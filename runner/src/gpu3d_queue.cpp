#include "gpu3d_queue.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace {
constexpr uint32_t kSwapBuffers = 0x50u;

constexpr uint32_t kStackError = 1u << 15;
}  // namespace

void nds_gx_settle_timing(melonDS::GPU3D& g3) {
    // Held for VBlank, the engine must still owe cycles: they are what moves
    // the ARM9's clock while a full FIFO stalls it.
    g3.CycleCount = g3.FlushRequest ? std::max(g3.CycleCount, 64) : 0;
    g3.VertexPipeline = 0;
    g3.NormalPipeline = 0;
    g3.PolygonPipeline = 0;
    g3.VertexSlotCounter = 0;
    g3.VertexSlotsFree = 1;
    if (g3.FlushRequest) return;
    // Matrix stack, test and engine busy.
    g3.GXStat &= ~((1u << 27) | (1u << 14) | 1u);
}

void NdsGxQueue::set_threaded(bool enabled) {
    if (enabled == thread.joinable()) return;
    if (enabled) {
        if (!ring) ring = std::make_unique<std::array<Entry, kSize>>();
        stop.store(false);
        thread = std::thread([this] { worker(); });
        return;
    }
    sync();
    {
        std::lock_guard<std::mutex> hold(wake_lock);
        stop.store(true);
    }
    wake.notify_all();
    thread.join();
}

bool NdsGxQueue::begin() {
    if (flowing_) return true;
    // Between FIFO words of one command the engine itself keeps count.
    if (!thread.joinable() || g3.NumCommands != 0u) return false;
    nds_gx_settle_timing(g3);
    status_ = g3.Read32(0x04000600u) & ~0x3F00u;
    status_changed_ = false;
    matrix_mode_ = g3.MatrixMode;
    pos_level_ = uint32_t(g3.PosMatrixStackPointer);
    proj_level_ = uint32_t(g3.ProjMatrixStackPointer);
    tex_level_ = uint32_t(g3.TexMatrixStackPointer);
    packed_ = params_left_ = 0;
    flowing_ = true;
    return true;
}

// What GXSTAT shows of the matrix stacks: GPU3D::ExecuteCommand's own steps.
void NdsGxQueue::follow(uint32_t command, uint32_t value) {
    switch (command) {
    case 0x10: matrix_mode_ = value & 3u; break;
    case 0x11:
        if (matrix_mode_ == 0u) {
            if (proj_level_ > 0u) status_ |= kStackError;
            proj_level_ ^= 1u;
        } else if (matrix_mode_ == 3u) {
            if (tex_level_ > 0u) status_ |= kStackError;
            tex_level_ ^= 1u;
        } else {
            if (pos_level_ > 30u) status_ |= kStackError;
            pos_level_ = (pos_level_ + 1u) & 0x3Fu;
        }
        break;
    case 0x12:
        if (matrix_mode_ == 0u) {
            if (proj_level_ == 0u) status_ |= kStackError;
            proj_level_ ^= 1u;
        } else if (matrix_mode_ == 3u) {
            if (tex_level_ == 0u) status_ |= kStackError;
            tex_level_ ^= 1u;
        } else {
            pos_level_ = (pos_level_ - value) & 0x3Fu;  // value: 6 bits, signed
            if (pos_level_ > 30u) status_ |= kStackError;
        }
        break;
    case 0x13: case 0x14:
        if (matrix_mode_ - 1u < 2u && (value & 0x1Fu) > 30u) status_ |= kStackError;
        break;
    case 0x70: case 0x71: case 0x72:
        status_changed_ = true;  // the result has to be worked out
        break;
    }
}

// Follows the commands of packed_ up to the first that wants a parameter.
void NdsGxQueue::next_commands(const uint8_t* params) {
    for (; packed_ != 0u; packed_ >>= 8u) {
        const uint32_t command = packed_ & 0xFFu;
        params_left_ = params[command];
        if (params_left_ != 0u) return;
        follow(command, 0u);
    }
}

void NdsGxQueue::make_room() {
    read_seen_ = read.load(std::memory_order_acquire);
    if (write_ - read_seen_ < kSize) return;
    // Full: run some here rather than wait.
    publish();
    std::lock_guard<std::mutex> hold(lock);
    inline_ += run(kSize);
    read_seen_ = read.load(std::memory_order_relaxed);
}

