// forfeit-recorder: records a League of Legends game with libobs, the engine of OBS Studio.
// The FORFEIT app starts it and drives it over stdin/stdout, one JSON object per line
// (PROTOCOL.md). It owns no files beyond what it is told to write, and never decides on its
// own what to keep: the app does.
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#include <obs.h>
#include <util/base.h>
#include <util/platform.h>
#include <util/windows/window-helpers.h>

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <dxgi1_2.h>
#include <objbase.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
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

/** Wall clock, in milliseconds since 1970 (the app's Date.now()). */
double wall_ms()
{
	FILETIME ft;
	GetSystemTimePreciseAsFileTime(&ft);
	ULARGE_INTEGER t{{ft.dwLowDateTime, ft.dwHighDateTime}};
	return (double)(t.QuadPart - 116444736000000000ULL) / 10000.0;
}

/** libobs time (os_gettime_ns) as wall clock milliseconds. */
double obs_ns_to_wall(uint64_t ns)
{
	return wall_ms() - ((double)os_gettime_ns() - (double)ns) / 1e6;
}

// ---------------------------------------------------------------- startup

std::string exe_dir()
{
	wchar_t path[MAX_PATH];
	DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
	std::wstring dir(path, len);
	dir.resize(dir.find_last_of(L"\\/"));
	char *utf8 = nullptr;
	os_wcs_to_utf8_ptr(dir.c_str(), dir.size(), &utf8);
	std::string result(utf8 ? utf8 : "");
	bfree(utf8);
	return result;
}

// The plugins shipped next to the helper, in OBS's own layout (core/<name>/<name>.dll).
const char *const MODULES[] = {"image-source", "obs-ffmpeg", "obs-nvenc", "obs-outputs",
			       "obs-qsv11",    "obs-x264",   "win-capture", "win-wasapi"};

bool load_modules(const std::string &root)
{
	bool ok = true;
	for (const char *name : MODULES) {
		std::string bin = root + "/core/" + name + "/" + name + ".dll";
		std::string data = root + "/core/" + name + "/data";
		obs_module_t *module = nullptr;
		int code = obs_open_module(&module, bin.c_str(), data.c_str());
		if (code != MODULE_SUCCESS || !obs_init_module(module)) {
			blog(LOG_ERROR, "Module %s failed to load (%d)", name, code);
			ok = false;
		}
	}
	obs_post_load_modules();
	return ok;
}

// ---------------------------------------------------------------- GPUs

/** A GPU as DXGI lists it: `index` is its place in EnumAdapters1's order, libobs's `adapter`. */
struct Gpu {
	UINT index;
	LUID luid;
	std::string name;
	uint64_t vram;
};

std::vector<Gpu> gpus;
/** The GPU libobs renders and encodes on, chosen once at startup (libobs can't move). */
const Gpu *gpu_in_use = nullptr;

std::string utf8(const wchar_t *w)
{
	char *u = nullptr;
	os_wcs_to_utf8_ptr(w, 0, &u);
	std::string s(u ? u : "");
	bfree(u);
	return s;
}

bool same_luid(LUID a, LUID b)
{
	return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

std::string luid_text(LUID l)
{
	char text[17];
	snprintf(text, sizeof(text), "%08lx%08lx", (unsigned long)l.HighPart, (unsigned long)l.LowPart);
	return text;
}

bool parse_luid(const std::string &text, LUID &l)
{
	if (text.size() != 16 || text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
		return false;
	l.HighPart = (LONG)std::stoul(text.substr(0, 8), nullptr, 16);
	l.LowPart = (DWORD)std::stoul(text.substr(8), nullptr, 16);
	return true;
}

/** Every hardware GPU, in the order libobs counts them. */
std::vector<Gpu> list_gpus()
{
	std::vector<Gpu> list;
	IDXGIFactory1 *factory = nullptr;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return list;
	IDXGIAdapter1 *a = nullptr;
	for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; i++) {
		DXGI_ADAPTER_DESC1 d;
		if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			list.push_back({i, d.AdapterLuid, utf8(d.Description), d.DedicatedVideoMemory});
		a->Release();
	}
	factory->Release();
	return list;
}

const Gpu *gpu_by_luid(LUID luid)
{
	for (const Gpu &g : gpus)
		if (same_luid(g.luid, luid))
			return &g;
	return nullptr;
}

/** The GPU with the most video memory: the graphics card, never the processor's own graphics.
 * DXGI's first adapter is the processor's on many PCs with both on (Windows' power-saving
 * choice), and recording there copied every frame across to it (a Radeon with a Ryzen's
 * graphics, 11-05: the whole desktop stuttered in fullscreen). */
const Gpu *strongest_gpu()
{
	const Gpu *best = nullptr;
	for (const Gpu &g : gpus)
		if (!best || g.vram > best->vram)
			best = &g;
	return best;
}

/** GPU time a process has used on one GPU (100 ns units), summed over its engines: what Task
 * Manager's GPU column reads. 0 when Windows won't say. */
uint64_t gpu_time(HANDLE process, LUID luid)
{
	D3DKMT_QUERYSTATISTICS q = {};
	q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
	q.AdapterLuid = luid;
	if (D3DKMTQueryStatistics(&q) < 0)
		return 0;
	uint64_t total = 0;
	for (ULONG node = 0; node < q.QueryResult.AdapterInformation.NodeCount; node++) {
		D3DKMT_QUERYSTATISTICS p = {};
		p.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
		p.AdapterLuid = luid;
		p.hProcess = process;
		p.QueryProcessNode.NodeId = node;
		if (D3DKMTQueryStatistics(&p) >= 0)
			total += (uint64_t)p.QueryResult.ProcessNodeInformation.RunningTime.QuadPart;
	}
	return total;
}

/** The GPU the game behind `hwnd` draws on (the one it has used most), and its exe's path. */
const Gpu *game_gpu(HWND hwnd, std::string &exe)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process)
		return nullptr;
	wchar_t path[MAX_PATH];
	DWORD len = MAX_PATH;
	if (QueryFullProcessImageNameW(process, 0, path, &len))
		exe = utf8(path);
	const Gpu *best = nullptr;
	uint64_t most = 0;
	for (const Gpu &g : gpus) {
		uint64_t t = gpu_time(process, g.luid);
		blog(LOG_INFO, "[recorder] the game's GPU time on %s: %.1f s", g.name.c_str(), t / 1e7);
		if (t > most) {
			most = t;
			best = &g;
		}
	}
	CloseHandle(process);
	return best;
}

