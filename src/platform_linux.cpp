// Linux platform layer for forfeit-recorder (Wayland/KDE first, X11 fallback).
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#include "platform.h"
#include "pw_audio_linux.h"

#include <obs-nix-platform.h>
#include <util/base.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <gio/gio.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <wayland-client.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

enum class Backend {
	Wayland,
	X11,
};

Backend backend = Backend::Wayland;
struct wl_display *wl_dpy = nullptr;
Display *x11_dpy = nullptr;

GMainLoop *glib_loop = nullptr;
std::thread glib_thread;
GDBusConnection *dbus_conn = nullptr;

std::string config_dir()
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	std::string base = (xdg && *xdg) ? xdg : ((home && *home) ? std::string(home) + "/.config" : "/tmp");
	return base + "/forfeit-recorder";
}

std::string lower_ascii(std::string s)
{
	for (char &c : s)
		c = (char)std::tolower((unsigned char)c);
	return s;
}

std::string trim(std::string s)
{
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
		s.pop_back();
	size_t i = 0;
	while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
		i++;
	return s.substr(i);
}

std::string read_file_line(const std::string &path)
{
	std::ifstream f(path);
	std::string line;
	if (std::getline(f, line))
		return trim(line);
	return "";
}

// ---------------------------------------------------------------- chime playback

const std::vector<int16_t> &chime_pcm()
{
	static std::vector<int16_t> pcm = [] {
		const int rate = 44100, samples = rate / 8;
		std::vector<int16_t> p(samples);
		for (int i = 0; i < samples; i++) {
			double t = (double)i / rate, freq = i < samples / 2 ? 880.0 : 1320.0;
			double fade = std::min(1.0, std::min(i, samples - i) / (rate * 0.01));
			p[i] = (int16_t)(sin(2 * 3.141592653589793 * freq * t) * fade * 6000);
		}
		return p;
	}();
	return pcm;
}

void play_chime_async()
{
	std::thread([] {
		static const pa_sample_spec ss = {
			.format = PA_SAMPLE_S16LE,
			.rate = 44100,
			.channels = 1,
		};
		int err = 0;
		pa_simple *pa = pa_simple_new(nullptr, "forfeit-recorder", PA_STREAM_PLAYBACK, nullptr, "hotkey-chime",
					      &ss, nullptr, nullptr, &err);
		if (!pa)
			return;
		const auto &pcm = chime_pcm();
		pa_simple_write(pa, pcm.data(), pcm.size() * sizeof(int16_t), &err);
		pa_simple_drain(pa, &err);
		pa_simple_free(pa);
	}).detach();
}

// ---------------------------------------------------------------- GPUs

struct Gpu {
	uint32_t index = 0;
	std::string render_node; // e.g. /dev/dri/renderD128
	std::string pci_id;      // e.g. 10de:28a0 (lowercase)
	std::string pci_slot;    // e.g. 0000:01:00.0
	std::string driver;      // e.g. nvidia, amdgpu, i915, xe
	std::string name;
	uint64_t vram = 0;
};

std::vector<Gpu> gpus;
const Gpu *gpu_in_use = nullptr;

std::string nvidia_model_for_slot(const std::string &slot)
{
	std::ifstream f("/proc/driver/nvidia/gpus/" + slot + "/information");
	std::string line;
	while (std::getline(f, line)) {
		if (line.rfind("Model:", 0) == 0)
			return trim(line.substr(6));
	}
	return "";
}

std::vector<Gpu> list_gpus()
{
	std::vector<Gpu> out;
	std::vector<std::string> nodes;
	DIR *d = opendir("/dev/dri");
	if (!d)
		return out;
	while (dirent *ent = readdir(d)) {
		if (strncmp(ent->d_name, "renderD", 7) == 0)
			nodes.emplace_back(ent->d_name);
	}
	closedir(d);
	std::sort(nodes.begin(), nodes.end());

	uint32_t idx = 0;
	for (const std::string &node : nodes) {
		std::string sys = "/sys/class/drm/" + node + "/device/";
		std::ifstream uf(sys + "uevent");
		if (!uf)
			continue;
		Gpu g;
		g.index = idx++;
		g.render_node = "/dev/dri/" + node;
		std::string line;
		while (std::getline(uf, line)) {
			if (line.rfind("DRIVER=", 0) == 0)
				g.driver = trim(line.substr(7));
			else if (line.rfind("PCI_ID=", 0) == 0)
				g.pci_id = lower_ascii(trim(line.substr(7)));
			else if (line.rfind("PCI_SLOT_NAME=", 0) == 0)
				g.pci_slot = lower_ascii(trim(line.substr(14)));
		}
		std::string vram_str = read_file_line(sys + "mem_info_vram_total");
		if (!vram_str.empty())
			g.vram = std::strtoull(vram_str.c_str(), nullptr, 10);

		if (g.driver == "nvidia") {
			std::string m = nvidia_model_for_slot(g.pci_slot);
			g.name = m.empty() ? ("NVIDIA GPU (" + g.pci_id + ")") : m;
			if (g.vram == 0)
				g.vram = 4ULL << 30; // fallback rank if sysfs doesn't expose VRAM size
		} else if (g.driver == "amdgpu" || g.driver == "radeon") {
			g.name = "AMD GPU (" + g.pci_id + ")";
		} else if (g.driver == "i915" || g.driver == "xe") {
			g.name = "Intel Graphics (" + g.pci_id + ")";
		} else {
			g.name = (g.driver.empty() ? "GPU" : g.driver) + " (" + g.pci_id + ")";
		}
		out.push_back(std::move(g));
	}
	return out;
}

const Gpu *find_gpu_arg(const std::string &arg)
{
	std::string a = lower_ascii(arg);
	for (const Gpu &g : gpus) {
		std::string node_base = g.render_node.substr(g.render_node.find_last_of('/') + 1);
		if (lower_ascii(g.render_node) == a || lower_ascii(node_base) == a || g.pci_id == a ||
		    g.pci_slot == a)
			return &g;
	}
	return nullptr;
}

const Gpu *strongest_gpu()
{
	const Gpu *best = nullptr;
	for (const Gpu &g : gpus)
		if (!best || g.vram > best->vram)
			best = &g;
	return best;
}

std::string vaapi_render_node()
{
	if (gpu_in_use && gpu_in_use->driver != "nvidia")
		return gpu_in_use->render_node;
	for (const Gpu &g : gpus)
		if (g.driver != "nvidia")
			return g.render_node;
	return "";
}

// ---------------------------------------------------------------- window string parsing ("title:class:exe")

struct WindowSpec {
	std::string title;
	std::string cls;
	std::string exe;
};

WindowSpec parse_window_spec(const std::string &window)
{
	// OBS uses ':' as delimiter with '#3A' for literal ':' and '#23' for literal '#'.
	auto unescape = [](std::string s) {
		std::string out;
		for (size_t i = 0; i < s.size(); i++) {
			if (s[i] == '#' && i + 2 < s.size()) {
				if (s[i + 1] == '3' && (s[i + 2] == 'A' || s[i + 2] == 'a')) {
					out.push_back(':');
					i += 2;
					continue;
				}
				if (s[i + 1] == '2' && s[i + 2] == '3') {
					out.push_back('#');
					i += 2;
					continue;
				}
			}
			out.push_back(s[i]);
		}
		return out;
	};
	size_t c1 = window.find(':');
	if (c1 == std::string::npos)
		return {unescape(window), "", ""};
	size_t c2 = window.find(':', c1 + 1);
	if (c2 == std::string::npos)
		return {unescape(window.substr(0, c1)), unescape(window.substr(c1 + 1)), ""};
	return {unescape(window.substr(0, c1)), unescape(window.substr(c1 + 1, c2 - c1 - 1)),
		unescape(window.substr(c2 + 1))};
}

