#include "gpu3d_queue.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace {
constexpr uint32_t kSwapBuffers = 0x50u;

// What GXSTAT shows beside the FIFO: the matrix stacks and the tests.
bool changes_status(uint32_t command) {
    return (command >= 0x11u && command <= 0x14u) ||
           (command >= 0x70u && command <= 0x72u);
}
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
    status_ = g3.Read32(0x04000600u);
    status_changed_ = false;
    params_left_ = 0;
    flowing_ = true;
    return true;
}

void NdsGxQueue::push(uint32_t command, uint32_t value) {
    if (write_ - read.load(std::memory_order_acquire) >= kSize) {
        // Full: make room here rather than wait.
        publish();
        std::lock_guard<std::mutex> hold(lock);
        inline_ += run(kSize);
    }
    (*ring)[write_ % kSize] = {command, value};
    ++write_;
    ++queued_;
}

void NdsGxQueue::publish() {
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
            --params_left_;
        } else {
            uint32_t left = 0;
            for (uint32_t packed = value; packed; packed >>= 8u) {
                const uint32_t command = packed & 0xFFu;
                if (command == kSwapBuffers) {
                    publish();
                    sync();
                    return i;
                }
                left += params[command];
                status_changed_ |= changes_status(command);
            }
            params_left_ = left;
        }
        push(kWord, value);
    }
    publish();
    return count;
}

bool NdsGxQueue::port(uint32_t command, uint32_t value) {
    if (command == kSwapBuffers) {
        sync();
        return false;
    }
    if (!begin()) return false;
    status_changed_ |= changes_status(command);
    push(command, value);
    publish();
    return true;
}

void NdsGxQueue::finish() {
    written.store(write_, std::memory_order_release);
    {
        std::lock_guard<std::mutex> hold(lock);
        inline_ += run(kSize);
        nds_gx_settle_timing(g3);
    }
    flowing_ = false;
    ++syncs_;
}

uint32_t NdsGxQueue::run(uint32_t most) {
    uint32_t at = read.load(std::memory_order_relaxed);
    const uint32_t end = written.load(std::memory_order_acquire);
    const uint32_t total = std::min(end - at, most);
    for (uint32_t left = total; left != 0u;) {
        const Entry& first = (*ring)[at % kSize];
        if (first.command != kWord) {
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
