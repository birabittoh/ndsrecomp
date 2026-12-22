// title_save.h -- importing and exporting the cartridge save from a title's
// own menus.
//
// A title hook asks for an import or an export; the frontend shows the
// file dialog on its next frame and does the work:
//   - export writes the cartridge save image to the picked file;
//   - import reads the picked file, turns it into a save image with the
//     title's converter (a raw image of the right size is taken as is
//     without one), installs it as the cartridge save, writes it to the
//     save file and resets the console, so the game boots with it.
// The result is shown as a notice on the screen.
//
// Like a title menu request (title_menu.h), this is host state a hook only
// sends: the guest sees the new save after the reset, as after a launch.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Turns a picked file's bytes into a cartridge save image of exactly the
// save's size. False and *error (shown to the player) refuse the file.
using NdsTitleSaveConvert = bool (*)(const std::vector<uint8_t>& file,
                                     std::vector<uint8_t>* image,
                                     std::string* error);

// For the title thread. A request made while one is pending is dropped.
void nds_title_save_import(NdsTitleSaveConvert convert);
void nds_title_save_export();

// For the frontend.
enum class NdsTitleSaveAction { Import, Export };
struct NdsTitleSaveRequest {
    NdsTitleSaveAction action = NdsTitleSaveAction::Export;
    NdsTitleSaveConvert convert = nullptr;
};
// The pending request, if any; it stays pending until
// nds_title_save_finish().
bool nds_title_save_take_request(NdsTitleSaveRequest* request);
void nds_title_save_finish();

// A console reset asked for by a title hook (e.g. a "turn the power off"
// screen that should go back to the title): the frontend runs the
// power-on reset on its next frame, as after an import. For the title
// thread; a request made while one is pending is merged into it.
void nds_title_request_reset();
// For the frontend: whether a reset was asked for since the last call.
bool nds_title_take_reset_request();

// Data a title or a mod keeps with the save past the cartridge's own bytes
// (save_blocks.h): blocks by name, of any size and number, in the battery
// file after the save's image. The game sees none of it. What `get` and `set`
// work on is the running game's (savestates carry it, a reset empties it):
// `store` puts it in the save, called as the game builds its own, and `load`
// takes it back, called as the game loads one. Names start with their owner
// ("dq9.bestiary"). For the title thread.
bool nds_title_save_block_get(const std::string& name,
                              std::vector<uint8_t>* data);
// No data takes the block out.
void nds_title_save_block_set(const std::string& name,
                              const std::vector<uint8_t>& data);
void nds_title_save_blocks_store();
void nds_title_save_blocks_load();
// Empties the running game's, as a new game begins.
void nds_title_save_blocks_clear();

// A title can watch the cartridge save as the player has it: the observer is
// handed the whole image, the blocks above after it, once it is loaded at start and each time a save is
// written to disk (after the game's burst of writes settles). It runs on the
// thread that loads or writes the file, never the title thread, and must
// only copy what it needs. Call from a static initializer; nullptr removes
// it.
using NdsTitleSaveObserver = void (*)(const uint8_t* image, size_t size);
void nds_title_set_save_observer(NdsTitleSaveObserver observer);
// For the runner.
void nds_title_save_observe(const uint8_t* image, size_t size);
