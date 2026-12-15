#pragma once

#include <cstddef>

namespace AutoExec
{
// Points Shared::autoexecute_folder at the folder beside the workspace folder
// and creates it on disk if needed. Safe to call more than once.
void Initialize();

// Queues every .txt/.lua/.luau file in the autoexec folder for execution, in
// filename order. Intended to run once the executor has initialized for a new
// game. Returns the number of scripts queued.
std::size_t RunForCurrentGame();
} // namespace AutoExec
