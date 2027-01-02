// smooth_3d's command-stream path against the vendored melonDS geometry
// engine: what the recorder captures must replay to the same render list, and
// a blend must move things halfway without mixing up look-alikes.
#include "gpu3d_gxstream.h"

#include "NDS.h"
#include "Platform.h"
#include "Savestate.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <stdexcept>
#include <vector>

namespace melonDS {
void NDS::SetIRQ(u32, u32) {}
void NDS::ClearIRQ(u32, u32) {}
void NDS::CheckDMAs(u32, u32) {}
void NDS::GXFIFOStall() {}
void NDS::GXFIFOUnstall() {}
bool GPU::MakeVRAMFlat_TextureCoherent(NonStupidBitField<1024>&) noexcept { return false; }
bool GPU::MakeVRAMFlat_TexPalCoherent(NonStupidBitField<256>&) noexcept { return false; }
namespace Platform {
void Log(LogLevel, const char*, ...) {}
struct Thread {};
struct Semaphore {};
Thread* Thread_Create(std::function<void()>) { throw std::runtime_error("unexpected renderer thread"); }
void Thread_Free(Thread*) {}
void Thread_Wait(Thread*) {}
Semaphore* Semaphore_Create() { return new Semaphore; }
void Semaphore_Free(Semaphore* s) { delete s; }
void Semaphore_Reset(Semaphore*) {}
void Semaphore_Wait(Semaphore*) {}
void Semaphore_Post(Semaphore*, int) {}
}  // namespace Platform
}  // namespace melonDS

namespace {
using melonDS::GPU3D;
using melonDS::Polygon;

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

constexpr int32_t kOne = 0x1000;  // 1.0 in matrix 20.12 and vertex 4.12

// Commands, as the engine executes them.
struct Builder {
    std::vector<std::pair<uint8_t, std::vector<uint32_t>>> commands;
    void cmd(uint8_t op, std::vector<uint32_t> params = {}) {
        commands.emplace_back(op, std::move(params));
    }
    void mode(uint32_t m) { cmd(0x10, {m}); }
    void identity() { cmd(0x15); }
    void translate(int32_t x, int32_t y, int32_t z) {
        cmd(0x1C, {uint32_t(x), uint32_t(y), uint32_t(z)});
    }
    void vertex(int16_t x, int16_t y, int16_t z) {
        cmd(0x23, {uint32_t(uint16_t(x)) | (uint32_t(uint16_t(y)) << 16), uint32_t(uint16_t(z))});
    }
    // One opaque triangle, about a tenth of the screen wide, at the current matrix.
    void triangle(int16_t size = 0x200) {
        cmd(0x29, {0x001F00C0u});  // alpha 31, front and back
        cmd(0x40, {0});
        vertex(0, 0, 0);
        vertex(size, 0, 0);
        vertex(0, size, 0);
        cmd(0x41);
    }
    // Camera: identity projection, a full-screen viewport. Each model after
    // it starts from its own identity, as a game's models start from the
    // camera.
    void begin() {
        mode(0);
        identity();
        mode(2);
        cmd(0x60, {0xBFFF0000u});
    }
    void model(int32_t x, int32_t y = 0) {
        identity();
        translate(x, y, 0);
    }
    void swap() { cmd(0x50, {0}); }
};

void run(GPU3D& g, const Builder& b) {
    for (const auto& [op, params] : b.commands)
        g.ExecuteReplayCommand(op, params.data(), uint32_t(params.size()));
}

struct Engine {
    melonDS::NDS nds;
    GPU3D& g = nds.GPU.GPU3D;
    NdsGxRecorder recorder;