// ---------------------------------------------------------------- KWin Scripting (Wayland window tracking)

struct TrackedWindow {
	std::string title;
	std::string cls;
	std::string name;
	std::string exe;
	std::string uuid;
	int pid = 0;
	bool minimized = false;
};

std::mutex kwin_mutex;
std::string kwin_active_exe;
std::vector<TrackedWindow> kwin_windows;
std::atomic<bool> kwin_has_data{false};
guint kwin_dbus_reg_id = 0;
std::string kwin_script_path;
std::string kwin_script_plugin_name;

void handle_kwin_report(const char *json_str)
{
	obs_data_t *root = obs_data_create_from_json(json_str);
	if (!root)
		return;
	int active_pid = (int)obs_data_get_int(root, "activePid");
	std::string active_exe = active_pid > 0 ? resolve_proc_exe_name(active_pid) : "";
	if (active_exe.empty())
		active_exe = obs_data_get_string(root, "activeClass");

	std::vector<TrackedWindow> list;
	obs_data_array_t *arr = obs_data_get_array(root, "windows");
	if (arr) {
		size_t n = obs_data_array_count(arr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *w = obs_data_array_item(arr, i);
			TrackedWindow tw;
			tw.title = obs_data_get_string(w, "title");
			tw.cls = obs_data_get_string(w, "cls");
			tw.name = obs_data_get_string(w, "name");
			tw.pid = (int)obs_data_get_int(w, "pid");
			tw.uuid = obs_data_get_string(w, "uuid");
			tw.minimized = obs_data_get_bool(w, "minimized");
			tw.exe = tw.pid > 0 ? resolve_proc_exe_name(tw.pid) : "";
			list.push_back(std::move(tw));
			obs_data_release(w);
		}
		obs_data_array_release(arr);
	}
	obs_data_release(root);

	std::lock_guard lock(kwin_mutex);
	kwin_active_exe = std::move(active_exe);
	kwin_windows = std::move(list);
	kwin_has_data = true;
}

void kwin_dbus_method_call(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *method_name,
			   GVariant *parameters, GDBusMethodInvocation *invocation, gpointer)
{
	if (strcmp(method_name, "ReportWindows") == 0) {
		const gchar *json = nullptr;
		g_variant_get(parameters, "(&s)", &json);
		if (json)
			handle_kwin_report(json);
		g_dbus_method_invocation_return_value(invocation, nullptr);
	} else {
		g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.DBus.Error.UnknownMethod",
							   "Unknown method");
	}
}

const GDBusInterfaceVTable kwin_vtable = {kwin_dbus_method_call, nullptr, nullptr, {0}};

