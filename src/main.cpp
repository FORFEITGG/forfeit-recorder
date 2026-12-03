// forfeit-recorder: records a League of Legends game with libobs, the engine of OBS Studio.
// The FORFEIT app starts it and drives it over stdin/stdout, one JSON object per line
// (PROTOCOL.md). It owns no files beyond what it is told to write, and never decides on its
// own what to keep: the app does.
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#include "platform.h"

#include <obs.h>
#include <util/base.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define RECORDER_VERSION "0.1.7"
#define PROTOCOL_VERSION 1

namespace {

// ---------------------------------------------------------------- output to the app

std::mutex out_mutex;

/** Writes one event line to stdout and releases the data. `raw` is one more member written
 * verbatim (`"key":value`), for what obs_data cannot hold, such as an array of strings; only
 * fixed text of ours goes there, never input. */
void emit(obs_data_t *data, const std::string &raw = "")
{
	std::lock_guard lock(out_mutex);
	obs_data_set_int(data, "v", PROTOCOL_VERSION);
	std::string line = obs_data_get_json(data); // compact, one line, ends with '}'
	if (!raw.empty())
		line.insert(line.size() - 1, "," + raw);
	fputs(line.c_str(), stdout);
	fputc('\n', stdout);
	fflush(stdout);
	obs_data_release(data);
}

obs_data_t *event(const char *name, long long id = 0)
{
	obs_data_t *data = obs_data_create();
	obs_data_set_string(data, "ev", name);
	if (id)
		obs_data_set_int(data, "id", id);
	return data;
}

void error(long long id, const char *code, const std::string &message)
{
	obs_data_t *data = event("error", id);
	obs_data_set_string(data, "code", code);
	obs_data_set_string(data, "message", message.c_str());
	emit(data);
}

bool debug_log = false;

// libobs's log goes to stderr, which the app keeps in its own log (debug lines only on request).
void log_handler(int level, const char *format, va_list args, void *)
{
	if (level == LOG_DEBUG && !debug_log)
		return;
	char line[4096];
	vsnprintf(line, sizeof(line), format, args);
	const char *tag = level <= LOG_ERROR ? "error" : level == LOG_WARNING ? "warn" : "info";
	std::lock_guard lock(out_mutex);
	fprintf(stderr, "[obs:%s] %s\n", tag, line);
	fflush(stderr);
}

// ---------------------------------------------------------------- clocks

/** libobs time (os_gettime_ns) as wall clock milliseconds. */
double obs_ns_to_wall(uint64_t ns)
{
	return platform_wall_ms() - ((double)os_gettime_ns() - (double)ns) / 1e6;
}

// ---------------------------------------------------------------- video & encoders

bool reset_video(uint32_t base_w, uint32_t base_h, uint32_t out_w, uint32_t out_h, uint32_t fps)
{
	obs_video_info ovi = {};
	ovi.graphics_module = platform_graphics_module();
	ovi.fps_num = fps;
	ovi.fps_den = 1;
	ovi.base_width = base_w;
	ovi.base_height = base_h;
	ovi.output_width = out_w;
	ovi.output_height = out_h;
	ovi.output_format = VIDEO_FORMAT_NV12;
	ovi.adapter = platform_gpu_adapter_index();
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BICUBIC;
	return obs_reset_video(&ovi) == OBS_VIDEO_SUCCESS;
}

/** Between recordings (the app starts us in champ select, minutes before the game) libobs still
 * renders its canvas every frame: the smallest one, 10 times a second, until start_recording sets
 * the real one. 10, not 1: changing video waits for the graphics thread's next frame, so at 1 fps
 * a start could wait up to a second. Sources are made only after start sets the real fps (game
 * capture and Windows Graphics Capture size their frame interval from it). */
bool idle_video()
{
	return reset_video(64, 64, 64, 64, 10);
}

bool registered(const char *id)
{
	if (!id)
		return false;
	const char *type;
	for (size_t i = 0; obs_enum_encoder_types(i, &type); i++)
		if (strcmp(type, id) == 0)
			return true;
	return false;
}

// ---------------------------------------------------------------- the recording

struct Recording {
	obs_scene_t *scene = nullptr;
	obs_source_t *video = nullptr;
	obs_sceneitem_t *item = nullptr;
	std::string capture; // what records the picture, for `started`
	// Game capture: today's capture, taken over when the game can't be hooked, and the seconds
	// the game's window has been there without a hook.
	obs_data_t *fallback = nullptr;
	std::atomic<bool> hooked{false};
	int unhooked_seconds = 0;
	// The game in front (game_front): only monitor capture hides the picture behind it.
	bool front = true;
	bool monitor_capture = false;
	std::string window;
	// The executable in front, as last told to the app (`front`).
	std::string front_exe;
	std::vector<obs_source_t *> audio;
	obs_encoder_t *venc = nullptr;
	std::vector<obs_encoder_t *> aenc;
	obs_output_t *ring = nullptr;
	obs_output_t *game = nullptr;
	PlatformRecording *plat = nullptr;

