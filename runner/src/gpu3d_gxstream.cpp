#include "gpu3d_gxstream.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "NDS.h"

using melonDS::GPU3D;
using melonDS::Polygon;
using melonDS::Vertex;

namespace {

bool is_matrix(uint8_t op) { return op >= 0x10 && op <= 0x1C; }

// Loads and multiplies whose parameters are matrix entries.
bool is_blended(uint8_t op) { return op >= 0x16 && op <= 0x1C; }

// Commands whose parameters change between images without the thing drawn
// being another one: colours, materials and lights fade or flash, textures
// animate, tests vary. The newer image's values are used as they are.
bool is_soft(uint8_t op) {
    switch (op) {
        case 0x20: case 0x2A: case 0x2B: case 0x30: case 0x31: case 0x32:
        case 0x33: case 0x34: case 0x60: case 0x70: case 0x71: case 0x72:
        case 0x50:
            return true;
        default:
            return false;
    }
}

// Whether parameter `i` of a matrix command is a translation, which has no
// natural scale, rather than a rotation, scale or projection entry.
constexpr bool is_translation(uint8_t op, uint32_t i) {
    switch (op) {
        case 0x16: case 0x18: return i >= 12 && i <= 14;
        case 0x17: case 0x19: return i >= 9;
        case 0x1C: return true;
        default: return false;
    }
}

// How far one entry may move between two images and still be the same thing
// moving. Generous: a wrong match among look-alikes is avoided by taking the
// one that moved least, not by this limit. 20.12 fixed point.
bool plausible(int32_t a, int32_t b, bool translation) {
    const int64_t delta = std::llabs(int64_t(b) - int64_t(a));
    const int64_t magnitude = std::max(std::llabs(int64_t(a)), std::llabs(int64_t(b)));
    if (translation) return delta <= magnitude / 2 + 0x4000;
    return delta <= std::max<int64_t>(0x800, magnitude / 2);
}

int32_t blend(int32_t a, int32_t b, float t) {
    if (t == 0.5f) {
        // Exactly what the line below gives, halves rounded away from zero.
        const int64_t d = int64_t(b) - int64_t(a);
        return static_cast<int32_t>(int64_t(a) + (d + (d > 0 ? 1 : d < 0 ? -1 : 0)) / 2);
    }
    return static_cast<int32_t>(
        int64_t(a) + std::llround(double(int64_t(b) - int64_t(a)) * double(t)));
}

// Where the 3x3 linear part of a matrix command's parameters sits: the
// first entry of each row, or none (scale, translation, 3-row-less forms).
// The DS multiplies row vectors, so each row is a local axis.
struct Layout {
    int rows[3] = {-1, -1, -1};
    int stride = 0;  // entries per row, 3 or 4
};

Layout layout_of(uint8_t op) {
    Layout l;
    switch (op) {
        case 0x16: case 0x18: l = {{0, 4, 8}, 4}; break;
        case 0x17: case 0x19: case 0x1A: l = {{0, 3, 6}, 3}; break;
        default: break;
    }
    return l;
}

using Pose = NdsGxPose;

bool decompose(const int32_t* m, const Layout& l, Pose* out) {
    double u[3][3];
    for (int r = 0; r < 3; ++r) {
        const int32_t* row = m + l.rows[r];
        const double x = row[0], y = row[1], z = row[2];
        const double len = std::sqrt(x * x + y * y + z * z);
        // Below 1/64: degenerate or a projection's rows, not a pose.
        if (len < 64.0) return false;
        out->scale[r] = len;
        u[r][0] = x / len;
        u[r][1] = y / len;
        u[r][2] = z / len;
    }
    // Orthogonal rows only: shear does not survive this decomposition.
    for (int a = 0; a < 3; ++a)
        for (int b = a + 1; b < 3; ++b)
            if (std::fabs(u[a][0] * u[b][0] + u[a][1] * u[b][1] + u[a][2] * u[b][2]) > 0.02)
                return false;
    const double det = u[0][0] * (u[1][1] * u[2][2] - u[1][2] * u[2][1]) -
                       u[0][1] * (u[1][0] * u[2][2] - u[1][2] * u[2][0]) +
                       u[0][2] * (u[1][0] * u[2][1] - u[1][1] * u[2][0]);
    if (det < 0) {
        // A mirror: carried by the last axis's scale.
        out->scale[2] = -out->scale[2];
        for (double& v : u[2]) v = -v;
    }
    // Quaternion of the rotation whose rows are u (Shepperd).
    double* q = out->q;
    const double tr = u[0][0] + u[1][1] + u[2][2];
    if (tr > 0) {
        const double k = std::sqrt(tr + 1.0) * 2;
        q[0] = 0.25 * k;
        q[1] = (u[1][2] - u[2][1]) / k;
        q[2] = (u[2][0] - u[0][2]) / k;
        q[3] = (u[0][1] - u[1][0]) / k;
    } else if (u[0][0] > u[1][1] && u[0][0] > u[2][2]) {
        const double k = std::sqrt(1.0 + u[0][0] - u[1][1] - u[2][2]) * 2;
        q[0] = (u[1][2] - u[2][1]) / k;
        q[1] = 0.25 * k;
        q[2] = (u[1][0] + u[0][1]) / k;
        q[3] = (u[2][0] + u[0][2]) / k;
    } else if (u[1][1] > u[2][2]) {
        const double k = std::sqrt(1.0 + u[1][1] - u[0][0] - u[2][2]) * 2;
        q[0] = (u[2][0] - u[0][2]) / k;
        q[1] = (u[1][0] + u[0][1]) / k;
        q[2] = 0.25 * k;
        q[3] = (u[2][1] + u[1][2]) / k;
    } else {
        const double k = std::sqrt(1.0 + u[2][2] - u[0][0] - u[1][1]) * 2;
        q[0] = (u[0][1] - u[1][0]) / k;
        q[1] = (u[2][0] + u[0][2]) / k;
        q[2] = (u[2][1] + u[1][2]) / k;
        q[3] = 0.25 * k;
    }
    const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int i = 0; i < 4; ++i) q[i] /= n;
    return true;
}

// The poses of one thing moving: at most this much rotation and scale change
// between two images. A limb in a run turns about 40 degrees per image at 30.
constexpr double kMaxTurnCos = 0.5;  // cos of half of 120 degrees
bool plausible_poses(const Pose& a, const Pose& b) {
    double dot = 0;
    for (int i = 0; i < 4; ++i) dot += a.q[i] * b.q[i];
    if (std::fabs(dot) < kMaxTurnCos) return false;
    for (int r = 0; r < 3; ++r) {
        if ((a.scale[r] < 0) != (b.scale[r] < 0)) return false;
        const double ratio = std::fabs(b.scale[r]) / std::fabs(a.scale[r]);
        if (ratio < 0.5 || ratio > 2.0) return false;
    }
    return true;
}