/** The GPU a monitor is plugged into, or null. */
const Gpu *monitor_gpu(HMONITOR monitor)
{
	const Gpu *found = nullptr;
	IDXGIFactory1 *factory = nullptr;
	if (!monitor || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return nullptr;
	IDXGIAdapter1 *a = nullptr;
	for (UINT i = 0; !found && factory->EnumAdapters1(i, &a) == S_OK; i++) {
		IDXGIOutput *o = nullptr;
		for (UINT j = 0; !found && a->EnumOutputs(j, &o) == S_OK; j++) {
			DXGI_OUTPUT_DESC d;
			if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == monitor) {
				DXGI_ADAPTER_DESC1 ad;
				if (SUCCEEDED(a->GetDesc1(&ad)))
					found = gpu_by_luid(ad.AdapterLuid);
			}
			o->Release();
		}
		a->Release();
	}
	factory->Release();
	return found;
}

/** A desktop PC: no battery. Laptops always show the picture through the processor's graphics. */
bool desktop_pc()
{
	SYSTEM_POWER_STATUS power;
	return GetSystemPowerStatus(&power) && power.BatteryFlag == 128;
}

bool process_running(std::initializer_list<const wchar_t *> names)
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE)
		return false;
	PROCESSENTRY32W e = {sizeof(e)};
	bool found = false;
	for (BOOL more = Process32FirstW(snap, &e); more && !found; more = Process32NextW(snap, &e))
		for (const wchar_t *name : names)
			found = found || _wcsicmp(e.szExeFile, name) == 0;
	CloseHandle(snap);
	return found;
}

bool reset_video(uint32_t base_w, uint32_t base_h, uint32_t out_w, uint32_t out_h, uint32_t fps)
{
	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-d3d11";
	ovi.fps_num = fps;
	ovi.fps_den = 1;
	ovi.base_width = base_w;
	ovi.base_height = base_h;
	ovi.output_width = out_w;
	ovi.output_height = out_h;
	ovi.output_format = VIDEO_FORMAT_NV12;
	ovi.adapter = gpu_in_use ? gpu_in_use->index : 0;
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

// ---------------------------------------------------------------- windows and monitors

/** The window named "title:class:exe", matched the way window capture matches it. */
HWND find_window(const std::string &window)
{
	if (window.empty())
		return nullptr;
	char *cls = nullptr, *title = nullptr, *exe = nullptr;
	ms_build_window_strings(window.c_str(), &cls, &title, &exe);
	HWND hwnd = ms_find_window_top_level(INCLUDE_MINIMIZED, WINDOW_PRIORITY_EXE, cls, title, exe);
	bfree(cls);
	bfree(title);
	bfree(exe);
	return hwnd;
}

/** The ids monitor capture may know a monitor by, best first (duplicator-monitor-capture.c:
 * the device interface name, else the GDI device name). */
std::vector<std::string> monitor_ids(HMONITOR monitor)
{
	std::vector<std::string> ids;
	MONITORINFOEXA mi;
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoA(monitor, (LPMONITORINFO)&mi))
		return ids;
	DISPLAY_DEVICEA device;
	device.cb = sizeof(device);
	if (EnumDisplayDevicesA(mi.szDevice, 0, &device, EDD_GET_DEVICE_INTERFACE_NAME))
		ids.push_back(device.DeviceID);
	ids.push_back(mi.szDevice);
	return ids;
}

/** monitor capture's own id for a monitor, taken from the source's list so it always matches.
 * Empty when it doesn't list it. */
std::string listed_id(HMONITOR monitor)
{
	std::string id;
	obs_properties_t *props = obs_get_source_properties("monitor_capture");
	obs_property_t *list = props ? obs_properties_get(props, "monitor_id") : nullptr;
	for (const std::string &candidate : monitor_ids(monitor))
		for (size_t i = 0; id.empty() && list && i < obs_property_list_item_count(list); i++)
			if (candidate == obs_property_list_item_string(list, i))
				id = candidate;
	obs_properties_destroy(props);
	return id;
}

/** monitor capture's id for the monitor that holds `window`, else for the primary monitor.
 * Empty when it lists neither. */
std::string pick_monitor(const std::string &window, HMONITOR &picked)
{
	std::string id;
	HWND hwnd = find_window(window);
	HMONITOR primary = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
	for (HMONITOR m : {hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY) : primary, primary})
		if (id.empty() && !(id = listed_id(m)).empty())
			picked = m;
	blog(LOG_INFO, "[recorder] monitor %s (%s)", id.c_str(),
	     !hwnd ? "no such window: primary" : picked == primary ? "the window's, primary" : "the window's");
	return id;
}

/** The monitor the player is using: the one of the window in front, or the pointer's while
 * the desktop or the taskbar is in front (they span every monitor). */
