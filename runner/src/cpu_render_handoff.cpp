#include "cpu_render_handoff.h"
#include "host_profile.h"
#include <chrono>
#include <stdexcept>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(__SWITCH__)
#include "switch/platform.h"
#endif

namespace {
thread_local NdsCpuRenderHandoff* owner = nullptr;
thread_local NdsCpuRenderHandoff* main_owner = nullptr;
uint64_t cycles() {
#if defined(_WIN32)
    ULONG64 value = 0;
    QueryThreadCycleTime(GetCurrentThread(), &value);
    return value;
#else
    return 0;
#endif
}
}
bool nds_cpu_render_on_worker() { return owner != nullptr; }
void nds_cpu_render_main(std::function<void()> request) {
    if (owner) owner->Main(std::move(request));
    else request();
}
void nds_cpu_render_post(std::function<void()> request) {
    if (owner) owner->Post(std::move(request));
    else request();
}
void nds_cpu_render_wait_posted() {
    if (owner) owner->WaitPosted();
    else if (main_owner) main_owner->RunPosted();
}

NdsCpuRenderHandoff::NdsCpuRenderHandoff(Clock source, std::function<void()> before)
    : clock(source), before_request(std::move(before)), main_id(std::this_thread::get_id()) {
    if (!clock) throw std::invalid_argument("CPU handoff needs its frontend clock");
    main_owner = this;
    // All synchronization members must exist before the new thread can run.
    producer=std::thread([this] { Produce(); });
}
NdsCpuRenderHandoff::~NdsCpuRenderHandoff() {
    // Drain even after a presentation failure: a producer might be waiting for
    // the main owner, so joining the OS thread before pumping would deadlock.
    try { Join(); } catch (...) {}
    { std::lock_guard lock(mutex); stopping = true; request = nullptr; posted = false; }
    changed.notify_all();
    producer.join();
    if (main_owner == this) main_owner = nullptr;
}
void NdsCpuRenderHandoff::Start(std::function<void()> next) {
    if (!next) throw std::invalid_argument("empty CPU frame");
    if (std::this_thread::get_id() != main_id)
        throw std::logic_error("frame publication is not on the main owner");
    std::lock_guard lock(mutex);
    if (active || stopping) throw std::logic_error("CPU frame already owned");
    frame = std::move(next); frame_error = nullptr; timing = {};
    active = true; done = false;
    changed.notify_all();
}
void NdsCpuRenderHandoff::Join(bool leave_posted) {
    if (std::this_thread::get_id() != main_id)
        throw std::logic_error("CPU frame join is not on the main owner");
    std::unique_lock lock(mutex);
    // A posted request may still wait when the frame is done. One that is to
    // be left is not started before either: it may take longer than the frame.
    const auto due = [&] { return leave_posted ? Urgent() : bool(request); };
    while (active && (!done || due())) {
        changed.wait(lock, [&] { return due() || done; });
        if (due()) Service(lock);
    }
    if (!active) return;
    active = false;
    auto error = frame_error;
    lock.unlock();
    if (error) std::rethrow_exception(error);
}
void NdsCpuRenderHandoff::RunPosted() {
    if (std::this_thread::get_id() != main_id)
        throw std::logic_error("posted request is not on the main owner");
    std::unique_lock lock(mutex);
    if (!request || !posted) return;
    Service(lock);
    if (active || !frame_error) return;
    auto error = frame_error;
    frame_error = nullptr;
    lock.unlock();
    std::rethrow_exception(error);
}
void NdsCpuRenderHandoff::ServiceFor(uint32_t ms) {
    if (std::this_thread::get_id() != main_id)
        throw std::logic_error("CPU frame service is not on the main owner");
    std::unique_lock lock(mutex);
    if (!changed.wait_for(lock, std::chrono::milliseconds(ms),
                          [&] { return Urgent() || stopping; }) ||
        !Urgent())
        return;
    Service(lock);
}
// Lock held, with a request.
void NdsCpuRenderHandoff::Service(std::unique_lock<std::mutex>& lock) {
    auto action = std::move(request);
    request = nullptr;
    lock.unlock();
    std::exception_ptr error;
    try { if (before_request) before_request(); action(); }
    catch (...) { error = std::current_exception(); }
    lock.lock();
    if (posted) {
        posted = wanted = false;
        if (error && !frame_error) frame_error = error;  // Join's to throw
    } else {
        request_error = error; request_done = true;
    }
    changed.notify_all();
}
// Lock held, on the producer.
void NdsCpuRenderHandoff::AwaitPosted(std::unique_lock<std::mutex>& lock) {
    if (!posted) return;
    wanted = true;
    changed.notify_all();
    changed.wait(lock, [&] { return !posted; });
}
void NdsCpuRenderHandoff::Post(std::function<void()> action) {
    std::unique_lock lock(mutex);
    if (!active || (request && !posted)) throw std::logic_error("invalid native borrow");
    AwaitPosted(lock);
    request = std::move(action); posted = true;
    ++timing.main_requests;
    changed.notify_all();
}
void NdsCpuRenderHandoff::WaitPosted() {
    const auto begin = clock();
    std::unique_lock lock(mutex);
    if (!posted) return;
    AwaitPosted(lock);
    timing.wait_ticks += clock() - begin;
}
bool NdsCpuRenderHandoff::FrameDone() {
    std::lock_guard lock(mutex);
    return !active || done;
}
void NdsCpuRenderHandoff::Main(std::function<void()> action) {
    const auto begin = clock();
    std::unique_lock lock(mutex);
    AwaitPosted(lock);
    if (!active || request) throw std::logic_error("invalid native borrow");
    if (!timing.first_request) {
        timing.first_request = begin;
        timing.cycles_first_request = cycles();
    }
    ++timing.main_requests;
    request_error = nullptr; request_done = false; request = std::move(action);
    changed.notify_all();
    changed.wait(lock, [&] { return request_done; });
    timing.wait_ticks += clock() - begin;
    auto error = request_error;
    lock.unlock();
    if (error) std::rethrow_exception(error);
}
void NdsCpuRenderHandoff::Produce() {
    NdsHostProfThreadScope profile(NDS_HOSTPROF_ROLE_EMU);
#if defined(__SWITCH__)
    nds_switch_place_emulation_thread();
#endif
    owner = this;
    std::unique_lock lock(mutex);
    for (;;) {
        changed.wait(lock, [&] { return stopping || bool(frame); });
        if (stopping) break;
        auto action = std::move(frame);
        frame = nullptr;
        lock.unlock();
        timing.begin = clock(); timing.cycles_begin = cycles();
        std::exception_ptr error;
        try { action(); } catch (...) { error = std::current_exception(); }
        timing.cycles_end = cycles(); timing.end = clock();
        lock.lock();
        if (error) frame_error = error;
        done = true;
        changed.notify_all();
        // Start cannot publish another action until Join consumes this slot.
    }
    owner = nullptr;
}
