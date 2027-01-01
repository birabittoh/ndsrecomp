// profiler.cpp -- a sampling profiler for the Nintendo Switch build.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.
//
// Off unless NDS_SWITCH_PROFILE=<samples per second> is set ("--env" line in
// args.txt). It pauses each thread in turn for a moment and writes where it
// was, its callers and the CPU time it has used to profile.bin beside the ROM;
// tools/switch_profile.py reads that with the build's nds_runner.
//
// Threads are seen through libnx's threadCreate, which pthreads, SDL and the
// Vulkan driver all end in.
//
// NDS_EMU_THREAD places the emulation thread: "free" (any core, shared with
// the other threads), "core" (core 1, above them) or "ab" (alternates every
// ten seconds, and the profile says which was on).

#include "platform.h"

#include "../frontend.h"
#include "../gpu3d.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <switch.h>

extern "C" {
Result __real_threadCreate(Thread*, ThreadFunc, void*, void*, size_t, int, int);
Result __real_threadClose(Thread*);
}

namespace {

constexpr int kMaxThreads = 48;
constexpr int kInnerFrames = 32;
constexpr int kOuterFrames = 4;

struct Slot {
    Handle handle;
    u32 id;
    u64 stack;
    u64 stack_end;
};
Mutex g_lock;
Slot g_slots[kMaxThreads];
std::atomic<int> g_live{0};  // threads made and not closed
u32 g_next_id = 1;

std::atomic<Handle> g_emu_thread{0};
std::atomic<bool> g_emu_on_core{false};

Thread g_profiler;
bool g_running = false;
std::atomic<bool> g_stop{false};

// profile.bin: a header, then records of {u16 kind, u16 words} and words u32s.
enum : u16 { kRecordSample = 1, kRecordSecond = 2 };
std::vector<u32> g_out;

void put64(u64 value) {
    g_out.push_back(static_cast<u32>(value));
    g_out.push_back(static_cast<u32>(value >> 32));
}

size_t begin_record(u16 kind) {
    g_out.push_back(kind);
    return g_out.size();
}

void end_record(size_t start) {
    g_out[start - 1] |= static_cast<u32>(g_out.size() - start) << 16;
}

u64 g_code, g_code_end;

u32 code_offset(u64 address) {
    return address >= g_code && address < g_code_end
        ? static_cast<u32>(address - g_code) : ~0u;
}

// Everything between the pause and the resume must not allocate or lock: the
// paused thread may hold any lock.
void sample_thread(const Slot& slot, u32 now_ms) {
    static u32 inner[kInnerFrames];
    static u32 outer[kOuterFrames];
    static ThreadContext context;
    int count = 0;
    u64 ticks = 0;
    if (R_FAILED(svcSetThreadActivity(slot.handle, ThreadActivity_Paused)))
        return;
    const bool ok = R_SUCCEEDED(svcGetThreadContext3(&context, slot.handle));
    if (ok) {
        svcGetInfo(&ticks, InfoType_ThreadTickCount, slot.handle,
                   TickCountInfo_Total);
        inner[count++] = code_offset(context.pc.x);
        u64 frame = context.fp;
        // The caller may still be in x30 alone (leaf functions).
        inner[count++] = code_offset(context.lr);
        for (int walked = 0; walked < 1024; ++walked) {
            if ((frame & 7) || frame < slot.stack ||
                frame + 16 > slot.stack_end)
                break;
            const u64* record = reinterpret_cast<const u64*>(frame);
            const u32 address = code_offset(record[1]);
            if (count < kInnerFrames) inner[count] = address;
            else outer[count % kOuterFrames] = address;
            ++count;
            if (record[0] <= frame) break;
            frame = record[0];
        }
    }
    svcSetThreadActivity(slot.handle, ThreadActivity_Runnable);
    if (!ok) return;

    const size_t start = begin_record(kRecordSample);
    g_out.push_back(now_ms);
    g_out.push_back(slot.id);
    put64(ticks);
    for (int i = 0; i < count && i < kInnerFrames; ++i)
        g_out.push_back(inner[i]);
    if (count > kInnerFrames) {
        const int kept = count - kInnerFrames < kOuterFrames
            ? count - kInnerFrames : kOuterFrames;
        for (int i = count - kept; i < count; ++i)
            g_out.push_back(outer[i % kOuterFrames]);
    }
    end_record(start);
}

void sample_second(u32 now_ms) {
    NdsFrontendLiveStats stats{};
    nds_frontend_live_stats(&stats);
    NdsGpu3dProfile gpu3d{};
    nds_gpu3d_profile(&gpu3d);
    const size_t start = begin_record(kRecordSecond);
    g_out.push_back(now_ms);
    g_out.push_back(g_emu_on_core.load() ? 1 : 0);
    put64(stats.freq);
    put64(stats.frames);
    put64(stats.cpu_frames_produced);
    put64(gpu3d.gx_new_images + gpu3d.gx_interp_images);
    put64(stats.emu_ticks);
    put64(stats.present_ticks);
    put64(stats.adaptive_ticks);
    put64(stats.upload_ticks);
    put64(stats.draw_ticks);
    put64(stats.swap_ticks);
    put64(stats.drain_ticks);
    end_record(start);
}

void place_emu_thread(bool on_core) {
    const Handle handle = g_emu_thread.load();
    if (!handle) return;
    // 0x2C is main's priority, above the 0x3B of every pthread.
    Result rc = on_core ? svcSetThreadCoreMask(handle, 1, 1u << 1)
                        : svcSetThreadCoreMask(handle, -1, 0x7);
    if (R_FAILED(rc) && !on_core)
        rc = svcSetThreadCoreMask(handle, 1, 0x7);
    const Result priority =
        svcSetThreadPriority(handle, on_core ? 0x2C : 0x3B);
    if (R_FAILED(rc) || R_FAILED(priority)) {
        std::fprintf(stderr, "[switch] emulation thread not placed: 0x%x 0x%x\n",
                     rc, priority);
        return;
    }
    g_emu_on_core.store(on_core);
}

bool alternate_placement() {
    const char* mode = std::getenv("NDS_EMU_THREAD");
    return mode && std::strcmp(mode, "ab") == 0;
}

void profile_main(void* opaque) {
    const u32 rate = static_cast<u32>(reinterpret_cast<uintptr_t>(opaque));
    const bool alternate = alternate_placement();
    FILE* file = std::fopen("profile.bin", "wb");
    if (!file) return;
    std::setvbuf(file, nullptr, _IONBF, 0);
    g_out.reserve(1u << 20);
    const char magic[8] = {'N', 'X', 'P', 'R', 'O', 'F', '0', '1'};
    std::fwrite(magic, 1, sizeof(magic), file);
    const u64 header[2] = {armGetSystemTickFreq(), rate};
    std::fwrite(header, 1, sizeof(header), file);

    const u64 begin = armGetSystemTick();
    const u64 period = armGetSystemTickFreq() / rate;
    u64 next = begin;
    u32 last_second = 0;
    while (!g_stop.load()) {
        next += period;
        const u64 now = armGetSystemTick();
        if (next > now) svcSleepThread(armTicksToNs(next - now));
        else next = now;  // a slow card write: skip, do not catch up
        const u32 now_ms = static_cast<u32>(
            armTicksToNs(armGetSystemTick() - begin) / 1000000u);
        mutexLock(&g_lock);
        for (const Slot& slot : g_slots)
            if (slot.handle) sample_thread(slot, now_ms);
        mutexUnlock(&g_lock);
        const u32 second = now_ms / 1000u;
        if (second == last_second) continue;
        last_second = second;
        sample_second(now_ms);
        if (alternate) {
            const bool on_core = (second / 10u) % 2u != 0;
            if (on_core != g_emu_on_core.load()) place_emu_thread(on_core);
        }
        if (second % 4u == 0) {
            std::fwrite(g_out.data(), 4, g_out.size(), file);
            std::fflush(file);
            fsdevCommitDevice("sdmc");
            g_out.clear();
        }
    }
    std::fwrite(g_out.data(), 4, g_out.size(), file);
    std::fclose(file);
}

}  // namespace

