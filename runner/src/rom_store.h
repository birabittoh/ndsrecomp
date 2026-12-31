#pragma once

// The ROM the game runs from, kept as one file: opening the thousands an
// unpacked one has takes far longer than reading it.
//
//   <rom_file>            the player's ROM. The build's release runs from it
//   assets/converted.nds  any other release, converted to run as the build's
//   assets/converted.txt  what that was made from, and its SHA-1
//
// A folder an earlier version unpacked into assets/ is taken over once: its
// ROM becomes the file above and the folder goes. One whose files were changed
// stays, marked by a keep.txt, and the game goes on running from it.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

struct NdsRomStore {
    std::filesystem::path rom_file;
    std::filesystem::path assets;
    // Whether to look for an unpacked folder in assets/ at all: not when the
    // player named a ROM file. `folder` is the one the settings name, and then
    // the only one looked at; empty: any that runs.
    bool use_folders = true;
    std::filesystem::path folder;
    std::string expected_sha1;     // the build's release
    std::string prepared_version;  // nds_release_prepare_version()
    // Whether the release with this SHA-1 can be converted.
    std::function<bool(const std::string& sha1)> convertible;
    // Converts the unpacked folder `source` of it into the folder `dest`.
    std::function<bool(const std::string& sha1,
                       const std::filesystem::path& source,
                       const std::filesystem::path& dest, std::string* error)>
        convert;
};

struct NdsStoredRom {
    std::filesystem::path path;  // the file or folder it came from
    std::vector<uint8_t> bytes;
    std::string sha1;
    std::string identity;  // NdsRomFolderInfo::identity
};

enum class NdsRomStoreResult {
    Ready,
    Missing,      // no ROM
    Unreadable,   // rom_file cannot be read
    NotThisGame,  // rom_file is not a ROM this build runs or converts
    NeedsWork,    // call nds_rom_store_prepare with the same `out`
    Failed,
};

// The file, or unpacked folder, to take the loading animation from.
std::filesystem::path nds_rom_store_file(const NdsRomStore& store);

// Another program's folder (`--prepare-content`, player_launch.h).
inline constexpr const char* kNdsContentOwner = ".recomplauncher-content";

// Reads the ROM to run. Writes nothing.
NdsRomStoreResult nds_rom_store_load(const NdsRomStore& store,
                                     NdsStoredRom* out);

// Puts the ROM file `rom` at `dest`, moved there or copied, and returns where
// it is. A file already there is never replaced: the same ROM is used as it is,
// beside another one it becomes "<name>-2.nds" and so on. On an error, `rom`.
std::filesystem::path nds_rom_store_adopt(const NdsRomStore& store,
                                          const std::filesystem::path& rom,
                                          const std::filesystem::path& dest,
                                          bool move);

// The slow step before a load: takes over unpacked folders and converts the
// ROM, then loads it. Other processes doing the same wait for this one.
NdsRomStoreResult nds_rom_store_prepare(const NdsRomStore& store,
                                        NdsStoredRom* out, std::string* error);