void write_pose(const Pose& a, const Pose& b, double t, const Layout& l, int32_t* out) {
    // Slerp, the short way round.
    double qb[4];
    double dot = 0;
    for (int i = 0; i < 4; ++i) dot += a.q[i] * b.q[i];
    const double sign = dot < 0 ? -1.0 : 1.0;
    for (int i = 0; i < 4; ++i) qb[i] = b.q[i] * sign;
    dot = std::fabs(dot);
    double q[4];
    if (dot > 0.9995) {
        for (int i = 0; i < 4; ++i) q[i] = a.q[i] + (qb[i] - a.q[i]) * t;
    } else {
        const double theta = std::acos(dot);
        const double wa = std::sin((1 - t) * theta) / std::sin(theta);
        const double wb = std::sin(t * theta) / std::sin(theta);
        for (int i = 0; i < 4; ++i) q[i] = a.q[i] * wa + qb[i] * wb;
    }
    const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    const double w = q[0] / n, x = q[1] / n, y = q[2] / n, z = q[3] / n;
    // Rows of the rotation, matching decompose().
    const double rot[3][3] = {
        {1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)},
        {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)},
        {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)},
    };
    for (int r = 0; r < 3; ++r) {
        const double s = a.scale[r] + (b.scale[r] - a.scale[r]) * t;
        for (int c = 0; c < 3; ++c) out[l.rows[r] + c] = int32_t(std::llround(rot[r][c] * s));
    }
}

// How a matrix command's `kCount` parameters are judged: a 3x3 block, if it
// has one, and the entries beside it. Known to the compiler, so that the loops
// below come out straight: a blend compares thousands of look-alikes.
template <uint8_t kOp> struct Command {
    static constexpr uint32_t kCount = kOp == 0x16 || kOp == 0x18   ? 16
                                       : kOp == 0x17 || kOp == 0x19 ? 12
                                       : kOp == 0x1A                ? 9
                                                                    : 3;
    static constexpr bool kBlock = kOp <= 0x1A;
    static constexpr uint32_t kStride = kCount == 16 ? 4 : 3;
    static constexpr bool in_block(uint32_t e) {
        return kBlock && e / kStride < 3 && e % kStride < 3;
    }
};

// Whether two 3x3 blocks are so close that the answer is known without their
// poses: one thing that hardly turned, blended linearly. The rows differ by
// under 3% of the shortest one's length (1.7 degrees at most, where a turn
// starts at 3.6), and no entry by more than plausible() always takes.
template <uint32_t kStride>
bool hardly_moved(const int32_t* a, const int32_t* b) {
    // Two's complement differences: one that wraps is refused with the large.
    uint32_t large = 0;
    int32_t moved = 0;
    double shortest = 1e300;
    for (uint32_t r = 0; r < 3; ++r) {
        const int32_t* ra = a + r * kStride;
        const int32_t* rb = b + r * kStride;
        for (uint32_t c = 0; c < 3; ++c)
            large |= uint32_t(rb[c]) - uint32_t(ra[c]) + 0x800u;
    }
    // Every difference in [-0x800, 0x800).
    if (large >= 0x1000u) return false;
    for (uint32_t r = 0; r < 3; ++r) {
        const int32_t* ra = a + r * kStride;
        const int32_t* rb = b + r * kStride;
        double la = 0, lb = 0;
        for (uint32_t c = 0; c < 3; ++c) {
            const int32_t d = rb[c] - ra[c];
            moved += d * d;
            la += double(ra[c]) * double(ra[c]);
            lb += double(rb[c]) * double(rb[c]);
        }
        shortest = std::min(shortest, std::min(la, lb));
    }
    return double(moved) <= 0.0009 * shortest;
}

const Pose& pose_of(const int32_t* m, const Layout& l, Pose* pose) {
    if (pose->state == Pose::Unknown)
        pose->state = decompose(m, l, pose) ? Pose::Posed : Pose::Not;
    return *pose;
}

// The parameters of one matrix command `t` of the way from a to b, or false
// when the two are not one thing moving. `out` may be null (check only) and
// may alias b. `pose_a`, `pose_b`: their poses, worked out when first needed.
//
// The 3x3 part of a load or multiply is blended as rotation (slerp) and
// scale, so a fast-turning bone neither shrinks halfway nor is refused;
// anything else (projections, sheared matrices, the rest of the entries) is
// blended linearly and judged per entry.
template <uint8_t kOp>
bool blend_as(const int32_t* a, const int32_t* b, float t, int32_t* out, Pose* pose_a,
              Pose* pose_b) {
    using C = Command<kOp>;
    // The cheap entries first: most look-alikes differ in where they are.
    bool refused = false;
    for (uint32_t e = 0; e < C::kCount; ++e)
        if (!C::in_block(e)) refused |= !plausible(a[e], b[e], is_translation(kOp, e));
    if (refused) return false;
    // Under about 3.6 degrees, linear blending shrinks nothing visible and,
    // unlike rebuilding the rotation, keeps a still matrix exactly as it is.
    bool turning = false;
    const Layout l = layout_of(kOp);
    if constexpr (C::kBlock) {
        if (!hardly_moved<C::kStride>(a, b)) {
            const Pose& pa = pose_of(a, l, pose_a);
            const Pose& pb = pose_of(b, l, pose_b);
            if (pa.state == Pose::Posed && pb.state == Pose::Posed) {
                if (!plausible_poses(pa, pb)) return false;
                double dot = 0;
                for (int i = 0; i < 4; ++i) dot += pa.q[i] * pb.q[i];
                turning = std::fabs(dot) <= 0.9995;
            } else {
                for (uint32_t e = 0; e < C::kCount; ++e)
                    if (C::in_block(e)) refused |= !plausible(a[e], b[e], false);
                if (refused) return false;
            }
        }
    }
    if (!out) return true;
    int32_t rotated[16];
    if (turning) write_pose(*pose_a, *pose_b, t, l, rotated);
    for (uint32_t e = 0; e < C::kCount; ++e)
        out[e] = turning && C::in_block(e) ? rotated[e] : blend(a[e], b[e], t);
    return true;
}

// For is_blended(op); `n` parameters, all of them unless the stream is broken.
bool blend_command(uint8_t op, const int32_t* a, const int32_t* b, uint32_t n, float t,
                   int32_t* out, Pose* pose_a, Pose* pose_b) {
    const auto as = [&]<uint8_t kOp>() {
        return n == Command<kOp>::kCount && blend_as<kOp>(a, b, t, out, pose_a, pose_b);
    };
    switch (op) {
        case 0x16: return as.template operator()<0x16>();
        case 0x17: return as.template operator()<0x17>();
        case 0x18: return as.template operator()<0x18>();
        case 0x19: return as.template operator()<0x19>();
        case 0x1A: return as.template operator()<0x1A>();
        case 0x1B: return as.template operator()<0x1B>();
        case 0x1C: return as.template operator()<0x1C>();
        default: return false;
    }
}

uint64_t mix(uint64_t hash, uint64_t value) {
    hash ^= value;
    hash *= 1099511628211ull;
    return hash ^ (hash >> 31);
}

using Unit = NdsGxUnit;

// The matrix mode each command runs in.
void matrix_modes(const NdsGxStream& s, std::vector<uint8_t>* modes) {
    modes->resize(s.size());
    uint8_t mode = uint8_t(s.start.matrix_mode & 3);
    for (size_t i = 0; i < s.size(); ++i) {
        (*modes)[i] = mode;
        if (s.ops[i] == 0x10 && s.count(i) > 0 && !melonDS::IsUiMark(s.params[s.first[i]]))
            mode = uint8_t(s.params[s.first[i]] & 3);
    }
}

bool is_load(uint8_t op) { return op == 0x16 || op == 0x17; }
bool is_position(uint8_t mode) { return mode == 1 || mode == 2; }

