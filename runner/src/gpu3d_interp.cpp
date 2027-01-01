#include "gpu3d_interp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu3d_gxstream.h"
#if defined(__SWITCH__)
#include "switch/platform.h"
#endif

using melonDS::GPU3D;
using melonDS::Polygon;

namespace {

// Past this many DS frames apart, the game was not animating between them.
constexpr uint64_t kMaxImageGap = 4;
// Images per NDS_GX_CMD_TRACE file: about a minute of play at 30.
constexpr uint32_t kMaxTraceImages = 1800;
// With NDS_GX_CMD_TRACE_RING, the most images written around marks.
constexpr uint32_t kMaxMarkedTraceImages = 20000;

// Mark key presses not yet seen by the emulation thread.
std::atomic<uint32_t> g_mark_requests{0};

using Clock = std::chrono::steady_clock;
double ms_between(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

enum class Kind : uint8_t {
    None,
    Halfway,  // between `a` and `b`
    Again,    // `a`, exactly
};

// The image to make for one VBlank. One at a time: it is collected, or
// dropped, before the next is started.
struct Job {
    Kind kind = Kind::None;
    uint32_t serial = 0;
    const NdsGxStream* a = nullptr;
    const NdsGxStream* b = nullptr;
    bool done = false;
    // Written by whoever makes it, read once done.
    bool shown = false;
    NdsGxLerpStats lerp;
    Clock::time_point started, finished;
};

struct InterpState {
    NdsGxRecorder recorder;
    // Swapped by pointer: a job may be reading the last two images.
    std::unique_ptr<NdsGxStream> last = std::make_unique<NdsGxStream>();
    std::unique_ptr<NdsGxStream> incoming = std::make_unique<NdsGxStream>();
    NdsGxStream halfway;
    std::unique_ptr<NdsGxReplayer> replayer;
    melonDS::NDS* nds = nullptr;  // set while smoothing
    bool early = false;           // `job` was started at the swap

    std::mutex mutex;  // job, expected, list, totals
    std::condition_variable changed;
    Job job;
    uint32_t jobs = 0;
    bool expected = false;  // a VBlank shows `job`; the drawing collects it
    std::vector<Polygon*> list;
    NdsGxInterpStats made;  // not yet reported
    NdsGxInterpTiming timing;
    Clock::time_point vblank_at;
    std::thread worker;
    bool stop = false;

    ~InterpState() { set_threaded(false); }
    void set_threaded(bool enabled);

    std::vector<Polygon*> real = std::vector<Polygon*>(melonDS::kMaxPolygons);
    size_t real_count = 0;
    bool last_valid = false;
    bool showing_blend = false;
    uint64_t vblank = 0;
    uint64_t last_vblank = 0;
    FILE* trace = nullptr;
    uint32_t traced = 0;
    // NDS_GX_CMD_TRACE_RING=<n>: keep the last n images in memory and write
    // them, and the n/4 after, only when the mark key is pressed.
    uint32_t ring_size = 0;
    std::deque<std::vector<uint8_t>> ring;
    uint32_t write_after = 0;  // images still to write since the last mark
    uint32_t marks_seen = 0;
};

InterpState& state() {
    static InterpState instance;
    return instance;
}

// Makes the job's image. Nothing else touches the replayer, `halfway` or the
// two streams meanwhile.
void make(InterpState& s, Job& job) {
    if (job.kind == Kind::Again) {
        job.shown = s.replayer->run(*job.a);
    } else {
        job.shown = nds_gx_lerp_streams(*job.a, *job.b, 0.5f, &s.halfway, &job.lerp) &&
                    s.replayer->run(s.halfway);
    }
    job.shown = job.shown && s.replayer->count() > 0;
    job.finished = Clock::now();
}

void InterpState::set_threaded(bool enabled) {
    if (enabled == worker.joinable()) return;
    if (!enabled) {
        {
            std::lock_guard<std::mutex> hold(mutex);
            stop = true;
        }
        changed.notify_all();
        worker.join();  // after the job it has
        return;
    }
    stop = false;
    worker = std::thread([this] {
#if defined(__SWITCH__)
        nds_switch_raise_thread();
#endif
        std::unique_lock<std::mutex> hold(mutex);
        for (;;) {
            const auto due = [this] { return job.kind != Kind::None && !job.done; };
            changed.wait(hold, [&] { return stop || due(); });
            if (!due()) return;
            Job mine = job;
            hold.unlock();
            make(*this, mine);
            hold.lock();
            mine.done = true;
            job = mine;
            changed.notify_all();
        }
    });
}

// Lock held. Waits for the job, if there is one, and forgets it: its list goes
// to `list` when a VBlank expects it. Both threads may ask for the same one.
void collect(InterpState& s, std::unique_lock<std::mutex>& hold) {
    if (s.job.kind == Kind::None) return;
    const auto asked = Clock::now();
    const uint32_t serial = s.job.serial;
    s.changed.wait(hold, [&] { return s.job.done || s.job.serial != serial; });
    if (s.job.serial != serial) return;
    Job& job = s.job;
    if (s.expected) {
        if (job.shown)
            s.list.assign(s.replayer->polygons(), s.replayer->polygons() + s.replayer->count());
        if (job.kind == Kind::Halfway) {
            s.made.units += job.lerp.moving_units;
            s.made.blended_units += job.lerp.blended_units;
            if (job.shown) ++s.made.images;
            else ++s.made.skipped;
        }
        ++s.timing.images;
        s.timing.work_ms += ms_between(job.started, job.finished);
        s.timing.lead_ms += std::max(0.0, ms_between(job.started, s.vblank_at));
        s.timing.wait_ms += ms_between(asked, Clock::now());
    }
    s.job = Job{};
    s.expected = false;
    s.changed.notify_all();
}

void settle(InterpState& s) {
    std::unique_lock<std::mutex> hold(s.mutex);
    collect(s, hold);
}

void start(InterpState& s, Kind kind, const NdsGxStream* a, const NdsGxStream* b) {
    settle(s);
    if (!s.replayer) s.replayer = std::make_unique<NdsGxReplayer>(*s.nds);
    Job job;
    job.kind = kind;
    job.a = a;
    job.b = b;
    job.started = Clock::now();
    if (!s.worker.joinable()) {
        make(s, job);
        job.done = true;
    }
    {
        std::lock_guard<std::mutex> hold(s.mutex);
        job.serial = ++s.jobs;
        s.job = job;
    }
    s.changed.notify_all();
}

// What an image shown `gap` DS frames after the last one needs.
Kind kind_for(uint64_t gap) {
    // The game drew it one DS frame after the last: there is no free frame to
    // fill, so the last image is shown again, exactly, keeping 3D one frame
    // late as after a blend. A game at 60 that misses a frame then holds the
    // newer image, and the image after that comes two frames apart and gets
    // the halfway image, so a slip shows as smooth motion instead of a
    // repeated frame.
    if (gap == 1) return Kind::Again;
    return gap <= kMaxImageGap ? Kind::Halfway : Kind::None;
}

// The game sent its SWAP_BUFFERS: most likely the next VBlank shows the image.
void swap_sent(void* context) {
    InterpState& s = *static_cast<InterpState*>(context);
    if (!s.nds || !s.last_valid || !s.worker.joinable()) return;
    const Kind kind = kind_for(s.vblank + 1 - s.last_vblank);
    if (kind == Kind::None) return;
    start(s, kind, s.last.get(), &s.recorder.recording());
    s.early = true;
}

// Puts a list made for an accelerated renderer in GPU3D's place.
void show_in_render_list(InterpState& s, GPU3D& gpu3d) {
    if (s.list.empty()) return;
    s.real_count = gpu3d.RenderNumPolygons;
    std::copy_n(gpu3d.RenderPolygonRAM.begin(), s.real_count, s.real.begin());
    std::copy(s.list.begin(), s.list.end(), gpu3d.RenderPolygonRAM.begin());
    gpu3d.RenderNumPolygons = static_cast<uint32_t>(s.list.size());
    gpu3d.RenderFrameIdentical = false;
    ++gpu3d.RenderListSerial;
    s.list.clear();
    s.showing_blend = true;
}

// The image on show is the real one; a job nobody expects is not waited for.
void forget_list(InterpState& s) {
    std::unique_lock<std::mutex> hold(s.mutex);
    if (s.expected) collect(s, hold);
    s.list.clear();
}

}  // namespace

void nds_gx_interp_show_real(GPU3D& gpu3d) {
    InterpState& s = state();
    forget_list(s);
    if (!s.showing_blend) return;
    std::copy_n(s.real.begin(), s.real_count, gpu3d.RenderPolygonRAM.begin());
    gpu3d.RenderNumPolygons = static_cast<uint32_t>(s.real_count);
    gpu3d.RenderFrameIdentical = false;
    ++gpu3d.RenderListSerial;
    s.showing_blend = false;
}

bool nds_gx_interp_presented(Polygon* const** list, uint32_t* count) {
    InterpState& s = state();
    std::unique_lock<std::mutex> hold(s.mutex);
    if (s.expected) collect(s, hold);
    if (s.list.empty()) return false;
    *list = s.list.data();
    *count = static_cast<uint32_t>(s.list.size());
    return true;
}

void nds_gx_interp_set_threaded(bool enabled) { state().set_threaded(enabled); }

NdsGxInterpTiming nds_gx_interp_take_timing() {
    InterpState& s = state();
    std::lock_guard<std::mutex> hold(s.mutex);
    NdsGxInterpTiming t = s.timing;
    s.timing = {};
    if (t.images) {
        t.work_ms /= t.images;
        t.lead_ms /= t.images;
        t.wait_ms /= t.images;
    }
    return t;
}

void nds_gx_interp_reset() {
    InterpState& s = state();
    settle(s);
    forget_list(s);
    s.early = false;
    s.last_valid = false;
    s.showing_blend = false;
    s.recorder.invalidate();
}

void nds_gx_interp_set_trace(FILE* file) {
    InterpState& s = state();
    s.trace = file;
    if (const char* ring = std::getenv("NDS_GX_CMD_TRACE_RING"))
        s.ring_size = static_cast<uint32_t>(std::strtoul(ring, nullptr, 10));
    if (file && s.ring_size)
        std::fprintf(stderr,
                     "[gx] command trace keeps the last %u images; press M to save "
                     "them when something looks wrong\n",
                     s.ring_size);
}

void nds_gx_interp_mark() {
    g_mark_requests.fetch_add(1, std::memory_order_relaxed);
}

namespace {

// Writes a traced image now (no ring), or keeps it for the next mark.
void trace_image(InterpState& s, std::vector<uint8_t>&& bytes) {
    if (!s.ring_size) {
        std::fwrite(bytes.data(), 1, bytes.size(), s.trace);
        if (++s.traced == kMaxTraceImages) std::fprintf(stderr, "[gx] command trace full\n");
        std::fflush(s.trace);
        return;
    }
    if (s.write_after > 0) {
        std::fwrite(bytes.data(), 1, bytes.size(), s.trace);
        ++s.traced;
        if (--s.write_after == 0) {
            std::fflush(s.trace);
            std::fprintf(stderr, "[gx] mark %u saved (%u images in the trace)\n",
                         s.marks_seen, s.traced);
        }
        return;
    }
    s.ring.push_back(std::move(bytes));
    while (s.ring.size() > s.ring_size) s.ring.pop_front();
}

void trace_marks(InterpState& s) {
    const uint32_t requests = g_mark_requests.exchange(0, std::memory_order_relaxed);
    if (!requests || !s.trace) return;
    for (uint32_t i = 0; i < requests; ++i) {
        ++s.marks_seen;
        std::fprintf(stderr, "[gx] mark %u at vblank %llu\n", s.marks_seen,
                     static_cast<unsigned long long>(s.vblank));
        // The ring first, so the mark sits right after the image on screen.
        for (const std::vector<uint8_t>& bytes : s.ring) {
            std::fwrite(bytes.data(), 1, bytes.size(), s.trace);
            ++s.traced;
        }
        s.ring.clear();
        nds_gx_trace_mark(s.trace, static_cast<uint32_t>(s.vblank), s.marks_seen);
    }
    std::fflush(s.trace);
    if (s.ring_size) s.write_after = std::max<uint32_t>(30, s.ring_size / 4);
}

}  // namespace

void nds_gx_interp_after_vblank(GPU3D& gpu3d, melonDS::NDS& nds, bool active,
                                NdsGxInterpTarget target, bool flushed,
                                bool swap, bool new_image,
                                NdsGxInterpStats* stats) {
    InterpState& s = state();
    ++s.vblank;
    trace_marks(s);
    const bool tracing =
        s.trace && s.traced < (s.ring_size ? kMaxMarkedTraceImages : kMaxTraceImages);
    const bool early = s.early;
    s.early = false;
    // GPU3D::VBlank has just rebuilt the render list from the bank, or the list
    // is empty (rendering off) and the real one's bank is the game's again.
    if (flushed) s.showing_blend = false;
    if (!active && !tracing) {
        settle(s);
        s.nds = nullptr;
        nds_gx_interp_show_real(gpu3d);
        if (s.recorder.attached()) s.recorder.detach(gpu3d);
        s.last_valid = false;
        return;
    }
    s.nds = active ? &nds : nullptr;
    if (!s.recorder.attached()) {
        s.recorder.attach(gpu3d);
        s.recorder.on_complete(swap_sent, &s);
    }
    // Whatever is being made then is not for this VBlank, and the recorder is
    // about to take over a stream it may be reading.
    if (flushed && !early) settle(s);
    const bool finished = s.recorder.after_vblank(gpu3d, flushed, &s.incoming);
    if (!swap) {
        if (flushed) settle(s);
        nds_gx_interp_show_real(gpu3d);
        // An image drawn with rendering off was never shown.
        if (flushed) s.last_valid = false;
        else s.early = early;  // not consumed yet
        return;
    }
    forget_list(s);
    if (!finished || gpu3d.RenderNumPolygons == 0) {
        settle(s);
        s.last_valid = false;
        return;
    }
    if (!new_image) {
        settle(s);
        return;
    }
    if (tracing) {
        std::vector<uint8_t> bytes;
        nds_gx_trace_image(&bytes, static_cast<uint32_t>(s.vblank), *s.incoming, gpu3d);
        trace_image(s, std::move(bytes));
    }

    const Kind kind =
        active && s.last_valid ? kind_for(s.vblank - s.last_vblank) : Kind::None;
    // Started at the swap, as what this VBlank turned out to need?
    bool started = false;
    if (early) {
        std::lock_guard<std::mutex> hold(s.mutex);
        started = s.job.kind == kind;
    }
    if (!started) {
        settle(s);
        if (kind != Kind::None) start(s, kind, s.last.get(), s.incoming.get());
    }
    if (kind != Kind::None) {
        std::unique_lock<std::mutex> hold(s.mutex);
        s.expected = true;
        s.vblank_at = Clock::now();
        if (target == NdsGxInterpTarget::RenderList) {
            collect(s, hold);
            show_in_render_list(s, gpu3d);
        }
    }
    std::swap(s.last, s.incoming);
    s.last_valid = true;
    s.last_vblank = s.vblank;
    if (stats) {
        std::lock_guard<std::mutex> hold(s.mutex);
        *stats = s.made;
        s.made = {};
    }
}
