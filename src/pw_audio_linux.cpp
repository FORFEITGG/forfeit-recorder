// In-process PipeWire audio capture source (per-app and desktop-exclude-PID) for Linux.
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#include "pw_audio_linux.h"

#include <obs.h>
#include <util/base.h>
#include <util/platform.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

std::string lower_ascii(std::string s)
{
	for (char &c : s)
		c = (char)std::tolower((unsigned char)c);
	return s;
}

std::string basename_any(const std::string &path)
{
	size_t pos = path.find_last_of("/\\");
	return pos == std::string::npos ? path : path.substr(pos + 1);
}

bool ends_with_ci(const std::string &s, const std::string &suffix)
{
	if (s.size() < suffix.size())
		return false;
	return lower_ascii(s.substr(s.size() - suffix.size())) == lower_ascii(suffix);
}

int read_ppid(int pid)
{
	std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
	std::string line;
	if (!std::getline(f, line))
		return 0;
	size_t rparen = line.rfind(')');
	if (rparen == std::string::npos || rparen + 2 >= line.size())
		return 0;
	char state = 0;
	int ppid = 0;
	if (sscanf(line.c_str() + rparen + 2, "%c %d", &state, &ppid) == 2)
		return ppid;
	return 0;
}

bool is_pid_or_descendant(int pid, int ancestor)
{
	if (pid <= 0 || ancestor <= 0)
		return false;
	int cur = pid;
	for (int depth = 0; depth < 32 && cur > 1; depth++) {
		if (cur == ancestor)
			return true;
		int ppid = read_ppid(cur);
		if (ppid <= 0 || ppid == cur)
			break;
		cur = ppid;
	}
	return false;
}

} // namespace