	// The ring output's file splits. We ask for each one ourselves on the first keyframe at or
	// past `max_time`: OBS's own rule splits only on a keyframe landing within 1 ms of it, and a
	// real game's keyframes drift off that, so the ring became one file for the whole game.
	std::mutex split_mutex;
	bool have_first = false;
	int64_t file_start = 0;
	int64_t max_time = 0;
	std::deque<double> starts;
	std::string first_path;
	std::atomic<bool> game_started{false};
};

Recording *rec = nullptr;
std::atomic<bool> recording{false};
// Guards `rec` between the command thread (start, stop) and the stats thread.
std::mutex rec_mutex;

void ring_packet(obs_output_t *, encoder_packet *pkt, encoder_packet_time *time, void *param)
{
	auto *r = static_cast<Recording *>(param);
	if (pkt->type != OBS_ENCODER_VIDEO || pkt->track_idx != 0 || !pkt->keyframe)
		return;
	// When the frame was rendered; without it (never seen), when its packet came out.
	double wall = time ? obs_ns_to_wall(time->cts) : platform_wall_ms();
	std::lock_guard lock(r->split_mutex);
	if (!r->have_first) {
		r->have_first = true;
		r->file_start = pkt->dts_usec;
		obs_data_t *data = event("segment");
		obs_data_set_string(data, "file", r->first_path.c_str());
		obs_data_set_double(data, "start", wall);
		emit(data);
		return;
	}
	if (pkt->dts_usec - r->file_start >= r->max_time - 1000) {
		// Runs just before the output takes this packet, so the new file starts on it.
		calldata_t cd = {};
		proc_handler_call(obs_output_get_proc_handler(r->ring), "split_file", &cd);
		calldata_free(&cd);
		r->file_start = pkt->dts_usec;
		r->starts.push_back(wall);
	}
}

/** The whole-game file's first frame, once: marks on it are placed from this time. */
void game_packet(obs_output_t *, encoder_packet *pkt, encoder_packet_time *time, void *param)
{
	auto *r = static_cast<Recording *>(param);
	if (pkt->type != OBS_ENCODER_VIDEO || pkt->track_idx != 0 || !pkt->keyframe || r->game_started)
		return;
	r->game_started = true;
	obs_data_t *data = event("game");
	obs_data_set_double(data, "start", time ? obs_ns_to_wall(time->cts) : platform_wall_ms());
	emit(data);
}

void ring_file_changed(void *param, calldata_t *cd)
{
	auto *r = static_cast<Recording *>(param);
	double start = 0;
	{
		std::lock_guard lock(r->split_mutex);
		if (!r->starts.empty()) {
			start = r->starts.front();
			r->starts.pop_front();
		}
	}
	obs_data_t *data = event("segment");
	obs_data_set_string(data, "file", calldata_string(cd, "next_file"));
	if (start)
		obs_data_set_double(data, "start", start);
	emit(data);
}

void output_stopped(void *param, calldata_t *cd)
{
	auto *name = static_cast<const char *>(param);
	long long code = calldata_int(cd, "code");
	if (code == OBS_OUTPUT_SUCCESS)
		return;
	const char *last = obs_output_get_last_error(static_cast<obs_output_t *>(calldata_ptr(cd, "output")));
	obs_data_t *data = event("error");
	obs_data_set_string(data, "code", "output_stopped");
	obs_data_set_string(data, "output", name);
	obs_data_set_int(data, "status", code);
	obs_data_set_string(data, "message", last ? last : "");
	emit(data);
}

void on_hotkey(const char *name)
{
	obs_data_t *ev = event("hotkey");
	obs_data_set_string(ev, "name", name);
	obs_data_set_double(ev, "at", platform_wall_ms());
	emit(ev);
}

void on_hooked(void *param, calldata_t *)
{
	auto *r = static_cast<Recording *>(param);
	r->hooked = true;
	obs_data_t *data = event("capture");
	obs_data_set_string(data, "method", "game");
	emit(data);
}

void on_unhooked(void *param, calldata_t *)
{
	static_cast<Recording *>(param)->hooked = false;
}

void watch_hook(Recording *r, bool on)
{
	signal_handler_t *sh = obs_source_get_signal_handler(r->video);
	if (on) {
		signal_handler_connect(sh, "hooked", on_hooked, r);
		signal_handler_connect(sh, "unhooked", on_unhooked, r);
	} else {
		signal_handler_disconnect(sh, "hooked", on_hooked, r);
		signal_handler_disconnect(sh, "unhooked", on_unhooked, r);
	}
}

void release(Recording *r)
{
	if (r->video && r->capture == "game")
		watch_hook(r, false);
	obs_data_release(r->fallback);
	platform_unbind_hotkeys(r->plat);
	if (r->game)
		obs_output_remove_packet_callback(r->game, game_packet, r);
	if (r->ring) {
		obs_output_remove_packet_callback(r->ring, ring_packet, r);
		signal_handler_disconnect(obs_output_get_signal_handler(r->ring), "file_changed", ring_file_changed,
					  r);
	}
	obs_output_release(r->ring);
	obs_output_release(r->game);
	obs_encoder_release(r->venc);
	for (obs_encoder_t *e : r->aenc)
		obs_encoder_release(e);
	for (uint32_t channel = 0; channel < 1 + r->audio.size(); channel++)
		obs_set_output_source(channel, nullptr);
	for (obs_source_t *s : r->audio)
		obs_source_release(s);
	obs_source_release(r->video);
	platform_recording_destroy(r->plat);
	obs_scene_release(r->scene);
	delete r;
}

void wait_inactive(obs_output_t *output)
{
	for (int i = 0; output && obs_output_active(output) && i < 200; i++)
		os_sleep_ms(50);
}

void stop_recording()
{
	if (!rec)
		return;
	recording = false;
	if (rec->ring)
		obs_output_stop(rec->ring);
	if (rec->game)
		obs_output_stop(rec->game);
	wait_inactive(rec->ring);
	wait_inactive(rec->game);
	std::lock_guard lock(rec_mutex);
	release(rec);
	rec = nullptr;
}

long long int_in(obs_data_t *data, const char *key, long long min, long long max, long long fallback)
{
	if (!obs_data_has_user_value(data, key))
		return fallback;
	long long v = obs_data_get_int(data, key);
	return v < min || v > max ? -1 : v;
}

/** "mics": the microphones the app may name in an audio entry's "mic". */
void list_mics(long long id)
{
	obs_data_t *data = event("mics", id);
	obs_data_array_t *items = obs_data_array_create();
	for (const auto &m : platform_mic_list()) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "id", m.id.c_str());
		obs_data_set_string(item, "name", m.name.c_str());
		obs_data_array_push_back(items, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "mics", items);
	obs_data_array_release(items);
	emit(data);
}

