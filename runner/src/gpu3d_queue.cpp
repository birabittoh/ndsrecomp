#include "gpu3d_queue.h"

#include <algorithm>
#include <chrono>
#include <cstring>

// The engine's own arithmetic (GPU3D.cpp).
namespace melonDS {
void MatrixLoadIdentity(s32* m);
void MatrixLoad4x4(s32* m, s32* s);
void MatrixLoad4x3(s32* m, s32* s);
void MatrixMult4x4(s32* m, s32* s);
void MatrixMult4x3(s32* m, s32* s);
void MatrixMult3x3(s32* m, s32* s);
void MatrixScale(s32* m, s32* s);
void MatrixTranslate(s32* m, s32* s);
}  // namespace melonDS

namespace {
constexpr uint32_t kSwapBuffers = 0x50u;

constexpr uint32_t kStackError = 1u << 15;
constexpr uint32_t kBoxInView = 1u << 1;

template <class T> void copy(T& to, const T& from) { std::memcpy(&to, &from, sizeof to); }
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
    copy(proj_, g3.ProjMatrix);
    copy(pos_, g3.PosMatrix);
    copy(vec_, g3.VecMatrix);
    copy(proj_stack_, g3.ProjMatrixStack);
    copy(pos_stack_, g3.PosMatrixStack);
    copy(vec_stack_, g3.VecMatrixStack);
    clip_dirty_ = true;
    copy(viewport_, g3.Viewport);
    next_attr_ = g3.PolygonAttr;
    attr_ = g3.CurPolygonAttr;
    copy(params_, g3.ExecParams);
    param_count_ = g3.ExecParamCount;
    packed_ = params_left_ = 0;
    flowing_ = true;
    return true;
}

namespace {
// The commands follow() does something for. Most words are vertices, colours
// and texture coordinates, which change nothing kept here.
constexpr bool followed(uint32_t command) {
    return (command >= 0x10u && command <= 0x1Cu) || command == 0x29u ||
           command == 0x40u || command == 0x60u ||
           (command >= 0x70u && command <= 0x72u);
}
}  // namespace

// GPU3D::ExecuteEntry's collecting of parameters.
inline void NdsGxQueue::entry(uint32_t command, uint32_t value) {
    const uint32_t wanted = melonDS::GPU3D::CommandParamCounts()[command];
    if (!followed(command)) {
        // Only the count: a command can be cut in two by the end of a block.
        if (wanted > 1u && ++param_count_ >= wanted) param_count_ = 0u;
        return;
    }
    if (wanted <= 1u) {
        follow(command, &value);
        return;
    }
    params_[param_count_++] = value;
    if (param_count_ < 2u || param_count_ < wanted) return;
    param_count_ = 0u;
    follow(command, params_);
}

// `change` on the matrix the mode selects; on the vector matrix too in mode 2,
// if the command does that. The texture matrix cannot be read.
template <class Change>
void NdsGxQueue::change_matrix(Change change, bool with_vector) {
    if (matrix_mode_ == 3u) return;
    clip_dirty_ = true;
    if (matrix_mode_ == 0u) {
        change(proj_);
        return;
    }
    change(pos_);
    if (matrix_mode_ == 2u && with_vector) change(vec_);
}

void NdsGxQueue::update_clip() {
    if (!clip_dirty_) return;
    clip_dirty_ = false;
    copy(clip_, proj_);
    melonDS::MatrixMult4x4(clip_, pos_);
}

bool NdsGxQueue::matrix(uint32_t addr, uint32_t* value) {
    if (!flowing_ || (addr & 3u)) return false;
    if (addr - 0x04000640u < 0x40u) {
        update_clip();
        *value = uint32_t(clip_[(addr & 0x3Cu) >> 2]);
        return true;
    }
    if (addr - 0x04000680u >= 0x24u) return false;
    const uint32_t i = (addr - 0x04000680u) >> 2;  // rows of 3, stored as 4
    *value = uint32_t(vec_[i / 3u * 4u + i % 3u]);
    return true;
}

