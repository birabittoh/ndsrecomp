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

bool NdsProgressAnimation::open_file(const std::filesystem::path& path) {
    const auto* animation = g_animation.load(std::memory_order_acquire);
    std::error_code ec;
    const uint64_t image = std::filesystem::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (!animation || ec || !in) return false;
    const auto read = [&](uint64_t at, size_t size, std::vector<uint8_t>* to) {
        to->resize(size);
        in.seekg(static_cast<std::streamoff>(at));
        return bool(in.read(reinterpret_cast<char*>(to->data()),
                            static_cast<std::streamsize>(size)));
    };
    const auto u32 = [](const std::vector<uint8_t>& d, size_t at) {
        return uint64_t{d[at]} | uint64_t{d[at + 1]} << 8 |
               uint64_t{d[at + 2]} << 16 | uint64_t{d[at + 3]} << 24;
    };
    // The ROM up to the end of its file tables, which come before its files.
    std::vector<uint8_t> head;
    if (!read(0, 0x200, &head)) return false;
    const uint64_t tables = std::max(u32(head, 0x40) + u32(head, 0x44),
                                     u32(head, 0x48) + u32(head, 0x4C));
    if (tables < 0x200 || tables > 16u * 1024u * 1024u ||
        !read(0, static_cast<size_t>(tables), &head))
        return false;
    uint32_t offset = 0, size = 0;
    std::vector<uint8_t> data;
    return nds_rom_file_place(head, image, animation->file, &offset, &size) &&
           read(offset, size, &data) && open(animation, data.data(), size);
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