obs_output_t *make_output(const char *name, obs_data_t *settings, Recording *r)
{
	obs_output_t *out = obs_output_create("mp4_output", name, settings, nullptr);
	if (!out)
		return nullptr;
	obs_output_set_video_encoder(out, r->venc);
	for (size_t i = 0; i < r->aenc.size(); i++)
		obs_output_set_audio_encoder(out, r->aenc[i], i);
	signal_handler_connect(obs_output_get_signal_handler(out), "stop", output_stopped, (void *)name);
	return out;
}

std::string join(const std::string &dir, const std::string &file)
{
	return dir.empty() || dir.back() == '/' || dir.back() == '\\' ? dir + file : dir + "/" + file;
}

void start_recording(long long id, obs_data_t *cmd)
{
	if (rec) {
		error(id, "busy", "already recording");
		return;
	}
	obs_data_t *video = obs_data_get_obj(cmd, "video");
	obs_data_t *ring = obs_data_get_obj(cmd, "ring");
	obs_data_array_t *audio = obs_data_get_array(cmd, "audio");
	obs_data_t *hotkeys = obs_data_get_obj(cmd, "hotkeys");
	std::string why;
	std::string err_code;
	std::string err_luid;
	auto *r = new Recording();
	r->plat = platform_recording_create();
	PlatformGpuCheck *gpu_check = nullptr;
	size_t codec = 0; // index in CODECS: asked for, then what really records

	do {
		if (!video || !ring) {
			why = "video and ring are required";
			break;
		}
		long long w = int_in(video, "width", 320, 7680, 1920);
		long long h = int_in(video, "height", 240, 4320, 1080);
		long long ow = int_in(video, "outWidth", 320, 7680, w);
		long long oh = int_in(video, "outHeight", 240, 4320, h);
		long long fps = int_in(video, "fps", 24, 240, 60);
		long long kbps = int_in(video, "kbps", 500, 100000, 12000);
		long long keyint = int_in(video, "keyint", 1, 10, 2);
		long long segment = int_in(ring, "seconds", 2, 60, 10);
		std::string dir = obs_data_get_string(ring, "dir");
		if (w < 0 || h < 0 || ow < 0 || oh < 0 || fps < 0 || kbps < 0 || keyint < 0 || segment < 0 ||
		    segment % keyint != 0) {
			why = "a number is out of range (segment must be a multiple of keyint)";
			break;
		}
		const char *codec_name = obs_data_get_string(video, "codec");
		codec = *codec_name ? CODEC_COUNT : 0;
		for (size_t c = 0; c < CODEC_COUNT && codec == CODEC_COUNT; c++)
			if (strcmp(codec_name, CODECS[c]) == 0)
				codec = c;
		if (codec == CODEC_COUNT) {
			why = "video.codec must be h264, hevc or av1";
			break;
		}
		if (dir.empty() || os_mkdirs(dir.c_str()) == MKDIR_ERROR) {
			why = "ring.dir cannot be created";
			break;
		}
		gpu_check = platform_check_game_gpu(video, why, err_code, err_luid);
		if (!why.empty())
			break;
		if (!reset_video((uint32_t)w, (uint32_t)h, (uint32_t)ow, (uint32_t)oh, (uint32_t)fps)) {
			why = "video could not start on this GPU";
			break;
		}

		r->window = obs_data_get_string(video, "window");
		r->video = platform_make_video_source(video, r->plat, r->capture, r->monitor_capture, r->fallback, why);
		if (!r->video)
			break;
		if (r->capture == "game")
			watch_hook(r, true);
		r->scene = obs_scene_create_private("scene");
		r->item = obs_scene_add(r->scene, r->video);
		vec2 bounds{(float)w, (float)h};
		obs_sceneitem_set_bounds_type(r->item, OBS_BOUNDS_SCALE_INNER);
		obs_sceneitem_set_bounds_alignment(r->item, OBS_ALIGN_CENTER);
		obs_sceneitem_set_bounds(r->item, &bounds);
		obs_set_output_source(0, obs_scene_get_source(r->scene));

		for (size_t i = 0; audio && i < obs_data_array_count(audio) && why.empty(); i++) {
			obs_data_t *a = obs_data_array_item(audio, i);
			obs_source_t *s = platform_make_audio_source(a, why);
			obs_data_release(a);
			if (s) {
				r->audio.push_back(s);
				obs_set_output_source((uint32_t)r->audio.size(), s);
			}
		}
		if (!why.empty())
			break;

		// Track 1 is the mix; each source also has its own track.
		size_t tracks = 1;
		for (obs_source_t *s : r->audio) {
			uint32_t mixers = obs_source_get_audio_mixers(s);
			for (size_t t = 1; t < MAX_AUDIO_MIXES; t++)
				if (mixers & (1u << t))
					tracks = std::max(tracks, t + 1);
		}
		for (size_t t = 0; t < tracks; t++) {
			obs_data_t *as = obs_data_create();
			obs_data_set_int(as, "bitrate", t == 0 ? 192 : 128);
			std::string name = "audio" + std::to_string(t + 1);
			obs_encoder_t *e = obs_audio_encoder_create("ffmpeg_opus", name.c_str(), as, t, nullptr);
			obs_data_release(as);
			if (!e) {
				why = "the audio encoder could not be created";
				break;
			}
			obs_encoder_set_audio(e, obs_get_audio());
			r->aenc.push_back(e);
		}
		if (!why.empty())
			break;

		// The ring: short files that the app cuts clips from and deletes when they are old.
		char *first = os_generate_formatted_filename("mp4", false, "seg-%CCYY%MM%DD-%hh%mm%ss");
		r->first_path = join(dir, first);
		bfree(first);
		r->max_time = segment * 1000000LL;
		obs_data_t *rs = obs_data_create();
		obs_data_set_string(rs, "path", r->first_path.c_str());
		obs_data_set_string(rs, "directory", dir.c_str());
		obs_data_set_string(rs, "format", "seg-%CCYY%MM%DD-%hh%mm%ss");
		obs_data_set_string(rs, "extension", "mp4");
		// Split on, but no max_time_sec: ring_packet asks for every split.
		obs_data_set_bool(rs, "split_file", true);
		r->ring = make_output("ring", rs, r);
		obs_data_release(rs);
		if (!r->ring) {
			why = "the ring output could not be created";
			break;
		}
		obs_output_add_packet_callback(r->ring, ring_packet, r);
		signal_handler_connect(obs_output_get_signal_handler(r->ring), "file_changed", ring_file_changed, r);

		// The whole game, when asked: one Hybrid MP4 from the same encoders.
		const char *game = obs_data_get_string(cmd, "game");
		if (*game) {
			obs_data_t *gs = obs_data_create();
			obs_data_set_string(gs, "path", game);
			r->game = make_output("game", gs, r);
			obs_data_release(gs);
			if (!r->game) {
				why = "the game output could not be created";
				break;
			}
			obs_output_add_packet_callback(r->game, game_packet, r);
		}

		// The first encoder the ring starts with. With "auto", one that is registered but fails
		// to open (NVENC on an old driver, say) hands over to the next in the table. A codec no
		// family here can record (AV1 on an older GPU) records H.264 instead of failing.
		const char *wanted = obs_data_get_string(video, "encoder");
		bool any = !*wanted || strcmp(wanted, "auto") == 0;
		bool started = false;
		why = "no encoder available";
		const auto &encoders = platform_encoders();
		for (size_t c : {codec, size_t(0)}) {
			for (const auto &e : encoders) {
				if (started || (!any && strcmp(wanted, e.name) != 0) || !registered(e.ids[c]))
					continue;
				obs_data_t *vs = platform_encoder_settings(e.name, c, (int)kbps, (int)keyint);
				obs_encoder_t *venc = obs_video_encoder_create(e.ids[c], "video", vs, nullptr);
				obs_data_release(vs);
				if (!venc) {
					why = std::string("the ") + e.name + " " + CODECS[c] + " encoder could not be created";
					blog(LOG_WARNING, "[recorder] %s", why.c_str());
					continue;
				}
				obs_encoder_set_video(venc, obs_get_video());
				obs_output_set_video_encoder(r->ring, venc);
				if (r->game)
					obs_output_set_video_encoder(r->game, venc);
				obs_encoder_release(r->venc); // the one that failed before, now held by nothing
				r->venc = venc;
				if (obs_output_start(r->ring)) {
					started = true;
					codec = c;
					break;
				}
				const char *last = obs_output_get_last_error(r->ring);
				why = std::string("the ring could not start with ") + e.name + " " + CODECS[c] + ": " +
				      (last ? last : "");
				blog(LOG_WARNING, "[recorder] %s", why.c_str());
			}
		}
		if (!started)
			break;
		why.clear();
		if (r->game && !obs_output_start(r->game)) {
			const char *last = obs_output_get_last_error(r->game);
			why = std::string("the game file could not start: ") + (last ? last : "");
			obs_output_stop(r->ring);
			wait_inactive(r->ring);
			break;
		}
		if (hotkeys)
			platform_bind_hotkeys(r->plat, hotkeys, on_hotkey);
	} while (false);

	obs_data_release(video);
	obs_data_release(ring);
	obs_data_array_release(audio);
	obs_data_release(hotkeys);

	if (!why.empty()) {
		platform_free_gpu_check(gpu_check);
		release(r);
		idle_video();
		if (err_code.empty()) {
			error(id, "start_failed", why);
			return;
		}
		obs_data_t *data = event("error", id);
		obs_data_set_string(data, "code", err_code.c_str());
		obs_data_set_string(data, "message", why.c_str());
		if (!err_luid.empty())
			obs_data_set_string(data, "luid", err_luid.c_str());
		emit(data);
		return;
	}
	platform_on_video_source_created(r->plat, r->video, r->item);
	{
		std::lock_guard lock(rec_mutex);
		rec = r;
	}
	recording = true;
	obs_data_t *ok = event("started", id);
	obs_data_set_string(ok, "encoder", obs_encoder_get_id(r->venc));
	obs_data_set_string(ok, "codec", CODECS[codec]);
	obs_data_set_string(ok, "capture", r->capture.c_str());
	platform_add_started_gpu_fields(ok, gpu_check);
	platform_free_gpu_check(gpu_check);
	emit(ok);
}