HMONITOR front_monitor()
{
	HWND hwnd = GetForegroundWindow();
	char cls[32] = "";
	if (hwnd)
		GetClassNameA(hwnd, cls, sizeof(cls));
	POINT pointer;
	if ((!hwnd || !strcmp(cls, "Progman") || !strcmp(cls, "WorkerW") || !strcmp(cls, "Shell_TrayWnd") ||
	     !strcmp(cls, "Shell_SecondaryTrayWnd")) &&
	    GetCursorPos(&pointer))
		return MonitorFromPoint(pointer, MONITOR_DEFAULTTOPRIMARY);
	return hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

/** The executable of the window in front ("FortniteClient-Win64-Shipping.exe"), or empty. */
std::string front_exe()
{
	HWND hwnd = GetForegroundWindow();
	if (!hwnd)
		return "";
	struct dstr exe = {0};
	ms_get_window_exe(&exe, hwnd);
	std::string name = exe.array ? exe.array : "";
	dstr_free(&exe);
	return name;
}

/** The monitor an id the app gave names, or null. */
HMONITOR monitor_by_id(const std::string &id)
{
	struct Find {
		const std::string *id;
		HMONITOR found;
	} find{&id, nullptr};
	EnumDisplayMonitors(
		nullptr, nullptr,
		[](HMONITOR m, HDC, LPRECT, LPARAM param) -> BOOL {
			auto *f = (Find *)param;
			for (const std::string &candidate : monitor_ids(m))
				if (candidate == *f->id) {
					f->found = m;
					return FALSE;
				}
			return TRUE;
		},
		(LPARAM)&find);
	return find.found;
}

// ---------------------------------------------------------------- encoders

// GPU first; x264 only when no GPU encoder works on this PC. One OBS id per codec, in the
// order of CODECS; nullptr where the family has no encoder for it.
const char *const CODECS[] = {"h264", "hevc", "av1"};
constexpr size_t CODEC_COUNT = sizeof(CODECS) / sizeof(CODECS[0]);
struct EncoderFamily {
	const char *name;
	const char *ids[CODEC_COUNT];
};
const EncoderFamily ENCODERS[] = {
	{"nvenc", {"obs_nvenc_h264_tex", "obs_nvenc_hevc_tex", "obs_nvenc_av1_tex"}},
	{"amf", {"h264_texture_amf", "h265_texture_amf", "av1_texture_amf"}},
	{"qsv", {"obs_qsv11_v2", "obs_qsv11_hevc", "obs_qsv11_av1"}},
	{"x264", {"obs_x264", nullptr, nullptr}},
};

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

/** Constant bitrate, a keyframe every `keyint` seconds and no B-frames: every frame's time in
 * the file is its capture time, and clips cut on any keyframe. */
obs_data_t *encoder_settings(const char *family, size_t codec, int kbps, int keyint)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "rate_control", "CBR");
	obs_data_set_int(s, "bitrate", kbps);
	obs_data_set_int(s, "keyint_sec", keyint);
	if (codec == 0) // "high" is an H.264 profile only; HEVC and AV1 keep their encoder's default
		obs_data_set_string(s, "profile", "high");
	if (strcmp(family, "nvenc") == 0) {
		// Lean on the GPU (11-04, RTX 3090 Ti, 1080p60 at 12 Mbps): adaptive quantization ran on
		// the CUDA cores (3D 11.9 % -> 0.6 %, beside the game), and p4 single pass with no
		// lookahead halves the encoder's own work (27.5 % -> 12.3 %). The same clip lost no
		// visible detail (SSIM 0.991 -> 0.990).
		obs_data_set_string(s, "preset", "p4");
		obs_data_set_string(s, "tune", "hq");
		obs_data_set_string(s, "multipass", "disabled");
		obs_data_set_bool(s, "lookahead", false);
		obs_data_set_bool(s, "adaptive_quantization", false);
		obs_data_set_int(s, "bf", 0);
	} else if (strcmp(family, "amf") == 0) {
		// Balanced, AMD's preset for recording and streaming: "quality", the heaviest, kept a
		// Radeon RX 9060 XT's video encoder 50 % busy at 1080p60 (11-05). Same bitrate.
		obs_data_set_string(s, "preset", "balanced");
		obs_data_set_int(s, "bf", 0);
	} else if (strcmp(family, "qsv") == 0) {
		obs_data_set_string(s, "target_usage", "TU4");
		obs_data_set_int(s, "bframes", 0);
	} else {
		obs_data_set_string(s, "preset", "veryfast");
		obs_data_set_string(s, "x264opts", "bframes=0");
	}
	return s;
}

// ---------------------------------------------------------------- the recording

struct Recording {
	obs_scene_t *scene = nullptr;
	obs_source_t *video = nullptr;
	obs_sceneitem_t *item = nullptr;
	const char *capture = ""; // what records the picture, for `started`
	// Game capture: today's capture, taken over when the game can't be hooked, and the seconds
	// the game's window has been there without a hook.
	obs_data_t *fallback = nullptr;
	std::atomic<bool> hooked{false};
	int unhooked_seconds = 0;
	// The game in front (game_front): only monitor capture hides the picture behind it.
	bool front = true;
	bool monitor_capture = false;
	// Monitor capture cropped to the game's window (Windows 10, windowed League).
	bool crop_to_window = false;
	std::string window;
	HMONITOR monitor = nullptr;
	// Monitor capture that follows the monitor in use (video.monitor "follow"): its method and
	// cursor, and the next monitor's capture, under the current one until it has a picture.
	bool follow = false;
	int monitor_method = 0;
	bool cursor = true;
	obs_source_t *next_video = nullptr;
	obs_sceneitem_t *next_item = nullptr;
	HMONITOR next_monitor = nullptr;
	int next_seconds = 0;
	// The executable in front, as last told to the app (`front`).
	std::string front_exe;
	std::vector<obs_source_t *> audio;
	obs_encoder_t *venc = nullptr;
	std::vector<obs_encoder_t *> aenc;
	obs_output_t *ring = nullptr;
	obs_output_t *game = nullptr;
	obs_hotkey_id hotkeys[2] = {OBS_INVALID_HOTKEY_ID, OBS_INVALID_HOTKEY_ID};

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

/** Crops the monitor picture to the game window's client area on that monitor. A window that
 * is gone, minimized or elsewhere keeps the last crop. */
void update_crop(Recording *r)
{
	if (!r->crop_to_window || !r->monitor)
		return;
	HWND hwnd = find_window(r->window);
	if (!hwnd || IsIconic(hwnd))
		return;
	RECT client;
	POINT origin{0, 0};
	if (!GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin))
		return;
	RECT win{origin.x, origin.y, origin.x + client.right, origin.y + client.bottom}, in;
	MONITORINFO mi = {sizeof(mi)};
	if (!GetMonitorInfoW(r->monitor, &mi) || !IntersectRect(&in, &win, &mi.rcMonitor))
		return;
	const RECT &m = mi.rcMonitor;
	uint32_t sw = obs_source_get_width(r->video), sh = obs_source_get_height(r->video);
	if (!sw || !sh)
		return;
	// The source's pixels may differ from the desktop's coordinates (scaling): crop in its own.
	double sx = (double)sw / (m.right - m.left), sy = (double)sh / (m.bottom - m.top);
	obs_sceneitem_crop crop{(int)lround((in.left - m.left) * sx), (int)lround((in.top - m.top) * sy),
				(int)lround((m.right - in.right) * sx), (int)lround((m.bottom - in.bottom) * sy)};
	obs_sceneitem_set_crop(r->item, &crop);
}

