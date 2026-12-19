#pragma once

// ScummVM on the esp-cpp emulators: what a cart needs to run one game. The
// engine runs in its own task between scummvm_start() and its end (the game
// quits, or scummvm_stop()).

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

/// ScummVM's one-time set-up (its OSystem, plugins, settings, singletons);
/// done by the first scummvm_start() too. Early, its allocations stay out of
/// the way of the big blocks the board's games want.
void scummvm_prepare();
/// A block of the board's for the games' arena (what a game allocates while
/// it runs, given back whole when it ends), instead of one from the heap;
/// null: the heap's. Before scummvm_start().
void scummvm_set_arena(void *block, size_t size);
/// Detect the game in `game_dir` and start it; false if it can't start
bool scummvm_start(const std::string &game_dir);
/// True until the engine has finished
bool scummvm_running();
/// Why the engine stopped (empty: it quit normally)
std::string scummvm_status();
/// Park the engine (its sound stops) for the cart's pause menu
void scummvm_pause();
void scummvm_resume();
/// Save / load a state to / from `path` while parked (the game decides
/// whether it can save now)
bool scummvm_save(const std::string &path, int slot);
bool scummvm_load(const std::string &path, int slot);
/// Quit the game and wait for the engine to finish
void scummvm_stop();
/// scummvm_stop(), then everything scummvm_prepare() made freed: for a
/// build that goes away with its game (an emulator-SDK core file)
void scummvm_shutdown();
/// The game screen as RGB565 for screenshots (in the board's frame_buffer1;
/// a screen bigger than that, Myst's 544x332, in a buffer of the backend's
/// until the game ends). While the game is parked.
std::span<uint8_t> scummvm_video_buffer();
std::pair<int, int> scummvm_video_size();

/// Allocation tracking (SCUMMVM_ESP32_TRACK_ALLOCS builds; no-ops otherwise):
/// a new game run, and a report of what the current run left allocated
void scummvm_alloc_new_generation();
void scummvm_alloc_report(const char *path);