    Engine() {
        g.Reset();
        g.SetEnabled(true, true);
        recorder.attach(g);
        // A first, empty image so the recorder knows a start state.
        Builder empty;
        empty.swap();
        frame(empty, nullptr);
    }
    bool frame(const Builder& b, NdsGxStream* out) {
        run(g, b);
        const bool flushed = g.GeometryEnabled && g.FlushRequest;
        g.VBlank();
        NdsGxStream ignored;
        return recorder.after_vblank(g, flushed, out ? out : &ignored);
    }
};

float centroid_x(const Polygon& p) {
    float x = 0;
    for (uint32_t v = 0; v < p.NumVertices; ++v) x += float(p.Vertices[v]->HiresPosition[0]);
    return x / float(p.NumVertices) / 16.f;
}

bool same_polygon(const Polygon& a, const Polygon& b) {
    if (a.NumVertices != b.NumVertices || a.Attr != b.Attr || a.Translucent != b.Translucent ||
        a.FacingView != b.FacingView || a.WBuffer != b.WBuffer)
        return false;
    for (uint32_t v = 0; v < a.NumVertices; ++v) {
        const auto& va = *a.Vertices[v];
        const auto& vb = *b.Vertices[v];
        for (int c = 0; c < 2; ++c) {
            if (va.FinalPosition[c] != vb.FinalPosition[c] ||
                va.HiresPosition[c] != vb.HiresPosition[c])
                return false;
        }
        for (int c = 0; c < 3; ++c)
            if (va.FinalColor[c] != vb.FinalColor[c]) return false;
        if (va.TexCoords[0] != vb.TexCoords[0] || va.TexCoords[1] != vb.TexCoords[1] ||
            a.FinalZ[v] != b.FinalZ[v] || a.FinalW[v] != b.FinalW[v])
            return false;
    }
    return true;
}

Builder scene(int32_t x) {
    Builder b;
    b.begin();
    b.model(x);
    b.triangle();
    b.swap();
    return b;
}

void test_replay_matches_engine() {
    Engine e;
    NdsGxStream stream;
    Builder b;
    b.begin();
    b.model(-kOne / 2, kOne / 4);
    b.cmd(0x11);  // push, so the stack is used
    b.triangle();
    b.translate(kOne / 3, -kOne / 5, 0);
    b.triangle(0x300);
    b.cmd(0x12, {1});
    b.swap();
    check(e.frame(b, &stream), "a recorded image is complete");
    check(stream.complete && stream.size() == b.commands.size(), "every command recorded");

    NdsGxReplayer replayer(e.nds);
    check(replayer.run(stream), "replay reaches the swap");
    check(replayer.count() == e.g.RenderNumPolygons && replayer.count() == 2,
          "replay draws as many polygons");
    for (uint32_t i = 0; i < replayer.count() && i < e.g.RenderNumPolygons; ++i)
        check(same_polygon(*replayer.polygons()[i], *e.g.RenderPolygonRAM[i]),
              "replayed polygon equals the engine's");

    // Replaying again (the other bank) is the same.
    check(replayer.run(stream) && replayer.count() == 2 &&
              same_polygon(*replayer.polygons()[0], *e.g.RenderPolygonRAM[0]),
          "a second replay is the same");
}

// The title's mark on its UI: on the polygons between the two writes only,
// gone at the swap, no matrix mode, and kept in the halfway image.
void test_ui_mark() {
    Engine e;
    NdsGxStream a, b, mid;
    const auto image = [](int32_t x) {
        Builder s;
        s.begin();
        s.model(x);
        s.triangle();
        s.mode(melonDS::kUiMarkOn);
        s.model(x);  // still the position matrix
        s.triangle();
        s.mode(melonDS::kUiMarkOff);
        s.model(x);
        s.triangle();
        s.mode(melonDS::kUiMarkOn);  // left on
        s.swap();
        return s;
    };
    const auto marked = [](const Polygon& p) { return (p.Attr & melonDS::kUiAttrBit) != 0; };
    check(e.frame(image(0), &a) && e.frame(image(kOne / 4), &b), "marked images");
    check(e.g.RenderNumPolygons == 3, "marked image draws");
    if (e.g.RenderNumPolygons != 3) return;
    const auto& real = e.g.RenderPolygonRAM;
    check(!marked(*real[0]) && marked(*real[1]) && !marked(*real[2]),
          "only the polygons between the marks have it");
    check(centroid_x(*real[0]) == centroid_x(*real[1]), "a mark changes no matrix mode");
    check(nds_gx_lerp_streams(a, b, 0.5f, &mid, nullptr), "marked images blend");
    NdsGxReplayer replayer(e.nds);
    check(replayer.run(mid) && replayer.count() == 3, "marked halfway image draws");
    if (replayer.count() == 3)
        check(!marked(*replayer.polygons()[0]) && marked(*replayer.polygons()[1]) &&
                  !marked(*replayer.polygons()[2]),
              "the halfway image keeps the marks");
}

void test_halfway() {
    Engine e;
    NdsGxStream a, b, mid;
    check(e.frame(scene(0), &a), "image a");
    const float xa = centroid_x(*e.g.RenderPolygonRAM[0]);
    check(e.frame(scene(kOne / 4), &b), "image b");
    const float xb = centroid_x(*e.g.RenderPolygonRAM[0]);
    NdsGxLerpStats stats;
    check(nds_gx_lerp_streams(a, b, 0.5f, &mid, &stats), "the pair blends");
    check(stats.moving_units == 1 && stats.blended_units == 1, "one moving unit, blended");
    NdsGxReplayer replayer(e.nds);
    check(replayer.run(mid) && replayer.count() == 1, "halfway image draws");
    if (replayer.count() == 1) {
        const float xm = centroid_x(*replayer.polygons()[0]);
        check(std::abs(xm - (xa + xb) / 2) < 1.f, "the triangle is halfway");
        check(xb - xa > 20.f, "it moved enough to tell");
    }
    // t = 1 is b exactly.
    NdsGxStream end;
    check(nds_gx_lerp_streams(a, b, 1.f, &end, nullptr) && end.params == b.params,
          "t = 1 gives b's parameters");
}

// Two copies of one model; the first leaves the view. The one left must blend
// with itself, not with the one that left.
void test_look_alikes() {
    Engine e;
    NdsGxStream a, b, mid;
    Builder two;
    two.begin();
    two.model(-kOne / 2);
    two.triangle();
    two.model(kOne / 2);
    two.triangle();
    two.swap();
    check(e.frame(two, &a), "image a");
    Builder one;
    one.begin();
    one.model(kOne / 2 + kOne / 16);
    one.triangle();
    one.swap();
    check(e.frame(one, &b), "image b");
    const float xb = centroid_x(*e.g.RenderPolygonRAM[0]);
    check(nds_gx_lerp_streams(a, b, 0.5f, &mid, nullptr), "the pair blends");
    NdsGxReplayer replayer(e.nds);
    check(replayer.run(mid) && replayer.count() == 1, "halfway image draws one copy");
    if (replayer.count() == 1) {
        const float xm = centroid_x(*replayer.polygons()[0]);
        // Its own half step is 1/32 of the half screen (4 px); the other copy
        // would put it 64 px away.
        check(std::abs(xm - xb) < 8.f, "the copy blends with itself");
    }
}

// Another mesh under the same matrices is not the same thing.
void test_other_mesh() {
    Engine e;
    NdsGxStream a, b, mid;
    check(e.frame(scene(0), &a), "image a");
    Builder other;
    other.begin();
    other.model(kOne / 4);
    other.triangle(0x280);
    other.swap();
    check(e.frame(other, &b), "image b");
    NdsGxLerpStats stats;
    check(!nds_gx_lerp_streams(a, b, 0.5f, &mid, &stats) && stats.blended_units == 0,
          "different meshes do not blend");
}

// A cut: the same model far away.
void test_jump() {
    Engine e;
    NdsGxStream a, b, mid;
    check(e.frame(scene(0), &a), "image a");
    check(e.frame(scene(int32_t(kOne) * 40), &b), "image b");
    check(!nds_gx_lerp_streams(a, b, 0.5f, &mid, nullptr), "a jump does not blend");
}


// A bone turning fast (100 degrees between images, past what per-entry limits
// allow) blends as a rotation: halfway it is turned 50 degrees and keeps its
// length, where averaging the entries would shrink it to a third.
void test_fast_turn() {
    auto turned = [](double degrees) {
        const double r = degrees * 3.14159265358979 / 180;
        const int32_t c = int32_t(std::lround(std::cos(r) * kOne));
        const int32_t sn = int32_t(std::lround(std::sin(r) * kOne));
        Builder b;
        b.begin();
        b.model(0);
        // MTX_MULT_3x3, rows (c, s, 0), (-s, c, 0), (0, 0, 1).
        b.cmd(0x1A, {uint32_t(c), uint32_t(sn), 0, uint32_t(-sn), uint32_t(c), 0, 0, 0,
                     uint32_t(kOne)});
        b.triangle(0x800);
        b.swap();
        return b;
    };
    Engine e;
    NdsGxStream a, b, mid;
    check(e.frame(turned(0), &a), "image a");
    check(e.frame(turned(100), &b), "image b");
    NdsGxLerpStats stats;
    check(nds_gx_lerp_streams(a, b, 0.5f, &mid, &stats) && stats.blended_units == 1,
          "a fast turn blends");
    NdsGxReplayer replayer(e.nds);
    check(replayer.run(mid) && replayer.count() == 1, "halfway image draws");
    if (replayer.count() != 1) return;
    // The triangle's corner on the local x axis, relative to the origin
    // corner at the screen centre.
    const Polygon& p = *replayer.polygons()[0];
    double best = 0, angle = 0;
    for (uint32_t v = 0; v < p.NumVertices; ++v) {
        const double dx = p.Vertices[v]->HiresPosition[0] / 16.0 - 128;
        const double dy = 96 - p.Vertices[v]->HiresPosition[1] / 16.0;
        const double len = std::hypot(dx, dy);
        // Of the two outer corners, the one that started on +x.
        // In clip units: the view is 256x192, the model's units square.
        const double at = std::atan2(dy / 48, dx / 64) * 180 / 3.14159265358979;
        if (len > 8 && std::abs(at - 50) < std::abs(angle - 50)) {
            best = len;
            angle = at;
        }
    }
    // 0x800 is half the view: 64 px across, and 48 px up (192 / 4).
    const double expected = std::hypot(64 * std::cos(50 * 3.14159265358979 / 180),
                                       48 * std::sin(50 * 3.14159265358979 / 180));
    check(std::abs(angle - 50) < 3, "turned halfway");
    check(std::abs(best - expected) < 2, "not shrunk");
}

// HiresZ: finer than FinalZ's 0x200 steps under a perspective projection,
// never far from it, and equal to it under any other.
void test_hires_z() {
    Engine e;
    auto image = [&](bool perspective, int32_t z) {
        Builder b;
        b.begin();
        if (perspective) {
            // near 1/16, far 48: Z = -1.0026 z - 0.1252, W = -z
            b.mode(0);
            b.cmd(0x16, {uint32_t(kOne), 0, 0, 0, 0, uint32_t(kOne), 0, 0, 0, 0,
                         uint32_t(-4107), uint32_t(-kOne), 0, 0, uint32_t(-513), 0});
            b.mode(2);
        }
        b.identity();
        b.translate(0, 0, z);
        b.triangle();
        b.swap();
        e.frame(b, nullptr);
        return e.g.RenderNumPolygons == 1 ? e.g.RenderPolygonRAM[0] : nullptr;
    };
    int32_t last = -1;
    bool rises = true, near_final = true, finer = false;
    for (int32_t w = 0x4000; w < 0x4100; ++w) {
        const Polygon* p = image(true, -w);
        if (!p) { check(false, "the perspective triangle is drawn"); return; }
        rises &= p->HiresZ[0] > last;
        near_final &= std::abs(p->HiresZ[0] - p->FinalZ[0]) <= 3 * 0x200;
        finer |= (p->HiresZ[0] & 0x1FF) != (last & 0x1FF);
        last = p->HiresZ[0];
    }
    check(rises, "every step away is deeper");
    check(near_final, "HiresZ stays within FinalZ's rounding");
    check(finer, "HiresZ has more than 15 bits");
    const Polygon* flat = image(false, 0x123);
    check(flat && flat->HiresZ[0] == flat->FinalZ[0], "no perspective: HiresZ is FinalZ");
}

// A scene as NNS G3D sends one: each object loads the projection and the
// camera, then its place as a unit of its own, then a mesh on two bones.
struct Crowd {
    struct One { int32_t x; int16_t size; int32_t swing; };
    static Builder image(const std::vector<One>& all, int32_t camera_x) {
        Builder b;
        b.mode(0);
        b.identity();
        b.mode(2);
        b.cmd(0x60, {0xBFFF0000u});
        const uint32_t one = uint32_t(kOne);
        for (const One& o : all) {
            b.mode(0);
            b.cmd(0x16, {one, 0, 0, 0, 0, one, 0, 0, 0, 0, uint32_t(-4107), uint32_t(-kOne),
                         0, 0, uint32_t(-513), 0});
            b.mode(2);
            b.cmd(0x17, {one, 0, 0, 0, one, 0, 0, 0, one, uint32_t(camera_x), 0,
                         uint32_t(-20 * kOne)});
            b.cmd(0x30, {0});
            b.cmd(0x19, {one, 0, 0, 0, one, 0, 0, 0, one, uint32_t(o.x), 0, 0});
            b.cmd(0x1B, {one, one, one});
            b.cmd(0x2A, {0});
            b.cmd(0x13, {0});
            b.translate(0, o.swing, 0);
            b.cmd(0x13, {1});
            b.cmd(0x14, {0});
            b.triangle(o.size);
            b.cmd(0x14, {1});
            b.triangle(o.size);
        }
        b.swap();
        return b;
    }
    // The halfway image of two crowds has each triangle of `b` within
    // `slack` of where `expected` gives it, in DS pixels.
    static void expect(const std::vector<One>& before, const std::vector<One>& after,
                       int32_t camera_before, int32_t camera_after,
                       const std::vector<One>& halfway, int32_t camera_halfway,
                       const char* what) {
        const auto engine = std::make_unique<Engine>();  // too big for the stack
        Engine& e = *engine;
        NdsGxStream a, b, mid, truth;
        check(e.frame(image(before, camera_before), &a), "crowd a");
        check(e.frame(image(after, camera_after), &b), "crowd b");
        check(e.frame(image(halfway, camera_halfway), &truth), "crowd halfway");
        NdsGxReplayer made(e.nds), real(e.nds);
        check(nds_gx_lerp_streams(a, b, 0.5f, &mid, nullptr), what);
        check(made.run(mid) && real.run(truth) && made.count() == real.count() &&
                  made.count() == 2 * after.size(), what);
        for (uint32_t i = 0; i < made.count() && i < real.count(); ++i)
            check(std::abs(centroid_x(*made.polygons()[i]) - centroid_x(*real.polygons()[i])) < 0.3f,
                  what);
    }
};

void test_crowd() {
    const int32_t u = kOne;
    // Each walks a little; the camera moves as well.
    Crowd::expect({{-4 * u, 0x1000, 0}, {3 * u, 0x1000, 200}},
                  {{-4 * u + 800, 0x1000, 100}, {3 * u - 800, 0x1000, 0}}, 0, 1000,
                  {{-4 * u + 400, 0x1000, 50}, {3 * u - 400, 0x1000, 100}}, 500,
                  "two copies blend with themselves");
    // One comes into view, drawn first.
    Crowd::expect({{3 * u, 0x1000, 200}},
                  {{-4 * u, 0x1000, 100}, {3 * u - 800, 0x1000, 0}}, 0, 1000,
                  {{-4 * u, 0x1000, 100}, {3 * u - 400, 0x1000, 100}}, 500,
                  "a copy coming into view leaves the other alone");
    // One comes as another leaves: a row of tiles the camera passes.
    Crowd::expect({{-6 * u, 0x1000, 0}, {-3 * u, 0x1000, 0}, {0, 0x1000, 0}},
                  {{-3 * u, 0x1000, 0}, {0, 0x1000, 0}, {3 * u, 0x1000, 0}}, 2 * u, u,
                  {{-3 * u, 0x1000, 0}, {0, 0x1000, 0}, {3 * u, 0x1000, 0}}, 3 * u / 2,
                  "a new tile is not the one that left");
    // The same with another model leaving: their places look alike as well.
    Crowd::expect({{-6 * u, 0x1200, 0}, {-3 * u, 0x1000, 0}, {0, 0x1400, 0}},
                  {{-3 * u, 0x1000, 0}, {0, 0x1400, 0}, {3 * u, 0x1100, 0}}, 2 * u, u,
                  {{-3 * u, 0x1000, 0}, {0, 0x1400, 0}, {3 * u, 0x1100, 0}}, 3 * u / 2,
                  "a new object does not take another's place");
}

void test_start_needs_a_swap() {
    melonDS::NDS nds;
    GPU3D& g = nds.GPU.GPU3D;
    g.Reset();
    g.SetEnabled(true, true);
    NdsGxRecorder recorder;
    recorder.attach(g);
    NdsGxStream out;
    run(g, scene(0));
    const bool flushed = g.FlushRequest != 0;
    g.VBlank();
    check(!recorder.after_vblank(g, flushed, &out),
          "the first image after attach has no known start");
    run(g, scene(0));
    g.VBlank();
    check(recorder.after_vblank(g, true, &out), "the next one does");
}

}  // namespace

int main() {
    test_replay_matches_engine();
    test_ui_mark();
    test_halfway();
    test_look_alikes();
    test_other_mesh();
    test_jump();
    test_fast_turn();
    test_hires_z();
    test_crowd();
    test_start_needs_a_swap();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gpu3d_gxstream_test: all passed\n");
    return 0;
}
