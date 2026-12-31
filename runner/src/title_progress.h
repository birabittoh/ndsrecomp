// title_progress.h -- a small animation the title shows in the bottom right
// corner of the progress window (progress.h): while a ROM is unpacked or
// converted, and while the Switch build loads.
//
// None of the game's code has run by then, so the title draws it itself, from
// a file of the player's own ROM.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

struct NdsTitleProgressAnimation {
    const char* file;   // on the cartridge, e.g. "data/ani/loading.pac"
    int width, height;  // of its picture, in DS pixels
    // Starts it from the beginning. False: `data` is not the expected file.
    bool (*open)(const uint8_t* data, size_t size);
    void (*step)();  // one DS frame, about 1/59.83 s
    // Into width * height pixels (bytes R, G, B, A), transparent on entry.
    void (*draw)(uint32_t* pixels);
};

// Call from a static initializer, like a setting. `animation` has to stay
// valid; nullptr removes it.
void nds_title_set_progress_animation(
    const NdsTitleProgressAnimation* animation);

// For the progress window, on one thread: the title's animation in real time.
// Does nothing when the title has none or the ROM lacks its file.
class NdsProgressAnimation {
public:
    bool open_rom(const std::vector<uint8_t>& rom);
    bool open_folder(const std::filesystem::path& dir);  // rom_folder.h
    // A ROM file, of which only what this needs is read.
    bool open_file(const std::filesystem::path& path);
    // The picture for now, or nullptr when there is nothing to show.
    const uint32_t* frame();
    int width() const { return animation_ ? animation_->width : 0; }
    int height() const { return animation_ ? animation_->height : 0; }

private:
    bool open(const NdsTitleProgressAnimation* animation, const uint8_t* data,
              size_t size);

    const NdsTitleProgressAnimation* animation_ = nullptr;
    std::vector<uint32_t> pixels_;
    std::chrono::steady_clock::time_point start_;
    int64_t steps_ = -1;
};