void ring_packet(obs_output_t *, encoder_packet *pkt, encoder_packet_time *time, void *param)
{
	auto *r = static_cast<Recording *>(param);
	if (pkt->type != OBS_ENCODER_VIDEO || pkt->track_idx != 0 || !pkt->keyframe)
		return;
	// When the frame was rendered; without it (never seen), when its packet came out.
	double wall = time ? obs_ns_to_wall(time->cts) : wall_ms();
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
	obs_data_set_double(data, "start", time ? obs_ns_to_wall(time->cts) : wall_ms());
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

/** A short two-note tick, built once as a WAV in memory: the player hears that a key worked
 * without looking away from the game. It plays on the default device, which is never captured
 * (only the chosen apps are). */
const std::vector<char> &chime()
{
	static std::vector<char> wav = [] {
		const int rate = 44100, samples = rate / 8;
		std::vector<int16_t> pcm(samples);
		for (int i = 0; i < samples; i++) {
			double t = (double)i / rate, freq = i < samples / 2 ? 880.0 : 1320.0;
			double fade = std::min(1.0, std::min(i, samples - i) / (rate * 0.01));
			pcm[i] = (int16_t)(sin(2 * 3.141592653589793 * freq * t) * fade * 6000);
		}
		auto u32 = [](std::vector<char> &v, uint32_t x) { v.insert(v.end(), (char *)&x, (char *)&x + 4); };
		auto u16 = [](std::vector<char> &v, uint16_t x) { v.insert(v.end(), (char *)&x, (char *)&x + 2); };
		std::vector<char> w;
		uint32_t bytes = samples * 2;
		w.insert(w.end(), {'R', 'I', 'F', 'F'});
		u32(w, 36 + bytes);
		w.insert(w.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
		u32(w, 16);
		u16(w, 1);
		u16(w, 1);
		u32(w, rate);
		u32(w, rate * 2);
		u16(w, 2);
		u16(w, 16);
		w.insert(w.end(), {'d', 'a', 't', 'a'});
		u32(w, bytes);
		w.insert(w.end(), (char *)pcm.data(), (char *)pcm.data() + bytes);
		return w;
	}();
	return wav;
}

void hotkey_pressed(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	PlaySoundA(chime().data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
	obs_data_t *ev = event("hotkey");
	obs_data_set_string(ev, "name", static_cast<const char *>(data));
	obs_data_set_double(ev, "at", wall_ms());
	emit(ev);
}

const char *const HOTKEYS[] = {"clip", "mark"};

void bind_hotkeys(Recording *r, obs_data_t *keys)
{
	for (int i = 0; i < 2; i++) {
		obs_data_t *combo = obs_data_get_obj(keys, HOTKEYS[i]);
		if (!combo)
			continue;
		r->hotkeys[i] = obs_hotkey_register_frontend(HOTKEYS[i], HOTKEYS[i], hotkey_pressed,
							     (void *)HOTKEYS[i]);
		obs_data_array_t *bindings = obs_data_array_create();
		obs_data_array_push_back(bindings, combo);
		obs_hotkey_load(r->hotkeys[i], bindings);
		obs_data_array_release(bindings);
		obs_data_release(combo);
	}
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
	if (r->video && strcmp(r->capture, "game") == 0)
		watch_hook(r, false);
	obs_data_release(r->fallback);
	for (obs_hotkey_id id : r->hotkeys)
		if (id != OBS_INVALID_HOTKEY_ID)
			obs_hotkey_unregister(id);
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
	obs_source_release(r->next_video);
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

/** The video source the app asked for: the game itself (game capture), its window, a monitor,
 * or OBS's colour (tests). */
obs_source_t *make_video_source(obs_data_t *video, Recording *r, std::string &why)
{
	std::string kind = obs_data_get_string(video, "source");
	r->window = obs_data_get_string(video, "window");
	r->crop_to_window = false;
	r->monitor = nullptr;
	r->monitor_capture = false;
	r->follow = false;
	obs_data_t *s = obs_data_create();
	obs_source_t *source = nullptr;
	if (kind == "game") {
		// The frames straight from the game's own Present, on its own GPU, through OBS's signed
		// hook: no compositor in the way (exclusive fullscreen too) and only the game recorded.
		// OBS Studio (or Streamlabs) shares the hook's names: while one runs, theirs comes first.
		obs_data_t *fallback = obs_data_get_obj(video, "fallback");
		bool other = process_running({L"obs64.exe", L"obs32.exe", L"Streamlabs OBS.exe"});
		if (r->window.empty()) {
			why = "video.window is required";
		} else if (!fallback || strcmp(obs_data_get_string(fallback, "source"), "game") == 0) {
			why = "video.fallback (a window or monitor) is required with game capture";
		} else if (other) {
			blog(LOG_INFO, "[recorder] OBS Studio is running: no game capture");
			source = make_video_source(fallback, r, why);
		} else {
			obs_data_set_string(s, "capture_mode", "window");
			obs_data_set_string(s, "window", r->window.c_str());
			obs_data_set_int(s, "priority", WINDOW_PRIORITY_EXE);
			obs_data_set_bool(s, "capture_cursor", obs_data_get_bool(video, "cursor"));
			obs_data_set_bool(s, "anti_cheat_hook", true);
			obs_data_set_bool(s, "capture_overlays", false);
			obs_data_set_bool(s, "allow_transparency", false);
			obs_data_set_bool(s, "limit_framerate", false);
			source = obs_source_create_private("game_capture", "game", s);
			r->capture = "game";
			r->fallback = fallback;
			fallback = nullptr;
		}
		obs_data_release(fallback);
	} else if (kind == "window") {
		if (r->window.empty()) {
			why = "video.window is required";
		} else {
			obs_data_set_string(s, "window", r->window.c_str());
			obs_data_set_int(s, "method", 2); // Windows Graphics Capture
			obs_data_set_int(s, "priority", WINDOW_PRIORITY_EXE);
			obs_data_set_bool(s, "cursor", obs_data_get_bool(video, "cursor"));
			obs_data_set_bool(s, "client_area", true);
			// 8-bit SDR frames from Windows, as on an SDR screen: on an HDR desktop no FP16
			// copy and tone-mapping per frame (League draws in SDR); no change on an SDR one.
			obs_data_set_bool(s, "force_sdr", true);
			source = obs_source_create_private("window_capture", "game", s);
			r->capture = "wgc";
		}
	} else if (kind == "monitor") {
		// monitor_capture's methods: 0 auto, 1 DXGI Desktop Duplication (no yellow border on
		// Windows 10), 2 Windows Graphics Capture.
		std::string method = obs_data_get_string(video, "method");
		int m = method.empty() || method == "auto" ? 0 : method == "dxgi" ? 1 : method == "wgc" ? 2 : -1;
		std::string id = obs_data_get_string(video, "monitor");
		// "follow": the monitor in use now, and whichever the player moves to (follow_front).
		// No id: the monitor League is on (exclusive fullscreen included), else the primary.
		r->follow = id == "follow";
		if (r->follow) {
			r->monitor = front_monitor();
			id = listed_id(r->monitor);
			if (id.empty())
				id = pick_monitor("", r->monitor);
		} else if (id.empty()) {
			id = pick_monitor(r->window, r->monitor);
		} else {
			r->monitor = monitor_by_id(id);
		}
		r->crop_to_window = obs_data_get_bool(video, "cropToWindow");
		r->monitor_method = m;
		r->cursor = obs_data_get_bool(video, "cursor");
		if (m < 0) {
			why = "video.method must be auto, dxgi or wgc";
		} else if (id.empty()) {
			why = "no monitor to capture";
		} else if (r->crop_to_window && r->window.empty()) {
			why = "video.cropToWindow needs video.window";
		} else if (r->crop_to_window && r->follow) {
			why = "video.cropToWindow can't follow the monitor in use";
		} else {
			obs_data_set_string(s, "monitor_id", id.c_str());
			obs_data_set_int(s, "method", m);
			obs_data_set_bool(s, "capture_cursor", obs_data_get_bool(video, "cursor"));
			obs_data_set_bool(s, "force_sdr", true); // as window capture
			source = obs_source_create_private("monitor_capture", "game", s);
			r->capture = m == 1 ? "dxgi" : m == 2 ? "wgc" : "monitor";
			r->monitor_capture = true;
		}
	} else if (kind == "test") {
		obs_data_set_int(s, "color", 0xFF2D6B3A);
		obs_data_set_int(s, "width", obs_data_get_int(video, "width"));
		obs_data_set_int(s, "height", obs_data_get_int(video, "height"));
		source = obs_source_create_private(obs_get_latest_input_type_id("color_source"), "game", s);
		r->capture = "test";
	} else {
		why = "video.source must be game, window, monitor or test";
	}
	obs_data_release(s);
	return source;
}

/** The microphones as wasapi_input_capture lists them (id, name), its "default" first. */
std::vector<std::pair<std::string, std::string>> mic_list()
{
	// Its list comes from Windows' device enumerator, which needs COM on this thread.
	HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	std::vector<std::pair<std::string, std::string>> mics;
	obs_properties_t *props = obs_get_source_properties("wasapi_input_capture");
	obs_property_t *list = props ? obs_properties_get(props, "device_id") : nullptr;
	for (size_t i = 0; list && i < obs_property_list_item_count(list); i++)
		mics.emplace_back(obs_property_list_item_string(list, i), obs_property_list_item_name(list, i));
	obs_properties_destroy(props);
	if (SUCCEEDED(com))
		CoUninitialize();
	return mics;
}

/**
 * How much a capture device looks like a microphone: 0 for one that records what the speakers
 * play (Stereo Mix, "What U Hear": its form factor is unknown), 2 for a microphone, headset or
 * handset, 1 for the rest (line in, virtual cables).
 */
int mic_rank(IMMDevice *device)
{
	// PKEY_AudioEndpoint_FormFactor, here so no GUID library is needed.
	const PROPERTYKEY form_factor = {{0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};
	IPropertyStore *store = nullptr;
	if (FAILED(device->OpenPropertyStore(STGM_READ, &store)))
		return 1;
	PROPVARIANT value;
	PropVariantInit(&value);
	int rank = 1;
	if (SUCCEEDED(store->GetValue(form_factor, &value)) && value.vt == VT_UI4) {
		if (value.ulVal == UnknownFormFactor)
			rank = 0;
		else if (value.ulVal == Microphone || value.ulVal == Headset || value.ulVal == Handset)
			rank = 2;
	}
	PropVariantClear(&value);
	store->Release();
	return rank;
}

std::string device_id(IMMDevice *device)
{
	LPWSTR id = nullptr;
	if (FAILED(device->GetId(&id)))
		return "";
	int size = WideCharToMultiByte(CP_UTF8, 0, id, -1, nullptr, 0, nullptr, nullptr);
	std::string utf8(size > 0 ? size - 1 : 0, '\0');
	WideCharToMultiByte(CP_UTF8, 0, id, -1, utf8.data(), size, nullptr, nullptr);
	CoTaskMemFree(id);
	return utf8;
}

/**
 * The mic to record for "default": Windows' default microphone, unless that is Stereo Mix (it
 * would put the game and Discord in twice, 11-08). Then the communications default, or the
 * device that looks most like a microphone, by id. "default" when Windows' own is fine or
 * there is nothing better.
 */
std::string default_mic()
{
	HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	std::string mic = "default";
	IMMDeviceEnumerator *devices = nullptr;
	IMMDevice *device = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
				       __uuidof(IMMDeviceEnumerator), (void **)&devices)) &&
	    SUCCEEDED(devices->GetDefaultAudioEndpoint(eCapture, eConsole, &device))) {
		bool replace = mic_rank(device) == 0;
		device->Release();
		if (replace && SUCCEEDED(devices->GetDefaultAudioEndpoint(eCapture, eCommunications, &device))) {
			if (mic_rank(device) > 0)
				mic = device_id(device);
			device->Release();
		}
		IMMDeviceCollection *all = nullptr;
		if (replace && mic == "default" && SUCCEEDED(devices->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &all))) {
			UINT count = 0;
			int best = 0;
			all->GetCount(&count);
			for (UINT i = 0; i < count; i++) {
				if (FAILED(all->Item(i, &device)))
					continue;
				int rank = mic_rank(device);
				if (rank > best) {
					best = rank;
					mic = device_id(device);
				}
				device->Release();
			}
			all->Release();
		}
		if (mic.empty())
			mic = "default";
	}
	if (devices)
		devices->Release();
	if (SUCCEEDED(com))
		CoUninitialize();
	return mic;
}

/** "mics": the microphones the app may name in an audio entry's "mic". */
void list_mics(long long id)
{
	obs_data_t *data = event("mics", id);
	obs_data_array_t *items = obs_data_array_create();
	for (const auto &[device, name] : mic_list()) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "id", device.c_str());
		obs_data_set_string(item, "name", name.c_str());
		obs_data_array_push_back(items, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "mics", items);
	obs_data_array_release(items);
	emit(data);
}

