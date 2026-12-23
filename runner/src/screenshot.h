// screenshot.h -- screenshots of the window: one capture for everyone who
// wants it (the player's own files, the companion app).
//
// The player's (Print Screen, the left stick's press) are PNG files, lossless
// and at the size the window shows the game: <time>.png as the window shows it
// and, when a UI is drawn over the game, <time>_game.png without it and
// <time>_ui.png with it alone, transparent around it. They go in the directory
// below or, on Android, where an app's own folders are closed to file
// managers, in the device's gallery (Pictures/<app>), which the activity's
// saveScreenshot(String name, byte[] png) writes; it needs no permission.
//
// Frontend thread only.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct NdsScreenshot {
    std::vector<uint8_t> game;  // RGBA8, top-down, opaque
    std::vector<uint8_t> ui;    // drawn over it, straight alpha; empty = none
    unsigned width = 0, height = 0;
    bool native = false;  // both DS screens stacked, not the window's view
};

// Hands over a following frame: the HD presenter's split capture
// (nds_compute_host_request_capture) or, when it does not answer, both
// native screens. Requests made while one waits share its frame.
using NdsScreenshotReady =
    std::function<void(const std::shared_ptr<const NdsScreenshot>&)>;
void nds_screenshot_capture(NdsScreenshotReady ready);

// Where the player's files go; made when the first one is saved. Unused on
// Android.
void nds_screenshot_set_directory(const std::filesystem::path& directory);
// Saves a following frame as one file or three, written on another thread.
void nds_screenshot_save();

// Once per host frame, after everything that may ask for a capture. Returns
// the notice to show when a file could not be saved, else "": never while a
// capture waits, so that it is not in the picture.
std::string nds_screenshot_tick();

// The camera's flash, a white border over the game once the player's shot has
// its frame (so never in a picture): its opacity now, 0 (none) to 255.
unsigned nds_screenshot_flash();
// Waits for the files still being written.
void nds_screenshot_finish();