/** The game in front or not. Behind it, the picture is black (audio goes on), so monitor
 * capture never records what the player alt-tabbed to; the game's own picture needs no hiding. */
void game_front(long long id, obs_data_t *cmd)
{
	if (!obs_data_has_user_value(cmd, "front")) {
		error(id, "bad_command", "game_front needs front");
		return;
	}
	std::lock_guard lock(rec_mutex);
	if (!rec)
		return;
	rec->front = obs_data_get_bool(cmd, "front");
	if (rec->monitor_capture)
		platform_on_game_front(rec->plat, rec->item, rec->front);
}

/** Game capture that never hooked: today's capture takes over the same scene, mid-recording. */
void use_fallback(Recording *r, const char *reason)
{
	obs_data_t *fallback = r->fallback;
	r->fallback = nullptr;
	std::string why;
	obs_source_t *source =
		platform_make_video_source(fallback, r->plat, r->capture, r->monitor_capture, r->fallback, why);
	obs_data_release(fallback);
	if (!source) {
		blog(LOG_WARNING, "[recorder] no fallback capture: %s", why.c_str());
		return;
	}
	watch_hook(r, false);
	obs_sceneitem_t *item = obs_scene_add(r->scene, source);
	vec2 bounds;
	obs_sceneitem_get_bounds(r->item, &bounds);
	obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
	obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
	obs_sceneitem_set_bounds(item, &bounds);
	obs_sceneitem_set_visible(item, !r->monitor_capture || r->front);
	obs_sceneitem_remove(r->item);
	obs_source_release(r->video);
	r->video = source;
	r->item = item;
	platform_on_video_source_created(r->plat, r->video, r->item);
	blog(LOG_INFO, "[recorder] game capture %s: %s instead", reason, r->capture.c_str());
	obs_data_t *data = event("capture");
	obs_data_set_string(data, "method", r->capture.c_str());
	obs_data_set_string(data, "reason", reason);
	emit(data);
}