void split_units(const NdsGxStream& s, const std::vector<uint8_t>& modes,
                 std::vector<Unit>* units, std::vector<uint32_t>* matrices) {
    units->clear();
    matrices->clear();
    // A matrix set anew (with the mode command before it) also starts a unit:
    // what is left of the last object's matrix commands depends on that object.
    const auto sets = [&](size_t i) {
        return (is_load(s.ops[i]) && modes[i] != 3) ||
               (s.ops[i] == 0x15 && is_position(modes[i]));
    };
    for (size_t i = 0; i < s.size(); ++i) {
        const uint8_t op = s.ops[i];
        // The swap stands alone, so the last model's unit looks the same
        // whether or not anything follows it.
        if (i == 0 || op == 0x50 || s.ops[i - 1] == 0x50 ||
            (is_matrix(op) && !is_matrix(s.ops[i - 1])) ||
            (op == 0x10 && i + 1 < s.size() && sets(i + 1)) ||
            (s.ops[i - 1] != 0x10 && sets(i))) {
            if (!units->empty()) units->back().end = uint32_t(i);
            Unit unit;
            unit.begin = uint32_t(i);
            unit.first_matrix = uint32_t(matrices->size());
            unit.signature = 1469598103934665603ull;
            units->push_back(unit);
        }
        Unit& unit = units->back();
        const uint32_t n = s.count(i);
        // The command and its first parameter in one step: an image has some
        // 15000 commands, nearly all of one or two parameters.
        uint64_t word = op | n << 8;
        if (is_blended(op)) {
            if (modes[i] != 3) unit.moving = true;
            matrices->push_back(uint32_t(i));
            ++unit.matrices;
        } else if (n > 0 && !is_soft(op)) {
            const uint32_t* p = &s.params[s.first[i]];
            // Polygon alpha fades; the rest says what is drawn.
            word |= uint64_t(op == 0x29 ? p[0] & ~0x001F0000u : p[0]) << 32;
            for (uint32_t k = 1; k < n; ++k) word = mix(word, p[k]);
        }
        unit.signature = mix(unit.signature, word);
    }
    if (!units->empty()) units->back().end = uint32_t(s.size());
}

const int32_t* params_of(const NdsGxStream& s, uint32_t i) {
    return reinterpret_cast<const int32_t*>(s.params.data() + s.first[i]);
}

// Whether commands `i` of `a` and `j` of `b` are the same, parameters too.
bool same_command(const NdsGxStream& a, uint32_t i, const NdsGxStream& b, uint32_t j) {
    const uint32_t n = b.count(j);
    return a.ops[i] == b.ops[j] && a.count(i) == n &&
           std::memcmp(params_of(a, i), params_of(b, j), n * 4) == 0;
}

// A position matrix without its last column: rows of three, the translation
// last. Enough to tell where things are; nothing is drawn with it.
struct Affine {
    float m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    bool known = true;
};

constexpr float kUnit = 1.f / 4096;

Affine affine_of(uint8_t op, const int32_t* p) {
    Affine out;
    const int stride = op == 0x16 || op == 0x18 ? 4 : 3;
    const int rows = op == 0x1A ? 3 : 4;
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < 3; ++c) out.m[r * 3 + c] = float(p[r * stride + c]) * kUnit;
    return out;
}

// p, then c: the DS multiplies row vectors.
Affine combine(const Affine& p, const Affine& c) {
    Affine out;
    out.known = p.known && c.known;
    for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 3; ++k)
            out.m[r * 3 + k] = p.m[r * 3] * c.m[k] + p.m[r * 3 + 1] * c.m[3 + k] +
                               p.m[r * 3 + 2] * c.m[6 + k] + (r == 3 ? c.m[9 + k] : 0.f);
    return out;
}

void apply_position(uint8_t op, const int32_t* p, Affine* m) {
    if (op == 0x1B) {
        for (int i = 0; i < 9; ++i) m->m[i] *= float(p[i / 3]) * kUnit;
    } else if (op == 0x1C) {
        for (int k = 0; k < 3; ++k)
            m->m[9 + k] += (float(p[0]) * m->m[k] + float(p[1]) * m->m[3 + k] +
                            float(p[2]) * m->m[6 + k]) * kUnit;
    } else {
        *m = combine(affine_of(op, p), *m);
    }
}

// Follows the position matrix stack: call one of the two for each command, or
// read() after a written() that gave -1.
struct Walk {
    int sp;
    explicit Walk(const NdsGxStream& s) : sp(s.start.pos_sp) {}
    // The slot command `i` writes or reads, or -1.
    int written(const NdsGxStream& s, uint32_t i, uint8_t mode) {
        if (!is_position(mode)) return -1;
        if (s.ops[i] == 0x13) return int(s.params[s.first[i]] & 31u);
        if (s.ops[i] != 0x11) return -1;
        const int slot = sp & 31;
        sp = (sp + 1) & 63;
        return slot;
    }
    int read(const NdsGxStream& s, uint32_t i, uint8_t mode) {
        if (!is_position(mode)) return -1;
        if (s.ops[i] == 0x14) return int(s.params[s.first[i]] & 31u);
        if (s.ops[i] != 0x12) return -1;
        sp = (sp - (int32_t(s.params[s.first[i]] << 26) >> 26)) & 63;
        return sp & 31;
    }
};

using Object = NdsGxObject;

