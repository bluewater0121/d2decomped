// SPDX-License-Identifier: GPL-3.0-or-later
// The log file (log.hpp's lines go there too once it's open): apart, so
// only the apps that open one parse <filesystem> for it.
#pragma once

#include <filesystem>

namespace d2d::log {

// `append`: add to the file (a server's log across restarts) instead of
// starting it over.
void open(const std::filesystem::path& path, bool append = false);

// A background writer (a handheld's card: a line written and flushed there stalls the frame for
// milliseconds). Lines gather in memory and a worker appends them to the file every `period_ms`,
// closing it each time so a run that is cut off keeps what was written. An error is written at once.
void background(int period_ms = 1500);
// The end of the run, or before something else reads the file.
void finish();

}  // namespace d2d::log