/** Once a second: game capture gets this long to hook the game's window once it is there. */
const int HOOK_SECONDS = 15;
void check_hook(Recording *r)
{
	if (!r->fallback || r->hooked)
		return;
	r->unhooked_seconds = platform_window_exists(r->window) ? r->unhooked_seconds + 1 : 0;
	if (r->unhooked_seconds >= HOOK_SECONDS)
		use_fallback(r, "did not hook");
}

/** Once a second: tells the app which executable is in front when that changes, so a clip
 * taken with its key can carry the game the player was looking at. */
void report_front(Recording *r)
{
	std::string exe = platform_front_exe();
	if (exe == r->front_exe)
		return;
	r->front_exe = exe;
	obs_data_t *data = event("front");
	obs_data_set_string(data, "exe", exe.c_str());
	emit(data);
}

/** "game_start": the whole game as one file from now on, beside the running ring. It begins on
 * the next keyframe; `game` says when. */
void start_game_file(long long id, obs_data_t *cmd)
{
	std::string path = obs_data_get_string(cmd, "path");
	if (!rec) {
		error(id, "not_recording", "nothing is recording");
		return;
	}
	if (rec->game) {
		error(id, "busy", "a whole-game file is already being written");
		return;
	}
	if (path.empty()) {
		error(id, "bad_command", "game_start needs path");
		return;
	}
	obs_data_t *gs = obs_data_create();
	obs_data_set_string(gs, "path", path.c_str());
	obs_output_t *game = make_output("game", gs, rec);
	obs_data_release(gs);
	if (!game) {
		error(id, "start_failed", "the game output could not be created");
		return;
	}
	rec->game_started = false;
	obs_output_add_packet_callback(game, game_packet, rec);
	if (!obs_output_start(game)) {
		const char *last = obs_output_get_last_error(game);
		error(id, "start_failed", std::string("the game file could not start: ") + (last ? last : ""));
		obs_output_remove_packet_callback(game, game_packet, rec);
		obs_output_release(game);
		return;
	}
	{
		std::lock_guard lock(rec_mutex);
		rec->game = game;
	}
	emit(event("game_started", id));
}