// Cuts the stream into objects and works out where each one is.
void find_objects(const NdsGxStream& s, NdsGxStreamIndex* index) {
    const std::vector<uint8_t>& modes = index->modes;
    std::vector<Unit>& units = index->units;
    std::vector<Object>& objects = index->objects;
    objects.clear();
    index->start_slots = 0;

    // Until which command each store is used.
    static thread_local std::vector<uint32_t> used_until;
    used_until.assign(s.size(), 0);
    {
        Walk walk(s);
        int32_t store[32];
        std::fill_n(store, 32, -1);
        for (const Unit& unit : units) {
            // A unit's matrix commands come first.
            for (uint32_t i = unit.begin; i < unit.end && is_matrix(s.ops[i]); ++i) {
                if (const int w = walk.written(s, i, modes[i]); w >= 0) store[w] = int32_t(i);
                else if (const int r = walk.read(s, i, modes[i]); r >= 0) {
                    if (store[r] >= 0) used_until[size_t(store[r])] = i;
                    else index->start_slots |= 1u << r;
                }
            }
        }
    }

    Walk walk(s);
    Affine at, root, slots[32];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) at.m[r * 3 + c] = float(s.start.pos[r * 4 + c]) * kUnit;
    for (Affine& slot : slots) slot.known = false;
    const int32_t* projection = s.start.proj;
    int32_t projection_load = -1;
    bool plain_projection = true;
    uint32_t live = 0;   // the last use of anything this object stored
    bool placed = false;

    const auto place = [&] {
        if (placed) return;
        placed = true;
        Object& o = objects.back();
        std::copy_n(at.m, 12, o.place);
        o.projection = projection_load;
        if (!plain_projection || !projection || projection[11] == 0) return;
        const Affine seen = combine(at, root);
        float reach = 0;
        for (int c = 0; c < 4; ++c) {
            if (c == 2) continue;
            const float v = (seen.m[9] * float(projection[c]) + seen.m[10] * float(projection[4 + c]) +
                             seen.m[11] * float(projection[8 + c]) + float(projection[12 + c])) * kUnit;
            reach = std::max(reach, std::fabs(v));
        }
        o.reach = reach;
    };
    for (uint32_t u = 0; u < units.size(); ++u) {
        Unit& unit = units[u];
        if (u == 0) objects.emplace_back();
        for (uint32_t i = unit.begin; i < unit.end; ++i) {
            const uint8_t op = s.ops[i], mode = modes[i];
            if (!is_matrix(op)) {
                if (placed) break;  // nor do any follow
                if ((op >= 0x23 && op <= 0x28) || op == 0x70) place();
                continue;
            }
            const int32_t* p = params_of(s, i);
            if (mode == 0) {
                if (is_load(op)) {
                    plain_projection = op == 0x16;
                    projection = p;
                    projection_load = int32_t(i);
                } else if (op != 0x10 && op != 0x11 && op != 0x13) {
                    // A skinned joint clears it for a while; `place` has run
                    // by then. Anything else is not worked out.
                    plain_projection = false;
                }
                continue;
            }
            if (!is_position(mode) || op == 0x10) continue;
            if (is_load(op) || op == 0x15) {
                if (live > i) {
                    place();
                    at.known = false;
                    continue;
                }
                // The next object, with the projection sent just before it.
                uint32_t first = u;
                if (u > objects.back().first_unit + 1 && projection_load >= 0 &&
                    uint32_t(projection_load) >= units[u - 1].begin &&
                    uint32_t(projection_load) < units[u - 1].end)
                    first = u - 1;
                place();
                if (first > objects.back().first_unit) {
                    objects.back().end_unit = first;
                    objects.emplace_back();
                    objects.back().first_unit = first;
                }
                objects.back().load = op == 0x15 ? -1 : int32_t(i);
                placed = false;
                live = 0;
                at = Affine{};
                root = op == 0x15 ? Affine{} : affine_of(op, p);
                continue;
            }
            if (const int w = walk.written(s, i, mode); w >= 0) {
                place();
                slots[w] = at;
                live = std::max(live, used_until[i]);
            } else if (const int r = walk.read(s, i, mode); r >= 0) {
                at = slots[r];
            } else if (is_blended(op)) {
                apply_position(op, p, &at);
            }
        }
        unit.located = at.known;
        std::copy_n(at.m + 9, 3, unit.at);
    }
    if (objects.empty()) return;
    place();
    objects.back().end_unit = uint32_t(units.size());
    for (Object& o : objects) {
        o.signature = 1469598103934665603ull;
        for (uint32_t u = o.first_unit; u < o.end_unit; ++u) {
            o.signature = mix(o.signature, uint32_t(units[u].signature));
            o.signature = mix(o.signature, uint32_t(units[u].signature >> 32));
        }
    }

    // The camera: what most objects in perspective load. When each loads
    // another one, the camera is part of their places and is not known.
    index->camera = index->projection = -1;
    uint32_t most = 0;
    struct Seen { int32_t load; uint32_t count; int32_t projection; };
    static thread_local std::vector<Seen> seen;
    seen.clear();
    for (const Object& o : objects) {
        if (o.load < 0 || o.reach < 0) continue;
        auto it = std::find_if(seen.begin(), seen.end(), [&](const Seen& x) {
            return same_command(s, uint32_t(x.load), s, uint32_t(o.load));
        });
        if (it == seen.end()) {
            if (seen.size() == 16) continue;
            it = seen.insert(seen.end(), {o.load, 0, o.projection});
        }
        if (++it->count > most) {
            most = it->count;
            index->camera = it->load;
            index->projection = it->projection;
        }
    }
    if (most == 1 && seen.size() > 1) index->camera = index->projection = -1;
    for (Object& o : objects) {
        if (o.load < 0) continue;
        const uint32_t load = uint32_t(o.load);
        o.camera = index->camera >= 0 && same_command(s, uint32_t(index->camera), s, load);
        if (o.camera) continue;
        Affine local;
        std::copy_n(o.place, 12, local.m);
        std::copy_n(combine(local, affine_of(s.ops[load], params_of(s, load))).m, 12, o.place);
    }
}

NdsGxStreamIndex& index_of(const NdsGxStream& s) {
    NdsGxStreamIndex& index = s.index;
    if (index.valid) return index;
    matrix_modes(s, &index.modes);
    split_units(s, index.modes, &index.units, &index.matrices);
    index.poses.assign(index.matrices.size(), Pose{});
    find_objects(s, &index);
    index.by_signature.clear();
    for (uint32_t i = 0; i < index.objects.size(); ++i)
        index.by_signature.emplace_back(index.objects[i].signature, i);
    std::sort(index.by_signature.begin(), index.by_signature.end());
    index.valid = true;
    return index;
}

// How far apart two objects are: the way between them, and their turn as if
// at a twentieth of their distance from the eye.
float distance(const Object& a, const Object& b) {
    float way = 0, turn = 0;
    for (int i = 9; i < 12; ++i) way += (a.place[i] - b.place[i]) * (a.place[i] - b.place[i]);
    for (int i = 0; i < 9; ++i) turn += (a.place[i] - b.place[i]) * (a.place[i] - b.place[i]);
    const float arm = 0.05f * std::max(1.f, b.reach);
    return std::sqrt(way + turn * arm * arm);
}

// The most one thing moves in one image, as a part of its distance from the
// eye. In Dragon Quest IX's field the fastest move by 0.018 of it, and the
// tiles a grotto is made of are 0.1 apart: taking a neighbour for the same
// tile throws it across the view.
constexpr float kMaxWay = 0.05f;
// For two objects whose commands differ.
constexpr float kMaxWayAltered = 0.025f;

float limit_of(const Object& a, const Object& b, float part) {
    // With no perspective, or no camera to tell its movement from theirs, the
    // entries decide (plausible()).
    if (a.reach < 0 || b.reach < 0 || !a.camera || !b.camera) return 1e30f;
    return part * std::max(a.reach, b.reach);
}

// Pairs the objects of `of_a` and `of_b` that are each other's nearest, or as
// near as it. Both lists in drawing order, which decides between equals.
void pair_nearest(const std::vector<Object>& a, const std::vector<uint32_t>& of_a,
                  const std::vector<Object>& b, const std::vector<uint32_t>& of_b, float part,
                  std::vector<int32_t>* b_to_a, std::vector<uint8_t>* a_used) {
    // Most things stand still: no search for those.
    size_t left = 0;
    for (size_t j = 0, i = 0; j < of_b.size(); ++j) {
        const Object& ob = b[of_b[j]];
        if ((*b_to_a)[of_b[j]] >= 0) continue;
        bool found = false;
        for (size_t n = 0; n < of_a.size() && !found; ++n) {
            const size_t k = (i + n) % of_a.size();
            const Object& oa = a[of_a[k]];
            if ((*a_used)[of_a[k]] || oa.camera != ob.camera ||
                std::memcmp(oa.place, ob.place, sizeof oa.place) != 0)
                continue;
            (*b_to_a)[of_b[j]] = int32_t(of_a[k]);
            (*a_used)[of_a[k]] = 1;
            i = k + 1;
            found = true;
        }
        left += !found;
    }
    if (left == 0) return;
    struct Candidate {
        float way;
        uint32_t b, a;
    };
    static thread_local std::vector<Candidate> candidates;
    static thread_local std::vector<float> nearest_to_a;
    candidates.clear();
    // The nearest of all, matched ones too: what is nearest to a thing that
    // stood still is another one.
    nearest_to_a.assign(of_a.size(), 1e30f);
    for (size_t k = 0; k < of_a.size(); ++k) {
        if ((*a_used)[of_a[k]]) continue;
        for (const uint32_t j : of_b)
            if (a[of_a[k]].camera == b[j].camera)
                nearest_to_a[k] = std::min(nearest_to_a[k], distance(a[of_a[k]], b[j]));
    }
    const auto as_near = [](float way, float nearest) { return way <= nearest * 1.01f + 0.002f; };
    for (const uint32_t j : of_b) {
        if ((*b_to_a)[j] >= 0) continue;
        float nearest = 1e30f;
        for (const uint32_t i : of_a)
            if (a[i].camera == b[j].camera) nearest = std::min(nearest, distance(a[i], b[j]));
        for (size_t k = 0; k < of_a.size(); ++k) {
            const uint32_t i = of_a[k];
            if ((*a_used)[i] || a[i].camera != b[j].camera) continue;
            const float way = distance(a[i], b[j]);
            if (as_near(way, nearest) && as_near(way, nearest_to_a[k]) &&
                way <= limit_of(a[i], b[j], part))
                candidates.push_back({way, j, i});
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& l, const Candidate& r) {
        return l.way != r.way ? l.way < r.way : (l.b != r.b ? l.b < r.b : l.a < r.a);
    });
    for (const Candidate& c : candidates) {
        if ((*b_to_a)[c.b] >= 0 || (*a_used)[c.a]) continue;
        (*b_to_a)[c.b] = int32_t(c.a);
        (*a_used)[c.a] = 1;
    }
}

