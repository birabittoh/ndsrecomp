// Runs the 3D engine's commands on a thread of its own.
//
// With instant geometry (nds_gpu3d_set_instant_geometry) the engine is idle
// between commands as far as the guest can tell, so when they really run only
// matters to whoever looks at the engine. The emulation thread queues them;
// sync() runs what is left on the caller, so nobody waits for a thread to wake
// up, at most for the worker's current turn.
//
// Everything here but the worker belongs to the emulation thread. While
// flowing() is true the engine belongs to the worker: sync() first.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

#include "GPU3D.h"

// After commands ran at no cost in guest time: the engine owes none and is
// idle, unless a SwapBuffers holds it until VBlank.
void nds_gx_settle_timing(melonDS::GPU3D& g3);

class NdsGxQueue {
public:
    explicit NdsGxQueue(melonDS::GPU3D& engine) : g3(engine) {}
    ~NdsGxQueue() { set_threaded(false); }

    void set_threaded(bool enabled);
    bool threaded() const { return thread.joinable(); }
    bool flowing() const { return flowing_; }

    // Commands for an idle engine (the caller checks, when not flowing), in
    // GXFIFO words; returns how many were taken. It stops in front of a word
    // with a SwapBuffers, synced: the caller sends that one itself.
    uint32_t words(const uint8_t* data, uint32_t count);
    // One write to a command's own port. False (and synced) as above.
    bool port(uint32_t command, uint32_t value);

    void sync() { if (flowing_) finish(); }

    // GXSTAT, when nothing queued can have changed it.
    bool status(uint32_t* value) const {
        if (!flowing_ || status_changed_) return false;
        *value = status_;
        return true;
    }
    // GXSTAT's FIFO interrupt mode (bits 30-31), fixed while flowing.
    uint32_t irq_mode() const { return status_ >> 30; }

    struct Stats { uint64_t queued, inline_run, syncs; };
    Stats stats() const { return {queued_, inline_, syncs_}; }

private:
    struct Entry { uint32_t command, value; };  // command 0x100: a FIFO word
    static constexpr uint32_t kWord = 0x100u;
    static constexpr uint32_t kSize = 1u << 14;
    static constexpr uint32_t kWake = 48;
    static constexpr uint32_t kTurn = 64;

    bool begin();
    void push(uint32_t command, uint32_t value);
    void publish();
    void finish();
    uint32_t run(uint32_t most);  // lock held
    void worker();

    melonDS::GPU3D& g3;
    std::unique_ptr<std::array<Entry, kSize>> ring;
    // Emulation thread.
    bool flowing_ = false, status_changed_ = false;
    uint32_t status_ = 0, params_left_ = 0, write_ = 0;
    uint64_t queued_ = 0, inline_ = 0, syncs_ = 0;
    // Shared.
    std::atomic<uint32_t> written{0}, read{0};
    std::mutex lock;  // the engine and `read`, while commands run
    std::thread thread;
    std::mutex wake_lock;
    std::condition_variable wake;
    std::atomic<bool> asleep{false}, stop{false};
};