/** "game_stop": closes the whole-game file; the ring goes on. */
void stop_game_file(long long id)
{
	if (!rec || !rec->game) {
		error(id, "no_game", "no whole-game file is being written");
		return;
	}
	obs_output_t *game = rec->game;
	obs_output_stop(game);
	wait_inactive(game);
	{
		std::lock_guard lock(rec_mutex);
		rec->game = nullptr;
	}
	obs_output_remove_packet_callback(game, game_packet, rec);
	obs_output_release(game);
	emit(event("game_stopped", id));
}

/** "monitors": what monitor capture can record, with monitor capture's own ids. */
void list_monitors(long long id)
{
	obs_data_t *data = event("monitors", id);
	obs_data_array_t *items = obs_data_array_create();
	for (const auto &m : platform_monitor_list()) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "id", m.id.c_str());
		obs_data_set_string(item, "name", m.name.c_str());
		obs_data_set_int(item, "width", m.width);
		obs_data_set_int(item, "height", m.height);
		obs_data_set_bool(item, "primary", m.primary);
		obs_data_array_push_back(items, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "monitors", items);
	obs_data_array_release(items);
	emit(data);
}

void add_mark(long long id, obs_data_t *cmd)
{
	if (!rec || !rec->game) {
		error(id, "no_game", "no whole-game file is being written");
		return;
	}
	calldata_t cd = {};
	calldata_set_string(&cd, "chapter_name", obs_data_get_string(cmd, "name"));
	proc_handler_call(obs_output_get_proc_handler(rec->game), "add_chapter", &cd);
	calldata_free(&cd);
	emit(event("marked", id));
}