// Which object of `a` each of b's is, or -1.
void match_objects(const NdsGxStreamIndex& a, const NdsGxStreamIndex& b,
                   std::vector<int32_t>* b_to_a) {
    static thread_local std::vector<uint8_t> a_used;
    static thread_local std::vector<uint32_t> of_a, of_b;
    b_to_a->assign(b.objects.size(), -1);
    a_used.assign(a.objects.size(), 0);
    size_t i = 0;
    for (size_t j = 0; j < b.by_signature.size();) {
        const uint64_t signature = b.by_signature[j].first;
        of_a.clear();
        of_b.clear();
        for (; j < b.by_signature.size() && b.by_signature[j].first == signature; ++j)
            of_b.push_back(b.by_signature[j].second);
        while (i < a.by_signature.size() && a.by_signature[i].first < signature) ++i;
        for (; i < a.by_signature.size() && a.by_signature[i].first == signature; ++i)
            of_a.push_back(a.by_signature[i].second);
        if (!of_a.empty())
            pair_nearest(a.objects, of_a, b.objects, of_b, kMaxWay, b_to_a, &a_used);
    }
    of_a.clear();
    of_b.clear();
    for (uint32_t k = 0; k < a.objects.size(); ++k)
        if (!a_used[k]) of_a.push_back(k);
    for (uint32_t k = 0; k < b.objects.size(); ++k)
        if ((*b_to_a)[k] < 0) of_b.push_back(k);
    if (!of_a.empty() && !of_b.empty())
        pair_nearest(a.objects, of_a, b.objects, of_b, kMaxWayAltered, b_to_a, &a_used);
}

bool same_shape(const NdsGxStream& a, const Unit& ua, const NdsGxStream& b, const Unit& ub) {
    return ua.signature == ub.signature && ua.end - ua.begin == ub.end - ub.begin &&
           ua.matrices == ub.matrices &&
           std::memcmp(&a.ops[ua.begin], &b.ops[ub.begin], ub.end - ub.begin) == 0;
}

// The units of two matched objects that are the same, in order.
void match_units(const NdsGxStream& a, const Object& oa, const NdsGxStream& b, const Object& ob,
                 std::vector<int32_t>* b_to_a) {
    const bool identical = oa.signature == ob.signature;
    const float limit = limit_of(oa, ob, kMaxWay);
    uint32_t next = oa.first_unit;
    for (uint32_t u = ob.first_unit; u < ob.end_unit && next < oa.end_unit; ++u) {
        const Unit& ub = b.index.units[u];
        const uint32_t last = identical ? next + 1 : std::min(oa.end_unit, next + 16);
        for (uint32_t v = next; v < last; ++v) {
            const Unit& ua = a.index.units[v];
            if (!same_shape(a, ua, b, ub)) continue;
            if (!identical && ua.located && ub.located) {
                float way = 0;
                for (int k = 0; k < 3; ++k)
                    way = std::max(way, std::fabs(ua.at[k] - ub.at[k]));
                if (way > limit) continue;
            }
            (*b_to_a)[u] = int32_t(v);
            next = v + 1;
            break;
        }
        if (identical && (*b_to_a)[u] < 0) ++next;
    }
}

// Brings what `b` shows through its camera to where a's camera saw it:
// the inverse of b's camera, then a's.
struct ViewBack {
    bool valid = false;
    double m[12] = {};

    ViewBack(const NdsGxStream& a, const NdsGxStream& b) {
        const uint32_t i = uint32_t(a.index.camera), j = uint32_t(b.index.camera);
        double ca[12], cb[12], inverse[12];
        const auto read = [](const NdsGxStream& s, uint32_t c, double* out) {
            const int stride = s.ops[c] == 0x16 ? 4 : 3;
            for (int k = 0; k < 12; ++k)
                out[k] = params_of(s, c)[k / 3 * stride + k % 3] / 4096.0;
        };
        read(a, i, ca);
        read(b, j, cb);
        double det = 0;
        for (int k = 0; k < 3; ++k)
            det += cb[k] * (cb[3 + (k + 1) % 3] * cb[6 + (k + 2) % 3] -
                            cb[3 + (k + 2) % 3] * cb[6 + (k + 1) % 3]);
        if (std::fabs(det) < 1e-6) return;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) {
                const int r1 = (c + 1) % 3 * 3, r2 = (c + 2) % 3 * 3;
                const int c1 = (r + 1) % 3, c2 = (r + 2) % 3;
                inverse[r * 3 + c] = (cb[r1 + c1] * cb[r2 + c2] - cb[r1 + c2] * cb[r2 + c1]) / det;
            }
        for (int c = 0; c < 3; ++c)
            inverse[9 + c] = -(cb[9] * inverse[c] + cb[10] * inverse[3 + c] + cb[11] * inverse[6 + c]);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                m[r * 3 + c] = inverse[r * 3] * ca[c] + inverse[r * 3 + 1] * ca[3 + c] +
                               inverse[r * 3 + 2] * ca[6 + c] + (r == 3 ? ca[9 + c] : 0);
        valid = true;
    }

    // A load's parameters.
    void apply(uint8_t op, const int32_t* p, int32_t* out) const {
        const int stride = op == 0x16 ? 4 : 3;
        std::copy_n(p, op == 0x16 ? 16 : 12, out);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c) {
                const int32_t* row = p + r * stride;
                out[r * stride + c] = int32_t(std::llround(
                    row[0] * m[c] + row[1] * m[3 + c] + row[2] * m[6 + c] +
                    (r == 3 ? m[9 + c] * 4096 : 0)));
            }
    }
};

// A 4x4 matrix halfway, or b's own when the two are not one thing moving.
void blend_matrix(const int32_t* a, const int32_t* b, float t, int32_t* out) {
    int32_t mid[16];
    Pose pose_a, pose_b;
    // A 4x4 load (0x16) has the layout of a stored matrix.
    if (std::memcmp(a, b, sizeof mid) != 0 &&
        blend_command(0x16, a, b, 16, t, mid, &pose_a, &pose_b))
        std::copy_n(mid, 16, out);
    else std::copy_n(b, 16, out);
}

