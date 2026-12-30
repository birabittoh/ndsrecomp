#include "title_progress.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iterator>

#include "io.h"

namespace {
// Constant-initialized, so a title's static initializer may set it first.
std::atomic<const NdsTitleProgressAnimation*> g_animation{nullptr};
}  // namespace

void nds_title_set_progress_animation(
        const NdsTitleProgressAnimation* animation) {
    g_animation.store(animation, std::memory_order_release);
}

bool NdsProgressAnimation::open(const NdsTitleProgressAnimation* animation,
                                const uint8_t* data, size_t size) {
    if (!animation->open(data, size)) return false;
    animation_ = animation;
    pixels_.assign(size_t(animation->width) * animation->height, 0);
    steps_ = -1;
    return true;
}

bool NdsProgressAnimation::open_rom(const std::vector<uint8_t>& rom) {
    const auto* animation = g_animation.load(std::memory_order_acquire);
    const uint8_t* data = nullptr;
    uint32_t size = 0;
    return animation && nds_rom_file(rom, animation->file, &data, &size) &&
           open(animation, data, size);
}

bool NdsProgressAnimation::open_folder(const std::filesystem::path& dir) {
    const auto* animation = g_animation.load(std::memory_order_acquire);
    if (!animation) return false;
    std::ifstream in(dir / "data" / animation->file, std::ios::binary);
    if (!in) return false;
    const std::vector<char> data(std::istreambuf_iterator<char>(in), {});
    return open(animation, reinterpret_cast<const uint8_t*>(data.data()),
                data.size());
}

const uint32_t* NdsProgressAnimation::frame() {
    if (!animation_) return nullptr;
    const auto now = std::chrono::steady_clock::now();
    if (steps_ < 0) {
        start_ = now;
        steps_ = 0;
    }
    // The DS's frame: 560190 cycles of its 33.513982 MHz clock.
    const int64_t due = std::chrono::duration_cast<std::chrono::microseconds>(
                            now - start_).count() * 33513982 /
                        (560190 * int64_t{1000000});
    if (due - steps_ > 60) {  // the window was held up: go on from here
        start_ = now;
        steps_ = 0;
    } else {
        for (; steps_ < due; ++steps_) animation_->step();
    }
    std::fill(pixels_.begin(), pixels_.end(), 0u);
    animation_->draw(pixels_.data());
    return pixels_.data();
}