extern "C" {
Result __wrap_threadCreate(Thread* thread, ThreadFunc entry, void* arg,
                           void* stack, size_t size, int priority, int core) {
    const Result rc =
        __real_threadCreate(thread, entry, arg, stack, size, priority, core);
    if (R_FAILED(rc)) return rc;
    ++g_live;
    mutexLock(&g_lock);
    for (Slot& slot : g_slots) {
        if (slot.handle) continue;
        const u64 base = reinterpret_cast<u64>(thread->stack_mirror);
        slot = {thread->handle, g_next_id++, base, base + thread->stack_sz};
        break;
    }
    mutexUnlock(&g_lock);
    return rc;
}

Result __wrap_threadClose(Thread* thread) {
    mutexLock(&g_lock);
    for (Slot& slot : g_slots)
        if (slot.handle == thread->handle) slot.handle = 0;
    mutexUnlock(&g_lock);
    const Result rc = __real_threadClose(thread);
    if (R_SUCCEEDED(rc)) --g_live;
    return rc;
}
}

int nds_switch_live_threads() { return g_live.load(); }

void nds_switch_place_emulation_thread() {
    g_emu_thread.store(threadGetCurHandle());
    const char* mode = std::getenv("NDS_EMU_THREAD");
    const bool on_core = mode && std::strcmp(mode, "core") == 0;
    if (on_core) place_emu_thread(true);
    std::fprintf(stderr, "[switch] emulation thread: %s\n",
                 mode ? mode : "free");
}

void nds_switch_raise_thread() {
    const Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3A);
    if (R_FAILED(rc)) std::fprintf(stderr, "[switch] thread priority unchanged: %x\n", rc);
}

void nds_switch_start_profiler() {
    const char* value = std::getenv("NDS_SWITCH_PROFILE");
    const long rate = value ? std::strtol(value, nullptr, 10) : 0;
    if (rate <= 0) return;
    MemoryInfo info{};
    u32 page;
    svcQueryMemory(&info, &page, reinterpret_cast<u64>(&profile_main));
    g_code = info.addr;
    g_code_end = info.addr + info.size;
    void* argument =
        reinterpret_cast<void*>(static_cast<uintptr_t>(rate > 1000 ? 1000 : rate));
    // Above everything it samples, and not in its own table.
    Result rc = __real_threadCreate(&g_profiler, profile_main, argument, nullptr,
                                    256 * 1024, 0x2B, 2);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g_profiler);
    g_running = R_SUCCEEDED(rc);
    std::fprintf(stderr, "[switch] profiler: %ld Hz to profile.bin%s\n", rate,
                 R_FAILED(rc) ? " (did not start)" : "");
}

// Nothing may still run when main() returns: the code is unmapped.
void nds_switch_stop_profiler() {
    if (!g_running) return;
    g_stop.store(true);
    threadWaitForExit(&g_profiler);
    __real_threadClose(&g_profiler);
    g_running = false;
}