void blend_state(const NdsGxGeometryState& a, const NdsGxGeometryState& b, float t,
                 uint32_t slots, NdsGxGeometryState* out) {
    *out = b;
    blend_matrix(a.proj, b.proj, t, out->proj);
    blend_matrix(a.pos, b.pos, t, out->pos);
    blend_matrix(a.vec, b.vec, t, out->vec);
    blend_matrix(a.proj_stack, b.proj_stack, t, out->proj_stack);
    for (int i = 0; i < 32; ++i) {
        // The others are written before they are read.
        if (!(slots >> i & 1u)) continue;
        blend_matrix(a.pos_stack[i], b.pos_stack[i], t, out->pos_stack[i]);
        blend_matrix(a.vec_stack[i], b.vec_stack[i], t, out->vec_stack[i]);
    }
}

class NullRenderer final : public melonDS::Renderer3D {
public:
    NullRenderer() : Renderer3D(false) {}
    void Reset(melonDS::GPU&) override {}
    void RenderFrame(melonDS::GPU&) override {}
    melonDS::u32* GetLine(int) override { return line_; }

private:
    melonDS::u32 line_[448] = {};
};

void put_bytes(std::vector<uint8_t>* out, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + size);
}

template <typename T>
void put(std::vector<uint8_t>* out, const T& value) {
    put_bytes(out, &value, sizeof(value));
}

template <typename T>
bool get(FILE* file, T* value) {
    return std::fread(value, sizeof(*value), 1, file) == 1;
}

}  // namespace

void nds_gx_capture_state(const GPU3D& g, NdsGxGeometryState* s) {
    *s = NdsGxGeometryState{};
    s->matrix_mode = g.MatrixMode;
    std::memcpy(s->proj, g.ProjMatrix, sizeof(s->proj));
    std::memcpy(s->pos, g.PosMatrix, sizeof(s->pos));
    std::memcpy(s->vec, g.VecMatrix, sizeof(s->vec));
    std::memcpy(s->tex, g.TexMatrix, sizeof(s->tex));
    std::memcpy(s->proj_stack, g.ProjMatrixStack, sizeof(s->proj_stack));
    std::memcpy(s->pos_stack, g.PosMatrixStack, sizeof(s->pos_stack));
    std::memcpy(s->vec_stack, g.VecMatrixStack, sizeof(s->vec_stack));
    std::memcpy(s->tex_stack, g.TexMatrixStack, sizeof(s->tex_stack));
    s->proj_sp = g.ProjMatrixStackPointer;
    s->pos_sp = g.PosMatrixStackPointer;
    s->tex_sp = g.TexMatrixStackPointer;
    std::memcpy(s->viewport, g.Viewport, sizeof(s->viewport));
    s->polygon_mode = g.PolygonMode;
    std::memcpy(s->cur_vertex, g.CurVertex, sizeof(s->cur_vertex));
    std::memcpy(s->vertex_color, g.VertexColor, sizeof(s->vertex_color));
    std::memcpy(s->tex_coords, g.TexCoords, sizeof(s->tex_coords));
    std::memcpy(s->raw_tex_coords, g.RawTexCoords, sizeof(s->raw_tex_coords));
    std::memcpy(s->normal, g.Normal, sizeof(s->normal));
    std::memcpy(s->light_direction, g.LightDirection, sizeof(s->light_direction));
    std::memcpy(s->spec_recip, g.SpecRecip, sizeof(s->spec_recip));
    std::memcpy(s->light_color, g.LightColor, sizeof(s->light_color));
    std::memcpy(s->mat_diffuse, g.MatDiffuse, sizeof(s->mat_diffuse));
    std::memcpy(s->mat_ambient, g.MatAmbient, sizeof(s->mat_ambient));
    std::memcpy(s->mat_specular, g.MatSpecular, sizeof(s->mat_specular));
    std::memcpy(s->mat_emission, g.MatEmission, sizeof(s->mat_emission));
    s->use_shininess = g.UseShininessTable ? 1 : 0;
    std::memcpy(s->shininess, g.ShininessTable, sizeof(s->shininess));
    s->polygon_attr = g.PolygonAttr;
    s->cur_polygon_attr = g.CurPolygonAttr;
    s->tex_param = g.TexParam;
    s->tex_palette = g.TexPalette;
    s->zero_dot_w_limit = g.ZeroDotWLimit;
    s->flush_attributes = g.FlushAttributes;
    s->vertex_num = g.VertexNum;
    s->vertex_num_in_poly = g.VertexNumInPoly;
    s->num_consecutive_polygons = g.NumConsecutivePolygons;
    s->render_width = g.GetRenderViewWidth();
    s->guest_wide = g.GetGuestWideProjection() ? 1 : 0;
    s->render_height = g.GetRenderHeight();
    std::memcpy(s->temp_vertices, g.TempVertexBuffer, sizeof(s->temp_vertices));
}

void nds_gx_apply_state(const NdsGxGeometryState& s, GPU3D* out) {
    GPU3D& g = *out;
    g.MatrixMode = s.matrix_mode;
    g.UiMark = false;  // an image starts unmarked
    std::memcpy(g.ProjMatrix, s.proj, sizeof(s.proj));
    std::memcpy(g.PosMatrix, s.pos, sizeof(s.pos));
    std::memcpy(g.VecMatrix, s.vec, sizeof(s.vec));
    std::memcpy(g.TexMatrix, s.tex, sizeof(s.tex));
    std::memcpy(g.ProjMatrixStack, s.proj_stack, sizeof(s.proj_stack));
    std::memcpy(g.PosMatrixStack, s.pos_stack, sizeof(s.pos_stack));
    std::memcpy(g.VecMatrixStack, s.vec_stack, sizeof(s.vec_stack));
    std::memcpy(g.TexMatrixStack, s.tex_stack, sizeof(s.tex_stack));
    g.ProjMatrixStackPointer = s.proj_sp;
    g.PosMatrixStackPointer = s.pos_sp;
    g.TexMatrixStackPointer = s.tex_sp;
    g.ClipMatrixDirty = true;
    std::memcpy(g.Viewport, s.viewport, sizeof(s.viewport));
    g.PolygonMode = s.polygon_mode;
    std::memcpy(g.CurVertex, s.cur_vertex, sizeof(s.cur_vertex));
    std::memcpy(g.VertexColor, s.vertex_color, sizeof(s.vertex_color));
    std::memcpy(g.TexCoords, s.tex_coords, sizeof(s.tex_coords));
    std::memcpy(g.RawTexCoords, s.raw_tex_coords, sizeof(s.raw_tex_coords));
    std::memcpy(g.Normal, s.normal, sizeof(s.normal));
    std::memcpy(g.LightDirection, s.light_direction, sizeof(s.light_direction));
    std::memcpy(g.SpecRecip, s.spec_recip, sizeof(s.spec_recip));
    std::memcpy(g.LightColor, s.light_color, sizeof(s.light_color));
    std::memcpy(g.MatDiffuse, s.mat_diffuse, sizeof(s.mat_diffuse));
    std::memcpy(g.MatAmbient, s.mat_ambient, sizeof(s.mat_ambient));
    std::memcpy(g.MatSpecular, s.mat_specular, sizeof(s.mat_specular));
    std::memcpy(g.MatEmission, s.mat_emission, sizeof(s.mat_emission));
    g.UseShininessTable = s.use_shininess != 0;
    std::memcpy(g.ShininessTable, s.shininess, sizeof(s.shininess));
    g.PolygonAttr = s.polygon_attr;
    g.CurPolygonAttr = s.cur_polygon_attr;
    g.TexParam = s.tex_param;
    g.TexPalette = s.tex_palette;
    g.ZeroDotWLimit = s.zero_dot_w_limit;
    g.FlushAttributes = s.flush_attributes;
    g.VertexNum = s.vertex_num;
    g.VertexNumInPoly = s.vertex_num_in_poly;
    g.NumConsecutivePolygons = s.num_consecutive_polygons;
    // A strip never continues into a new image.
    g.LastStripPolygon = nullptr;
    std::memcpy(g.TempVertexBuffer, s.temp_vertices, sizeof(s.temp_vertices));
    if (g.GetRenderViewWidth() != s.render_width) g.SetRenderWidth(s.render_width);
    g.SetGuestWideProjection(s.guest_wide != 0);
    if (g.GetRenderHeight() != s.render_height) g.SetRenderHeight(s.render_height);
}