/** One audio source on its own track (2-6), also mixed into track 1. */
obs_source_t *make_audio_source(obs_data_t *a, std::string &why)
{
	long long track = int_in(a, "track", 2, 6, -1);
	if (track < 0) {
		why = "audio.track must be 2-6";
		return nullptr;
	}
	obs_data_t *s = obs_data_create();
	obs_source_t *source = nullptr;
	std::string name = "track" + std::to_string(track);
	if (obs_data_has_user_value(a, "app")) {
		// Matched by executable: "title:class:exe" with an empty title and class.
		std::string window = std::string("::") + obs_data_get_string(a, "app");
		obs_data_set_string(s, "window", window.c_str());
		obs_data_set_int(s, "priority", 2);
		source = obs_source_create_private("wasapi_process_output_capture", name.c_str(), s);
	} else if (obs_data_has_user_value(a, "mic")) {
		// A microphone that is gone (unplugged) records silence: Windows' default instead.
		std::string device = obs_data_get_string(a, "mic");
		if (device != "default") {
			bool found = false;
			for (const auto &m : mic_list())
				found = found || m.first == device;
			if (!found) {
				blog(LOG_WARNING, "[recorder] mic %s not found: the default one", device.c_str());
				device = "default";
			}
		}
		if (device == "default") {
			device = default_mic();
			if (device != "default")
				blog(LOG_INFO, "[recorder] Windows' default mic is Stereo Mix: %s instead", device.c_str());
		}
		obs_data_set_string(s, "device_id", device.c_str());
		source = obs_source_create_private("wasapi_input_capture", name.c_str(), s);
		if (source && obs_data_get_bool(a, "mono"))
			obs_source_set_flags(source, OBS_SOURCE_FLAG_FORCE_MONO);
	} else if (obs_data_get_bool(a, "desktop")) {
		// Everything the PC plays: a recording of the desktop, not of one game. With "except",
		// everything but that process tree (the app's own sounds, such as its clip chime), through
		// process loopback in exclude mode (patches/win-wasapi-exclude-process.patch).
		long long except = int_in(a, "except", 1, 0xFFFFFFFFLL, 0);
		HANDLE process = except > 0 ? OpenProcess(SYNCHRONIZE, FALSE, (DWORD)except) : nullptr;
		bool exclude = process && obs_source_get_display_name("wasapi_process_output_capture");
		if (process)
			CloseHandle(process);
		if (except < 0) {
			why = "audio.except must be a process id";
		} else if (exclude) {
			obs_data_set_int(s, "exclude_process", except);
			source = obs_source_create_private("wasapi_process_output_capture", name.c_str(), s);
		} else {
			if (except > 0)
				blog(LOG_WARNING, "[recorder] desktop sound can't leave out process %lld: all of it",
				     except);
			obs_data_set_string(s, "device_id", "default");
			source = obs_source_create_private("wasapi_output_capture", name.c_str(), s);
		}
	} else {
		why = "audio entries need app, mic or desktop";
	}
	obs_data_release(s);
	if (source) {
		obs_source_set_audio_mixers(source, 1u | (1u << (track - 1)));
		double db = obs_data_get_double(a, "db");
		obs_source_set_volume(source, (float)pow(10.0, db / 20.0));
	}
	return source;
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
	auto *r = new Recording();
	// The GPU the game draws on, one it should leave for a stronger one, and the GPU its screen
	// hangs off when that is another (a desktop's screen in the motherboard's port).
	std::string game_exe;
	const Gpu *drawn_on = nullptr, *wrong_gpu = nullptr, *screen_gpu = nullptr;
	bool weaker = false;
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
		HWND hwnd = strcmp(obs_data_get_string(video, "source"), "test") == 0
				    ? nullptr
				    : find_window(obs_data_get_string(video, "window"));
		drawn_on = hwnd ? game_gpu(hwnd, game_exe) : nullptr;
		if (drawn_on) {
			const Gpu *best = strongest_gpu();
			weaker = best != drawn_on && best->vram >= 2 * drawn_on->vram &&
				 best->vram - drawn_on->vram >= (2ull << 30);
			const Gpu *screen = monitor_gpu(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
			if (screen && screen != drawn_on && desktop_pc())
				screen_gpu = screen;
		}
		// Recording on another GPU than the game's copies every frame across: the app starts
		// us again on the game's (--adapter) and asks once more.
		if (drawn_on && gpu_in_use && drawn_on != gpu_in_use) {
			wrong_gpu = drawn_on;
			why = "the game draws on " + drawn_on->name + ", not on " + gpu_in_use->name;
			break;
		}
		if (!reset_video((uint32_t)w, (uint32_t)h, (uint32_t)ow, (uint32_t)oh, (uint32_t)fps)) {
			why = "video could not start on this GPU";
			break;
		}

		r->video = make_video_source(video, r, why);
		if (!r->video)
			break;
		if (strcmp(r->capture, "game") == 0)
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
			obs_source_t *s = make_audio_source(a, why);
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
		for (size_t c : {codec, size_t(0)}) {
			for (const auto &e : ENCODERS) {
				if (started || (!any && strcmp(wanted, e.name) != 0) || !registered(e.ids[c]))
					continue;
				obs_data_t *vs = encoder_settings(e.name, c, (int)kbps, (int)keyint);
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
			bind_hotkeys(r, hotkeys);
	} while (false);

	obs_data_release(video);
	obs_data_release(ring);
	obs_data_array_release(audio);
	obs_data_release(hotkeys);

	if (!why.empty()) {
		release(r);
		idle_video();
		if (!wrong_gpu) {
			error(id, "start_failed", why);
			return;
		}
		obs_data_t *data = event("error", id);
		obs_data_set_string(data, "code", "adapter");
		obs_data_set_string(data, "message", why.c_str());
		obs_data_set_string(data, "luid", luid_text(wrong_gpu->luid).c_str());
		emit(data);
		return;
	}
	update_crop(r);
	{
		std::lock_guard lock(rec_mutex);
		rec = r;
	}
	recording = true;
	obs_data_t *ok = event("started", id);
	obs_data_set_string(ok, "encoder", obs_encoder_get_id(r->venc));
	obs_data_set_string(ok, "codec", CODECS[codec]);
	obs_data_set_string(ok, "capture", r->capture);
	if (gpu_in_use)
		obs_data_set_string(ok, "gpu", gpu_in_use->name.c_str());
	if (drawn_on) {
		obs_data_t *g = obs_data_create();
		obs_data_set_string(g, "name", drawn_on->name.c_str());
		obs_data_set_string(g, "exe", game_exe.c_str());
		obs_data_set_bool(g, "weaker", weaker);
		obs_data_set_obj(ok, "gameGpu", g);
		obs_data_release(g);
	}
	if (screen_gpu)
		obs_data_set_string(ok, "screenGpu", screen_gpu->name.c_str());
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
		obs_sceneitem_set_visible(rec->item, rec->front);
}

/** Game capture that never hooked: today's capture takes over the same scene, mid-recording. */
void use_fallback(Recording *r, const char *reason)
{
	obs_data_t *fallback = r->fallback;
	r->fallback = nullptr;
	std::string why;
	obs_source_t *source = make_video_source(fallback, r, why);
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
	update_crop(r);
	blog(LOG_INFO, "[recorder] game capture %s: %s instead", reason, r->capture);
	obs_data_t *data = event("capture");
	obs_data_set_string(data, "method", r->capture);
	obs_data_set_string(data, "reason", reason);
	emit(data);
}

/** Once a second: game capture gets this long to hook the game's window once it is there. */
const int HOOK_SECONDS = 15;
void check_hook(Recording *r)
{
	if (!r->fallback || r->hooked)
		return;
	r->unhooked_seconds = find_window(r->window) ? r->unhooked_seconds + 1 : 0;
	if (r->unhooked_seconds >= HOOK_SECONDS)
		use_fallback(r, "did not hook");
}

/** Once a second, monitor capture with "follow": the player moved to another monitor, so its
 * capture is added under the current one and takes over, in the same files, once it shows a
 * picture (or after 3 s: a monitor that stays black is still the one in use). */
void follow_front(Recording *r)
{
	if (r->next_item) {
		if (obs_source_get_width(r->next_video) == 0 && ++r->next_seconds < 3)
			return;
		obs_sceneitem_remove(r->item);
		obs_source_release(r->video);
		r->video = r->next_video;
		r->item = r->next_item;
		r->monitor = r->next_monitor;
		r->next_video = nullptr;
		r->next_item = nullptr;
		blog(LOG_INFO, "[recorder] following the monitor in use: %s", listed_id(r->monitor).c_str());
		return;
	}
	if (!r->follow || !r->monitor_capture)
		return;
	HMONITOR monitor = front_monitor();
	std::string id = monitor == r->monitor ? "" : listed_id(monitor);
	if (id.empty())
		return;
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "monitor_id", id.c_str());
	obs_data_set_int(s, "method", r->monitor_method);
	obs_data_set_bool(s, "capture_cursor", r->cursor);
	obs_data_set_bool(s, "force_sdr", true); // as window capture
	obs_source_t *source = obs_source_create_private("monitor_capture", "game", s);
	obs_data_release(s);
	if (!source)
		return;
	obs_sceneitem_t *item = obs_scene_add(r->scene, source);
	vec2 bounds;
	obs_sceneitem_get_bounds(r->item, &bounds);
	obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
	obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
	obs_sceneitem_set_bounds(item, &bounds);
	obs_sceneitem_set_visible(item, r->front);
	// Shown (so it starts capturing) but under the current picture until it takes over.
	obs_sceneitem_set_order(item, OBS_ORDER_MOVE_BOTTOM);
	r->next_video = source;
	r->next_item = item;
	r->next_monitor = monitor;
	r->next_seconds = 0;
}

/** Once a second: tells the app which executable is in front when that changes, so a clip
 * taken with its key can carry the game the player was looking at. */
void report_front(Recording *r)
{
	std::string exe = front_exe();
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
	obs_properties_t *props = obs_get_source_properties("monitor_capture");
	obs_property_t *list = props ? obs_properties_get(props, "monitor_id") : nullptr;
	for (size_t i = 0; list && i < obs_property_list_item_count(list); i++) {
		const char *monitor_id = obs_property_list_item_string(list, i);
		MONITORINFO mi = {sizeof(mi)};
		HMONITOR monitor = monitor_by_id(monitor_id);
		if (!monitor || !GetMonitorInfoW(monitor, &mi))
			continue;
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "id", monitor_id);
		obs_data_set_string(item, "name", obs_property_list_item_name(list, i));
		obs_data_set_int(item, "width", mi.rcMonitor.right - mi.rcMonitor.left);
		obs_data_set_int(item, "height", mi.rcMonitor.bottom - mi.rcMonitor.top);
		obs_data_set_bool(item, "primary", (mi.dwFlags & MONITORINFOF_PRIMARY) != 0);
		obs_data_array_push_back(items, item);
		obs_data_release(item);
	}
	obs_properties_destroy(props);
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
	ULONGLONG last_cpu = 0, last_tick = GetTickCount64();
	const int cores = (int)std::thread::hardware_concurrency();
	int tick = 0;
	while (running) {
		os_sleep_ms(250);
		// Once a second: the game's window may move or resize (re-crop), game capture may not
		// have hooked it, the player may have moved to another monitor or app.
		if (++tick % 4 == 0) {
			std::lock_guard lock(rec_mutex);
			if (rec) {
				update_crop(rec);
				check_hook(rec);
				follow_front(rec);
				report_front(rec);
			}
		}
		if (tick % 20)
			continue;
		FILETIME created, exited, kernel, user;
		GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
		ULONGLONG cpu = ((ULONGLONG)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) +
				((ULONGLONG)user.dwHighDateTime << 32 | user.dwLowDateTime);
		ULONGLONG now = GetTickCount64();
		double cpu_pct = last_cpu ? (double)(cpu - last_cpu) / 1e4 / (double)(now - last_tick) / cores * 100
					  : 0;
		last_cpu = cpu;
		last_tick = now;
		std::lock_guard lock(rec_mutex);
		if (!recording || !rec)
			continue;
		PROCESS_MEMORY_COUNTERS_EX mem = {sizeof(mem)};
		GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&mem, sizeof(mem));
		uint32_t lagged = obs_get_lagged_frames(), total = obs_get_total_frames();
		uint32_t skipped = video_output_get_skipped_frames(obs_get_video());
		obs_data_t *data = event("stats");
		obs_data_set_double(data, "fps", obs_get_active_fps());
		obs_data_set_int(data, "frames", total - last_total);
		obs_data_set_int(data, "lagged", lagged - last_lagged);
		obs_data_set_int(data, "skipped", skipped - last_skipped);
		obs_data_set_int(data, "dropped", rec->ring ? obs_output_get_frames_dropped(rec->ring) : 0);
		obs_data_set_double(data, "cpu", cpu_pct);
		obs_data_set_int(data, "memMB", (long long)(mem.PrivateUsage >> 20));
		// Game capture still waiting for its hook isn't a missing picture yet: the fallback comes.
		obs_data_set_bool(data, "source",
				  obs_source_get_width(rec->video) > 0 || (rec->fallback && !rec->hooked));
		emit(data);
		last_lagged = lagged;
		last_total = total;
		last_skipped = skipped;
	}
}

} // namespace

