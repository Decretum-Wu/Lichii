// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace Nx2Sampler {

// EDEN_NX2_SAMPLE=<thread names>: a sampling profiler for named host threads (Windows only).
// Names are comma separated; a name ending in '*' matches by prefix (CPUCore_*). From
// EDEN_NX2_SAMPLE_START seconds (default 60) for EDEN_NX2_SAMPLE_SECONDS (default 30), each
// thread is paused about 1000 times a second and its call stack recorded; the counts per
// function (where the thread is, and everything on its stack) go to EDEN_NX2_SAMPLE_OUT
// (default nx2_samples.txt).
void StartFromEnvironment();

/// Samples the named threads for `seconds` now (blocking), writes the report to `out` (and
/// the folded stacks to `out`.folded) and returns the report.
std::string Sample(const char* names, double seconds, const std::string& out);

/// Pauses every named host thread `samples` times, `interval_ms` apart, and returns each one's
/// distinct call stacks with how many samples showed them, a frame per line as module+offset
/// (for llvm-symbolizer with the build's symbols) and its symbol when one is loaded. For a hang:
/// a thread blocked in host code shows the same stack in every sample. Empty off Windows.
std::string StackSnapshot(unsigned samples, unsigned interval_ms);

} // namespace Nx2Sampler