void NdsGxRecorder::attach(GPU3D& gpu3d) {
    gpu3d.ExecObserver = &NdsGxRecorder::observe;
    gpu3d.ExecObserverContext = this;
    attached_ = true;
    valid_ = false;
}

void NdsGxRecorder::detach(GPU3D& gpu3d) {
    if (gpu3d.ExecObserverContext == this) {
        gpu3d.ExecObserver = nullptr;
        gpu3d.ExecObserverContext = nullptr;
    }
    attached_ = false;
    valid_ = false;
}

void NdsGxRecorder::observe(void* self, uint32_t command, const uint32_t* params,
                            uint32_t count) {
    NdsGxRecorder& r = *static_cast<NdsGxRecorder*>(self);
    NdsGxStream& s = *r.recording_;
    // Far past any real image; a game that never swaps must not grow this.
    // And once complete it may be in use by another thread.
    if (s.complete || s.ops.size() >= (1u << 20)) return;
    s.push(uint8_t(command), params, count);
    if (command != 0x50) return;
    s.complete = true;
    if (r.valid_ && r.completed_) r.completed_(r.completed_context_);
}

void NdsGxRecorder::restart(const GPU3D& gpu3d) {
    recording_->clear();
    nds_gx_capture_state(gpu3d, &recording_->start);
    valid_ = true;
}

bool NdsGxRecorder::after_vblank(const GPU3D& gpu3d, bool flushed, NdsGxStream* out) {
    if (!attached_ || !flushed) return false;
    const bool finished = valid_ && recording_->complete;
    if (finished) std::swap(*recording_, *out);
    restart(gpu3d);
    return finished;
}

bool NdsGxRecorder::after_vblank(const GPU3D& gpu3d, bool flushed,
                                 std::unique_ptr<NdsGxStream>* out) {
    if (!attached_ || !flushed) return false;
    const bool finished = valid_ && recording_->complete;
    if (finished) std::swap(recording_, *out);
    restart(gpu3d);
    return finished;
}

bool nds_gx_lerp_streams(const NdsGxStream& a, const NdsGxStream& b, float t,
                         NdsGxStream* out, NdsGxLerpStats* stats,
                         std::vector<NdsGxUnitMatch>* report) {
    NdsGxLerpStats local;
    NdsGxLerpStats& st = stats ? *stats : local;
    st = NdsGxLerpStats{};
    if (!a.complete || !b.complete || b.size() == 0) return false;

    NdsGxStreamIndex& index_a = index_of(a);
    NdsGxStreamIndex& index_b = index_of(b);
    st.units = index_b.units.size();
    st.commands = b.size();

    static thread_local std::vector<int32_t> objects, units;
    match_objects(index_a, index_b, &objects);
    units.assign(index_b.units.size(), -1);
    for (uint32_t o = 0; o < objects.size(); ++o)
        if (objects[o] >= 0)
            match_units(a, index_a.objects[size_t(objects[o])], b, index_b.objects[o], &units);

    // The camera and its projection, sent again for every object: blended once.
    struct Shared {
        int32_t a = -1, b = -1;
        bool moves = false;
        int32_t mid[16] = {};
    };
    const auto share = [&](int32_t i, int32_t j) {
        Shared s;
        if (i < 0 || j < 0 || a.ops[size_t(i)] != b.ops[size_t(j)]) return s;
        Pose pose_a, pose_b;
        s.moves = blend_command(b.ops[size_t(j)], params_of(a, uint32_t(i)),
                                params_of(b, uint32_t(j)), b.count(size_t(j)), t, s.mid, &pose_a,
                                &pose_b);
        s.a = i;
        s.b = j;
        return s;
    };
    const Shared camera = share(index_a.camera, index_b.camera);
    const Shared projection = share(index_a.projection, index_b.projection);
    // A cut: the camera is elsewhere.
    if (camera.b >= 0 && !camera.moves) return false;

    out->index.valid = false;
    out->ops = b.ops;
    out->first = b.first;
    out->params = b.params;
    out->complete = true;

    std::unique_ptr<ViewBack> back;  // rarely needed
    if (report) report->assign(index_b.units.size(), NdsGxUnitMatch{});
    size_t moving_objects = 0, found_objects = 0;
    for (uint32_t o = 0; o < objects.size(); ++o) {
        const Object& object = index_b.objects[o];
        bool moving = false;
        for (uint32_t u = object.first_unit; u < object.end_unit; ++u) {
            const Unit& ub = index_b.units[u];
            const Unit* ua = units[u] >= 0 ? &index_a.units[size_t(units[u])] : nullptr;
            bool whole = ua != nullptr;
            for (uint32_t k = 0; ub.moving && k < ub.matrices; ++k) {
                const uint32_t mb = ub.first_matrix + k, j = index_b.matrices[mb];
                const uint8_t mode = index_b.modes[j];
                if (mode == 3) continue;
                const int32_t* pb = params_of(b, j);
                auto* po = reinterpret_cast<int32_t*>(&out->params[b.first[j]]);
                const uint32_t ma = ua ? ua->first_matrix + k : 0;
                const uint32_t i = ua ? index_a.matrices[ma] : 0;
                const Shared& shared = mode == 0 ? projection : camera;
                if (shared.moves && is_load(b.ops[j]) &&
                    same_command(b, uint32_t(shared.b), b, j) &&
                    (!ua || same_command(a, uint32_t(shared.a), a, i))) {
                    std::copy_n(shared.mid, b.count(j), po);
                    continue;
                }
                if (ua && a.count(i) == b.count(j) &&
                    blend_command(b.ops[j], params_of(a, i), pb, b.count(j), t, po,
                                  &index_a.poses[ma], &index_b.poses[mb]))
                    continue;
                // b's own. A skinned joint comes with b's camera in it, which
                // is taken out as if the joint had stood still.
                whole = false;
                if (mode == 0 || !is_load(b.ops[j]) || !object.camera || camera.b < 0) continue;
                if (!back) back = std::make_unique<ViewBack>(a, b);
                if (!back->valid) continue;
                int32_t before[16];
                Pose pose_a, pose_b;
                back->apply(b.ops[j], pb, before);
                blend_command(b.ops[j], before, pb, b.count(j), t, po, &pose_a, &pose_b);
            }
            if (ub.moving) {
                moving = true;
                ++st.moving_units;
                st.blended_units += whole;
            }
            if (report) {
                NdsGxUnitMatch& r = (*report)[u];
                r.begin = ub.begin;
                r.end = ub.end;
                r.object = int32_t(o);
                r.a_begin = ua ? int32_t(ua->begin) : -1;
                r.status = !ub.moving         ? NdsGxUnitStatus::Still
                           : whole            ? NdsGxUnitStatus::Blended
                           : ua               ? NdsGxUnitStatus::Implausible
                           : objects[o] >= 0  ? NdsGxUnitStatus::NoUnit
                                              : NdsGxUnitStatus::NoObject;
            }
        }
        moving_objects += moving;
        found_objects += moving && objects[o] >= 0;
    }
    // Different scenes. With the camera known to have moved on, whatever is new
    // is in its place, and a quarter of the objects is enough.
    if (camera.b >= 0 ? found_objects * 4 < moving_objects
                      : st.blended_units * 2 < st.moving_units)
        return false;
    blend_state(a.start, b.start, t, index_b.start_slots, &out->start);
    return true;
}

