// Platform abstraction for forfeit-recorder: Windows (Win32/DXGI/WASAPI) and Linux (Wayland/KDE, X11).
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#pragma once

#include <obs.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

constexpr size_t CODEC_COUNT = 3;
inline constexpr const char *CODECS[CODEC_COUNT] = {"h264", "hevc", "av1"};

struct EncoderFamily {
	const char *name;
	const char *ids[CODEC_COUNT];
};

struct MicInfo {
	std::string id;
	std::string name;
};

struct MonitorInfo {
	std::string id;
	std::string name;
	int width = 0;
	int height = 0;
	bool primary = false;
};

struct ProcessStats {
	double cpu_pct = 0;
	long long mem_mb = 0;
};

struct PlatformRecording;
struct PlatformGpuCheck;
struct PlatformStatsState;

using HotkeyCallback = void (*)(const char *name);

// Startup / shutdown / clocks
bool platform_init(int argc, char **argv, std::string &root, bool &debug_log);
void platform_post_obs_startup();
void platform_shutdown();
double platform_wall_ms();

// Graphics & modules
const char *platform_graphics_module();
bool platform_load_modules(const std::string &root);

// GPUs & adapter selection
void platform_init_gpus(int argc, char **argv);
uint32_t platform_gpu_adapter_index();
void platform_add_ready_gpu_fields(obs_data_t *ready);
PlatformGpuCheck *platform_check_game_gpu(obs_data_t *video, std::string &why, std::string &err_code,
					  std::string &err_luid);
void platform_add_started_gpu_fields(obs_data_t *ok, PlatformGpuCheck *check);
void platform_free_gpu_check(PlatformGpuCheck *check);

// Encoders
const std::vector<EncoderFamily> &platform_encoders();
obs_data_t *platform_encoder_settings(const char *family, size_t codec, int kbps, int keyint);

// Per-recording platform state & capture
PlatformRecording *platform_recording_create();
void platform_recording_destroy(PlatformRecording *pr);

obs_source_t *platform_make_video_source(obs_data_t *video, PlatformRecording *pr, std::string &capture,
					 bool &monitor_capture, obs_data_t *&fallback, std::string &why);
void platform_on_video_source_created(PlatformRecording *pr, obs_source_t *video, obs_sceneitem_t *item);
void platform_on_game_front(PlatformRecording *pr, obs_sceneitem_t *item, bool front);
bool platform_window_exists(const std::string &window);
void platform_recording_tick(PlatformRecording *pr, obs_scene_t *scene, obs_source_t *&video, obs_sceneitem_t *&item,
			     bool front, const std::string &window);

// Audio & monitors
std::vector<MicInfo> platform_mic_list();
std::vector<MonitorInfo> platform_monitor_list();
obs_source_t *platform_make_audio_source(obs_data_t *a, std::string &why);

// Foreground executable & hotkeys
std::string platform_front_exe();
void platform_bind_hotkeys(PlatformRecording *pr, obs_data_t *keys, HotkeyCallback cb);
void platform_unbind_hotkeys(PlatformRecording *pr);

// Stats
PlatformStatsState *platform_stats_create();
void platform_stats_destroy(PlatformStatsState *st);
ProcessStats platform_sample_stats(PlatformStatsState *st);