int main(int argc, char **argv)
{
	// libobs finds its data and helpers relative to the working directory.
	// Physical pixels everywhere, like OBS: window and monitor rects match what is captured.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	std::string root = exe_dir();
	SetCurrentDirectoryA(root.c_str());
	root += "/../..";
	debug_log = GetEnvironmentVariableA("FORFEIT_RECORDER_DEBUG", nullptr, 0) > 0;
	base_set_log_handler(log_handler, nullptr);

	// The GPU: the one the app names (--adapter <LUID>, the game's), else the graphics card.
	gpus = list_gpus();
	for (const Gpu &g : gpus)
		blog(LOG_INFO, "[recorder] GPU %u: %s, %llu MB (%s)", g.index, g.name.c_str(),
		     (unsigned long long)(g.vram >> 20), luid_text(g.luid).c_str());
	LUID asked;
	for (int i = 1; i + 1 < argc; i++)
		if (strcmp(argv[i], "--adapter") == 0 && parse_luid(argv[i + 1], asked))
			gpu_in_use = gpu_by_luid(asked);
	if (!gpu_in_use)
		gpu_in_use = strongest_gpu();
	if (gpu_in_use)
		blog(LOG_INFO, "[recorder] recording on %s", gpu_in_use->name.c_str());

	if (!obs_startup("en-US", nullptr, nullptr)) {
		error(0, "startup", "libobs could not start");
		return 1;
	}
	obs_audio_info2 oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	if (!obs_reset_audio2(&oai) || !idle_video()) {
		error(0, "startup", "audio or video could not start");
		obs_shutdown();
		return 1;
	}
	bool all_modules = load_modules(root);
	// The helper never has focus: its keys work while the game has it.
	obs_hotkey_enable_background_press(true);

	obs_data_t *ready = event("ready");
	obs_data_set_string(ready, "version", RECORDER_VERSION);
	obs_data_set_string(ready, "obs", obs_get_version_string());
	obs_data_set_int(ready, "protocol", PROTOCOL_VERSION);
	obs_data_set_bool(ready, "modules", all_modules);
	if (gpu_in_use) {
		obs_data_set_string(ready, "gpu", gpu_in_use->name.c_str());
		obs_data_set_string(ready, "gpuLuid", luid_text(gpu_in_use->luid).c_str());
	}
	// [{"name":"nvenc","codecs":["h264","hevc"]}, ...], by hand: obs_data holds no array of
	// strings. Only our fixed names go in, so nothing needs escaping.
	std::string encoders;
	for (const auto &e : ENCODERS) {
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
	return 0;
}