std::string resolve_proc_exe_name(int pid)
{
	if (pid <= 0)
		return "";
	// Check /proc/<pid>/cmdline first for Wine/Proton .exe (e.g. "C:\...\League of Legends.exe").
	std::ifstream cmdf("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
	if (cmdf) {
		std::string cmd((std::istreambuf_iterator<char>(cmdf)), std::istreambuf_iterator<char>());
		if (!cmd.empty()) {
			size_t nul = cmd.find('\0');
			std::string arg0 = nul == std::string::npos ? cmd : cmd.substr(0, nul);
			std::string base0 = basename_any(arg0);
			if (ends_with_ci(base0, ".exe"))
				return base0;
			// Proton sometimes launches wine64-preloader <exe> or pressure-vessel: scan args for .exe
			size_t pos = 0;
			while (pos < cmd.size()) {
				size_t end = cmd.find('\0', pos);
				std::string arg = end == std::string::npos ? cmd.substr(pos) : cmd.substr(pos, end - pos);
				std::string base = basename_any(arg);
				if (ends_with_ci(base, ".exe"))
					return base;
				if (end == std::string::npos)
					break;
				pos = end + 1;
			}
		}
	}
	char exe_path[4096];
	std::string link = "/proc/" + std::to_string(pid) + "/exe";
	ssize_t n = readlink(link.c_str(), exe_path, sizeof(exe_path) - 1);
	if (n > 0) {
		exe_path[n] = '\0';
		std::string name = basename_any(exe_path);
		const std::string del = " (deleted)";
		if (ends_with_ci(name, del))
			name.resize(name.size() - del.size());
		return name;
	}
	std::ifstream commf("/proc/" + std::to_string(pid) + "/comm");
	std::string comm;
	if (std::getline(commf, comm))
		return comm;
	return "";
}

namespace {

struct PwClient {
	std::string app;
	std::string binary;
	int pid = 0;
};

struct PwNode {
	uint32_t client_id = 0;
	std::string app;
	std::string binary;
	std::string node_name;
	int pid = 0;
	bool match = false; // matches_app, worked out when the node or its client arrives
};

struct PwPort {
	uint32_t node_id = 0;
	std::string dir;
	std::string channel;
};

struct PwAudioSource {
	obs_source_t *source = nullptr;
	std::string target_app;
	int64_t except_pid = 0;
	int self_pid = 0;

	pw_thread_loop *loop = nullptr;
	pw_context *ctx = nullptr;
	pw_core *core = nullptr;
	pw_registry *reg = nullptr;
	spa_hook reg_hook = {};
	pw_stream *stream = nullptr;
	spa_hook stream_hook = {};
	uint32_t our_node_id = SPA_ID_INVALID;

	std::map<uint32_t, PwClient> clients;
	std::map<uint32_t, PwNode> nodes;
	std::map<uint32_t, PwPort> ports;
	// (src_port_id, dst_port_id) -> proxy
	std::map<std::pair<uint32_t, uint32_t>, pw_proxy *> links;
};

bool matches_app(const PwAudioSource *s, const PwNode &n, const PwClient *c)
{
	std::string app = !n.app.empty() ? n.app : (c ? c->app : "");
	std::string bin = !n.binary.empty() ? n.binary : (c ? c->binary : "");
	int pid = n.pid ? n.pid : (c ? c->pid : 0);

	if (pid == s->self_pid)
		return false;

	if (s->except_pid > 0) {
		if (pid > 0 && is_pid_or_descendant(pid, (int)s->except_pid))
			return false;
		return true;
	}

	if (s->target_app.empty())
		return false;

	std::string needle = lower_ascii(basename_any(s->target_app));
	std::string needle_stem = ends_with_ci(needle, ".exe") ? needle.substr(0, needle.size() - 4) : needle;

	auto check = [&](const std::string &cand) {
		if (cand.empty())
			return false;
		std::string lc = lower_ascii(basename_any(cand));
		if (lc == needle || lc == needle_stem)
			return true;
		if (lc.find(needle) != std::string::npos || (!needle_stem.empty() && lc.find(needle_stem) != std::string::npos))
			return true;
		return false;
	};

	if (check(app) || check(bin) || check(n.node_name))
		return true;
	if (pid > 0) {
		std::string proc_exe = resolve_proc_exe_name(pid);
		if (check(proc_exe))
			return true;
	}
	return false;
}

/** matches_app reads /proc: once per node when it or its client arrives, not on every event. */
void update_matches(PwAudioSource *s, uint32_t client_id)
{
	for (auto &[nid, node] : s->nodes) {
		if (client_id != SPA_ID_INVALID && node.client_id != client_id)
			continue;
		auto cit = s->clients.find(node.client_id);
		node.match = matches_app(s, node, cit == s->clients.end() ? nullptr : &cit->second);
	}
}

void reconcile_links(PwAudioSource *s)
{
	if (s->our_node_id == SPA_ID_INVALID)
		return;

	std::vector<std::pair<uint32_t, std::string>> our_ports;
	for (const auto &[pid, p] : s->ports) {
		if (p.node_id == s->our_node_id && p.dir == "in")
			our_ports.push_back({pid, p.channel});
	}
	if (our_ports.empty())
		return;

	std::set<std::pair<uint32_t, uint32_t>> desired;
	for (const auto &[nid, node] : s->nodes) {
		if (nid == s->our_node_id || !node.match)
			continue;

		std::vector<std::pair<uint32_t, std::string>> src_ports;
		for (const auto &[pid, p] : s->ports) {
			if (p.node_id == nid && p.dir == "out")
				src_ports.push_back({pid, p.channel});
		}
		if (src_ports.empty())
			continue;

		for (size_t i = 0; i < our_ports.size(); i++) {
			uint32_t dport = our_ports[i].first;
			uint32_t sport = src_ports[i % src_ports.size()].first;
			if (!our_ports[i].second.empty()) {
				for (const auto &sp : src_ports) {
					if (sp.second == our_ports[i].second) {
						sport = sp.first;
						break;
					}
				}
			}
			desired.insert({sport, dport});
			auto key = std::make_pair(sport, dport);
			if (s->links.find(key) == s->links.end()) {
				pw_properties *props = pw_properties_new(
					PW_KEY_LINK_OUTPUT_NODE, std::to_string(nid).c_str(),
					PW_KEY_LINK_OUTPUT_PORT, std::to_string(sport).c_str(),
					PW_KEY_LINK_INPUT_NODE, std::to_string(s->our_node_id).c_str(),
					PW_KEY_LINK_INPUT_PORT, std::to_string(dport).c_str(),
					PW_KEY_OBJECT_LINGER, "false",
					nullptr);
				pw_proxy *link = (pw_proxy *)pw_core_create_object(
					s->core, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props->dict, 0);
				pw_properties_free(props);
				if (link)
					s->links[key] = link;
			}
		}
	}

	for (auto it = s->links.begin(); it != s->links.end();) {
		if (desired.find(it->first) == desired.end()) {
			pw_proxy_destroy(it->second);
			it = s->links.erase(it);
		} else {
			++it;
		}
	}
}

void on_stream_state_changed(void *userdata, enum pw_stream_state, enum pw_stream_state state, const char *)
{
	auto *s = static_cast<PwAudioSource *>(userdata);
	if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
		s->our_node_id = pw_stream_get_node_id(s->stream);
		reconcile_links(s);
	}
}

void on_stream_process(void *userdata)
{
	auto *s = static_cast<PwAudioSource *>(userdata);
	pw_buffer *b = pw_stream_dequeue_buffer(s->stream);
	if (!b)
		return;
	spa_buffer *buf = b->buffer;
	if (buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk && buf->datas[0].chunk->size > 0) {
		uint32_t stride = sizeof(float) * 2;
		uint32_t frames = buf->datas[0].chunk->size / stride;
		if (frames > 0) {
			obs_source_audio audio = {};
			audio.data[0] = (const uint8_t *)buf->datas[0].data + buf->datas[0].chunk->offset;
			audio.frames = frames;
			audio.speakers = SPEAKERS_STEREO;
			audio.format = AUDIO_FORMAT_FLOAT;
			audio.samples_per_sec = 48000;
			audio.timestamp = os_gettime_ns();
			obs_source_output_audio(s->source, &audio);
		}
	}
	pw_stream_queue_buffer(s->stream, b);
}

const struct pw_stream_events stream_events = [] {
	struct pw_stream_events ev = {};
	ev.version = PW_VERSION_STREAM_EVENTS;
	ev.state_changed = on_stream_state_changed;
	ev.process = on_stream_process;
	return ev;
}();

void on_registry_global(void *data, uint32_t id, uint32_t, const char *type, uint32_t, const spa_dict *props)
{
	auto *s = static_cast<PwAudioSource *>(data);
	if (!props)
		return;
	if (strcmp(type, PW_TYPE_INTERFACE_Client) == 0) {
		PwClient ci;
		if (const char *v = spa_dict_lookup(props, PW_KEY_APP_NAME))
			ci.app = v;
		if (const char *v = spa_dict_lookup(props, PW_KEY_APP_PROCESS_BINARY))
			ci.binary = v;
		if (const char *v = spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID))
			ci.pid = atoi(v);
		s->clients[id] = ci;
		update_matches(s, id);
		reconcile_links(s);
	} else if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
		const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
		if (mc && strcmp(mc, "Stream/Output/Audio") == 0) {
			PwNode ni;
			if (const char *v = spa_dict_lookup(props, PW_KEY_CLIENT_ID))
				ni.client_id = (uint32_t)atoi(v);
			if (const char *v = spa_dict_lookup(props, PW_KEY_APP_NAME))
				ni.app = v;
			if (const char *v = spa_dict_lookup(props, PW_KEY_APP_PROCESS_BINARY))
				ni.binary = v;
			if (const char *v = spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID))
				ni.pid = atoi(v);
			if (const char *v = spa_dict_lookup(props, PW_KEY_NODE_NAME))
				ni.node_name = v;
			auto cit = s->clients.find(ni.client_id);
			ni.match = matches_app(s, ni, cit == s->clients.end() ? nullptr : &cit->second);
			s->nodes[id] = ni;
			reconcile_links(s);
		}
	} else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
		const char *nid = spa_dict_lookup(props, PW_KEY_NODE_ID);
		const char *dir = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
		if (nid && dir) {
			PwPort pi;
			pi.node_id = (uint32_t)atoi(nid);
			pi.dir = dir;
			if (const char *ch = spa_dict_lookup(props, PW_KEY_AUDIO_CHANNEL))
				pi.channel = ch;
			s->ports[id] = pi;
			reconcile_links(s);
		}
	}
}