// ---------------------------------------------------------------- stats

/** Every few seconds while recording: frames, drops and what the helper costs. */
void stats_loop(std::atomic<bool> &running)
{
	uint32_t last_lagged = obs_get_lagged_frames();
	uint32_t last_total = obs_get_total_frames();
	uint32_t last_skipped = 0;
	PlatformStatsState *st = platform_stats_create();
	int tick = 0;
	while (running) {
		os_sleep_ms(250);
		// Once a second: the game's window may move or resize (re-crop), game capture may not
		// have hooked it, the player may have moved to another monitor or app.
		if (++tick % 4 == 0) {
			std::lock_guard lock(rec_mutex);
			if (rec) {
				platform_recording_tick(rec->plat, rec->scene, rec->video, rec->item, rec->front,
							rec->window);
				check_hook(rec);
				report_front(rec);
			}
		}
		if (tick % 20)
			continue;
		ProcessStats pstats = platform_sample_stats(st);
		std::lock_guard lock(rec_mutex);
		if (!recording || !rec)
			continue;
		uint32_t lagged = obs_get_lagged_frames(), total = obs_get_total_frames();
		uint32_t skipped = video_output_get_skipped_frames(obs_get_video());
		obs_data_t *data = event("stats");
		obs_data_set_double(data, "fps", obs_get_active_fps());
		obs_data_set_int(data, "frames", total - last_total);
		obs_data_set_int(data, "lagged", lagged - last_lagged);
		obs_data_set_int(data, "skipped", skipped - last_skipped);
		obs_data_set_int(data, "dropped", rec->ring ? obs_output_get_frames_dropped(rec->ring) : 0);
		obs_data_set_double(data, "cpu", pstats.cpu_pct);
		obs_data_set_int(data, "memMB", pstats.mem_mb);
		// Game capture still waiting for its hook isn't a missing picture yet: the fallback comes.
		obs_data_set_bool(data, "source",
				  obs_source_get_width(rec->video) > 0 || (rec->fallback && !rec->hooked));
		emit(data);
		last_lagged = lagged;
		last_total = total;
		last_skipped = skipped;
	}
	platform_stats_destroy(st);
}

} // namespace

