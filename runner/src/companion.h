// companion.h -- the companion app (recomp-companion's rcomp client): a web
// app on the player's phone that shows their progress and where they are,
// fed by the game. Built only with NDS_COMPANION.
//
// The runner owns the client: it starts it with [companion] from the game
// config (server_url, game_id), adds a "Companion app" Action row to the
// runtime settings (pair, then unpair) and, while a pairing waits, draws its
// link as a QR code over the game for a phone to scan. A title reports what
// it knows by calling rcomp_* itself (rcomp/rcomp.h is on its include path):
// every setter only copies into memory under a short lock, so it may be
// called from the title thread; the network runs on rcomp's own threads.
//
// Nothing is sent until the player pairs. The token lives in
// <data dir>/companion/companion.json.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "runtime_menu_item.h"

struct NdsCompanionConfig {
    std::string server_url;   // https://..., or http:// for a local server
    std::string game_id;      // the server's id for the title
    std::string game_version;
    std::string data_dir;     // where companion/ goes
    // Keep the cartridge save on the server (the pack's cloud_save): off for
    // an --instance N > 0, which plays a save of its own.
    bool cloud_save = true;
};

// Main thread. Logs and does nothing without a server URL or a game id.
void nds_companion_start(const NdsCompanionConfig& config);
void nds_companion_stop();
bool nds_companion_available();

// The runtime settings' row ("companion.account"), like the netplay rows.
void nds_companion_menu_append_items(std::vector<NdsMenuItem>* items);
bool nds_companion_menu_owns(const NdsMenuItem* item);
int nds_companion_menu_run_action(const NdsMenuItem* item);
int nds_companion_menu_is_enabled(const NdsMenuItem* item);
// Once per host frame: follows the pairing, rewrites the row's label and
// runs the title's tick.
void nds_companion_menu_tick();

// A screenshot of the main view as the window shows it, at its size there
// (screenshot.h): the game (the 3D and the 2D behind it)
// and, as a separate layer, everything drawn over it: the 2D in front of the
// 3D, the second screen's inset, a title's fixed-size UI and the host's own
// overlay. Without the GPU presenter, both native screens.
// Taken on a following host frame: Print Screen and the left stick's press
// (which also save a file), or a title on an event of its own (kind
// RCOMP_SHOT_AUTO with a trigger id). The app's own requests are served the
// same way. Any thread.
void nds_companion_screenshot(int kind, const char* trigger,
                              const char* caption);

// The title's sampler, run once per host frame on the frontend thread while
// the client runs (paired or not): it reads guest memory, like the presence
// query (title_presence.h), and calls the rcomp_* setters, throttling itself.
// Call from a static initializer; nullptr removes it.
using NdsCompanionTick = void (*)();
void nds_companion_set_tick(NdsCompanionTick tick);

// Cloud save (rcomp_save_*): the runner reports the cartridge save file to
// the client when it is loaded and each time it is written
// (nds_title_save_observe calls nds_companion_save_observe). When the server
// has another save, and the title's gate says nothing would be lost, the player
// is asked (close_prompt.h) which one to play: the server's is installed
// (writing the file and resetting the console, as an imported save), or this
// one is kept. Asked once a run for each of the server's saves; the
// "companion.cloud" row installs it too, and is the only way without a gate.
// The title says when the game loads the save into play, which makes this
// device the one playing it.
void nds_companion_save_observe(const uint8_t* image, size_t size);
using NdsCompanionSaveGate = bool (*)();
void nds_companion_set_save_gate(NdsCompanionSaveGate gate);  // static init
// The question in the title's language: fills in `prompt`'s lines, confirm (load
// the server's save) and cancel (keep this one). English without one.
struct NdsClosePrompt;
struct NdsCompanionOtherSave {
    std::string device;      // who made the server's; empty when it was restored
    int64_t cloud_at = 0;    // when each was written, Unix seconds, 0 unknown
    int64_t local_at = 0;
    bool has_local = false;  // there is a save here
    bool older = false;      // the server's is the older one
};
using NdsCompanionSavePrompter = void (*)(const NdsCompanionOtherSave& save,
                                          NdsClosePrompt* prompt);
void nds_companion_set_save_prompter(NdsCompanionSavePrompter prompter);  // static init
void nds_companion_save_in_play();  // any thread

// The QR code over one screen, in its DS pixels: filled rectangles like the
// close prompt's. Empty while no pairing waits.
struct NdsCompanionRect {
    int x = 0, y = 0, w = 0, h = 0;
    uint32_t argb = 0;
};
bool nds_companion_qr_drawing();
void nds_companion_qr_rects(int width, int height,
                            std::vector<NdsCompanionRect>* out);
// Takes the code off the screen (the page that shows the pairing row was
// left). The pairing goes on; the code is not shown again by itself.
void nds_companion_qr_hide();
