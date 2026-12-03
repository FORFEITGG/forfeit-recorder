// Windows platform layer for forfeit-recorder (Win32, DXGI, WASAPI, win-capture).
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#include "platform.h"

#include <util/base.h>
#include <util/dstr.h>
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
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

struct PlatformRecording {
	bool crop_to_window = false;
	std::string window;
	HMONITOR monitor = nullptr;
	bool follow = false;
	int monitor_method = 0;
	bool cursor = true;
	obs_source_t *next_video = nullptr;
	obs_sceneitem_t *next_item = nullptr;
	HMONITOR next_monitor = nullptr;
	int next_seconds = 0;
	obs_hotkey_id hotkeys[2] = {OBS_INVALID_HOTKEY_ID, OBS_INVALID_HOTKEY_ID};
	HotkeyCallback hotkey_cb = nullptr;
};

struct PlatformStatsState {
	ULONGLONG last_cpu = 0;
	ULONGLONG last_tick = 0;
	int cores = 1;
};

namespace {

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

// ---------------------------------------------------------------- windows & monitors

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

/** Crops the monitor picture to the game window's client area on that monitor. A window that
 * is gone, minimized or elsewhere keeps the last crop. */
void update_crop(PlatformRecording *pr, obs_source_t *video, obs_sceneitem_t *item)
{
	if (!pr || !pr->crop_to_window || !pr->monitor || !video || !item)
		return;
	HWND hwnd = find_window(pr->window);
	if (!hwnd || IsIconic(hwnd))
		return;
	RECT client;
	POINT origin{0, 0};
	if (!GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin))
		return;
	RECT win{origin.x, origin.y, origin.x + client.right, origin.y + client.bottom}, in;
	MONITORINFO mi = {sizeof(mi)};
	if (!GetMonitorInfoW(pr->monitor, &mi) || !IntersectRect(&in, &win, &mi.rcMonitor))
		return;
	const RECT &m = mi.rcMonitor;
	uint32_t sw = obs_source_get_width(video), sh = obs_source_get_height(video);
	if (!sw || !sh)
		return;
	// The source's pixels may differ from the desktop's coordinates (scaling): crop in its own.
	double sx = (double)sw / (m.right - m.left), sy = (double)sh / (m.bottom - m.top);
	obs_sceneitem_crop crop{(int)lround((in.left - m.left) * sx), (int)lround((in.top - m.top) * sy),
				(int)lround((m.right - in.right) * sx), (int)lround((m.bottom - in.bottom) * sy)};
	obs_sceneitem_set_crop(item, &crop);
}

/** Once a second, monitor capture with "follow": the player moved to another monitor, so its
 * capture is added under the current one and takes over, in the same files, once it shows a
 * picture (or after 3 s: a monitor that stays black is still the one in use). */
void follow_front(PlatformRecording *pr, obs_scene_t *scene, obs_source_t *&video, obs_sceneitem_t *&item, bool front)
{
	if (pr->next_item) {
		if (obs_source_get_width(pr->next_video) == 0 && ++pr->next_seconds < 3)
			return;
		obs_sceneitem_remove(item);
		obs_source_release(video);
		video = pr->next_video;
		item = pr->next_item;
		pr->monitor = pr->next_monitor;
		pr->next_video = nullptr;
		pr->next_item = nullptr;
		blog(LOG_INFO, "[recorder] following the monitor in use: %s", listed_id(pr->monitor).c_str());
		return;
	}
	if (!pr->follow)
		return;
	HMONITOR monitor = front_monitor();
	std::string id = monitor == pr->monitor ? "" : listed_id(monitor);
	if (id.empty())
		return;
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "monitor_id", id.c_str());
	obs_data_set_int(s, "method", pr->monitor_method);
	obs_data_set_bool(s, "capture_cursor", pr->cursor);
	obs_data_set_bool(s, "force_sdr", true); // as window capture
	obs_source_t *source = obs_source_create_private("monitor_capture", "game", s);
	obs_data_release(s);
	if (!source)
		return;
	obs_sceneitem_t *next_item = obs_scene_add(scene, source);
	vec2 bounds;
	obs_sceneitem_get_bounds(item, &bounds);
	obs_sceneitem_set_bounds_type(next_item, OBS_BOUNDS_SCALE_INNER);
	obs_sceneitem_set_bounds_alignment(next_item, OBS_ALIGN_CENTER);
	obs_sceneitem_set_bounds(next_item, &bounds);
	obs_sceneitem_set_visible(next_item, front);
	// Shown (so it starts capturing) but under the current picture until it takes over.
	obs_sceneitem_set_order(next_item, OBS_ORDER_MOVE_BOTTOM);
	pr->next_video = source;
	pr->next_item = next_item;
	pr->next_monitor = monitor;
	pr->next_seconds = 0;
}

