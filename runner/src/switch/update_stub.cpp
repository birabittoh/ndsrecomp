// update_stub.cpp -- self-updater stand-in for the Nintendo Switch build.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.
//
// The desktop self-updater stages a new release and hands the file swap to a
// detached helper script that relaunches the executable (update/self_update.h).
// Switch homebrew is installed and updated by the launcher (.nro on the SD
// card), there is no fork/exec helper to spawn from newlib, and the online
// release check would drag libcurl in. So the platform reports updates as
// unsupported: Enabled() is false, which makes serve_title_update() keep the
// title menu row at NdsTitleUpdateState::Off and never contact the network.
//
// The declaration surface lives in update/self_update.h so the frontend and
// title_update.cpp compile unchanged.

#include "../update/self_update.h"

#include <algorithm>
#include <cctype>
#include <string_view>

#ifndef NDS_RELEASE_VERSION
#define NDS_RELEASE_VERSION ""
#endif

namespace nds::update {

namespace {

int VersionPart(std::string_view text, size_t& pos) {
    while (pos < text.size() && !std::isdigit(static_cast<unsigned char>(text[pos])))
        ++pos;
    int value = 0;
    while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
        value = value * 10 + (text[pos] - '0');
        ++pos;
    }
    return value;
}

}  // namespace

Config BuildConfig() {
    Config config;
    config.repo.clear();
    config.asset_format.clear();
    config.current_version = NDS_RELEASE_VERSION;
    return config;
}

std::string HostPlatformId() { return "switch-arm64"; }

int CompareVersionStrings(std::string_view have, std::string_view want) {
    size_t havePos = 0, wantPos = 0;
    for (int i = 0; i < 4; ++i) {
        const int a = VersionPart(have, havePos);
        const int b = VersionPart(want, wantPos);
        if (a != b) return a < b ? -1 : 1;
    }
    return 0;
}

SelfUpdater::~SelfUpdater() {
    if (check_thread_.joinable()) check_thread_.join();
    if (install_thread_.joinable()) install_thread_.join();
}

bool SelfUpdater::SupportsSelfUpdate() { return false; }

bool SelfUpdater::Enabled() const { return false; }

void SelfUpdater::CheckAsync() {
    state_.store(CheckState::kFailed, std::memory_order_release);
}

std::optional<UpdateInfo> SelfUpdater::Available() const {
    std::lock_guard<std::mutex> lock(info_mutex_);
    return available_;
}

void SelfUpdater::InstallAsync(const UpdateInfo&,
                               const std::filesystem::path&) {}

InstallResult SelfUpdater::InstallSnapshot() const {
    std::lock_guard<std::mutex> lock(install_mutex_);
    return install_result_;
}

std::filesystem::path SelfUpdater::ExecutablePath() { return {}; }

std::filesystem::path SelfUpdater::InstallRoot() { return {}; }

std::filesystem::path SelfUpdater::EnclosingAppBundle(
    const std::filesystem::path&) {
    return {};
}

std::filesystem::path SelfUpdater::StagingRoot(
    const std::filesystem::path& install_root) {
    return install_root / ".staging";
}

bool SelfUpdater::HasPendingSelfUpdate(const std::filesystem::path&,
                                       const std::string&) {
    return false;
}

std::filesystem::path SelfUpdater::StagedApkPath(
    const std::filesystem::path&) {
    return {};
}

std::string SelfUpdater::StagedApkVersion(const std::filesystem::path&) {
    return {};
}

bool SelfUpdater::ApplyAndRestart(const std::filesystem::path&,
                                  const std::filesystem::path&) {
    return false;
}

bool SelfUpdater::RestartsItself() { return true; }

std::string SelfUpdater::ExpandAssetFormat(const std::string& format,
                                           const std::string& tag) {
    std::string out = format;
    const auto replace_all = [&](const std::string& key,
                                 const std::string& value) {
        size_t at = 0;
        while ((at = out.find(key, at)) != std::string::npos) {
            out.replace(at, key.size(), value);
            at += value.size();
        }
    };
    replace_all("{tag}", tag);
    replace_all("{platform}", HostPlatformId());
    return out;
}

}  // namespace nds::update