void NdsGxQueue::push(uint32_t command, uint32_t value) {
    if (write_ - read_seen_ >= kSize) make_room();
    (*ring)[write_ % kSize] = {command, value};
    ++write_;
    ++queued_;
}

void NdsGxQueue::publish() {
    published_ = write_;
    written.store(write_, std::memory_order_release);
    if (write_ - read.load(std::memory_order_acquire) >= kWake &&
        asleep.load()) {
        { std::lock_guard<std::mutex> hold(wake_lock); }
        wake.notify_one();
    }
}

uint32_t NdsGxQueue::words(const uint8_t* data, uint32_t count) {
    if (!begin()) return 0u;
    const uint8_t* const params = melonDS::GPU3D::CommandParamCounts();
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t value;
        std::memcpy(&value, data + i * 4u, sizeof value);
        if (params_left_ != 0u) {
            if (--params_left_ == 0u) {
                // The commands followed have one parameter at most.
                follow(packed_ & 0xFFu, value);
                packed_ >>= 8u;
                next_commands(params);
            }
        } else {
            for (uint32_t packed = value; packed; packed >>= 8u) {
                if ((packed & 0xFFu) == kSwapBuffers) {
                    sync();
                    return i;
                }
            }
            packed_ = value;
            next_commands(params);
        }
        push(kWord, value);
    }
    publish_some();
    return count;
}

bool NdsGxQueue::port(uint32_t command, uint32_t value) {
    if (command == kSwapBuffers) {
        sync();
        return false;
    }
    if (!begin()) return false;
    follow(command, value);
    push(command, value);
    publish_some();
    return true;
}

bool NdsGxQueue::write_status(uint32_t value) {
    if (!flowing_) return false;
    if (value & kStackError) {
        status_ &= ~kStackError;
        proj_level_ = tex_level_ = 0u;
    }
    status_ = (status_ & 0x3FFFFFFFu) | (value & 0xC0000000u);
    push(kStatus, value);
    publish_some();
    return true;
}

void NdsGxQueue::finish() {
    published_ = write_;
    written.store(write_, std::memory_order_release);
    {
        std::lock_guard<std::mutex> hold(lock);
        inline_ += run(kSize);
        nds_gx_settle_timing(g3);
    }
    read_seen_ = write_;
    flowing_ = false;
    ++syncs_;
}

uint32_t NdsGxQueue::run(uint32_t most) {
    uint32_t at = read.load(std::memory_order_relaxed);
    const uint32_t end = written.load(std::memory_order_acquire);
    const uint32_t total = std::min(end - at, most);
    for (uint32_t left = total; left != 0u;) {
        const Entry& first = (*ring)[at % kSize];
        if (first.command == kStatus) {
            // GPU3D::Write32's, without the interrupt: that is the emulation
            // thread's to raise.
            if (first.value & kStackError) {
                g3.GXStat &= ~kStackError;
                g3.ProjMatrixStackPointer = 0;
                g3.TexMatrixStackPointer = 0;
            }
            g3.GXStat = (g3.GXStat & 0x3FFFFFFFu) | (first.value & 0xC0000000u);
            ++at;
            --left;
        } else if (first.command != kWord) {
            g3.RunQueuedCommand(first.command, first.value);
            ++at;
            --left;
        } else {
            uint32_t words[kTurn];
            uint32_t n = 0;
            while (n < left && n < kTurn) {
                const Entry& e = (*ring)[(at + n) % kSize];
                if (e.command != kWord) break;
                words[n++] = e.value;
            }
            g3.RunQueuedWords(reinterpret_cast<const uint8_t*>(words), n);
            at += n;
            left -= n;
        }
    }
    read.store(at, std::memory_order_release);
    return total;
}

void NdsGxQueue::worker() {
    const auto due = [this] {
        return written.load(std::memory_order_acquire) -
               read.load(std::memory_order_acquire);
    };
    while (!stop.load()) {
        if (due() != 0u) {
            std::lock_guard<std::mutex> hold(lock);
            run(kTurn);
            continue;
        }
        std::unique_lock<std::mutex> hold(wake_lock);
        asleep.store(true);
        // Bounded: a wake-up missed costs a moment, never the commands.
        wake.wait_for(hold, std::chrono::milliseconds(2),
                      [&] { return stop.load() || due() >= kWake; });
        asleep.store(false);
    }
}