// ---------------------------------------------------------------- audio helpers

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
	std::string u8(size > 0 ? size - 1 : 0, '\0');
	WideCharToMultiByte(CP_UTF8, 0, id, -1, u8.data(), size, nullptr, nullptr);
	CoTaskMemFree(id);
	return u8;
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

// ---------------------------------------------------------------- chime & hotkeys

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

struct HotkeySlot {
	PlatformRecording *pr;
	const char *name;
};

HotkeySlot hotkey_slots[2] = {{nullptr, "clip"}, {nullptr, "mark"}};

void hotkey_pressed(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	auto *slot = static_cast<HotkeySlot *>(data);
	PlaySoundA(chime().data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
	if (slot->pr && slot->pr->hotkey_cb)
		slot->pr->hotkey_cb(slot->name);
}

// GPU first; x264 only when no GPU encoder works on this PC. One OBS id per codec, in the
// order of CODECS; nullptr where the family has no encoder for it.
const std::vector<EncoderFamily> WIN_ENCODERS = {
	{"nvenc", {"obs_nvenc_h264_tex", "obs_nvenc_hevc_tex", "obs_nvenc_av1_tex"}},
	{"amf", {"h264_texture_amf", "h265_texture_amf", "av1_texture_amf"}},
	{"qsv", {"obs_qsv11_v2", "obs_qsv11_hevc", "obs_qsv11_av1"}},
	{"x264", {"obs_x264", nullptr, nullptr}},
};

} // namespace

// The GPU the game draws on, one it should leave for a stronger one, and the GPU its screen
// hangs off when that is another (a desktop's screen in the motherboard's port).
struct PlatformGpuCheck {
	std::string game_exe;
	const Gpu *drawn_on = nullptr;
	const Gpu *screen_gpu = nullptr;
	bool weaker = false;
};

bool platform_init(int, char **, std::string &root, bool &debug_log)
{
	// libobs finds its data and helpers relative to the working directory.
	// Physical pixels everywhere, like OBS: window and monitor rects match what is captured.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	root = exe_dir();
	SetCurrentDirectoryA(root.c_str());
	root += "/../..";
	debug_log = GetEnvironmentVariableA("FORFEIT_RECORDER_DEBUG", nullptr, 0) > 0;
	return true;
}

void platform_post_obs_startup()
{
	// The helper never has focus: its keys work while the game has it.
	obs_hotkey_enable_background_press(true);
}

void platform_shutdown() {}

/** Wall clock, in milliseconds since 1970 (the app's Date.now()). */
double platform_wall_ms()
{
	FILETIME ft;
	GetSystemTimePreciseAsFileTime(&ft);
	ULARGE_INTEGER t{{ft.dwLowDateTime, ft.dwHighDateTime}};
	return (double)(t.QuadPart - 116444736000000000ULL) / 10000.0;
}

const char *platform_graphics_module()
{
	return "libobs-d3d11";
}

bool platform_load_modules(const std::string &root)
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

// The GPU: the one the app names (--adapter <LUID>, the game's), else the graphics card.
void platform_init_gpus(int argc, char **argv)
{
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
}

uint32_t platform_gpu_adapter_index()
{
	return gpu_in_use ? gpu_in_use->index : 0;
}

void platform_add_ready_gpu_fields(obs_data_t *ready)
{
	if (gpu_in_use) {
		obs_data_set_string(ready, "gpu", gpu_in_use->name.c_str());
		obs_data_set_string(ready, "gpuLuid", luid_text(gpu_in_use->luid).c_str());
	}
}

