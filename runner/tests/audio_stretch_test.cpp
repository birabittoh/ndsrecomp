// The game is paced by how fast the device plays the audio queue, so a grain
// the stretcher repeats is time the game loses. Simulates the frontend's
// pacing loop and checks that repeats are counted, and that raising the
// target on them (as the frontend does) brings the full frame rate back.
#include "audio_stretch.h"

#include <cstdio>
#include <vector>

namespace {
constexpr double kRate = 33513982 / 1024;
constexpr double kFrameSamples = 2130.0 * 263.0 / 1024.0;

struct Result { double fps; uint64_t slowed; uint32_t floor; };

Result run(uint32_t pull, double work_seconds, bool adapt) {
    NdsAudioStretchQueue queue;
    std::vector<int16_t> in(4096), out(pull * 2u);
    uint32_t noise = 1;
    for (int16_t& v : in) {
        noise = noise * 1664525u + 1013904223u;
        v = static_cast<int16_t>(noise >> 22);
    }
    const std::vector<int16_t> prebuffer(4096 * 2);
    queue.push(prebuffer.data(), 4096);
    double now = 0.0, next_pull = 0.0, carry = 0.0, start = 0.0;
    uint32_t floor = 2048;
    uint64_t frames = 0, seen = 0, slowed_start = 0;
    const auto advance = [&](double to) {
        for (bool gap; next_pull <= to; next_pull += pull / kRate)
            queue.render(out.data(), pull, &gap);
        now = to;
    };
    while (now < 65.0) {
        if (start == 0.0 && now > 5.0) {
            start = now;
            frames = 0;
            slowed_start = queue.slowed_hops();
        }
        advance(now + work_seconds);
        carry += kFrameSamples;
        const uint32_t count = static_cast<uint32_t>(carry);
        carry -= count;
        queue.push(in.data(), count);
        if (adapt && queue.slowed_hops() != seen && floor < 5120) floor += 512;
        seen = queue.slowed_hops();
        while (queue.queued() > floor) advance(now + 0.001);
        ++frames;
    }
    return {frames / (now - start), queue.slowed_hops() - slowed_start, floor};
}

// A queue running dry repeats what it has, never input not written yet: with
// a constant signal, in a ring still zero past the input, that would show.
bool stays_within_input(uint32_t pull) {
    NdsAudioStretchQueue queue;
    const std::vector<int16_t> in(547 * 2, 1000);
    std::vector<int16_t> out(pull * 2u);
    for (int i = 0; i < 4; ++i) queue.push(in.data(), 547);
    uint32_t rendered = 0;
    for (int step = 0; step < 100; ++step) {
        // Less input than output, and short of the fade to silence.
        if (step % 2 == 0) queue.push(in.data(), 547);
        bool gap = false;
        queue.render(out.data(), pull, &gap);
        for (uint32_t i = 0; i < pull; ++i, ++rendered)
            if (rendered >= 512 && (out[i * 2] < 998 || out[i * 2] > 1002)) {
                std::printf("FAIL pull %u: sample %u is %d\n", pull, rendered,
                            out[i * 2]);
                return false;
            }
    }
    return true;
}
}  // namespace

int main() {
    int failures = 0;
    for (uint32_t pull : {512u, 698u, 760u, 1024u, 1396u})
        if (!stays_within_input(pull)) ++failures;
    bool any_loss = false;
    for (uint32_t pull : {256u, 512u, 698u, 760u, 1024u, 1396u}) {
        for (double work : {0.003, 0.006, 0.012, 0.015}) {
            const Result fixed = run(pull, work, false);
            const Result adaptive = run(pull, work, true);
            const bool lost = fixed.fps < 59.5;
            any_loss |= lost;
            const bool ok = (!lost || fixed.slowed > 0) && adaptive.fps > 59.7;
            if (!ok) ++failures;
            std::printf("%s pull %4u work %2.0f ms: fixed %.2f fps (%llu "
                        "repeats), adaptive %.2f fps at %u frames\n",
                        ok ? "ok  " : "FAIL", pull, work * 1e3, fixed.fps,
                        static_cast<unsigned long long>(fixed.slowed),
                        adaptive.fps, adaptive.floor);
        }
    }
    // The case under test must occur, or this proves nothing.
    if (!any_loss) { std::puts("FAIL no case lost time"); ++failures; }
    return failures ? 1 : 0;
}