void on_registry_global_remove(void *data, uint32_t id)
{
	auto *s = static_cast<PwAudioSource *>(data);
	bool changed = false;
	if (s->clients.erase(id)) {
		update_matches(s, id);
		changed = true;
	}
	if (s->nodes.erase(id))
		changed = true;
	if (s->ports.erase(id))
		changed = true;
	if (changed)
		reconcile_links(s);
}

const struct pw_registry_events registry_events = [] {
	struct pw_registry_events ev = {};
	ev.version = PW_VERSION_REGISTRY_EVENTS;
	ev.global = on_registry_global;
	ev.global_remove = on_registry_global_remove;
	return ev;
}();

const char *pw_audio_get_name(void *)
{
	return "PipeWire Application Audio Capture";
}

void *pw_audio_create(obs_data_t *settings, obs_source_t *source)
{
	static bool pw_inited = false;
	if (!pw_inited) {
		pw_init(nullptr, nullptr);
		pw_inited = true;
	}

	auto *s = new PwAudioSource();
	s->source = source;
	s->target_app = obs_data_get_string(settings, "target_app");
	s->except_pid = obs_data_get_int(settings, "except_pid");
	s->self_pid = (int)getpid();

	s->loop = pw_thread_loop_new("forfeit-pw-audio", nullptr);
	if (!s->loop) {
		delete s;
		return nullptr;
	}
	s->ctx = pw_context_new(pw_thread_loop_get_loop(s->loop), nullptr, 0);
	if (!s->ctx) {
		pw_thread_loop_destroy(s->loop);
		delete s;
		return nullptr;
	}

	pw_thread_loop_lock(s->loop);
	if (pw_thread_loop_start(s->loop) < 0) {
		pw_thread_loop_unlock(s->loop);
		pw_context_destroy(s->ctx);
		pw_thread_loop_destroy(s->loop);
		delete s;
		return nullptr;
	}

	s->core = pw_context_connect(s->ctx, nullptr, 0);
	if (!s->core) {
		pw_thread_loop_unlock(s->loop);
		pw_thread_loop_stop(s->loop);
		pw_context_destroy(s->ctx);
		pw_thread_loop_destroy(s->loop);
		delete s;
		return nullptr;
	}

	s->reg = pw_core_get_registry(s->core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(s->reg, &s->reg_hook, &registry_events, s);

	std::string stream_name = s->except_pid > 0 ? "forfeit-desktop-except" : ("forfeit-app-" + s->target_app);
	pw_properties *sprops = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_MEDIA_ROLE, "DSP",
		PW_KEY_NODE_NAME, stream_name.c_str(),
		PW_KEY_NODE_PASSIVE, "true",
		PW_KEY_NODE_AUTOCONNECT, "false",
		nullptr);
	s->stream = pw_stream_new(s->core, stream_name.c_str(), sprops);
	pw_stream_add_listener(s->stream, &s->stream_hook, &stream_events, s);

	uint8_t buf[1024];
	spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	spa_audio_info_raw info = {};
	info.format = SPA_AUDIO_FORMAT_F32;
	info.rate = 48000;
	info.channels = 2;
	info.position[0] = SPA_AUDIO_CHANNEL_FL;
	info.position[1] = SPA_AUDIO_CHANNEL_FR;
	const spa_pod *params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
	pw_stream_connect(s->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
			  (pw_stream_flags)(PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
			  params, 1);

	pw_thread_loop_unlock(s->loop);
	return s;
}

void pw_audio_destroy(void *data)
{
	auto *s = static_cast<PwAudioSource *>(data);
	if (!s)
		return;
	pw_thread_loop_lock(s->loop);
	for (auto &[key, proxy] : s->links)
		pw_proxy_destroy(proxy);
	s->links.clear();
	if (s->stream)
		pw_stream_destroy(s->stream);
	if (s->reg)
		pw_proxy_destroy((pw_proxy *)s->reg);
	if (s->core)
		pw_core_disconnect(s->core);
	pw_thread_loop_unlock(s->loop);
	pw_thread_loop_stop(s->loop);
	pw_context_destroy(s->ctx);
	pw_thread_loop_destroy(s->loop);
	delete s;
}

} // namespace

void pw_audio_register_source()
{
	static obs_source_info info = {};
	info.id = "forfeit_pw_audio";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = pw_audio_get_name;
	info.create = pw_audio_create;
	info.destroy = pw_audio_destroy;
	obs_register_source(&info);
}
