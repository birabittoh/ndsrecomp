#include "battery_save.h"
#include "save_blocks.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {
int g_failures = 0;
void expect(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    ++g_failures;
}
}  // namespace

int main() {
    using Result = NdsSaveBlocksResult;
    NdsSaveBlocks out;
    expect(nds_save_blocks_encode({}).empty(), "no blocks, no bytes");
    expect(nds_save_blocks_decode(nullptr, 0, &out) == Result::None, "nothing");
    const std::vector<uint8_t> footer(122, 0x7Cu);  // an emulator's own
    expect(nds_save_blocks_decode(footer.data(), footer.size(), &out) == Result::None,
           "another footer");

    NdsSaveBlocks blocks;
    blocks["title.words"] = {1, 2, 3};
    blocks["mod.empty"] = {};
    blocks["mod.big"] = std::vector<uint8_t>(300000, 0x5Au);  // past the chip's size
    const std::vector<uint8_t> bytes = nds_save_blocks_encode(blocks);
    expect(nds_save_blocks_decode(bytes.data(), bytes.size(), &out) == Result::Loaded &&
               out == blocks, "round trip");
    std::vector<uint8_t> trailing = bytes;
    trailing.insert(trailing.end(), footer.begin(), footer.end());
    expect(nds_save_blocks_decode(trailing.data(), trailing.size(), &out) ==
               Result::Loaded && out == blocks, "bytes after are ignored");

    std::vector<uint8_t> bad = bytes;
    bad[bad.size() / 2] ^= 1u;
    expect(nds_save_blocks_decode(bad.data(), bad.size(), &out) == Result::Damaged &&
               out.empty(), "a flipped bit");
    const std::vector<uint8_t> small = nds_save_blocks_encode({{"a", {1, 2}}});
    for (size_t n = 8; n < small.size(); ++n)
        expect(nds_save_blocks_decode(small.data(), n, &out) == Result::Damaged,
               "cut short");
    bad = small;
    bad[8] = 2;
    expect(nds_save_blocks_decode(bad.data(), bad.size(), &out) == Result::Damaged,
           "a newer version");

    // The battery file: the chip's image, then the blocks.
    namespace fs = std::filesystem;
    const fs::path file = fs::temp_directory_path() /
        ("nds-save-blocks-test-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".sav");
    const std::vector<uint8_t> image(64, 0x11u);
    std::vector<uint8_t> whole = image;
    whole.insert(whole.end(), small.begin(), small.end());
    std::vector<uint8_t> read(64), tail;
    std::string error;
    nds_battery_save_write_atomic(file.string(), whole.data(), whole.size(), &error);
    expect(nds_battery_save_load_blocks(file.string(), read.data(), read.size(), &tail,
                                        &error) == NdsBatterySaveLoadResult::Loaded &&
               read == image && tail == small, "file with blocks");
    nds_battery_save_write_atomic(file.string(), image.data(), image.size(), &error);
    expect(nds_battery_save_load_blocks(file.string(), read.data(), read.size(), &tail,
                                        &error) == NdsBatterySaveLoadResult::Loaded &&
               read == image && tail.empty(), "plain file");
    whole = image;
    whole.insert(whole.end(), footer.begin(), footer.end());
    nds_battery_save_write_atomic(file.string(), whole.data(), whole.size(), &error);
    expect(nds_battery_save_load_blocks(file.string(), read.data(), read.size(), &tail,
                                        &error) == NdsBatterySaveLoadResult::InvalidSize,
           "a longer file without blocks");
    fs::remove(file);
    return g_failures ? 1 : 0;
}