NdsGxReplayer::NdsGxReplayer(melonDS::NDS& nds)
    : gpu_(std::make_unique<GPU3D>(nds, std::make_unique<NullRenderer>())) {
    gpu_->Reset();
}

NdsGxReplayer::~NdsGxReplayer() = default;

bool NdsGxReplayer::run(const NdsGxStream& stream) {
    GPU3D& g = *gpu_;
    g.FlushRequest = 0;
    g.NumVertices = 0;
    g.NumPolygons = 0;
    g.NumOpaquePolygons = 0;
    g.ExecParamCount = 0;
    g.GeometryEnabled = true;
    g.RenderingEnabled = true;
    nds_gx_apply_state(stream.start, &g);
    for (size_t i = 0; i < stream.size(); ++i) {
        const uint32_t n = stream.count(i);
        g.ExecuteReplayCommand(stream.ops[i], n ? &stream.params[stream.first[i]] : nullptr, n);
        if (g.FlushRequest) break;
    }
    if (!g.FlushRequest) return false;
    g.VBlank();
    return true;
}

melonDS::Polygon* const* NdsGxReplayer::polygons() const {
    return gpu_->RenderPolygonRAM.data();
}

uint32_t NdsGxReplayer::count() const { return gpu_->RenderNumPolygons; }

GPU3D& NdsGxReplayer::gpu() { return *gpu_; }

void nds_gx_trace_polygon(const Polygon& p, NdsGxTracePolygon* out) {
    *out = NdsGxTracePolygon{};
    out->attr = p.Attr;
    out->tex_param = p.TexParam;
    out->tex_palette = p.TexPalette;
    out->num_vertices = std::min<uint32_t>(p.NumVertices, 10);
    out->flags = (p.Translucent ? 1u : 0u) | (p.IsShadowMask ? 2u : 0u) |
                 (p.IsShadow ? 4u : 0u) | (p.FacingView ? 8u : 0u) |
                 (p.WBuffer ? 16u : 0u) | (p.Degenerate ? 32u : 0u) |
                 (p.Type == 1 ? 64u : 0u);
    for (uint32_t v = 0; v < out->num_vertices; ++v) {
        out->final_z[v] = p.FinalZ[v];
        out->final_w[v] = p.FinalW[v];
        out->vertices[v] = *p.Vertices[v];
    }
}

void nds_gx_trace_image(std::vector<uint8_t>* out, uint32_t vblank,
                        const NdsGxStream& stream, const GPU3D& gpu3d) {
    put_bytes(out, "GXCI", 4);
    put(out, vblank);
    put(out, uint32_t(sizeof(NdsGxGeometryState)));
    put(out, stream.start);
    put(out, uint32_t(stream.size()));
    put(out, uint32_t(stream.params.size()));
    put_bytes(out, stream.ops.data(), stream.ops.size());
    for (size_t i = 0; i < stream.size(); ++i) put(out, uint8_t(stream.count(i)));
    put_bytes(out, stream.params.data(), stream.params.size() * sizeof(uint32_t));
    put(out, uint32_t(gpu3d.RenderNumPolygons));
    for (uint32_t i = 0; i < gpu3d.RenderNumPolygons; ++i) {
        NdsGxTracePolygon p;
        nds_gx_trace_polygon(*gpu3d.RenderPolygonRAM[i], &p);
        put(out, p.attr);
        put(out, p.tex_param);
        put(out, p.tex_palette);
        put(out, p.num_vertices);
        put(out, p.flags);
        put(out, p.final_z);
        put(out, p.final_w);
        put_bytes(out, p.vertices, sizeof(Vertex) * p.num_vertices);
    }
}

void nds_gx_trace_image(FILE* file, uint32_t vblank, const NdsGxStream& stream,
                        const GPU3D& gpu3d) {
    std::vector<uint8_t> bytes;
    nds_gx_trace_image(&bytes, vblank, stream, gpu3d);
    std::fwrite(bytes.data(), 1, bytes.size(), file);
}

void nds_gx_trace_mark(FILE* file, uint32_t vblank, uint32_t mark) {
    std::vector<uint8_t> bytes;
    put_bytes(&bytes, "GXMK", 4);
    put(&bytes, vblank);
    put(&bytes, mark);
    std::fwrite(bytes.data(), 1, bytes.size(), file);
}

bool nds_gx_trace_read(FILE* file, NdsGxTraceImage* out) {
    char magic[4];
    out->marks.clear();
    for (;;) {
        if (std::fread(magic, 4, 1, file) != 1) return false;
        if (std::memcmp(magic, "GXMK", 4) != 0) break;
        uint32_t vblank = 0, mark = 0;
        if (!get(file, &vblank) || !get(file, &mark)) return false;
        (void)mark;
        out->marks.push_back(vblank);
    }
    if (std::memcmp(magic, "GXCI", 4) != 0) return false;
    uint32_t state_size = 0, commands = 0, params = 0, polygons = 0;
    if (!get(file, &out->vblank) || !get(file, &state_size) ||
        state_size != sizeof(NdsGxGeometryState) || !get(file, &out->stream.start) ||
        !get(file, &commands) || !get(file, &params))
        return false;
    NdsGxStream& s = out->stream;
    s.clear();
    s.ops.resize(commands);
    s.first.resize(commands);
    s.params.resize(params);
    std::vector<uint8_t> counts(commands);
    if (std::fread(s.ops.data(), 1, commands, file) != commands ||
        std::fread(counts.data(), 1, commands, file) != commands ||
        std::fread(s.params.data(), sizeof(uint32_t), params, file) != params)
        return false;
    uint32_t at = 0;
    for (uint32_t i = 0; i < commands; ++i) {
        s.first[i] = at;
        at += counts[i];
    }
    if (at != params) return false;
    s.complete = commands > 0 && s.ops.back() == 0x50;
    if (!get(file, &polygons) || polygons > melonDS::kMaxPolygons) return false;
    out->polygons.resize(polygons);
    for (NdsGxTracePolygon& p : out->polygons) {
        if (!get(file, &p.attr) || !get(file, &p.tex_param) || !get(file, &p.tex_palette) ||
            !get(file, &p.num_vertices) || p.num_vertices > 10 || !get(file, &p.flags) ||
            !get(file, &p.final_z) || !get(file, &p.final_w) ||
            std::fread(p.vertices, sizeof(Vertex), p.num_vertices, file) != p.num_vertices)
            return false;
    }
    return true;
}
