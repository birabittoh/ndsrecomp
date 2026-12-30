// update/self_update_switch.cpp -- SelfUpdater::ApplyAndRestart on the Nintendo
// Switch. See update/self_update.h.
//
// The homebrew loader reads a .nro into memory and closes it before starting
// it, so the file can be replaced while the game runs, and the loader starts
// whatever it was told to once the game returns to it.
#include "update/self_update.h"

#include <cstdio>

#include "switch/platform.h"

namespace nds::update {

bool SelfUpdater::ApplyAndRestart(const std::filesystem::path& install_root,
                                  const std::filesystem::path& executable_path) {
    const auto staged = StagedApkPath(install_root);
    if (staged.empty() || executable_path.empty()) return false;
    // Keeps the name the player gave the file. If this fails the old one is
    // back in its place (platform.cpp's rename).
    std::error_code ec;
    std::filesystem::rename(staged, executable_path, ec);
    if (ec) {
        std::fprintf(stderr, "[update] could not replace %s: %s\n",
                     executable_path.string().c_str(), ec.message().c_str());
        return false;
    }
    std::filesystem::remove_all(StagingRoot(install_root), ec);
    nds_switch_start_next(executable_path.string());
    return true;
}

}  // namespace nds::update