// What a command changes of the state kept here: GPU3D::ExecuteEntry's steps.
void NdsGxQueue::follow(uint32_t command, const uint32_t* params) {
    const uint32_t value = params[0];
    // The helpers only read it.
    int32_t* const m = reinterpret_cast<int32_t*>(const_cast<uint32_t*>(params));
    switch (command) {
    case 0x10:
        if (!melonDS::IsUiMark(value)) matrix_mode_ = value & 3u;
        break;
    case 0x11:
        if (matrix_mode_ == 0u) {
            if (proj_level_ > 0u) status_ |= kStackError;
            copy(proj_stack_, proj_);
            proj_level_ ^= 1u;
        } else if (matrix_mode_ == 3u) {
            if (tex_level_ > 0u) status_ |= kStackError;
            tex_level_ ^= 1u;
        } else {
            if (pos_level_ > 30u) status_ |= kStackError;
            copy(pos_stack_[pos_level_ & 0x1Fu], pos_);
            copy(vec_stack_[pos_level_ & 0x1Fu], vec_);
            pos_level_ = (pos_level_ + 1u) & 0x3Fu;
        }
        break;
    case 0x12:
        if (matrix_mode_ == 0u) {
            if (proj_level_ == 0u) status_ |= kStackError;
            proj_level_ ^= 1u;
            copy(proj_, proj_stack_);
            clip_dirty_ = true;
        } else if (matrix_mode_ == 3u) {
            if (tex_level_ == 0u) status_ |= kStackError;
            tex_level_ ^= 1u;
        } else {
            pos_level_ = (pos_level_ - value) & 0x3Fu;  // value: 6 bits, signed
            if (pos_level_ > 30u) status_ |= kStackError;
            copy(pos_, pos_stack_[pos_level_ & 0x1Fu]);
            copy(vec_, vec_stack_[pos_level_ & 0x1Fu]);
            clip_dirty_ = true;
        }
        break;
    case 0x13:
        if (matrix_mode_ == 0u) {
            copy(proj_stack_, proj_);
        } else if (matrix_mode_ != 3u) {
            if ((value & 0x1Fu) > 30u) status_ |= kStackError;
            copy(pos_stack_[value & 0x1Fu], pos_);
            copy(vec_stack_[value & 0x1Fu], vec_);
        }
        break;
    case 0x14:
        if (matrix_mode_ == 0u) {
            copy(proj_, proj_stack_);
            clip_dirty_ = true;
        } else if (matrix_mode_ != 3u) {
            if ((value & 0x1Fu) > 30u) status_ |= kStackError;
            copy(pos_, pos_stack_[value & 0x1Fu]);
            copy(vec_, vec_stack_[value & 0x1Fu]);
            clip_dirty_ = true;
        }
        break;
    case 0x15: change_matrix([](Matrix& to) { melonDS::MatrixLoadIdentity(to); }, true); break;
    case 0x16: change_matrix([m](Matrix& to) { melonDS::MatrixLoad4x4(to, m); }, true); break;
    case 0x17: change_matrix([m](Matrix& to) { melonDS::MatrixLoad4x3(to, m); }, true); break;
    case 0x18: change_matrix([m](Matrix& to) { melonDS::MatrixMult4x4(to, m); }, true); break;
    case 0x19: change_matrix([m](Matrix& to) { melonDS::MatrixMult4x3(to, m); }, true); break;
    case 0x1A: change_matrix([m](Matrix& to) { melonDS::MatrixMult3x3(to, m); }, true); break;
    case 0x1B: change_matrix([m](Matrix& to) { melonDS::MatrixScale(to, m); }, false); break;
    case 0x1C: change_matrix([m](Matrix& to) { melonDS::MatrixTranslate(to, m); }, true); break;
    case 0x29: next_attr_ = value; break;
    case 0x40: attr_ = next_attr_; break;
    case 0x60:
        viewport_[0] = value & 0xFFu;
        viewport_[1] = (191u - ((value >> 8) & 0xFFu)) & 0xFFu;
        viewport_[2] = (value >> 16) & 0xFFu;
        viewport_[3] = (191u - (value >> 24)) & 0xFFu;
        viewport_[4] = (viewport_[2] - viewport_[0] + 1u) & 0x1FFu;
        viewport_[5] = (viewport_[1] - viewport_[3] + 1u) & 0xFFu;
        break;
    case 0x70:
        update_clip();
        status_ &= ~kBoxInView;
        // The view's size only changes after a sync.
        if (melonDS::GPU3D::BoxInView(clip_, params,
                {attr_, viewport_, g3.GetRenderViewWidth(), g3.GetRenderHeight(),
                 g3.GetGuestWideProjection()}))
            status_ |= kBoxInView;
        break;
    case 0x71: case 0x72:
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
        entry(command, 0u);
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
            entry(packed_ & 0xFFu, value);
            if (--params_left_ == 0u) {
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
    entry(command, value);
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
