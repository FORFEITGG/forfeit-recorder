// In-process PipeWire audio capture source (per-app and desktop-exclude-PID) for Linux.
//
// Copyright (C) 2026 FORFEIT
// This program is free software; you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version. See LICENSE.

#pragma once

#include <string>

void pw_audio_register_source();
std::string resolve_proc_exe_name(int pid);