int main(int argc, char **argv)
{
	std::string root;
	if (!platform_init(argc, argv, root, debug_log))
		return 1;
	base_set_log_handler(log_handler, nullptr);

	// The GPU: the one the app names (--adapter ...), else the graphics card.
	platform_init_gpus(argc, argv);

	if (!obs_startup("en-US", nullptr, nullptr)) {
		error(0, "startup", "libobs could not start");
		platform_shutdown();
		return 1;
	}
	obs_audio_info2 oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	if (!obs_reset_audio2(&oai) || !idle_video()) {
		error(0, "startup", "audio or video could not start");
		obs_shutdown();
		platform_shutdown();
		return 1;
	}
	bool all_modules = platform_load_modules(root);
	platform_post_obs_startup();

	obs_data_t *ready = event("ready");
	obs_data_set_string(ready, "version", RECORDER_VERSION);
	obs_data_set_string(ready, "obs", obs_get_version_string());
	obs_data_set_int(ready, "protocol", PROTOCOL_VERSION);
	obs_data_set_bool(ready, "modules", all_modules);
	platform_add_ready_gpu_fields(ready);
	// [{"name":"nvenc","codecs":["h264","hevc"]}, ...], by hand: obs_data holds no array of
	// strings. Only our fixed names go in, so nothing needs escaping.
	std::string encoders;
	for (const auto &e : platform_encoders()) {
		std::string codecs;
		for (size_t c = 0; c < CODEC_COUNT; c++)
			if (registered(e.ids[c]))
				codecs += std::string(codecs.empty() ? "" : ",") + "\"" + CODECS[c] + "\"";
		if (!codecs.empty())
			encoders += std::string(encoders.empty() ? "" : ",") + "{\"name\":\"" + e.name +
				    "\",\"codecs\":[" + codecs + "]}";
	}
	emit(ready, "\"encoders\":[" + encoders + "]");

	std::atomic<bool> running{true};
	std::thread stats(stats_loop, std::ref(running));

	// One command per line until "quit" or until the app closes our stdin (it quit or died).
	std::string line;
	while (std::getline(std::cin, line)) {
		if (line.rfind("\xEF\xBB\xBF", 0) == 0) // a UTF-8 BOM some callers' pipes begin with
			line.erase(0, 3);
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			continue;
		obs_data_t *cmd = obs_data_create_from_json(line.c_str());
		if (!cmd) {
			error(0, "bad_json", "not a JSON object");
			continue;
		}
		long long id = obs_data_get_int(cmd, "id");
		std::string op = obs_data_get_string(cmd, "op");
		if (op == "start")
			start_recording(id, cmd);
		else if (op == "stop") {
			if (rec) {
				stop_recording();
				if (!idle_video())
					blog(LOG_WARNING, "[recorder] video could not go back to idle");
			}
			emit(event("stopped", id));
		} else if (op == "mark")
			add_mark(id, cmd);
		else if (op == "game_front")
			game_front(id, cmd);
		else if (op == "mics")
			list_mics(id);
		else if (op == "monitors")
			list_monitors(id);
		else if (op == "game_start")
			start_game_file(id, cmd);
		else if (op == "game_stop")
			stop_game_file(id);
		else if (op == "quit") {
			obs_data_release(cmd);
			break;
		} else
			error(id, "unknown_op", op);
		obs_data_release(cmd);
	}

	stop_recording();
	running = false;
	stats.join();
	obs_shutdown();
	platform_shutdown();
	return 0;
}
