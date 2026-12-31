#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "frontend.h"

// The zero-configuration way to run a title build: start the executable with
// no arguments (or just a .nds path). The title's game.toml is embedded at
// build time (-DNDS_TITLE_CONFIG), so nothing depends on the working
// directory, and everything the player owns lives in one data directory:
//
//   settings.toml   editable; the runtime menu writes changes back to it
//   dq9.nds         the ROM, copied here when the player picks it, unless
//                   paths.rom names another file; and
//   assets/         converted.nds, made from another release's (rom_store.h)
//   saves/          cartridge battery save
//   savestates/     savestate slots
//   bios/           optional home for the BIOS and firmware dumps
//
// Logs are the exception: they always go to logs/ next to the executable
// (<app>_NNN.log from stderr, log_file.h, performance logs and coverage
// manifests).
//
// The directory is named after [game].app_name:
//   Linux    $XDG_DATA_HOME/<app> (~/.local/share/<app>)
//   Windows  Documents\<app>
//   macOS    ~/Library/Application Support/<app>
// A file called portable.txt next to the executable selects the executable's
// own directory instead.
//
// `--instance N` (0..15) also counts as player mode and turns on local
// wireless, so several copies of the game on one machine can play together:
// start one with `--instance 0` and another with `--instance 1`. Instance N
// gets its own guest MAC, and from 1 on its own save (a copy of the main
// one, made on first launch: saves/<app>.instance-N.sav), savestates and
// logs.
//
// `--diagnostics on` keeps player mode too, and writes the performance log
// and the host profile to logs/.
//
// Any other command line keeps its explicit behaviour: scripted and headless
// runs never read settings.toml.

struct NdsPlayerLaunch {
    std::string rom;
    // The image itself, with its SHA-1 and NdsRomFolderInfo::identity; empty
    // when `rom` is an unpacked folder that runs as it is.
    std::vector<uint8_t> rom_bytes;
    std::string rom_sha1, rom_identity;
    std::string bios_dir;
    std::string firmware;
    bool embedded_dumps = false;  // dumps come from the executable
    std::string save;
    std::string savestate_dir;
    std::string log_dir;
    std::string diagnostics;  // the --diagnostics value, empty without it
    // The data directory itself, shared by every instance (the Netplay
    // sign-in key lives here).
    std::string data_dir;
    // Exit status when nds_player_prepare returns false.
    int exit_code = 0;
};

bool nds_player_requested(int argc, char** argv);

// Replaces NdsFirmwareLanguage::System in `options` with the OS language,
// or Preserve when that is not one of the five a DS title reads.
void nds_resolve_system_language(NdsFrontendOptions* options);

// The dumps baked in with -DNDS_EMBED_DUMPS_DIR. False when this build has
// none, in which case the player supplies a folder instead.
bool nds_player_embedded_dumps(std::vector<uint8_t>* arm9_bios,
                               std::vector<uint8_t>* arm7_bios,
                               std::vector<uint8_t>* firmware);

// Load the embedded config and settings.toml into `options`, then find the
// ROM and BIOS, asking the player for whichever is unknown and remembering
// the answer. False means do not boot: the player cancelled, or a dialog
// already reported the error.
bool nds_player_prepare(int argc, char** argv, NdsFrontendOptions* options,
                        NdsPlayerLaunch* out);

// `--prepare-content --source <rom.nds or unpacked folder> --destination
// <folder>`: writes the folder the game runs from (unpacked, its code rebuilt
// for another release with a built-in recipe) to <folder>, with no window,
// for an external launcher, which then starts the game with that folder as
// its argument. Prints `progress <0..1> <text>` lines to stdout and errors
// to stderr. The folder is built beside the destination and swapped in, so
// a failure keeps the previous copy; a destination this command did not
// create is refused. Returns -1 without --prepare-content, else the exit
// code: 0 done, 1 failed, 2 bad arguments.
int nds_prepare_content_command(int argc, char** argv);

// Show a fatal startup error: a player has no terminal to read stderr in.
void nds_player_error(const std::string& message);