void start_kwin_watcher()
{
	if (!dbus_conn)
		return;
	static const gchar intro_xml[] =
		"<node>"
		"  <interface name='com.forfeit.Recorder'>"
		"    <method name='ReportWindows'>"
		"      <arg type='s' name='json' direction='in'/>"
		"    </method>"
		"  </interface>"
		"</node>";
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(intro_xml, nullptr);
	if (!info || !info->interfaces || !info->interfaces[0])
		return;
	g_autoptr(GError) err = nullptr;
	kwin_dbus_reg_id = g_dbus_connection_register_object(dbus_conn, "/com/forfeit/Recorder", info->interfaces[0],
							     &kwin_vtable, nullptr, nullptr, &err);
	if (!kwin_dbus_reg_id) {
		blog(LOG_WARNING, "[recorder] D-Bus register_object failed: %s", err ? err->message : "");
		return;
	}

	const gchar *bus_name = g_dbus_connection_get_unique_name(dbus_conn);
	if (!bus_name)
		return;

	pid_t self = getpid();
	kwin_script_plugin_name = "forfeit-recorder-" + std::to_string(self);
	// The user's own runtime directory (0700), not /tmp, where another user could plant a link.
	kwin_script_path = std::string(g_get_user_runtime_dir()) + "/forfeit-kwin-" + std::to_string(self) + ".js";
	{
		std::ofstream js(kwin_script_path);
		if (!js)
			return;
		js << "function forfeitReport() {\n"
		      "  var a = workspace.activeWindow;\n"
		      "  var wins = [];\n"
		      "  var list = workspace.windowList();\n"
		      "  for (var i = 0; i < list.length; i++) {\n"
		      "    var w = list[i];\n"
		      "    if (w.desktopWindow) continue;\n"
		      "    wins.push({title: w.caption || '', cls: w.resourceClass || '', name: w.resourceName || '', "
		      "pid: w.pid || 0, uuid: String(w.internalId || ''), minimized: !!w.minimized});\n"
		      "  }\n"
		      "  var payload = JSON.stringify({activePid: a ? (a.pid || 0) : 0, activeClass: a ? (a.resourceClass || '') : '', windows: wins});\n"
		      "  callDBus('"
		   << bus_name
		   << "', '/com/forfeit/Recorder', 'com.forfeit.Recorder', 'ReportWindows', payload);\n"
		      "}\n"
		      "workspace.windowActivated.connect(forfeitReport);\n"
		      "workspace.windowAdded.connect(forfeitReport);\n"
		      "workspace.windowRemoved.connect(forfeitReport);\n"
		      "forfeitReport();\n";
	}

	g_autoptr(GVariant) res = g_dbus_connection_call_sync(
		dbus_conn, "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting", "loadScript",
		g_variant_new("(ss)", kwin_script_path.c_str(), kwin_script_plugin_name.c_str()),
		G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
	if (!res) {
		blog(LOG_INFO, "[recorder] KWin scripting unavailable (%s)", err ? err->message : "");
		return;
	}
	gint script_id = -1;
	g_variant_get(res, "(i)", &script_id);
	if (script_id >= 0) {
		std::string obj = "/Scripting/Script" + std::to_string(script_id);
		g_autoptr(GVariant) r2 = g_dbus_connection_call_sync(dbus_conn, "org.kde.KWin", obj.c_str(),
								     "org.kde.kwin.Script", "run", nullptr, nullptr,
								     G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
		(void)r2;
	}
}

void stop_kwin_watcher()
{
	if (dbus_conn && !kwin_script_plugin_name.empty()) {
		g_autoptr(GVariant) r = g_dbus_connection_call_sync(
			dbus_conn, "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting", "unloadScript",
			g_variant_new("(s)", kwin_script_plugin_name.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 500,
			nullptr, nullptr);
		(void)r;
	}
	if (!kwin_script_path.empty())
		unlink(kwin_script_path.c_str());
	if (dbus_conn && kwin_dbus_reg_id) {
		g_dbus_connection_unregister_object(dbus_conn, kwin_dbus_reg_id);
		kwin_dbus_reg_id = 0;
	}
}

// ---------------------------------------------------------------- Wayland monitors (wl_output v4)

struct WlMon {
	struct wl_output *proxy = nullptr;
	std::string name;
	std::string desc;
	int width = 0;
	int height = 0;
	int x = 0;
	int y = 0;
};

struct WlEnum {
	std::vector<WlMon *> mons;
};

void wl_out_geometry(void *data, struct wl_output *, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char *,
		     const char *, int32_t)
{
	auto *m = static_cast<WlMon *>(data);
	m->x = x;
	m->y = y;
}

void wl_out_mode(void *data, struct wl_output *, uint32_t flags, int32_t width, int32_t height, int32_t)
{
	auto *m = static_cast<WlMon *>(data);
	if (flags & WL_OUTPUT_MODE_CURRENT) {
		m->width = width;
		m->height = height;
	}
}

void wl_out_done(void *, struct wl_output *) {}
void wl_out_scale(void *, struct wl_output *, int32_t) {}
void wl_out_name(void *data, struct wl_output *, const char *name)
{
	static_cast<WlMon *>(data)->name = name ? name : "";
}
void wl_out_desc(void *data, struct wl_output *, const char *desc)
{
	static_cast<WlMon *>(data)->desc = desc ? desc : "";
}

const struct wl_output_listener wl_out_listener = {
	wl_out_geometry, wl_out_mode, wl_out_done, wl_out_scale, wl_out_name, wl_out_desc,
};

void wl_enum_global(void *data, struct wl_registry *reg, uint32_t id, const char *iface, uint32_t ver)
{
	auto *e = static_cast<WlEnum *>(data);
	if (strcmp(iface, wl_output_interface.name) == 0) {
		uint32_t bind_ver = std::min<uint32_t>(ver, 4);
		auto *m = new WlMon();
		m->proxy = static_cast<struct wl_output *>(wl_registry_bind(reg, id, &wl_output_interface, bind_ver));
		wl_output_add_listener(m->proxy, &wl_out_listener, m);
		e->mons.push_back(m);
	}
}

void wl_enum_global_remove(void *, struct wl_registry *, uint32_t) {}
const struct wl_registry_listener wl_enum_listener = {wl_enum_global, wl_enum_global_remove};

std::vector<MonitorInfo> list_wayland_monitors()
{
	std::vector<MonitorInfo> out;
	struct wl_display *d = wl_display_connect(nullptr);
	if (!d)
		return out;
	WlEnum e;
	struct wl_registry *reg = wl_display_get_registry(d);
	wl_registry_add_listener(reg, &wl_enum_listener, &e);
	wl_display_roundtrip(d);
	wl_display_roundtrip(d);

	bool any_zero = false;
	for (WlMon *m : e.mons)
		if (m->x == 0 && m->y == 0)
			any_zero = true;

	for (size_t i = 0; i < e.mons.size(); i++) {
		WlMon *m = e.mons[i];
		MonitorInfo mi;
		mi.id = m->name.empty() ? ("output-" + std::to_string(i)) : m->name;
		mi.name = m->desc.empty() ? mi.id : m->desc;
		mi.width = m->width;
		mi.height = m->height;
		mi.primary = any_zero ? (m->x == 0 && m->y == 0) : (i == 0);
		out.push_back(std::move(mi));
		wl_output_destroy(m->proxy);
		delete m;
	}
	wl_registry_destroy(reg);
	wl_display_disconnect(d);
	return out;
}

// ---------------------------------------------------------------- X11 helpers

std::string x11_window_prop_str(Window w, Atom prop)
{
	if (!x11_dpy)
		return "";
	Atom actual = None;
	int fmt = 0;
	unsigned long n = 0, after = 0;
	unsigned char *data = nullptr;
	if (XGetWindowProperty(x11_dpy, w, prop, 0, 1024, False, AnyPropertyType, &actual, &fmt, &n, &after, &data) !=
		    Success ||
	    !data)
		return "";
	std::string res(reinterpret_cast<char *>(data), n);
	XFree(data);
	while (!res.empty() && res.back() == '\0')
		res.pop_back();
	return res;
}

int x11_window_pid(Window w)
{
	if (!x11_dpy)
		return 0;
	Atom pid_atom = XInternAtom(x11_dpy, "_NET_WM_PID", True);
	if (pid_atom == None)
		return 0;
	Atom actual = None;
	int fmt = 0;
	unsigned long n = 0, after = 0;
	unsigned char *data = nullptr;
	if (XGetWindowProperty(x11_dpy, w, pid_atom, 0, 1, False, XA_CARDINAL, &actual, &fmt, &n, &after, &data) !=
		    Success ||
	    !data || n == 0)
		return 0;
	// Xlib returns 32-bit properties as longs.
	unsigned long pid = *reinterpret_cast<unsigned long *>(data);
	XFree(data);
	return (int)pid;
}

std::string x11_front_exe()
{
	if (!x11_dpy)
		return "";
	Atom active_atom = XInternAtom(x11_dpy, "_NET_ACTIVE_WINDOW", True);
	if (active_atom == None)
		return "";
	Atom actual = None;
	int fmt = 0;
	unsigned long n = 0, after = 0;
	unsigned char *data = nullptr;
	if (XGetWindowProperty(x11_dpy, DefaultRootWindow(x11_dpy), active_atom, 0, 1, False, XA_WINDOW, &actual, &fmt,
			       &n, &after, &data) != Success ||
	    !data || n == 0)
		return "";
	Window active = *reinterpret_cast<Window *>(data);
	XFree(data);
	if (!active)
		return "";
	int pid = x11_window_pid(active);
	if (pid > 0) {
		std::string exe = resolve_proc_exe_name(pid);
		if (!exe.empty())
			return exe;
	}
	XClassHint ch = {};
	if (XGetClassHint(x11_dpy, active, &ch)) {
		std::string cls = ch.res_class ? ch.res_class : "";
		if (ch.res_name)
			XFree(ch.res_name);
		if (ch.res_class)
			XFree(ch.res_class);
		return cls;
	}
	return "";
}

std::vector<TrackedWindow> list_x11_windows()
{
	std::vector<TrackedWindow> out;
	if (!x11_dpy)
		return out;
	Atom list_atom = XInternAtom(x11_dpy, "_NET_CLIENT_LIST", True);
	Atom name_atom = XInternAtom(x11_dpy, "_NET_WM_NAME", True);
	if (list_atom == None)
		return out;
	Atom actual = None;
	int fmt = 0;
	unsigned long n = 0, after = 0;
	unsigned char *data = nullptr;
	if (XGetWindowProperty(x11_dpy, DefaultRootWindow(x11_dpy), list_atom, 0, 4096, False, XA_WINDOW, &actual,
			       &fmt, &n, &after, &data) != Success ||
	    !data)
		return out;
	Window *wins = reinterpret_cast<Window *>(data);
	for (unsigned long i = 0; i < n; i++) {
		TrackedWindow tw;
		tw.uuid = std::to_string((unsigned long)wins[i]);
		if (name_atom != None)
			tw.title = x11_window_prop_str(wins[i], name_atom);
		if (tw.title.empty()) {
			char *wn = nullptr;
			if (XFetchName(x11_dpy, wins[i], &wn) && wn) {
				tw.title = wn;
				XFree(wn);
			}
		}
		XClassHint ch = {};
		if (XGetClassHint(x11_dpy, wins[i], &ch)) {
			tw.name = ch.res_name ? ch.res_name : "";
			tw.cls = ch.res_class ? ch.res_class : "";
			if (ch.res_name)
				XFree(ch.res_name);
			if (ch.res_class)
				XFree(ch.res_class);
		}
		tw.pid = x11_window_pid(wins[i]);
		tw.exe = tw.pid > 0 ? resolve_proc_exe_name(tw.pid) : "";
		out.push_back(std::move(tw));
	}
	XFree(data);
	return out;
}

std::vector<MonitorInfo> list_x11_monitors()
{
	std::vector<MonitorInfo> out;
	if (!x11_dpy)
		return out;
	int n = 0;
	XRRMonitorInfo *mons = XRRGetMonitors(x11_dpy, DefaultRootWindow(x11_dpy), True, &n);
	if (mons) {
		for (int i = 0; i < n; i++) {
			char *aname = XGetAtomName(x11_dpy, mons[i].name);
			std::string nm = aname ? aname : ("Screen " + std::to_string(i));
			if (aname)
				XFree(aname);
			out.push_back({std::to_string(i), nm, mons[i].width, mons[i].height, mons[i].primary != 0});
		}
		XRRFreeMonitors(mons);
	}
	return out;
}

bool match_tracked_window(const TrackedWindow &w, const WindowSpec &spec)
{
	std::string tl = lower_ascii(w.title);
	std::string cl = lower_ascii(w.cls);
	std::string nl = lower_ascii(w.name);
	std::string el = lower_ascii(w.exe);

	if (!spec.exe.empty()) {
		std::string se = lower_ascii(spec.exe);
		std::string se_stem = se.size() > 4 && se.substr(se.size() - 4) == ".exe" ? se.substr(0, se.size() - 4) : se;
		if (el == se || el == se_stem || cl == se || cl == se_stem || nl == se || nl == se_stem ||
		    el.find(se_stem) != std::string::npos)
			return true;
	}
	if (!spec.cls.empty()) {
		std::string sc = lower_ascii(spec.cls);
		if (cl == sc || nl == sc)
			return true;
	}
	if (!spec.title.empty()) {
		std::string st = lower_ascii(spec.title);
		if (tl.find(st) != std::string::npos)
			return true;
	}
	return false;
}

std::string find_x11_capture_window(const std::string &window_spec)
{
	WindowSpec spec = parse_window_spec(window_spec);
	auto wins = list_x11_windows();
	for (const auto &w : wins) {
		if (match_tracked_window(w, spec)) {
			// xcomposite_input expects "<win_id>\r\n<title>\r\n<class>"
			return w.uuid + "\r\n" + w.title + "\r\n" + w.cls;
		}
	}
	return "";
}

int x11_pick_screen_index(const std::string &mon, const std::string &window_spec)
{
	if (!x11_dpy)
		return 0;
	if (!mon.empty() && mon != "follow") {
		auto list = list_x11_monitors();
		for (size_t i = 0; i < list.size(); i++)
			if (list[i].id == mon || list[i].name == mon)
				return (int)i;
		if (std::all_of(mon.begin(), mon.end(), [](unsigned char c) { return std::isdigit(c); }))
			return atoi(mon.c_str());
	}
	int n = 0;
	XRRMonitorInfo *mons = XRRGetMonitors(x11_dpy, DefaultRootWindow(x11_dpy), True, &n);
	if (!mons)
		return 0;
	int picked = -1;
	if (!window_spec.empty()) {
		WindowSpec spec = parse_window_spec(window_spec);
		for (const auto &tw : list_x11_windows()) {
			if (!match_tracked_window(tw, spec))
				continue;
			Window w = (Window)strtoul(tw.uuid.c_str(), nullptr, 10);
			XWindowAttributes wa = {};
			int rx = 0, ry = 0;
			Window child = None;
			if (w && XGetWindowAttributes(x11_dpy, w, &wa) &&
			    XTranslateCoordinates(x11_dpy, w, DefaultRootWindow(x11_dpy), 0, 0, &rx, &ry, &child)) {
				int cx = rx + wa.width / 2;
				int cy = ry + wa.height / 2;
				for (int i = 0; i < n; i++) {
					if (cx >= mons[i].x && cx < mons[i].x + mons[i].width &&
					    cy >= mons[i].y && cy < mons[i].y + mons[i].height) {
						picked = i;
						break;
					}
				}
			}
			if (picked >= 0)
				break;
		}
	}
	if (picked < 0) {
		picked = 0;
		for (int i = 0; i < n; i++) {
			if (mons[i].primary) {
				picked = i;
				break;
			}
		}
	}
	XRRFreeMonitors(mons);
	return picked;
}

// ---------------------------------------------------------------- RestoreToken store

std::mutex token_mutex;

std::string token_file_path()
{
	return config_dir() + "/restore-tokens.json";
}

std::string load_restore_token(const std::string &key)
{
	std::lock_guard lock(token_mutex);
	obs_data_t *d = obs_data_create_from_json_file(token_file_path().c_str());
	if (!d)
		return "";
	std::string tok = obs_data_get_string(d, key.c_str());
	obs_data_release(d);
	return tok;
}

void save_restore_token(const std::string &key, const std::string &token)
{
	if (key.empty() || token.empty())
		return;
	std::lock_guard lock(token_mutex);
	std::error_code ec;
	fs::create_directories(config_dir(), ec);
	std::string path = token_file_path();
	obs_data_t *d = obs_data_create_from_json_file(path.c_str());
	if (!d)
		d = obs_data_create();
	const char *cur = obs_data_get_string(d, key.c_str());
	if (!cur || token != cur) {
		obs_data_set_string(d, key.c_str(), token.c_str());
		obs_data_save_json_safe(d, path.c_str(), ".tmp", nullptr);
	}
	obs_data_release(d);
}

// ---------------------------------------------------------------- Hotkey mapping (Wayland Portal + KGlobalAccel)

struct ParsedKey {
	std::string xdg_trigger;
	int qt_key = 0;
};

ParsedKey parse_obs_hotkey(obs_data_t *combo)
{
	ParsedKey out;
	std::string key = obs_data_get_string(combo, "key");
	bool shift = obs_data_get_bool(combo, "shift");
	bool ctrl = obs_data_get_bool(combo, "control");
	bool alt = obs_data_get_bool(combo, "alt");
	bool cmd = obs_data_get_bool(combo, "command");

	if (ctrl) {
		out.xdg_trigger += "CTRL+";
		out.qt_key |= 0x04000000;
	}
	if (alt) {
		out.xdg_trigger += "ALT+";
		out.qt_key |= 0x08000000;
	}
	if (shift) {
		out.xdg_trigger += "SHIFT+";
		out.qt_key |= 0x02000000;
	}
	if (cmd) {
		out.xdg_trigger += "LOGO+";
		out.qt_key |= 0x10000000;
	}

	std::string k = key;
	if (k.rfind("OBS_KEY_", 0) == 0)
		k = k.substr(8);

	int qt_base = 0;
	std::string xdg_key = k;
	if (k.size() == 1 && k[0] >= 'A' && k[0] <= 'Z') {
		qt_base = (int)k[0];
		xdg_key = lower_ascii(k);
	} else if (k.size() == 1 && k[0] >= '0' && k[0] <= '9') {
		qt_base = (int)k[0];
	} else if (k.size() >= 2 && k[0] == 'F' && std::isdigit((unsigned char)k[1])) {
		int fn = atoi(k.c_str() + 1);
		if (fn >= 1 && fn <= 35)
			qt_base = 0x01000030 + (fn - 1);
	} else if (k == "SPACE") {
		qt_base = 0x20;
		xdg_key = "space";
	} else if (k == "RETURN") {
		qt_base = 0x01000004;
		xdg_key = "Return";
	} else if (k == "ESCAPE") {
		qt_base = 0x01000000;
		xdg_key = "Escape";
	} else if (k == "TAB") {
		qt_base = 0x01000001;
		xdg_key = "Tab";
	} else if (k == "INSERT") {
		qt_base = 0x01000006;
		xdg_key = "Insert";
	} else if (k == "DELETE") {
		qt_base = 0x01000007;
		xdg_key = "Delete";
	} else if (k == "HOME") {
		qt_base = 0x01000010;
		xdg_key = "Home";
	} else if (k == "END") {
		qt_base = 0x01000011;
		xdg_key = "End";
	} else if (k == "PAGEUP") {
		qt_base = 0x01000016;
		xdg_key = "Prior";
	} else if (k == "PAGEDOWN") {
		qt_base = 0x01000017;
		xdg_key = "Next";
	}

	out.xdg_trigger += xdg_key;
	out.qt_key |= qt_base;
	return out;
}

// ---------------------------------------------------------------- Encoders

const std::vector<EncoderFamily> LINUX_ENCODERS = {
	{"nvenc", {"obs_nvenc_h264_tex", "obs_nvenc_hevc_tex", "obs_nvenc_av1_tex"}},
	{"vaapi", {"ffmpeg_vaapi_tex", "hevc_ffmpeg_vaapi_tex", "av1_ffmpeg_vaapi_tex"}},
	{"x264", {"obs_x264", nullptr, nullptr}},
};

// ---------------------------------------------------------------- Module loading

const char *const LINUX_MODULES[] = {"image-source",     "linux-pipewire", "linux-pulseaudio", "linux-capture",
				     "obs-ffmpeg",       "obs-nvenc",      "obs-outputs",      "obs-x264"};

bool is_optional_module(const char *name)
{
	return strcmp(name, "obs-nvenc") == 0;
}

bool find_module_paths(const std::string &root, const char *name, std::string &bin, std::string &data)
{
	std::vector<std::string> lib_dirs = {
		root + "/lib/obs-modules/core",
		root + "/core",
		"/usr/lib/obs-modules/core",
		"/usr/lib64/obs-plugins",
		"/usr/lib/x86_64-linux-gnu/obs-plugins",
		"/usr/lib/obs-plugins",
		"/usr/local/lib/obs-plugins",
	};
	std::vector<std::string> data_dirs = {
		root + "/share/obs/obs-modules/core/" + name,
		std::string("/usr/share/obs/obs-modules/core/") + name,
		std::string("/usr/share/obs/obs-plugins/") + name,
		std::string("/usr/local/share/obs/obs-plugins/") + name,
	};
	for (const std::string &ld : lib_dirs) {
		std::string cand = ld + "/" + name + ".so";
		if (access(cand.c_str(), R_OK) == 0) {
			bin = cand;
			break;
		}
	}
	if (bin.empty())
		return false;
	for (const std::string &dd : data_dirs) {
		if (fs::exists(dd)) {
			data = dd;
			return true;
		}
	}
	data = std::string("/usr/share/obs/obs-plugins/") + name;
	return true;
}

} // namespace

struct PlatformRecording {
	// Wayland PipeWire portal restore token tracking
	obs_source_t *portal_video = nullptr;
	std::string restore_token_key;
	std::string saved_restore_token;

	// Hotkeys
	HotkeyCallback hotkey_cb = nullptr;
	obs_hotkey_id x11_hotkeys[2] = {OBS_INVALID_HOTKEY_ID, OBS_INVALID_HOTKEY_ID};
	std::string portal_session;
	guint portal_sub_id = 0;
	guint kglobal_sub_id = 0;
	std::vector<std::string> kglobal_actions;
};

struct PlatformGpuCheck {};

struct PlatformStatsState {
	uint64_t last_cpu_ns = 0;
	uint64_t last_mono_ns = 0;
	long clk_tck = 100;
	int cores = 1;
};

namespace {

struct X11HotkeySlot {
	PlatformRecording *pr;
	const char *name;
};
X11HotkeySlot x11_slots[2] = {{nullptr, "clip"}, {nullptr, "mark"}};

void x11_hotkey_pressed(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	auto *slot = static_cast<X11HotkeySlot *>(data);
	play_chime_async();
	if (slot->pr && slot->pr->hotkey_cb)
		slot->pr->hotkey_cb(slot->name);
}

void portal_shortcut_activated(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *,
			       GVariant *parameters, gpointer user_data)
{
	auto *pr = static_cast<PlatformRecording *>(user_data);
	const gchar *sess = nullptr;
	const gchar *id = nullptr;
	g_autoptr(GVariant) opts = nullptr;
	guint64 ts = 0;
	g_variant_get(parameters, "(&o&st@a{sv})", &sess, &id, &ts, &opts);
	if (!pr || !sess || pr->portal_session != sess || !id)
		return;
	play_chime_async();
	if (pr->hotkey_cb)
		pr->hotkey_cb(strcmp(id, "clip") == 0 ? "clip" : "mark");
}

void kglobal_shortcut_pressed(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *,
			      GVariant *parameters, gpointer user_data)
{
	auto *pr = static_cast<PlatformRecording *>(user_data);
	const gchar *comp = nullptr;
	const gchar *action = nullptr;
	gint64 ts = 0;
	g_variant_get(parameters, "(&s&sx)", &comp, &action, &ts);
	if (!pr || !comp || strcmp(comp, "forfeit-recorder") != 0 || !action)
		return;
	play_chime_async();
	if (pr->hotkey_cb)
		pr->hotkey_cb(strcmp(action, "clip") == 0 ? "clip" : "mark");
}

bool try_bind_portal_shortcuts(PlatformRecording *pr, const std::vector<std::pair<std::string, ParsedKey>> &items)
{
	if (!dbus_conn || items.empty())
		return false;

	static uint32_t counter = 0;
	counter++;
	const char *uname = g_dbus_connection_get_unique_name(dbus_conn);
	if (!uname || !*uname)
		return false;
	std::string sender = uname + 1;
	for (char &c : sender)
		if (c == '.')
			c = '_';

	std::string sess_tok = "forfeit_gs_sess_" + std::to_string(counter);
	std::string req_tok = "forfeit_gs_req_" + std::to_string(counter);
	std::string req_path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + req_tok;

	struct Waiter {
		std::mutex m;
		bool done = false;
		uint32_t code = 1;
		std::string sess_handle;
	} w;

	guint sub = g_dbus_connection_signal_subscribe(
		dbus_conn, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
		req_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
		[](GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *, GVariant *params,
		   gpointer data) {
			auto *wt = static_cast<Waiter *>(data);
			guint32 resp = 1;
			g_autoptr(GVariant) res = nullptr;
			g_variant_get(params, "(u@a{sv})", &resp, &res);
			std::lock_guard lk(wt->m);
			wt->code = resp;
			if (res) {
				g_autoptr(GVariant) sh = g_variant_lookup_value(res, "session_handle", nullptr);
				if (sh)
					wt->sess_handle = g_variant_get_string(sh, nullptr);
			}
			wt->done = true;
		},
		&w, nullptr);

	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "handle_token", g_variant_new_string(req_tok.c_str()));
	g_variant_builder_add(&b, "{sv}", "session_handle_token", g_variant_new_string(sess_tok.c_str()));

	g_autoptr(GError) err = nullptr;
	g_autoptr(GVariant) call_res = g_dbus_connection_call_sync(
		dbus_conn, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.GlobalShortcuts", "CreateSession", g_variant_new("(a{sv})", &b),
		G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
	if (!call_res) {
		g_dbus_connection_signal_unsubscribe(dbus_conn, sub);
		return false;
	}

	for (int i = 0; i < 40; i++) {
		{
			std::lock_guard lk(w.m);
			if (w.done)
				break;
		}
		os_sleep_ms(25);
	}
	g_dbus_connection_signal_unsubscribe(dbus_conn, sub);
	if (!w.done || w.code != 0 || w.sess_handle.empty())
		return false;

	pr->portal_session = w.sess_handle;
	pr->portal_sub_id = g_dbus_connection_signal_subscribe(
		dbus_conn, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.GlobalShortcuts", "Activated",
		"/org/freedesktop/portal/desktop", nullptr, G_DBUS_SIGNAL_FLAGS_NONE, portal_shortcut_activated, pr,
		nullptr);

	GVariantBuilder sc_arr;
	g_variant_builder_init(&sc_arr, G_VARIANT_TYPE("a(sa{sv})"));
	for (const auto &[name, pk] : items) {
		GVariantBuilder opts;
		g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&opts, "{sv}", "description", g_variant_new_string(name.c_str()));
		if (!pk.xdg_trigger.empty())
			g_variant_builder_add(&opts, "{sv}", "preferred_trigger",
					      g_variant_new_string(pk.xdg_trigger.c_str()));
		g_variant_builder_add(&sc_arr, "(sa{sv})", name.c_str(), &opts);
	}
	GVariantBuilder bind_opts;
	g_variant_builder_init(&bind_opts, G_VARIANT_TYPE_VARDICT);
	g_autoptr(GVariant) bind_res = g_dbus_connection_call_sync(
		dbus_conn, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.GlobalShortcuts", "BindShortcuts",
		g_variant_new("(oa(sa{sv})sa{sv})", pr->portal_session.c_str(), &sc_arr, "", &bind_opts),
		G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
	if (!bind_res) {
		blog(LOG_WARNING, "[recorder] GlobalShortcuts BindShortcuts failed: %s", err ? err->message : "");
		g_dbus_connection_signal_unsubscribe(dbus_conn, pr->portal_sub_id);
		pr->portal_sub_id = 0;
		pr->portal_session.clear();
		return false;
	}
	return true;
}

void bind_kglobalaccel(PlatformRecording *pr, const std::vector<std::pair<std::string, ParsedKey>> &items)
{
	if (!dbus_conn || items.empty())
		return;
	for (const auto &[name, pk] : items) {
		if (!pk.qt_key)
			continue;
		GVariantBuilder id_arr;
		g_variant_builder_init(&id_arr, G_VARIANT_TYPE("as"));
		g_variant_builder_add(&id_arr, "s", "forfeit-recorder");
		g_variant_builder_add(&id_arr, "s", name.c_str());
		g_variant_builder_add(&id_arr, "s", "FORFEIT Recorder");
		g_variant_builder_add(&id_arr, "s", name.c_str());

		g_autoptr(GError) err = nullptr;
		g_autoptr(GVariant) r1 = g_dbus_connection_call_sync(
			dbus_conn, "org.kde.kglobalaccel", "/kglobalaccel", "org.kde.KGlobalAccel", "doRegister",
			g_variant_new("(as)", &id_arr), nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
		if (!r1)
			continue;

		GVariantBuilder id_arr2;
		g_variant_builder_init(&id_arr2, G_VARIANT_TYPE("as"));
		g_variant_builder_add(&id_arr2, "s", "forfeit-recorder");
		g_variant_builder_add(&id_arr2, "s", name.c_str());
		g_variant_builder_add(&id_arr2, "s", "FORFEIT Recorder");
		g_variant_builder_add(&id_arr2, "s", name.c_str());

		GVariantBuilder keys_arr;
		g_variant_builder_init(&keys_arr, G_VARIANT_TYPE("ai"));
		g_variant_builder_add(&keys_arr, "i", pk.qt_key);

		g_autoptr(GVariant) r2 = g_dbus_connection_call_sync(
			dbus_conn, "org.kde.kglobalaccel", "/kglobalaccel", "org.kde.KGlobalAccel", "setShortcut",
			g_variant_new("(asaiu)", &id_arr2, &keys_arr, (guint32)2), G_VARIANT_TYPE("(ai)"),
			G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
		if (r2)
			pr->kglobal_actions.push_back(name);
	}
	if (pr->kglobal_actions.empty())
		return;
	g_autoptr(GVariant) comp = g_dbus_connection_call_sync(
		dbus_conn, "org.kde.kglobalaccel", "/kglobalaccel", "org.kde.KGlobalAccel", "getComponent",
		g_variant_new("(s)", "forfeit-recorder"), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 1000,
		nullptr, nullptr);
	if (comp) {
		const gchar *comp_path = nullptr;
		g_variant_get(comp, "(&o)", &comp_path);
		if (comp_path) {
			pr->kglobal_sub_id = g_dbus_connection_signal_subscribe(
				dbus_conn, "org.kde.kglobalaccel", "org.kde.kglobalaccel.Component",
				"globalShortcutPressed", comp_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
				kglobal_shortcut_pressed, pr, nullptr);
		}
	}
}

void maybe_persist_restore_token(PlatformRecording *pr)
{
	if (!pr || !pr->portal_video || pr->restore_token_key.empty())
		return;
	// The portal's new token reaches the settings only through the source's save callback.
	obs_source_save(pr->portal_video);
	obs_data_t *s = obs_source_get_settings(pr->portal_video);
	if (!s)
		return;
	const char *tok = obs_data_get_string(s, "RestoreToken");
	if (tok && *tok && pr->saved_restore_token != tok) {
		pr->saved_restore_token = tok;
		save_restore_token(pr->restore_token_key, pr->saved_restore_token);
	}
	obs_data_release(s);
}

} // namespace

bool platform_init(int, char **, std::string &root, bool &debug_log)
{
	const char *dbg = getenv("FORFEIT_RECORDER_DEBUG");
	debug_log = dbg && *dbg && strcmp(dbg, "0") != 0;

	char exe[4096];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n > 0) {
		exe[n] = '\0';
		std::string s(exe);
		size_t slash = s.find_last_of('/');
		root = slash == std::string::npos ? "." : s.substr(0, slash);
		size_t p = root.find_last_of('/');
		if (p != std::string::npos)
			root = root.substr(0, p);
	} else {
		root = "/usr";
	}

	const char *force = getenv("FORFEIT_RECORDER_BACKEND");
	bool try_wayland = (!force || strcmp(force, "wayland") == 0) && getenv("WAYLAND_DISPLAY");
	if (try_wayland) {
		wl_dpy = wl_display_connect(nullptr);
		if (wl_dpy) {
			backend = Backend::Wayland;
			obs_set_nix_platform(OBS_NIX_PLATFORM_WAYLAND);
			obs_set_nix_platform_display(wl_dpy);
		}
	}
	if (!wl_dpy) {
		// One display for libobs's graphics thread and for our command and stats threads.
		XInitThreads();
		x11_dpy = XOpenDisplay(nullptr);
		if (!x11_dpy) {
			fprintf(stderr, "[obs:error] Could not connect to Wayland or X11 display\n");
			return false;
		}
		backend = Backend::X11;
		obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
		obs_set_nix_platform_display(x11_dpy);
	}

	g_autoptr(GError) err = nullptr;
	dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
	glib_loop = g_main_loop_new(nullptr, FALSE);
	glib_thread = std::thread([] { g_main_loop_run(glib_loop); });

	if (backend == Backend::Wayland)
		start_kwin_watcher();

	return true;
}

void platform_post_obs_startup()
{
	pw_audio_register_source();
	if (backend == Backend::X11)
		obs_hotkey_enable_background_press(true);
}

void platform_shutdown()
{
	if (backend == Backend::Wayland)
		stop_kwin_watcher();

	if (glib_loop) {
		g_main_loop_quit(glib_loop);
		if (glib_thread.joinable())
			glib_thread.join();
		g_main_loop_unref(glib_loop);
		glib_loop = nullptr;
	}
	if (dbus_conn) {
		g_object_unref(dbus_conn);
		dbus_conn = nullptr;
	}
	if (wl_dpy) {
		wl_display_disconnect(wl_dpy);
		wl_dpy = nullptr;
	}
	if (x11_dpy) {
		XCloseDisplay(x11_dpy);
		x11_dpy = nullptr;
	}
}

double platform_wall_ms()
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

const char *platform_graphics_module()
{
	return "libobs-opengl";
}

bool platform_load_modules(const std::string &root)
{
	bool ok = true;
	for (const char *name : LINUX_MODULES) {
		std::string bin, data;
		if (!find_module_paths(root, name, bin, data)) {
			if (!is_optional_module(name)) {
				blog(LOG_ERROR, "Module %s not found", name);
				ok = false;
			}
			continue;
		}
		obs_module_t *module = nullptr;
		int code = obs_open_module(&module, bin.c_str(), data.c_str());
		if (code != MODULE_SUCCESS || !obs_init_module(module)) {
			if (!is_optional_module(name)) {
				blog(LOG_ERROR, "Module %s failed to load (%d)", name, code);
				ok = false;
			} else {
				blog(LOG_INFO, "Optional module %s did not initialize (%d)", name, code);
			}
		}
	}
	obs_post_load_modules();
	return ok;
}

void platform_init_gpus(int argc, char **argv)
{
	gpus = list_gpus();
	for (const Gpu &g : gpus)
		blog(LOG_INFO, "[recorder] GPU %u: %s (%s, %s, %llu MB)", g.index, g.name.c_str(),
		     g.render_node.c_str(), g.pci_id.c_str(), (unsigned long long)(g.vram >> 20));
	for (int i = 1; i + 1 < argc; i++) {
		if (strcmp(argv[i], "--adapter") == 0)
			gpu_in_use = find_gpu_arg(argv[i + 1]);
	}
	if (!gpu_in_use)
		gpu_in_use = strongest_gpu();
	if (gpu_in_use) {
		blog(LOG_INFO, "[recorder] recording on %s (%s)", gpu_in_use->name.c_str(),
		     gpu_in_use->render_node.c_str());
		if (gpu_in_use->driver != "nvidia" &&
		    access("/usr/share/glvnd/egl_vendor.d/50_mesa.json", R_OK) == 0 &&
		    !getenv("__EGL_VENDOR_LIBRARY_FILENAMES")) {
			setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "/usr/share/glvnd/egl_vendor.d/50_mesa.json", 1);
		}
	}
}

uint32_t platform_gpu_adapter_index()
{
	return gpu_in_use ? gpu_in_use->index : 0;
}

void platform_add_ready_gpu_fields(obs_data_t *ready)
{
	if (gpu_in_use) {
		obs_data_set_string(ready, "gpu", gpu_in_use->name.c_str());
		obs_data_set_string(ready, "gpuId", gpu_in_use->render_node.c_str());
	}
}

PlatformGpuCheck *platform_check_game_gpu(obs_data_t *, std::string &, std::string &, std::string &)
{
	return new PlatformGpuCheck();
}

void platform_add_started_gpu_fields(obs_data_t *ok, PlatformGpuCheck *)
{
	if (gpu_in_use)
		obs_data_set_string(ok, "gpu", gpu_in_use->name.c_str());
}

void platform_free_gpu_check(PlatformGpuCheck *check)
{
	delete check;
}

const std::vector<EncoderFamily> &platform_encoders()
{
	return LINUX_ENCODERS;
}

obs_data_t *platform_encoder_settings(const char *family, size_t codec, int kbps, int keyint)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "rate_control", "CBR");
	obs_data_set_int(s, "bitrate", kbps);
	obs_data_set_int(s, "keyint_sec", keyint);
	if (strcmp(family, "nvenc") == 0) {
		if (codec == 0)
			obs_data_set_string(s, "profile", "high");
		obs_data_set_string(s, "preset", "p4");
		obs_data_set_string(s, "tune", "hq");
		obs_data_set_string(s, "multipass", "disabled");
		obs_data_set_bool(s, "lookahead", false);
		obs_data_set_bool(s, "adaptive_quantization", false);
		obs_data_set_int(s, "bf", 0);
	} else if (strcmp(family, "vaapi") == 0) {
		std::string dev = vaapi_render_node();
		if (!dev.empty())
			obs_data_set_string(s, "vaapi_device", dev.c_str());
		obs_data_set_int(s, "bf", 0);
	} else {
		if (codec == 0)
			obs_data_set_string(s, "profile", "high");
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
	maybe_persist_restore_token(pr);
	obs_source_release(pr->portal_video);
	platform_unbind_hotkeys(pr);
	delete pr;
}

obs_source_t *platform_make_video_source(obs_data_t *video, PlatformRecording *pr, std::string &capture,
					 bool &monitor_capture, obs_data_t *&fallback, std::string &why)
{
	(void)fallback;
	std::string kind = obs_data_get_string(video, "source");
	std::string window = obs_data_get_string(video, "window");
	bool cursor = obs_data_get_bool(video, "cursor");
	monitor_capture = false;

	obs_data_t *s = obs_data_create();
	obs_source_t *source = nullptr;

	if (kind == "game") {
		obs_data_t *fb = obs_data_get_obj(video, "fallback");
		if (fb && strcmp(obs_data_get_string(fb, "source"), "game") != 0) {
			if (!window.empty() && !obs_data_has_user_value(fb, "window"))
				obs_data_set_default_string(fb, "window", window.c_str());
			if (obs_data_has_user_value(video, "cursor") && !obs_data_has_user_value(fb, "cursor"))
				obs_data_set_default_bool(fb, "cursor", obs_data_get_bool(video, "cursor"));
			if (obs_data_has_user_value(video, "width") && !obs_data_has_user_value(fb, "width"))
				obs_data_set_default_int(fb, "width", obs_data_get_int(video, "width"));
			if (obs_data_has_user_value(video, "height") && !obs_data_has_user_value(fb, "height"))
				obs_data_set_default_int(fb, "height", obs_data_get_int(video, "height"));
			blog(LOG_INFO, "[recorder] game capture is not supported on Linux: using fallback");
			source = platform_make_video_source(fb, pr, capture, monitor_capture, fallback, why);
		} else {
			why = "game capture is not supported on Linux";
		}
		obs_data_release(fb);
	} else if (kind == "test") {
		long long tw = obs_data_get_int(video, "width");
		long long th = obs_data_get_int(video, "height");
		obs_data_set_int(s, "color", 0xFF2D6B3A);
		obs_data_set_int(s, "width", tw > 0 ? tw : 1920);
		obs_data_set_int(s, "height", th > 0 ? th : 1080);
		source = obs_source_create_private(obs_get_latest_input_type_id("color_source"), "game", s);
		capture = "test";
	} else if (backend == Backend::Wayland) {
		if (kind == "window" || kind == "monitor") {
			std::string key;
			if (kind == "window") {
				if (window.empty()) {
					why = "video.window is required";
					obs_data_release(s);
					return nullptr;
				}
				key = "window:" + window;
			} else {
				std::string mon = obs_data_get_string(video, "monitor");
				key = "monitor:" + (mon.empty() ? "default" : mon);
				monitor_capture = true;
			}
			std::string tok = load_restore_token(key);
			obs_data_set_bool(s, "ShowCursor", cursor);
			if (!tok.empty())
				obs_data_set_string(s, "RestoreToken", tok.c_str());
			source = obs_source_create_private("pipewire-screen-capture-source", "game", s);
			if (source) {
				obs_source_release(pr->portal_video);
				pr->portal_video = obs_source_get_ref(source);
				pr->restore_token_key = key;
				pr->saved_restore_token = tok;
				capture = "pipewire";
			} else {
				why = "pipewire-screen-capture-source could not be created";
			}
		} else {
			why = "video.source must be game, window, monitor or test";
		}
	} else {
		if (kind == "window") {
			if (window.empty()) {
				why = "video.window is required";
			} else {
				std::string cw = find_x11_capture_window(window);
				if (cw.empty()) {
					why = "matching X11 window not found";
				} else {
					obs_data_set_string(s, "capture_window", cw.c_str());
					obs_data_set_bool(s, "show_cursor", cursor);
					source = obs_source_create_private("xcomposite_input", "game", s);
					capture = "xcomposite";
				}
			}
		} else if (kind == "monitor") {
			std::string mon = obs_data_get_string(video, "monitor");
			int screen_idx = x11_pick_screen_index(mon, window);
			obs_data_set_int(s, "screen", screen_idx);
			obs_data_set_bool(s, "show_cursor", cursor);
			source = obs_source_create_private("xshm_input", "game", s);
			capture = "xshm";
			monitor_capture = true;
		} else {
			why = "video.source must be game, window, monitor or test";
		}
	}

	obs_data_release(s);
	return source;
}

void platform_on_video_source_created(PlatformRecording *pr, obs_source_t *, obs_sceneitem_t *)
{
	maybe_persist_restore_token(pr);
}

void platform_on_game_front(PlatformRecording *, obs_sceneitem_t *item, bool front)
{
	if (item)
		obs_sceneitem_set_visible(item, front);
}

bool platform_window_exists(const std::string &window)
{
	if (window.empty())
		return false;
	WindowSpec spec = parse_window_spec(window);
	if (backend == Backend::Wayland) {
		std::lock_guard lock(kwin_mutex);
		for (const auto &w : kwin_windows)
			if (match_tracked_window(w, spec))
				return true;
		return false;
	}
	for (const auto &w : list_x11_windows())
		if (match_tracked_window(w, spec))
			return true;
	return false;
}

void platform_recording_tick(PlatformRecording *pr, obs_scene_t *, obs_source_t *&, obs_sceneitem_t *&, bool,
			     const std::string &)
{
	maybe_persist_restore_token(pr);
}

std::vector<MicInfo> platform_mic_list()
{
	std::vector<MicInfo> mics;
	obs_properties_t *props = obs_get_source_properties("pulse_input_capture");
	obs_property_t *list = props ? obs_properties_get(props, "device_id") : nullptr;
	for (size_t i = 0; list && i < obs_property_list_item_count(list); i++)
		mics.push_back({obs_property_list_item_string(list, i), obs_property_list_item_name(list, i)});
	obs_properties_destroy(props);
	return mics;
}

std::vector<MonitorInfo> platform_monitor_list()
{
	if (backend == Backend::Wayland)
		return list_wayland_monitors();
	return list_x11_monitors();
}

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
		std::string app = obs_data_get_string(a, "app");
		if (obs_source_get_display_name("pipewire-audio-capture-application")) {
			obs_data_set_string(s, "TargetName", app.c_str());
			source = obs_source_create_private("pipewire-audio-capture-application", name.c_str(), s);
		} else {
			obs_data_set_string(s, "target_app", app.c_str());
			source = obs_source_create_private("forfeit_pw_audio", name.c_str(), s);
		}
	} else if (obs_data_has_user_value(a, "mic")) {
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
		obs_data_set_string(s, "device_id", device.c_str());
		source = obs_source_create_private("pulse_input_capture", name.c_str(), s);
		if (source && obs_data_get_bool(a, "mono"))
			obs_source_set_flags(source, OBS_SOURCE_FLAG_FORCE_MONO);
	} else if (obs_data_get_bool(a, "desktop")) {
		long long except = 0;
		if (obs_data_has_user_value(a, "except")) {
			long long v = obs_data_get_int(a, "except");
			except = (v < 1 || v > 0xFFFFFFFFLL) ? -1 : v;
		}
		if (except < 0) {
			why = "audio.except must be a process id";
		} else if (except > 0) {
			obs_data_set_int(s, "except_pid", except);
			source = obs_source_create_private("forfeit_pw_audio", name.c_str(), s);
		} else {
			obs_data_set_string(s, "device_id", "default");
			source = obs_source_create_private("pulse_output_capture", name.c_str(), s);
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

std::string platform_front_exe()
{
	if (backend == Backend::Wayland) {
		std::lock_guard lock(kwin_mutex);
		return kwin_active_exe;
	}
	return x11_front_exe();
}

void platform_bind_hotkeys(PlatformRecording *pr, obs_data_t *keys, HotkeyCallback cb)
{
	if (!pr || !keys)
		return;
	pr->hotkey_cb = cb;

	if (backend == Backend::X11) {
		const char *const names[] = {"clip", "mark"};
		for (int i = 0; i < 2; i++) {
			obs_data_t *combo = obs_data_get_obj(keys, names[i]);
			if (!combo)
				continue;
			x11_slots[i] = {pr, names[i]};
			pr->x11_hotkeys[i] =
				obs_hotkey_register_frontend(names[i], names[i], x11_hotkey_pressed, &x11_slots[i]);
			obs_data_array_t *bindings = obs_data_array_create();
			obs_data_array_push_back(bindings, combo);
			obs_hotkey_load(pr->x11_hotkeys[i], bindings);
			obs_data_array_release(bindings);
			obs_data_release(combo);
		}
		return;
	}

	std::vector<std::pair<std::string, ParsedKey>> items;
	for (const char *name : {"clip", "mark"}) {
		obs_data_t *combo = obs_data_get_obj(keys, name);
		if (!combo)
			continue;
		items.push_back({name, parse_obs_hotkey(combo)});
		obs_data_release(combo);
	}
	if (items.empty())
		return;

	if (!try_bind_portal_shortcuts(pr, items))
		bind_kglobalaccel(pr, items);
}

void platform_unbind_hotkeys(PlatformRecording *pr)
{
	if (!pr)
		return;
	for (int i = 0; i < 2; i++) {
		if (pr->x11_hotkeys[i] != OBS_INVALID_HOTKEY_ID) {
			obs_hotkey_unregister(pr->x11_hotkeys[i]);
			pr->x11_hotkeys[i] = OBS_INVALID_HOTKEY_ID;
		}
		if (x11_slots[i].pr == pr)
			x11_slots[i].pr = nullptr;
	}
	if (dbus_conn && pr->portal_sub_id) {
		g_dbus_connection_signal_unsubscribe(dbus_conn, pr->portal_sub_id);
		pr->portal_sub_id = 0;
	}
	if (dbus_conn && !pr->portal_session.empty()) {
		g_dbus_connection_call(dbus_conn, "org.freedesktop.portal.Desktop", pr->portal_session.c_str(),
				       "org.freedesktop.portal.Session", "Close", nullptr, nullptr,
				       G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
		pr->portal_session.clear();
	}
	if (dbus_conn && pr->kglobal_sub_id) {
		g_dbus_connection_signal_unsubscribe(dbus_conn, pr->kglobal_sub_id);
		pr->kglobal_sub_id = 0;
	}
	if (dbus_conn) {
		for (const std::string &act : pr->kglobal_actions) {
			GVariantBuilder id_arr;
			g_variant_builder_init(&id_arr, G_VARIANT_TYPE("as"));
			g_variant_builder_add(&id_arr, "s", "forfeit-recorder");
			g_variant_builder_add(&id_arr, "s", act.c_str());
			g_variant_builder_add(&id_arr, "s", "FORFEIT Recorder");
			g_variant_builder_add(&id_arr, "s", act.c_str());
			g_dbus_connection_call(dbus_conn, "org.kde.kglobalaccel", "/kglobalaccel",
					       "org.kde.KGlobalAccel", "unRegister", g_variant_new("(as)", &id_arr),
					       nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
		}
		pr->kglobal_actions.clear();
	}
	pr->hotkey_cb = nullptr;
}

static uint64_t read_self_cpu_ns(long clk_tck)
{
	std::ifstream f("/proc/self/stat");
	std::string line;
	if (std::getline(f, line)) {
		size_t rp = line.rfind(')');
		if (rp != std::string::npos && rp + 2 < line.size()) {
			unsigned long utime = 0, stime = 0;
			if (sscanf(line.c_str() + rp + 2,
				   "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &utime, &stime) == 2)
				return (uint64_t)(utime + stime) * (1000000000ULL / (uint64_t)clk_tck);
		}
	}
	return 0;
}

PlatformStatsState *platform_stats_create()
{
	auto *st = new PlatformStatsState();
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	st->last_mono_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	long tck = sysconf(_SC_CLK_TCK);
	st->clk_tck = tck > 0 ? tck : 100;
	st->last_cpu_ns = read_self_cpu_ns(st->clk_tck);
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
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	uint64_t cpu_ns = read_self_cpu_ns(st->clk_tck);

	double cpu_pct = 0;
	if (st->last_cpu_ns && now_ns > st->last_mono_ns)
		cpu_pct = (double)(cpu_ns - st->last_cpu_ns) / (double)(now_ns - st->last_mono_ns) / st->cores * 100.0;
	st->last_cpu_ns = cpu_ns;
	st->last_mono_ns = now_ns;

	long long mem_mb = 0;
	{
		std::ifstream f("/proc/self/status");
		std::string line;
		while (std::getline(f, line)) {
			if (line.rfind("VmRSS:", 0) == 0) {
				long long kb = std::strtoll(line.c_str() + 6, nullptr, 10);
				mem_mb = kb >> 10;
				break;
			}
		}
	}
	return {cpu_pct, mem_mb};
}
