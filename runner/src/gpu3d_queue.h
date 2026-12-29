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

#include "GPU.h"  // and GPU3D.h, which some disks take for the gpu3d.h here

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

    // GXSTAT written whole (32 bits): it takes its turn like a command. False
    // when nothing flows and the caller can write it itself.
    bool write_status(uint32_t value);

    void sync() { if (flowing_) finish(); }

    // GXSTAT, when nothing queued can have changed it.
    bool status(uint32_t* value) const {
        if (!flowing_ || status_changed_) return false;
        *value = status_ | (pos_level_ & 0x1Fu) << 8 | proj_level_ << 13;
        return true;
    }
    // The clip and vector matrix registers (0x04000640 to 0x040006A3), as the
    // queued commands leave them.
    bool matrix(uint32_t addr, uint32_t* value);
    // GXSTAT's FIFO interrupt mode (bits 30-31).
    uint32_t irq_mode() const { return status_ >> 30; }

    struct Stats { uint64_t queued, inline_run, syncs; };
    Stats stats() const { return {queued_, inline_, syncs_}; }

private:
    struct Entry { uint32_t command, value; };
    static constexpr uint32_t kWord = 0x100u;    // a FIFO word
    static constexpr uint32_t kStatus = 0x101u;  // a write to GXSTAT
    static constexpr uint32_t kSize = 1u << 14;
    // Waking the worker costs the emulation thread two system calls.
    static constexpr uint32_t kWake = 256;
    static constexpr uint32_t kTurn = 64;
    static constexpr uint32_t kBatch = 16;

    bool begin();
    void push(uint32_t command, uint32_t value);
    void make_room();
    void publish();
    void publish_some() { if (write_ - published_ >= kBatch) publish(); }
    void entry(uint32_t command, uint32_t value);
    void follow(uint32_t command, const uint32_t* params);
    template <class Change> void change_matrix(Change change, bool with_vector);
    void update_clip();
    void next_commands(const uint8_t* params);
    void finish();
    uint32_t run(uint32_t most);  // lock held
    void worker();

    melonDS::GPU3D& g3;
    std::unique_ptr<std::array<Entry, kSize>> ring;
    // Emulation thread.
    bool flowing_ = false, status_changed_ = false;
    uint32_t write_ = 0, published_ = 0, read_seen_ = 0;
    // The FIFO word being taken: its commands not yet run, and how many
    // parameters the first of them still wants.
    uint32_t packed_ = 0, params_left_ = 0;
    // GXSTAT as the queued commands leave it, without the stack levels.
    uint32_t status_ = 0, matrix_mode_ = 0;
    uint32_t pos_level_ = 0, proj_level_ = 0, tex_level_ = 0;
    // The engine's matrices, viewport and polygon attributes, as the queued
    // commands leave them: what a matrix read or a box test needs.
    using Matrix = int32_t[16];
    Matrix proj_{}, pos_{}, vec_{}, clip_{}, proj_stack_{};
    Matrix pos_stack_[32]{}, vec_stack_[32]{};
    bool clip_dirty_ = false;
    uint32_t viewport_[6]{};
    uint32_t next_attr_ = 0, attr_ = 0;
    uint32_t params_[32]{}, param_count_ = 0;  // of a command not complete yet
    uint64_t queued_ = 0, inline_ = 0, syncs_ = 0;
    // Shared.
    std::atomic<uint32_t> written{0}, read{0};
    std::mutex lock;  // the engine and `read`, while commands run
    std::thread thread;
    std::mutex wake_lock;
    std::condition_variable wake;
    std::atomic<bool> asleep{false}, stop{false};
};
