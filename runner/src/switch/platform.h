// platform.h -- what the Nintendo Switch build adds around the runner.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.

#pragma once

#include <cstdint>
#include <functional>
#include <string>

class NdsProgressAnimation;

// Settings, saves, logs and the unpacked ROM. No "sdmc:" device prefix:
// std::filesystem would not take that for an absolute path, and the card is
// the default device.
inline constexpr const char* kNdsSwitchDataDir = "/switch/DQ9Recompiled";

// The runner's main(), renamed by main.cpp and called from platform.cpp on a
// thread with a stack deep enough for it.
int nds_switch_runner_main(int argc, char** argv);

// Shows `message` as text until the player presses +. Only before the game's
// window exists.
void nds_switch_show_error(const std::string& message);

// Runs `work` on a thread of its own under a screen with its progress
// (progress.h) and, in the corner, the title's animation (title_progress.h).
// Only before the game's window exists.
bool nds_switch_run_with_progress(const std::string& title,
                                  const std::string& note,
                                  NdsProgressAnimation* animation,
                                  const std::function<bool()>& work);

// Whether the console asked the game to close (HOME menu, "Close"). It then has
// a few seconds to do so by itself: no prompt.
bool nds_switch_exit_requested();

// Whether a USB keyboard is connected (or was used since the start). SDL's
// Switch port says yes even without one.
bool nds_switch_keyboard_present();

// This program's .nro, as an absolute path without "sdmc:"; empty when it is
// not a file on the card.
const std::string& nds_switch_nro_path();

// Has the homebrew loader start the .nro at `path` once this program returns to
// it, in place of the Homebrew Menu.
void nds_switch_start_next(const std::string& path);

// The file's SHA-256 in lowercase hex, empty when it cannot be read.
std::string nds_switch_file_sha256(const std::string& path);

// The screen in pixels: 1280x720 in the hands, 1920x1080 docked.
void nds_switch_screen_size(int* width, int* height);

// profiler.cpp: NDS_SWITCH_PROFILE and NDS_EMU_THREAD. The placement is for the
// emulation thread to call on itself.
void nds_switch_start_profiler();
void nds_switch_stop_profiler();
void nds_switch_place_emulation_thread();
// Puts the calling thread before the other pthreads, for short work that the
// drawing waits for.
void nds_switch_raise_thread();
// Threads made and not closed yet, the profiler and the main one left out.
int nds_switch_live_threads();
