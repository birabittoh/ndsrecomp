// One simulation producer, with synchronous borrowing by the main GL owner.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>

// There is deliberately no unbounded command/frame queue. Start accepts exactly
// one frame; Join services its main-thread requests before returning ownership.
// A request may borrow live device state ONLY while its calling producer waits.
class NdsCpuRenderHandoff final {
public:
    using Clock = uint64_t (*)();
    struct Timing {
        uint64_t begin{}, end{}, first_request{}, wait_ticks{};
        uint64_t cycles_begin{}, cycles_end{}, cycles_first_request{};
        uint64_t main_requests{};
    };
    explicit NdsCpuRenderHandoff(Clock clock, std::function<void()> before_request = {});
    ~NdsCpuRenderHandoff();
    NdsCpuRenderHandoff(const NdsCpuRenderHandoff&) = delete;
    NdsCpuRenderHandoff& operator=(const NdsCpuRenderHandoff&) = delete;
    void Start(std::function<void()> frame);
    // `leave_posted`: a posted request nobody waits for stays, to be run by
    // RunPosted once the next frame is on its way.
    void Join(bool leave_posted = false);
    // Main only: runs the posted request, if one is left. Its error is thrown
    // here, or is the running frame's.
    void RunPosted();
    // Main only: waits up to `ms` for a request of the running frame and
    // services it. For the main thread's own waits (audio pacing) while the
    // producer runs, so the producer is never left waiting on a sleep.
    void ServiceFor(uint32_t ms);
    // Main only: whether the running frame has finished (Join would not wait).
    bool FrameDone();
    const Timing& LastTiming() const { return timing; } // only after Join
    void Main(std::function<void()> request);
    // Producer only: has main run `request` while the producer goes on. One
    // at a time: Join runs it before it returns, or RunPosted after it.
    // What it reads, the producer must leave alone until WaitPosted.
    void Post(std::function<void()> request);
    void WaitPosted();
private:
    void Service(std::unique_lock<std::mutex>& lock);
    void AwaitPosted(std::unique_lock<std::mutex>& lock);
    void Produce();
    Clock clock;
    std::function<void()> before_request;
    std::thread::id main_id;
    std::thread producer;
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> frame, request;
    std::exception_ptr frame_error, request_error;
    Timing timing{};
    bool active{}, done{}, stopping{}, request_done{};
    bool posted{};  // `request`, or what main took from it, was posted
    bool wanted{};  // the producer waits for it
    bool Urgent() const { return request && (!posted || wanted); }
};

// Only the CPU producer has this thread-local binding. Main and the existing
// scanline/audio/compiler workers never redirect calls or become CPU owners.
bool nds_cpu_render_on_worker();
void nds_cpu_render_main(std::function<void()> request);
// Post and WaitPosted; off the producer, the request runs at once, and main
// runs one that was left instead of waiting for it.
void nds_cpu_render_post(std::function<void()> request);
void nds_cpu_render_wait_posted();