PlatformGpuCheck *platform_check_game_gpu(obs_data_t *video, std::string &why, std::string &err_code,
					  std::string &err_luid)
{
	auto *check = new PlatformGpuCheck();
	HWND hwnd = strcmp(obs_data_get_string(video, "source"), "test") == 0
			    ? nullptr
			    : find_window(obs_data_get_string(video, "window"));
	check->drawn_on = hwnd ? game_gpu(hwnd, check->game_exe) : nullptr;
	if (check->drawn_on) {
		const Gpu *best = strongest_gpu();
		check->weaker = best != check->drawn_on && best->vram >= 2 * check->drawn_on->vram &&
				best->vram - check->drawn_on->vram >= (2ull << 30);
		const Gpu *screen = monitor_gpu(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
		if (screen && screen != check->drawn_on && desktop_pc())
			check->screen_gpu = screen;
	}
	// Recording on another GPU than the game's copies every frame across: the app starts
	// us again on the game's (--adapter) and asks once more.
	if (check->drawn_on && gpu_in_use && check->drawn_on != gpu_in_use) {
		err_code = "adapter";
		err_luid = luid_text(check->drawn_on->luid);
		why = "the game draws on " + check->drawn_on->name + ", not on " + gpu_in_use->name;
	}
	return check;
}

void platform_add_started_gpu_fields(obs_data_t *ok, PlatformGpuCheck *check)
{
	if (gpu_in_use)
		obs_data_set_string(ok, "gpu", gpu_in_use->name.c_str());
	if (check && check->drawn_on) {
		obs_data_t *g = obs_data_create();
		obs_data_set_string(g, "name", check->drawn_on->name.c_str());
		obs_data_set_string(g, "exe", check->game_exe.c_str());
		obs_data_set_bool(g, "weaker", check->weaker);
		obs_data_set_obj(ok, "gameGpu", g);
		obs_data_release(g);
	}
	if (check && check->screen_gpu)
		obs_data_set_string(ok, "screenGpu", check->screen_gpu->name.c_str());
}

void platform_free_gpu_check(PlatformGpuCheck *check)
{
	delete check;
}

const std::vector<EncoderFamily> &platform_encoders()
{
	return WIN_ENCODERS;
}

/** Constant bitrate, a keyframe every `keyint` seconds and no B-frames: every frame's time in
 * the file is its capture time, and clips cut on any keyframe. */
obs_data_t *platform_encoder_settings(const char *family, size_t codec, int kbps, int keyint)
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

PlatformRecording *platform_recording_create()
{
	return new PlatformRecording();
}

void platform_recording_destroy(PlatformRecording *pr)
{
	if (!pr)
		return;
	obs_source_release(pr->next_video);
	delete pr;
}

/** The video source the app asked for: the game itself (game capture), its window, a monitor,
 * or OBS's colour (tests). */
obs_source_t *platform_make_video_source(obs_data_t *video, PlatformRecording *pr, std::string &capture,
					 bool &monitor_capture, obs_data_t *&fallback, std::string &why)
{
	std::string kind = obs_data_get_string(video, "source");
	pr->window = obs_data_get_string(video, "window");
	pr->crop_to_window = false;
	pr->monitor = nullptr;
	monitor_capture = false;
	pr->follow = false;
	obs_data_t *s = obs_data_create();
	obs_source_t *source = nullptr;
	if (kind == "game") {
		// The frames straight from the game's own Present, on its own GPU, through OBS's signed
		// hook: no compositor in the way (exclusive fullscreen too) and only the game recorded.
		// OBS Studio (or Streamlabs) shares the hook's names: while one runs, theirs comes first.
		obs_data_t *fb = obs_data_get_obj(video, "fallback");
		bool other = process_running({L"obs64.exe", L"obs32.exe", L"Streamlabs OBS.exe"});
		if (pr->window.empty()) {
			why = "video.window is required";
		} else if (!fb || strcmp(obs_data_get_string(fb, "source"), "game") == 0) {
			why = "video.fallback (a window or monitor) is required with game capture";
		} else if (other) {
			blog(LOG_INFO, "[recorder] OBS Studio is running: no game capture");
			source = platform_make_video_source(fb, pr, capture, monitor_capture, fallback, why);
		} else {
			obs_data_set_string(s, "capture_mode", "window");
			obs_data_set_string(s, "window", pr->window.c_str());
			obs_data_set_int(s, "priority", WINDOW_PRIORITY_EXE);
			obs_data_set_bool(s, "capture_cursor", obs_data_get_bool(video, "cursor"));
			obs_data_set_bool(s, "anti_cheat_hook", true);
			obs_data_set_bool(s, "capture_overlays", false);
			obs_data_set_bool(s, "allow_transparency", false);
			obs_data_set_bool(s, "limit_framerate", false);
			source = obs_source_create_private("game_capture", "game", s);
			capture = "game";
			fallback = fb;
			fb = nullptr;
		}
		obs_data_release(fb);
	} else if (kind == "window") {
		if (pr->window.empty()) {
			why = "video.window is required";
		} else {
			obs_data_set_string(s, "window", pr->window.c_str());
			obs_data_set_int(s, "method", 2); // Windows Graphics Capture
			obs_data_set_int(s, "priority", WINDOW_PRIORITY_EXE);
			obs_data_set_bool(s, "cursor", obs_data_get_bool(video, "cursor"));
			obs_data_set_bool(s, "client_area", true);
			// 8-bit SDR frames from Windows, as on an SDR screen: on an HDR desktop no FP16
			// copy and tone-mapping per frame (League draws in SDR); no change on an SDR one.
			obs_data_set_bool(s, "force_sdr", true);
			source = obs_source_create_private("window_capture", "game", s);
			capture = "wgc";
		}
	} else if (kind == "monitor") {
		// monitor_capture's methods: 0 auto, 1 DXGI Desktop Duplication (no yellow border on
		// Windows 10), 2 Windows Graphics Capture.
		std::string method = obs_data_get_string(video, "method");
		int m = method.empty() || method == "auto" ? 0 : method == "dxgi" ? 1 : method == "wgc" ? 2 : -1;
		std::string id = obs_data_get_string(video, "monitor");
		// "follow": the monitor in use now, and whichever the player moves to (follow_front).
		// No id: the monitor League is on (exclusive fullscreen included), else the primary.
		pr->follow = id == "follow";
		if (pr->follow) {
			pr->monitor = front_monitor();
			id = listed_id(pr->monitor);
			if (id.empty())
				id = pick_monitor("", pr->monitor);
		} else if (id.empty()) {
			id = pick_monitor(pr->window, pr->monitor);
		} else {
			pr->monitor = monitor_by_id(id);
		}
		pr->crop_to_window = obs_data_get_bool(video, "cropToWindow");
		pr->monitor_method = m;
		pr->cursor = obs_data_get_bool(video, "cursor");
		if (m < 0) {
			why = "video.method must be auto, dxgi or wgc";
		} else if (id.empty()) {
			why = "no monitor to capture";
		} else if (pr->crop_to_window && pr->window.empty()) {
			why = "video.cropToWindow needs video.window";
		} else if (pr->crop_to_window && pr->follow) {
			why = "video.cropToWindow can't follow the monitor in use";
		} else {
			obs_data_set_string(s, "monitor_id", id.c_str());
			obs_data_set_int(s, "method", m);
			obs_data_set_bool(s, "capture_cursor", obs_data_get_bool(video, "cursor"));
			obs_data_set_bool(s, "force_sdr", true); // as window capture
			source = obs_source_create_private("monitor_capture", "game", s);
			capture = m == 1 ? "dxgi" : m == 2 ? "wgc" : "monitor";
			monitor_capture = true;
		}
	} else if (kind == "test") {
		obs_data_set_int(s, "color", 0xFF2D6B3A);
		obs_data_set_int(s, "width", obs_data_get_int(video, "width"));
		obs_data_set_int(s, "height", obs_data_get_int(video, "height"));
		source = obs_source_create_private(obs_get_latest_input_type_id("color_source"), "game", s);
		capture = "test";
	} else {
		why = "video.source must be game, window, monitor or test";
	}
	obs_data_release(s);
	return source;
}

void platform_on_video_source_created(PlatformRecording *pr, obs_source_t *video, obs_sceneitem_t *item)
{
	update_crop(pr, video, item);
}

void platform_on_game_front(PlatformRecording *, obs_sceneitem_t *item, bool front)
{
	if (item)
		obs_sceneitem_set_visible(item, front);
}

bool platform_window_exists(const std::string &window)
{
	return find_window(window) != nullptr;
}

void platform_recording_tick(PlatformRecording *pr, obs_scene_t *scene, obs_source_t *&video, obs_sceneitem_t *&item,
			     bool front, const std::string &)
{
	if (!pr)
		return;
	update_crop(pr, video, item);
	follow_front(pr, scene, video, item, front);
}

/** The microphones as wasapi_input_capture lists them (id, name), its "default" first. */
std::vector<MicInfo> platform_mic_list()
{
	// Its list comes from Windows' device enumerator, which needs COM on this thread.
	HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	std::vector<MicInfo> mics;
	obs_properties_t *props = obs_get_source_properties("wasapi_input_capture");
	obs_property_t *list = props ? obs_properties_get(props, "device_id") : nullptr;
	for (size_t i = 0; list && i < obs_property_list_item_count(list); i++)
		mics.push_back({obs_property_list_item_string(list, i), obs_property_list_item_name(list, i)});
	obs_properties_destroy(props);
	if (SUCCEEDED(com))
		CoUninitialize();
	return mics;
}

std::vector<MonitorInfo> platform_monitor_list()
{
	std::vector<MonitorInfo> out;
	obs_properties_t *props = obs_get_source_properties("monitor_capture");
	obs_property_t *list = props ? obs_properties_get(props, "monitor_id") : nullptr;
	for (size_t i = 0; list && i < obs_property_list_item_count(list); i++) {
		const char *monitor_id = obs_property_list_item_string(list, i);
		MONITORINFO mi = {sizeof(mi)};
		HMONITOR monitor = monitor_by_id(monitor_id);
		if (!monitor || !GetMonitorInfoW(monitor, &mi))
			continue;
		out.push_back({monitor_id, obs_property_list_item_name(list, i),
			       (int)(mi.rcMonitor.right - mi.rcMonitor.left),
			       (int)(mi.rcMonitor.bottom - mi.rcMonitor.top),
			       (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
	}
	obs_properties_destroy(props);
	return out;
}

/** One audio source on its own track (2-6), also mixed into track 1. */
obs_source_t *platform_make_audio_source(obs_data_t *a, std::string &why)
{
	long long track = -1;
	if (obs_data_has_user_value(a, "track")) {
		long long v = obs_data_get_int(a, "track");
		if (v >= 2 && v <= 6)
			track = v;
	}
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
			for (const auto &m : platform_mic_list())
				found = found || m.id == device;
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
		long long except = 0;
		if (obs_data_has_user_value(a, "except")) {
			long long v = obs_data_get_int(a, "except");
			except = (v < 1 || v > 0xFFFFFFFFLL) ? -1 : v;
		}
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

/** The executable of the window in front ("FortniteClient-Win64-Shipping.exe"), or empty. */
std::string platform_front_exe()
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

void platform_bind_hotkeys(PlatformRecording *pr, obs_data_t *keys, HotkeyCallback cb)
{
	if (!pr || !keys)
		return;
	pr->hotkey_cb = cb;
	const char *const names[] = {"clip", "mark"};
	for (int i = 0; i < 2; i++) {
		obs_data_t *combo = obs_data_get_obj(keys, names[i]);
		if (!combo)
			continue;
		hotkey_slots[i] = {pr, names[i]};
		pr->hotkeys[i] =
			obs_hotkey_register_frontend(names[i], names[i], hotkey_pressed, &hotkey_slots[i]);
		obs_data_array_t *bindings = obs_data_array_create();
		obs_data_array_push_back(bindings, combo);
		obs_hotkey_load(pr->hotkeys[i], bindings);
		obs_data_array_release(bindings);
		obs_data_release(combo);
	}
}

void platform_unbind_hotkeys(PlatformRecording *pr)
{
	if (!pr)
		return;
	for (int i = 0; i < 2; i++) {
		if (pr->hotkeys[i] != OBS_INVALID_HOTKEY_ID) {
			obs_hotkey_unregister(pr->hotkeys[i]);
			pr->hotkeys[i] = OBS_INVALID_HOTKEY_ID;
		}
		if (hotkey_slots[i].pr == pr)
			hotkey_slots[i].pr = nullptr;
	}
	pr->hotkey_cb = nullptr;
}

PlatformStatsState *platform_stats_create()
{
	auto *st = new PlatformStatsState();
	st->last_tick = GetTickCount64();
	st->cores = (int)std::thread::hardware_concurrency();
	if (st->cores < 1)
		st->cores = 1;
	return st;
}

void platform_stats_destroy(PlatformStatsState *st)
{
	delete st;
}

ProcessStats platform_sample_stats(PlatformStatsState *st)
{
	FILETIME created, exited, kernel, user;
	GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
	ULONGLONG cpu = ((ULONGLONG)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) +
			((ULONGLONG)user.dwHighDateTime << 32 | user.dwLowDateTime);
	ULONGLONG now = GetTickCount64();
	double cpu_pct = st->last_cpu ? (double)(cpu - st->last_cpu) / 1e4 / (double)(now - st->last_tick) / st->cores * 100
				      : 0;
	st->last_cpu = cpu;
	st->last_tick = now;

	PROCESS_MEMORY_COUNTERS_EX mem = {sizeof(mem)};
	GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&mem, sizeof(mem));
	return {cpu_pct, (long long)(mem.PrivateUsage >> 20)};
}
