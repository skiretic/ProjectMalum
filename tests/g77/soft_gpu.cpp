// SPDX-License-Identifier: MIT
// Where the hardware facts come from: g77_jm.cpp for registers, Mesa's src/panfrost (MIT) for descriptors, formats and tiles.
#include "soft_gpu.h"
#include "mfv9_private.h"
#include "nir_exec.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace g77 {
namespace {
u32 bits(const u32 *w, unsigned word, unsigned bit, unsigned size) { return w[word] >> bit & (size == 32 ? ~0u : (1u << size) - 1); }
u64 addr(const u32 *w, unsigned word) { return w[word] | (u64)w[word + 1] << 32; }
float half_to_float(uint16_t h) { __fp16 f; memcpy(&f, &h, 2); return (float)f; }
uint16_t float_to_half(float f) { __fp16 h = (__fp16)f; uint16_t u; memcpy(&u, &h, 2); return u; }
float as_float(u32 u) { float f; memcpy(&f, &u, 4); return f; }
u32 as_u32(float f) { u32 u; memcpy(&u, &f, 4); return u; }
float to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float to_srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f; }
float unorm8(float f) { return f > 0 ? std::floor(std::min(f, 1.0f) * 255.0f + 0.5f) / 255.0f : 0.0f; }

struct Pixel { u32 w[4]; };
// A pixel or an attribute in memory; 'type' is the hardware's number
struct Format {
    enum { Snorm = 3, Uint, Unorm, Int };
    u32 type, kind, n, size; // size: 3, 4, 5: bits of an integer, or of a float in the place of snorm or unorm: 7
    explicit Format(u32 t) : type(t), kind(t / 32), n(t / 8 % 4 + 1), size(t % 8) {}
    u32 one() const {
        if (word() || type == 237) return 4;
        if (kind < Snorm || kind > Int) return 0;
        return size == 3 ? 1 : size == 4 ? 2 : size == 5 ? 4 : size != 7 ? 0 : kind == Unorm ? 4 : kind == Int ? 2 : 0;
    }
    bool word() const { return type == 67 || type == 71 || type == 89 || type == 91; } // all components in one: RGB10A2 (71: whole numbers), floats of 11, 11 and 10 bits, RGB9E5
    u32 bytes() const { return word() ? 4 : one() * n; }
    bool integer() const { return type == 71 || (!word() && size != 7 && (kind == Uint || kind == Int)); }
    void read(const uint8_t *p, u32 out[4]) const {
        out[0] = out[1] = out[2] = 0;
        out[3] = integer() ? 1 : as_u32(1.0f);
        if (type == 67) {
            u32 v;
            memcpy(&v, p, 4);
            for (int i = 0; i < 4; i++) out[i] = as_u32(i < 3 ? (v >> 10 * i & 1023) / 1023.0f : (v >> 30) / 3.0f);
            return;
        }
        if (word()) {
            u32 v;
            memcpy(&v, p, 4);
            for (int i = 0; type == 71 && i < 4; i++) out[i] = i < 3 ? v >> 10 * i & 1023 : v >> 30;
            if (type == 71) return;
            for (int i = 0; i < 3; i++) {
                const u32 c = v >> (type == 91 ? 9 : 11) * i;
                out[i] = type == 91 ? as_u32(std::ldexp((float)(c & 511), (int)(v >> 27) - 24)) : as_u32(half_to_float((uint16_t)(i < 2 ? (c & 2047) << 4 : (c & 1023) << 5)));
            }
            return;
        }
        for (u32 i = 0; i < n; i++) {
            u32 v = 0;
            memcpy(&v, p + i * one(), one());
            const u32 up = 32 - 8 * one();
            const int32_t s = (int32_t)(v << up) >> up;
            if (size == 7) out[i] = kind == Unorm ? v : as_u32(half_to_float((uint16_t)v));
            else if (kind == Uint) out[i] = v;
            else if (kind == Int) out[i] = (u32)s;
            else if (kind == Unorm) out[i] = as_u32((float)(v / (double)(0xffffffffu >> up)));
            else out[i] = as_u32(std::max(-1.0f, (float)(s / (double)(0x7fffffffu >> up))));
        }
    }
    void write(uint8_t *p, const u32 in[4]) const {
        u32 all = 0;
        if (type == 89) { // no sign; towards zero
            for (int i = 0; i < 3; i++) {
                const float x = as_float(in[i]);
                const u32 h = x > 0 ? float_to_half(std::min(x, 65024.0f)) : 0;
                all |= (i < 2 ? h >> 4 : h >> 5) << 11 * i;
            }
        } else if (type == 71) {
            for (int i = 0; i < 4; i++) all |= std::min(in[i], i < 3 ? 1023u : 3u) << 10 * i;
        } else CHECK(!word(), "not written here: format %u", type);
        if (word()) { memcpy(p, &all, 4); return; }
        for (u32 i = 0; i < n; i++) {
            const u32 up = 32 - 8 * one();
            const u32 most = 0xffffffffu >> up, half = 0x7fffffffu >> up;
            const double x = as_float(in[i]);
            u32 v;
            if (size == 7) v = kind == Unorm ? in[i] : float_to_half(as_float(in[i]));
            else if (kind == Uint) v = std::min(in[i], most);
            else if (kind == Int) v = (u32)std::clamp<int64_t>((int32_t)in[i], -(int64_t)half - 1, half);
            else if (kind == Unorm) v = x > 0 ? (u32)std::llrint(std::min(x, 1.0) * most) : 0;
            else v = x == x ? (u32)(int32_t)std::llrint(std::clamp(x, -1.0, 1.0) * half) : 0;
            memcpy(p + i * one(), &v, one());
        }
    }
};

// Pixels in tiles of 16x16: where one is in its tile. As Mesa's pan_tiling.c, but bit by bit.
static u32 in_tile(u32 x, u32 y) {
    u32 at = 0;
    for (int i = 0; i < 4; i++) at |= ((x ^ y) >> i & 1) << 2 * i | (y >> i & 1) << (2 * i + 1);
    return at;
}
// AFBC here: the places and headers of the real thing, but the pixels of a block lie behind its header's offset uncompressed, and the
// header tells how they were written. So the model finds a reader and a writer that disagree; what the hardware compresses, it can't tell.
static std::atomic<uint64_t> soft_gpu_planes[3]; // quads read from rows, tiles, AFBC
extern "C" uint64_t host_plane_reads(int kind) { return soft_gpu_planes[kind]; }
struct Afbc { u32 offset, cpp, mode, mark; };
static u32 afbc_mark(bool ytr) { return 0xafbc0000u | ytr; }
static u32 afbc_cpp(u32 mode) { return mode == 0 ? 1 : mode == 3 ? 2 : mode == 10 || mode == 11 ? 4 : 0; }
struct Target {
    u32 layout = 2, body = 0, mode = 0; // 1: tiles, 2: rows, 12: AFBC
    bool ytr = false;
    u32 internal, writeback, swizzle, stride, clear[4];
    u64 base;
    bool store, clean_store, srgb;
    u32 one = 0; // only the first sample is written
    u32 each = 0, average = 0; // 4 samples: from one to the next; or what is written is their average
    std::vector<Pixel> px;
    std::vector<uint8_t> defined; // per sample of a pixel: loaded, cleared or drawn
    bool raw() const { return internal >= 32; }
    bool unorm() const { return internal <= 2; }
    u32 cpp() const { // 0: not known here
        switch (internal << 8 | writeback) {
        case 0x110: case 0x2000: return 1;
        case 0x111: case 0x1010: case 0x2101: return 2;
        case 0x113: case 0x218: case 0x1111: case 0x1414: case 0x2203: return 4;
        case 0x1213: case 0x2305: return 8;
        case 0x2407: return 16;
        default: return 0;
        }
    }
    u32 tile_bytes() const { return raw() ? cpp() : internal == 16 ? 2 : internal == 18 ? 8 : 4; }
    u32 tile_format() const {
        return (u32)srgb << 20 | (internal == 1 ? G77_TILE_RGBA8 : internal == 2 ? G77_TILE_RGB10A2 : internal == 16 ? 199u << 12
             : internal == 17 ? 207u << 12 : internal == 18 ? G77_TILE_RGBA16F : internal == 20 ? 89u << 12 : 0);
    }
    // bits as in memory: any format of their size will do
    bool takes(u32 conversion) const { return raw() ? !(conversion >> 20) && Format(conversion >> 12 & 255).bytes() == cpp() : conversion == tile_format(); }
    float kept(float v, int channel) const {
        if (internal == 2) { const float most = channel < 3 ? 1023 : 3; return v > 0 ? std::floor(std::min(v, 1.0f) * most + 0.5f) / most : 0; }
        if (internal == 20) {
            u32 in[4] = {}, out[4];
            uint8_t b[4];
            in[channel % 3] = as_u32(v), Format(89).write(b, in), Format(89).read(b, out);
            return channel < 3 ? as_float(out[channel]) : 1;
        }
        if (internal > 2) return half_to_float(float_to_half(v));
        return srgb && channel < 3 ? to_linear(unorm8(to_srgb(std::max(v, 0.0f)))) : unorm8(v);
    }
};

// depth and stencil of the tile buffer, and where they go
struct Depth {
    u32 width = 0;
    std::vector<float> z;
    std::vector<uint8_t> s;
    u64 z_base = 0, s_base = 0;
    u32 z_stride = 0, s_stride = 0, z_each = 0, s_each = 0;
    u32 samples = 1;
    bool clean = false, z16 = false;
};
bool compare(u32 f, float a, float b) { return f == 7 || (f & 1 && a < b) || (f & 2 && a == b) || (f & 4 && a > b); }

// where the samples are, in 1/256 of a pixel from its corner
const int64_t SAMPLE[4][2] = {{96, 32}, {224, 96}, {32, 160}, {160, 224}};

// one shader, with everything its descriptors name
struct Stage {
    SoftGpu &g;
    nx_program *p = nullptr;
    std::vector<u32> fau;
    u64 tables = 0;
    unsigned table_count = 0;
    u32 attribute_offset = 0;
    char error[256] = "";
    u64 shared = 0; // workgroup memory
    u32 shared_bytes = 0, shared_instances = 0;
    explicit Stage(SoftGpu &gpu) : g(gpu) {}

    bool open(const u32 *env, unsigned want_stage) {
        attribute_offset = env[0];
        tables = addr(env, 8) & ~63ull;
        table_count = env[8] & 63;
        CHECK(table_count % 4 == 0 && table_count, "resource tables come in fours");
        u32 spd[8], storage[8];
        const u64 at = addr(env, 10);
        CHECK(at && at % 32 == 0, "shader program descriptor %llx", at);
        g.get(at, spd, 32);
        CHECK(bits(spd, 0, 0, 4) == 8 && bits(spd, 0, 4, 4) == want_stage, "shader program: %08x", spd[0]);
        CHECK(addr(env, 12) && addr(env, 12) % 64 == 0);
        g.get(addr(env, 12), storage, 32);
        if (storage[2] | storage[3]) { // spilled registers; the NIR knows nothing of them
            const u64 stack = (addr(storage, 2) & ~(15ull << 60)) << 8;
            CHECK(bits(storage, 3, 28, 4) == 1 && stack && stack % 4096 == 0, "stacks: packed addressing, page aligned");
            u32 word;
            g.get(stack, &word, 4), g.get(stack + (16ull << (storage[0] & 31)) * 1024 * 23 - 4, &word, 4);
        } else {
            CHECK((storage[0] & 31) == 0);
        }
        if ((storage[1] & 31) != 31) {
            shared = addr(storage, 4), shared_instances = 1u << (storage[1] & 31);
            const u32 scale = bits(storage, 1, 8, 5);
            CHECK(want_stage == G77_STAGE_COMPUTE && shared && shared % 4096 == 0 && scale >= 8 && !bits(storage, 1, 5, 2), "workgroup memory");
            shared_bytes = 1u << (scale - 1);
        }
        CHECK(addr(spd, 2) && addr(spd, 2) < at);
        p = g.find(at);
        CHECK(p, "no program at %llx", at);
        fau.resize(2 * (env[1] & 255));
        if (fau.size()) {
            CHECK(addr(env, 14) && addr(env, 14) % 8 == 0);
            g.get(addr(env, 14), fau.data(), fau.size() * 4);
        }
        return p;
    }
    // the descriptor of 'bytes' that a handle names; false: outside of its table
    bool descriptor(u32 handle, void *to, unsigned bytes) {
        const unsigned t = handle >> 24, i = handle & 0xffffff;
        if (t >= table_count) return false;
        u32 r[4];
        g.get(tables + 16 * t, r, 16);
        if (!(r[1] >> 24 & 1) || (u64)(i + 1) * bytes > r[2]) return false;
        g.get((r[0] | (u64)(r[1] & 0xffffff) << 32) + i * bytes, to, bytes);
        return true;
    }
    void fill(nx_env &e) {
        e.ctx = this;
        e.fau = fau.data();
        e.fau_words = (u32)fau.size();
        e.error = error;
        e.load = [](void *c, uint64_t va, void *to, uint32_t n) { ((Stage *)c)->g.get(va, to, n); return true; };
        e.store = [](void *c, uint64_t va, const void *from, uint32_t n) { ((Stage *)c)->g.put(va, from, n); return true; };
        e.buffer = [](void *c, uint32_t handle, uint64_t *va, uint64_t *bytes) {
            u32 d[8];
            if (handle >> 24 == 62) { // the memory of a table, to read a texture's size
                Stage &s = *(Stage *)c;
                if ((handle & 0xffffff) >= s.table_count) return false;
                s.g.get(s.tables + 16 * (handle & 0xffffff), d, 16);
                *va = d[0] | (u64)(d[1] & 0xffffff) << 32, *bytes = d[2];
                return (d[1] >> 24 & 1) != 0;
            }
            if (!((Stage *)c)->descriptor(handle, d, 32) || bits(d, 0, 0, 4) != 9 || bits(d, 0, 4, 4) != 1) return false;
            *va = addr(d, 2);
            *bytes = d[1];
            return true;
        };
        fill_texture(e);
    }
    void fill_texture(nx_env &e);
};

struct VertexStage : Stage {
    using Stage::Stage;
    u64 packets = 0;
    u32 stride = 0;
    std::vector<float> *sizes = nullptr;
    void fill_vertex(nx_env &e) {
        fill(e);
        e.point_size = [](void *c, uint32_t vertex, uint16_t half) {
            auto *to = ((VertexStage *)c)->sizes;
            if (to && vertex < to->size()) (*to)[vertex] = half_to_float(half);
        };
        e.attribute = [](void *c, uint32_t handle, uint32_t vertex, uint32_t instance, uint32_t out[4]) -> int {
            VertexStage &s = *(VertexStage *)c;
            u32 a[8], b[8];
            // what is wrong, with the words found: whether something else was written there
            const auto wrong = [&](const char *what, const u32 *d) {
                snprintf(s.error, sizeof(s.error), "attribute %x of vertex %u, tables %llx: %s: %08x %08x %08x %08x %08x %08x %08x %08x", handle, vertex,
                         (unsigned long long)s.tables, what, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
                fprintf(stderr, "%s\n", s.error);
                return false;
            };
            memset(a, 0, sizeof(a)), memset(b, 0, sizeof(b));
            if (!s.descriptor(handle, a, 32)) return wrong("outside of its table", a);
            if (bits(a, 0, 0, 4) != 5) return wrong("no attribute", a);
            if (!s.descriptor(bits(a, 1, 0, 6) << 24 | a[3], b, 32)) return wrong("its buffer is outside of the table", a);
            if (bits(b, 0, 0, 4) != 9) return wrong("its buffer is none", b);
            const u32 type = bits(a, 0, 10, 22) >> 12;
            const unsigned n = Format(type).bytes();
            if (!n) return wrong("unknown format", a);
            const u32 frequency = bits(a, 1, 6, 2);
            const u32 kind = bits(a, 0, 4, 4), shift = bits(a, 1, 24, 5), more = bits(a, 1, 29, 1);
            CHECK(frequency < 2 && !(frequency && bits(a, 0, 8, 1)) && kind >= 1 && kind <= (frequency ? 3 : 1) && (kind > 1 || !(shift | more | a[5])) &&
                  (kind != 2 || !(more | a[5])), "attribute %08x %08x", a[0], a[1]);
            if (kind == 2) instance >>= shift;
            if (kind == 3) instance = (u32)((unsigned __int128)((u64)instance + more) * (a[5] | (u64)1 << 31) >> (32 + shift));
            const u64 at = (u64)a[4] * (frequency ? instance : vertex + (bits(a, 0, 8, 1) ? s.attribute_offset : 0)) + a[2];
            uint8_t data[16] = {};
            if (at + n <= b[1]) s.g.get(addr(b, 2) + at, data, n);
            Format(type).read(data, out);
            if ((bits(a, 0, 10, 22) & 0xfff) == 4) std::swap(out[0], out[2]);
            return !Format(type).integer() ? 1 : Format(type).kind == Format::Int ? 3 : 2;
        };
        e.vertex_out = [](void *c, bool varying, uint32_t vertex, uint32_t offset, const void *from, uint32_t n) {
            VertexStage &s = *(VertexStage *)c;
            const u32 at = (varying ? 16 : 0) + offset;
            if (at + n > (varying ? s.stride : 16)) return false;
            s.g.put(s.packets + (u64)vertex * s.stride + at, from, n);
            return true;
        };
    }
};

struct FragmentStage : Stage {
    using Stage::Stage;
    std::vector<Target> *targets = nullptr;
    u32 width = 0;
    std::vector<std::array<u32, 4>> blends;
    u32 varying_bytes = 0;
    std::vector<float> varyings[3];
    float w[3] = {1, 1, 1}, z[3] = {};
    double bary[NX_QUAD][3] = {};
    double sample_bary[4][NX_QUAD][3] = {}, step[2][3] = {}; // at the samples; and what a pixel to the right, and one down, adds
    u32 samples = 1, cover[NX_QUAD] = {}, raster[NX_QUAD] = {}, sample = 0;
    bool per_sample = false, alpha_to_coverage = false;
    std::array<double, 3> at_place(unsigned lane, unsigned place, u32 offset) const {
        std::array<double, 3> r;
        double dx = 0, dy = 0;
        if (place == 3) dx = (int16_t)(offset & 0xffff) / 256.0 - 0.5, dy = (int16_t)(offset >> 16) / 256.0 - 0.5;
        else if (samples == 4 && place == 2) dx = SAMPLE[sample][0] / 256.0 - 0.5, dy = SAMPLE[sample][1] / 256.0 - 0.5;
        else if (samples == 4 && place == 1 && raster[lane] != 15 && raster[lane]) { // the first covered one
            const int s = __builtin_ctz(raster[lane]);
            dx = SAMPLE[s][0] / 256.0 - 0.5, dy = SAMPLE[s][1] / 256.0 - 0.5;
        }
        for (int k = 0; k < 3; k++) r[k] = bary[lane][k] + dx * step[0][k] + dy * step[1][k];
        return r;
    }
    float inside[NX_QUAD][2] = {}; // a point
    u32 x = 0, y = 0;
    bool last = false; // the draw at the end of a tile: it reads any sample
    bool preload = false, front_ccw = false, cull_front = false, cull_back = false;

    // ---- depth and stencil
    Depth *zs = nullptr;
    u32 ds[8] = {}, kill = 2, update = 2, tested = 0;
    bool clip = false, front = true;
    int provokes = 0;
    float z0 = 0, z1 = 1; // near and far
    u32 written = 15;     // samples
    float slope = 0, unit = 0, emitted_z[NX_QUAD] = {};
    u32 emitted_s[NX_QUAD] = {};
    u64 count_at = 0, counted = 0; // samples that passed
    bool unannounced = false; // the shader gave depth or stencil, and the descriptor does not say so: the hardware waits forever
    bool counts_late() const { return kill == 3 || update == 3; }
    u32 count(u32 which, bool late) { if (count_at && late == counts_late()) counted += (u32)__builtin_popcount(which); return which; }
    // near and far: of a draw, not of what fills the tiles. The chip drops pixels by the depth descriptor, whatever the job says (seen on the G77, 2026-12-31).
    void load_depth(const u32 *dcd, bool near_far) {
        g.get(addr(dcd, 10), ds, 32);
        kill = bits(dcd, 0, 2, 2), update = bits(dcd, 0, 4, 2), clip = near_far && bits(ds, 4, 22, 1);
        CHECK(bits(ds, 4, 23, 2) == 1 || bits(ds, 4, 23, 2) == 2, "depth is clamped to %u", bits(ds, 4, 23, 2));
        z0 = as_float(dcd[6]), z1 = as_float(dcd[7]), written = dcd[1] & 15;
        CHECK((dcd[1] & 0xffff) == written * 0x1111 && (written == 15 || (samples == 4 && bits(dcd, 0, 20, 1) && !(dcd[0] & 1))), "samples that are not written: %x", dcd[1]);
        CHECK(z0 <= z1 && z0 >= 0 && z1 <= 1, "depth %f to %f", z0, z1);
        CHECK(bits(ds, 0, 0, 4) == 7 && addr(dcd, 10) % 32 == 0 && kill != 1 && update != 1, "depth descriptor");
        const u32 how = bits(dcd, 0, 14, 2);
        CHECK((how == 3 || !how) && !how == !addr(dcd, 14) && !(addr(dcd, 14) & 63), "samples are counted: %u, at %llx", how, addr(dcd, 14));
        count_at = addr(dcd, 14);
        const bool emits = nx_emits_depth(p), writes = bits(ds, 4, 27, 1) || ds[0] >> 31 || how;
        CHECK(!emits || (kill == 3 && update == 3), "%s emits depth, and the test is early", nx_name(p));
        CHECK(!(nx_discards(p) && writes) || update == 3, "%s discards, and depth or stencil is written before", nx_name(p));
        CHECK(!(dcd[0] & 1) || kill != 3, "%s: a late test, and what is below is killed before", nx_name(p));
        CHECK(zs || ((!writes || how) && !bits(ds, 4, 27, 1) && !(ds[0] >> 31) && ds[4] >> 29 == 7), "a depth test in a pass without depth");
    }
    float depth(unsigned lane, unsigned smp) const {
        double v = 0;
        for (int k = 0; k < 3; k++) v += (samples == 4 ? sample_bary[smp] : bary)[lane][k] * z[k];
        if (bits(ds, 4, 28, 1)) {
            float bias = as_float(ds[5]) * unit + as_float(ds[6]) * slope;
            const float limit = as_float(ds[7]);
            if (limit > 0) bias = std::min(bias, limit);
            if (limit < 0) bias = std::max(bias, limit);
            v += bias;
        }
        return (float)v;
    }
    // One sample. 'write': depth and stencil change; what fails changes stencil in any case.
    bool test(unsigned lane, unsigned smp, bool write) {
        const size_t at = ((size_t)(y + (lane >> 1)) * zs->width + x + (lane & 1)) * samples + smp;
        float z = bits(ds, 4, 25, 2) == 3 ? emitted_z[lane] : depth(lane, smp);
        z = bits(ds, 4, 23, 2) == 2 ? std::clamp(z, z0, z1) : std::clamp(z, 0.0f, 1.0f);
        const bool depth_ok = compare(ds[4] >> 29, z, zs->z[at]);
        uint8_t &s = zs->s[at];
        if (ds[0] >> 31) {
            const unsigned f = front ? 0 : 1, face = ds[0] >> (4 + 12 * f), mask = ds[1] >> (16 + 8 * f) & 255, change = ds[1] >> 8 * f & 255;
            const u32 ref = ds[0] >> 30 & 1 ? emitted_s[lane] & 255 : ds[2] >> 8 * f & 255;
            const bool stencil_ok = compare(face & 7, ref & mask, s & mask);
            const u32 op = face >> (!stencil_ok ? 3 : !depth_ok ? 6 : 9) & 7;
            const u32 made[8] = {s, ref, 0, ~(u32)s, s + 1u, s - 1u, std::min(s + 1u, 255u), s ? s - 1u : 0u};
            if (write || !stencil_ok || !depth_ok) s = (uint8_t)((s & ~change) | (made[op] & change));
            if (!stencil_ok) return false;
        }
        if (depth_ok && write && bits(ds, 4, 27, 1)) zs->z[at] = z;
        return depth_ok;
    }
    u32 tests(unsigned lane, u32 which, bool write) {
        for (unsigned k = 0; k < samples; k++) if (which >> k & 1 && !test(lane, k, write)) which &= ~(1u << k);
        return which;
    }
    // before the shader: what is left of 'cover'
    void early() {
        for (unsigned l = 0; l < NX_QUAD; l++) {
            if (clip) for (unsigned k = 0; k < samples; k++) if (cover[l] >> k & 1) { const float v = depth(l, k); if (v < z0 || v > z1) cover[l] &= ~(1u << k); }
            cover[l] &= written;
            if (kill != 3) cover[l] = tests(l, cover[l], update != 3);
        }
    }
    void fill_depth(nx_env &e) {
        e.atest = [](void *c, unsigned lane, uint32_t which, float alpha) -> uint32_t {
            FragmentStage &s = *(FragmentStage *)c;
            s.tested |= 1u << lane;
            if (s.alpha_to_coverage) { // so many of the four; the hardware's choice is not known here
                static const uint8_t some[5] = {0, 1, 9, 11, 15};
                which &= some[(int)(std::clamp(alpha, 0.0f, 1.0f) * 4 + 0.5f)];
            }
            if (nx_emits_depth(s.p)) return which;
            return s.count(!s.zs || (s.kill != 3 && s.update != 3) ? which : s.tests(lane, which, true), true);
        };
        e.emit = [](void *c, unsigned lane, uint32_t which, const float *z, const uint32_t *stencil) -> uint32_t {
            FragmentStage &s = *(FragmentStage *)c;
            if ((z && bits(s.ds, 4, 25, 2) != 3) || (stencil && !bits(s.ds, 0, 30, 1))) s.unannounced = true;
            if (z) s.emitted_z[lane] = *z;
            if (stencil) s.emitted_s[lane] = *stencil;
            return s.count(!s.zs ? which : s.tests(lane, which, true), true);
        };
    }

    size_t place(unsigned lane, unsigned smp) const { return ((size_t)(y + (lane >> 1)) * width + x + (lane & 1)) * samples + smp; }
    void define(unsigned target, unsigned lane, unsigned smp) { (*targets)[target].defined[place(lane, smp)] = 1; }
    Pixel &pixel(unsigned target, unsigned lane, unsigned smp) { return (*targets)[target].px[place(lane, smp)]; }
    void load_blends(const u32 *dcd) {
        const unsigned n = bits(dcd, 12, 0, 4);
        const u64 at = addr(dcd, 12) & ~15ull;
        CHECK(n == targets->size() && bits(dcd, 1, 16, 8) == (1u << n) - 1, "%u blend descriptors, %zu targets", n, targets->size());
        blends.resize(n);
        for (unsigned i = 0; i < n; i++) g.get(at + 16 * i, blends[i].data(), 16);
        const bool kills = dcd[0] & 1;
        for (unsigned i = 0; i < n; i++) {
            const u32 *b = blends[i].data(), mode = bits(b, 2, 0, 2);
            if (mode == 3) { CHECK(!kills, "a draw that leaves a target alone must not kill what is below"); continue; }
            CHECK(mode == 1 || mode == 2);
            const u32 rgb = bits(b, 1, 0, 12), a = bits(b, 1, 12, 12);
            const auto reads = [](u32 f) { return (f & 3) == 3 || (f >> 4 & 3) != 2 || (f >> 8 & 7) == 3 || (f >> 8 & 7) == 6; };
            CHECK(!(kills && (((reads(rgb) || reads(a)) && mode != 1) || b[1] >> 28 != 15)), "a draw that blends must not kill what is below");
            CHECK((mode == 2) == (bool)(b[0] & 1) || b[1] >> 28 != 15 || !(reads(rgb) || reads(a)), "load destination %u, mode %u, equation %08x", b[0] & 1, mode, b[1]);
            CHECK((*targets)[i].takes(bits(b, 3, 0, 22)), "blend format %x, tile buffer %x", bits(b, 3, 0, 22), (*targets)[i].tile_format());
            CHECK(bits(b, 2, 16, 4) == i && bits(b, 2, 3, 2) == 3 && bits(b, 0, 9, 1));
        }
        if (kills && p) CHECK(!nx_reads_tile(p) && !nx_discards(p), "%s reads the tile or discards, and kills what is below", nx_name(p));
    }
    static float operand(unsigned c, const float *s, const float *d, unsigned i) {
        switch (c) {
        case 1: return 0;
        case 2: return s[i];
        case 3: return d[i];
        case 4: return 2 * s[i];
        case 5: return s[3];
        case 6: return d[3];
        default: CHECK(0, "blend operand C %u", c); return 0;
        }
    }
    static float function(u32 f, const float *s, const float *d, unsigned i) {
        float a = (f & 3) == 1 ? 0 : (f & 3) == 2 ? s[i] : d[i];
        if (f >> 3 & 1) a = -a;
        float b = (f >> 4 & 3) == 0 ? s[i] - d[i] : (f >> 4 & 3) == 1 ? s[i] + d[i] : (f >> 4 & 3) == 2 ? s[i] : d[i];
        if (f >> 7 & 1) b = -b;
        float c = operand(f >> 8 & 7, s, d, i);
        if (f >> 11 & 1) c = 1 - c;
        return a + b * c;
    }
    void fill_fragment(nx_env &e) {
        fill(e);
        e.varying = [](void *c, uint32_t offset, unsigned lane, uint32_t n, bool flat, unsigned place, uint32_t where, void *to) {
            FragmentStage &s = *(FragmentStage *)c;
            float *out = (float *)to;
            if (offset % 4 || offset / 4 + n > s.varyings[0].size()) return false;
            if (flat) { memcpy(out, s.varyings[s.provokes].data() + offset / 4, 4 * n); return true; }
            const auto b = s.at_place(lane, place, where);
            const double q = b[0] * s.w[0] + b[1] * s.w[1] + b[2] * s.w[2];
            for (u32 i = 0; i < n; i++) {
                double v = 0;
                for (int k = 0; k < 3; k++) v += b[k] * s.w[k] * s.varyings[k][offset / 4 + i];
                out[i] = (float)(v / q);
            }
            return true;
        };
        e.point = [](void *c, unsigned lane, float *out) { memcpy(out, ((FragmentStage *)c)->inside[lane], 8); };
        e.special = [](void *c, unsigned lane, bool w, unsigned place, uint32_t where, float *out) {
            FragmentStage &s = *(FragmentStage *)c;
            double v = 0;
            const auto b = s.at_place(lane, place, where);
            for (int k = 0; k < 3; k++) v += b[k] * (w ? s.w[k] : s.z[k]);
            *out = (float)v;
        };
        e.tile_load = [](void *c, unsigned lane, uint32_t t, uint32_t smp, uint32_t conversion, bool integer, uint32_t out[4]) {
            FragmentStage &s = *(FragmentStage *)c;
            if (t >= s.targets->size() || smp >= s.samples) return false;
            CHECK(s.samples == 1 || s.per_sample || s.last, "%s reads the tile, and runs once for all samples", nx_name(s.p));
            const Target &x = (*s.targets)[t];
            CHECK(x.takes(conversion), "LD_TILE conversion %x, tile buffer %x", conversion, x.tile_format());
            const Format f(conversion >> 12 & 255);
            CHECK(integer == (x.raw() && f.integer()));
            if (x.raw()) f.read((const uint8_t *)s.pixel(t, lane, smp).w, out);
            else memcpy(out, s.pixel(t, lane, smp).w, 16);
            return true;
        };
        e.blend_descriptor = [](void *c, uint32_t t) -> uint64_t {
            FragmentStage &s = *(FragmentStage *)c;
            return t < s.blends.size() ? s.blends[t][2] | (u64)s.blends[t][3] << 32 : 3;
        };
        e.blend = [](void *c, unsigned lane, uint32_t t, uint64_t descriptor, uint32_t which, bool integer, const uint32_t in[4]) {
            FragmentStage &s = *(FragmentStage *)c;
            if ((descriptor & 3) == 3) return true;
            if (t >= s.blends.size()) return false;
            Target &x = (*s.targets)[t];
            const Format f(bits(s.blends[t].data(), 3, 12, 8));
            CHECK(integer == (x.raw() && f.integer()), "%s writes %s to target %u", nx_name(s.p), integer ? "integers" : "floats", t);
            const u32 eq = s.blends[t][1], mask = eq >> 28;
            s.g.worker().pixels++;
            for (unsigned smp = 0; smp < s.samples; smp++) {
            if (!(which >> smp & 1)) continue;
            Pixel &p = s.pixel(t, lane, smp);
            if (mask) s.define(t, lane, smp);
            if (x.raw()) {
                CHECK(mask == 15 && bits(s.blends[t].data(), 2, 0, 2) == 1);
                f.write((uint8_t *)p.w, in);
                continue;
            }
            float src[4], dst[4];
            for (int i = 0; i < 4; i++) {
                src[i] = as_float(in[i]);
                if (x.unorm()) src[i] = src[i] > 0 ? std::min(src[i], 1.0f) : 0; /* NaN: 0 */
                dst[i] = as_float(p.w[i]);
            }
            for (int i = 0; i < 4; i++) {
                if (!(mask >> i & 1)) continue;
                const float v = function(i < 3 ? eq & 0xfff : eq >> 12 & 0xfff, src, dst, (unsigned)i);
                p.w[i] = as_u32(x.kept(v, i));
            }
            }
            return true;
        };
    }
};

// Blocks of 8x8 ASTC pixels, decoded by Mesa; each thread keeps the last ones.
static const uint8_t *astc_pixel(const uint8_t block[16], bool srgb, unsigned x, unsigned y) {
    struct Kept { uint8_t key[17], pixels[256]; };
    static thread_local Kept kept[64] = {};
    u32 h = srgb;
    for (int i = 0; i < 16; i++) h = (h ^ block[i]) * 16777619u;
    Kept &k = kept[h >> 26];
    if (k.key[16] != 1 + srgb || memcmp(k.key, block, 16)) {
        nx_astc8(block, srgb, k.pixels);
        memcpy(k.key, block, 16), k.key[16] = 1 + srgb;
    }
    return k.pixels + 32 * y + 4 * x;
}

// Textures, for every kind of shader. The simulated ones have no levels in arrays.
inline void Stage::fill_texture(nx_env &e) {
    e.texture_size = [](void *c, uint32_t texture, uint32_t size[2]) {
        u32 t[8];
        if (!((Stage *)c)->descriptor(texture, t, 32) || bits(t, 0, 0, 4) != 2 || bits(t, 0, 4, 3) % 2) return false;
        size[0] = bits(t, 1, 0, 16) + 1, size[1] = bits(t, 1, 16, 16) + 1;
        return true;
    };
    e.texture = [](void *c, unsigned lane, uint32_t texture, uint32_t sampler, bool fetch, bool computed, float lod, const float *uv, const int32_t *xy, uint32_t layer, uint32_t out[4]) {
        Stage &s = *(Stage *)c;
        u32 t[8], pl[8], sm[8];
        if (!s.descriptor(texture, t, 32) || bits(t, 0, 0, 4) != 2 || bits(t, 0, 4, 3) % 2) return false;
        float flat[8]; // a cube: the face is in the upper bits of the first coordinate, which are those of any number from 0 to 1
        const bool cube = !bits(t, 0, 4, 3);
        u32 face = 0;
        if (cube) {
            u32 word[4];
            const float *q = uv - 2 * lane;
            for (int l = 0; l < 4; l++) {
                memcpy(&word[l], &q[2 * l], 4);
                u32 low = word[l] & 0x1fffffff;
                if (low) low |= 1u << 29;
                if (low == 1u << 29) low = 0;
                flat[2 * l] = as_float(low), flat[2 * l + 1] = q[2 * l + 1];
            }
            face = word[lane] >> 29;
            for (int l = 1; l < 4; l++) // of two faces: no difference
                if (word[l] >> 29 != word[0] >> 29) flat[2 * l] = flat[0], flat[2 * l + 1] = flat[1];
            u32 own = word[lane] & 0x1fffffff;
            static thread_local float mine[8];
            memcpy(mine, flat, sizeof(mine));
            if (computed && (word[1] >> 29 != word[0] >> 29 || word[2] >> 29 != word[0] >> 29)) lod = -100;
            mine[2 * lane] = own ? as_float(own | 1u << 29) : 0, mine[2 * lane + 1] = q[2 * lane + 1];
            uv = mine + 2 * lane;
            if (face > 5 || layer) return false;
        }
        layer = std::min(layer, bits(t, 6, 0, 16)); // the last one
        const u32 levels = bits(t, 2, 16, 5) + 1, W0 = bits(t, 1, 0, 16) + 1, H0 = bits(t, 1, 16, 16) + 1;
        if (!fetch && (!s.descriptor(sampler, sm, 32) || bits(sm, 0, 0, 4) != 1)) return false;
        u32 along = 1;
        float axis[2] = {0, 0};
        if (computed) { // from the quad's coordinates
            const float *q = uv - 2 * lane;
            const float tw = bits(sm, 0, 25, 1) ? W0 : 1, th = bits(sm, 0, 25, 1) ? H0 : 1;
            const float ax = (q[2] - q[0]) * tw, ay = (q[3] - q[1]) * th, bx = (q[4] - q[0]) * tw, by = (q[5] - q[1]) * th;
            const float a = ax * ax + ay * ay, b = bx * bx + by * by, large = std::max(a, b), small = std::min(a, b);
            if (bits(sm, 2, 24, 2) == 3 && !cube && std::isfinite(large) && large > 0) { // anisotropic: along the longer axis of the pixel
                along = std::clamp(std::ceil(std::sqrt(large / std::max(small, 1e-12f)) - 0.01f), 1.0f, bits(sm, 2, 16, 5) + 1.0f);
                const int to = a >= b ? 2 : 4;
                axis[0] = q[to] - q[0], axis[1] = q[to + 1] - q[1];
            }
            lod += 0.5f * std::log2(large) - std::log2((float)along);
        }
        if (levels > 1 && !fetch) lod = std::min(std::max(lod, bits(sm, 1, 0, 13) / 256.0f), bits(sm, 1, 16, 13) / 256.0f);
        const bool trilinear = levels > 1 && !fetch && bits(sm, 0, 30, 2) >= 2;
        const float at = std::isfinite(lod) ? std::clamp(lod, 0.0f, float(std::min(levels - 1, bits(t, 3, 16, 13) >> 8))) : 0;
        const u32 first = levels == 1 ? 0 : trilinear || fetch ? (u32)at : (u32)std::ceil(at - 0.5f);
        const float between = trilinear ? std::floor((at - first) * 256) / 256 : 0;
        const auto sample = [&](const u32 level, u32 *w) {
            s.g.get(addr(t, 4) + 32 * ((cube ? face : layer) * levels + level), pl, 32);
            const bool afbc = bits(pl, 0, 4, 4) == 6, tiles = !afbc && bits(pl, 0, 8, 4) == 1;
            if (bits(pl, 0, 0, 4) != 10 || (!afbc && !tiles && bits(pl, 0, 8, 4) != 2)) return false;
        const u32 format = bits(t, 0, 10, 22), W = std::max(W0 >> level, 1u), H = std::max(H0 >> level, 1u), order = format & 0xfff;
        const Format type(format >> 12 & 255);
        const bool srgb = format >> 20 & 1;
        const u64 base = addr(pl, 2), base_ = base;
        const bool astc = bits(pl, 0, 4, 4) == 4; // the format is that of the decoded pixels
        const u32 clump = bits(pl, 0, 24, 8), bc = !astc && !afbc && clump >= 48 && clump < 58 ? clump : 0; // BC1 to BC7: also in the plane
        const u32 bytes = astc ? 16 : bc ? (bc == 48 || bc == 51 || bc == 52 ? 8 : 16) : type.bytes();
        static const uint8_t decoded[] = {187, 187, 187, 164, 100, 172, 108, 223, 223, 187};
        if (bc) CHECK((format >> 12 & 255) == decoded[bc - 48] && (!srgb || decoded[bc - 48] == 187) && !(base & 63) && !(pl[4] & 63) && pl[4] >= (W + 3) / 4 * bytes && pl[1] >= pl[4] * ((H + 3) / 4),
            "plane of BC blocks: %08x, format %x, %ux%u, row %u, size %u", pl[0], format, W, H, pl[4], pl[1]);
        if (astc) CHECK((format >> 12 & 255) == (srgb ? 187u : 223u) && bits(pl, 0, 24, 8) == (4u << 2 | 4u << 5 | (srgb ? 0 : 2)) && !(base & 63) && !(pl[4] & 63) && pl[4] >= (W + 7) / 8 * 16 && pl[1] >= pl[4] * ((H + 7) / 8), "plane of ASTC blocks: %08x", pl[0]);
        if (!bytes || (bytes & (bytes - 1)) || (order != 0 && order != 4 && order != 16 && order != 20 && order != 240)) return false;
        const bool interleaved = bits(t, 2, 12, 1);
        if (!bc) CHECK(interleaved == (astc || afbc || tiles), "texel interleave %d with plane %08x", interleaved, pl[0]);
        soft_gpu_planes[afbc ? 2 : tiles].fetch_add(1, std::memory_order_relaxed);
        if (tiles) CHECK(!astc && !bc && pl[4] >= (W + 15) / 16 * 256 * bytes && pl[1] >= pl[4] * ((H + 15) / 16), "plane of tiles: %ux%u, %u bytes a pixel, %u a row, %u in all", W, H, bytes, pl[4], pl[1]);
        if (afbc) CHECK(!bits(pl, 0, 8, 8) && !bits(pl, 0, 17, 3) && afbc_cpp(bits(pl, 0, 26, 6)) == bytes && !(base & 127) && !(pl[4] & 15) && pl[4] >= (W + 15) / 16 * 16 && pl[5] >= pl[4] * ((H + 15) / 16) && pl[1] >= pl[5], "AFBC plane: %08x, %ux%u, %u a row, %u of headers", pl[0], W, H, pl[4], pl[5]);
        else if (!astc && !bc) CHECK(1u << bits(pl, 0, 24, 8) == bytes && !(base & 63) && !(pl[4] & 63), "plane of %u-byte pixels: %08x, format %x, %ux%u, at %llx, row %u", bytes, pl[0], format, W, H, base, pl[4]);
        const bool integer = !astc && !bc && type.integer();
        u32 edge[4] = {0, 0, 0, 0};
        const auto texel = [&](int x, int y, u32 *w) {
            u64 base = base_;
            if (cube && (x < 0 || y < 0 || x >= (int)W || y >= (int)H)) { // of the face next to this one; at a corner, of one of the two
                if ((x < 0 || x >= (int)W) && (y < 0 || y >= (int)H)) y = std::clamp(y, 0, (int)H - 1);
                const float a = (2 * x + 1.0f) / W - 1, b = (2 * y + 1.0f) / H - 1;
                const float all[6][3] = {{1, -b, -a}, {-1, -b, a}, {a, 1, b}, {a, -1, -b}, {a, -b, 1}, {-a, -b, -1}}, *v = all[face];
                const int i = std::fabs(v[0]) > 1 ? 0 : std::fabs(v[1]) > 1 ? 1 : 2;
                // the coordinate that is beyond the edge is the larger one now
                const float m = std::fabs(v[i]);
                const u32 to = 2 * i + (v[i] < 0);
                const float s1[6] = {-v[2], v[2], v[0], v[0], v[0], -v[0]}, t1[6] = {-v[1], -v[1], v[2], -v[2], -v[1], -v[1]};
                x = std::clamp(int((s1[to] / m + 1) / 2 * W), 0, (int)W - 1), y = std::clamp(int((t1[to] / m + 1) / 2 * H), 0, (int)H - 1);
                u32 other[8];
                s.g.get(addr(t, 4) + 32 * (to * levels + level), other, 32);
                base = addr(other, 2);
            }
            if (x < 0 || y < 0 || x >= (int)W || y >= (int)H) { memcpy(w, edge, 16); return; }
            uint8_t b[16];
            if (astc) {
                s.g.get(base + (u64)(y / 8) * pl[4] + (u64)(x / 8) * 16, b, 16);
                const uint8_t *p = astc_pixel(b, srgb, x & 7, y & 7);
                for (int i = 0; i < 4; i++) w[i] = as_u32(p[i] / 255.0f);
            } else if (bc) {
                float p[4];
                u32 in_x = x & 3, in_y = y & 3;
                u64 at = (u64)(y / 4) * pl[4] + (u64)(x / 4) * bytes;
                if (!interleaved) { // measured on the MT6893 with BC1, 2, 3, 5 and 7: a block covers 8x2 pixels, its texels in Z order
                    const u32 n = (y & 1) * 8 + (x & 7);
                    in_x = (n & 1) | (n >> 1 & 2), in_y = (n >> 1 & 1) | (n >> 2 & 2);
                    at = (u64)(y / 2) * pl[4] + (u64)(x / 8) * bytes;
                }
                if (at + bytes <= pl[1]) s.g.get(base + at, b, bytes); else memset(b, 0, 16);
                CHECK(nx_bc(bc, b, in_x, in_y, p), "BC format %u", bc);
                for (int i = 0; i < 4; i++) w[i] = as_u32(p[i]);
            } else {
                if (tiles) s.g.get(base + (u64)(y / 16) * pl[4] + ((u64)(x / 16) * 256 + in_tile(x & 15, y & 15)) * bytes, b, bytes);
                else if (afbc) {
                    Afbc h;
                    s.g.get(base + (u64)(y / 16) * pl[4] + (u64)(x / 16) * 16, &h, 16);
                    CHECK(h.mark == afbc_mark(bits(pl, 0, 16, 1)) && h.mode == bits(pl, 0, 26, 6) && h.cpp == bytes && h.offset >= pl[5] && h.offset + 256 * bytes <= pl[1], "AFBC header of pixel %d, %d: %x %x %x %x", x, y, h.offset, h.cpp, h.mode, h.mark);
                    s.g.get(base + h.offset + (u64)((y & 15) * 16 + (x & 15)) * bytes, b, bytes);
                } else s.g.get(base + (u64)y * pl[4] + (u64)x * bytes, b, bytes);
                type.read(b, w);
            }
            if (order & 4) std::swap(w[0], w[2]);
            if (srgb) for (int i = 0; i < 3; i++) w[i] = as_u32(to_linear(as_float(w[i])));
        };
        if (fetch) {
            texel(xy[0], xy[1], w);
        } else {
            memcpy(edge, sm + 4, 16);
            float u = uv[0], v = uv[1];
            if (bits(sm, 0, 25, 1)) u *= W, v *= H;
            const auto wrap = [](int i, u32 mode, int n) {
                switch (mode) {
                case G77_WRAP_REPEAT: return ((i % n) + n) % n;
                case G77_WRAP_MIRROR: i = ((i % (2 * n)) + 2 * n) % (2 * n); return i < n ? i : 2 * n - 1 - i;
                case G77_WRAP_MIRROR_ONCE: return std::clamp(i < 0 ? -1 - i : i, 0, n - 1);
                case G77_WRAP_BORDER: return std::clamp(i, -1, n);
                default: return std::clamp(i, 0, n - 1);
                }
            };
            const u32 mu = cube ? G77_WRAP_BORDER : bits(sm, 0, 16, 4), mv = cube ? G77_WRAP_BORDER : bits(sm, 0, 12, 4);
            const bool nearest = bits(sm, 0, lod > 0 ? 27 : 28, 1);
            if (!std::isfinite(u) || !std::isfinite(v)) u = v = 0;
            u = std::clamp(u, -1e8f, 1e8f), v = std::clamp(v, -1e8f, 1e8f);
            if (nearest) {
                if (bits(sm, 0, 21, 1)) u = std::nearbyint(u * 256) / 256, v = std::nearbyint(v * 256) / 256; // as measured on the device
                texel(wrap((int)std::floor(u), mu, W), wrap((int)std::floor(v), mv, H), w);
            } else {
                if (integer) return false;
                u -= 0.5f, v -= 0.5f;
                const int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
                const float fx = std::floor((u - x0) * 256) / 256, fy = std::floor((v - y0) * 256) / 256;
                float f[4] = {};
                for (int k = 0; k < 4; k++) {
                    texel(wrap(x0 + (k & 1), mu, W), wrap(y0 + (k >> 1), mv, H), w);
                    const float m = (k & 1 ? fx : 1 - fx) * (k >> 1 ? fy : 1 - fy);
                    if (m) for (int i = 0; i < 4; i++) f[i] += m * as_float(w[i]);
                }
                memcpy(w, f, 16);
            }
        }
        return true;
        };
        u32 w[4], more[4];
        const float *const middle = uv;
        float sum[4] = {};
        for (u32 k = 0; k < along; k++) {
            const float away = (k + 0.5f) / along - 0.5f, there[2] = {along > 1 ? middle[0] + away * axis[0] : 0, along > 1 ? middle[1] + away * axis[1] : 0};
            if (along > 1) uv = there;
            if (!sample(first, w)) return false;
            if (between > 0 && first + 1 < levels) {
                if (!sample(first + 1, more)) return false;
                for (int i = 0; i < 4; i++) w[i] = as_u32(as_float(w[i]) * (1 - between) + as_float(more[i]) * between);
            }
            for (int i = 0; along > 1 && i < 4; i++) sum[i] += as_float(w[i]) / along;
        }
        if (along > 1) memcpy(w, sum, 16);
        const bool whole = bits(pl, 0, 4, 4) != 4 && Format(bits(t, 0, 10, 22) >> 12 & 255).integer();
        for (int i = 0; i < 4; i++) {
            const u32 c = bits(t, 2, 3 * i, 3);
            out[i] = c < 4 ? w[c] : c == 4 ? 0 : whole ? 1 : as_u32(1.0f);
        }
        return true;
    };
}

// Quads of a workgroup with barriers take turns on one thread, each with a stack of its own.
extern "C" void g77_switch(void **save, void *to);
__asm__(R"(
.globl _g77_switch
.p2align 2
_g77_switch:
    sub sp, sp, #160
    stp x19, x20, [sp]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x9, sp
    str x9, [x0]
    mov sp, x1
    ldp x19, x20, [sp]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #160
    ret
)");
struct Kernel : Stage {
    using Stage::Stage;
    struct Fiber {
        std::vector<char> stack = std::vector<char>(256 << 10), values;
        void *sp = nullptr;
        bool done = false;
        nx_env e = {};
        u32 live = 0;
    };
    std::vector<std::unique_ptr<Fiber>> fibers;
    void *home = nullptr;
    Fiber *current = nullptr;
    std::optional<SoftGpu::Fault> fault;
    bool failed = false;
    static thread_local Kernel *starting;

    static void enter() {
        Kernel &k = *starting;
        Fiber &f = *k.current;
        try {
            if (!nx_run(k.p, &f.e, f.live)) k.failed = true;
        } catch (const SoftGpu::Fault &x) {
            k.fault = x;
        }
        f.done = true;
        g77_switch(&f.sp, k.home);
        abort();
    }
    static void wait(void *c) {
        Kernel &k = *(Kernel *)c;
        Fiber &f = *k.current;
        g77_switch(&f.sp, k.home);
    }
    void group(const u32 size[3], const u32 id[3], u64 memory) {
        const u32 n = size[0] * size[1] * size[2];
        const bool turns = nx_has_barrier(p) && n > NX_LANES;
        if (memory) {
            const std::vector<uint8_t> junk(shared_bytes, 0xa5); // it starts undefined
            g.put(memory, junk.data(), junk.size());
        }
        const unsigned quads = (n + NX_LANES - 1) / NX_LANES;
        while (turns && fibers.size() < quads) {
            fibers.push_back(std::make_unique<Fiber>());
            fibers.back()->values.resize(nx_values(p));
        }
        const auto prepare = [&](nx_env &e, unsigned quad) {
            e = {};
            fill(e);
            e.shared = memory, e.shared_bytes = shared_bytes;
            e.barrier = [](void *) {};
            memcpy(e.group, id, 12);
            for (u32 l = 0; l < NX_LANES; l++) {
                const u32 i = std::min(quad * NX_LANES + l, n - 1);
                e.local[l][0] = i % size[0], e.local[l][1] = i / size[0] % size[1], e.local[l][2] = i / size[0] / size[1];
                for (int c = 0; c < 3; c++) e.global[l][c] = id[c] * size[c] + e.local[l][c];
                e.subgroup[l] = i % 16;
            }
            return n - quad * NX_LANES >= NX_LANES ? (1u << NX_LANES) - 1 : (1u << (n - quad * NX_LANES)) - 1;
        };
        if (!turns) {
            for (unsigned q = 0; q < quads; q++) {
                nx_env e;
                const u32 live = prepare(e, q);
                CHECK(nx_run(p, &e, live), "%s", error);
            }
            return;
        }
        for (unsigned q = 0; q < quads; q++) {
            Fiber &f = *fibers[q];
            f.live = prepare(f.e, q);
            f.e.barrier = wait, f.e.values = f.values.data();
            f.done = false;
            void **top = (void **)(((uintptr_t)f.stack.data() + f.stack.size()) & ~15ull) - 20;
            memset(top, 0, 160);
            top[11] = (void *)enter; // x30
            f.sp = top;
        }
        for (bool more = true; more;) {
            more = false;
            unsigned ended = 0;
            for (unsigned q = 0; q < quads; q++) {
                current = fibers[q].get();
                if (current->done) { ended++; continue; }
                starting = this;
                g77_switch(&home, current->sp);
                if (fault) throw *std::exchange(fault, std::nullopt);
                CHECK(!failed, "%s", error);
                if (current->done) ended++;
                else more = true;
            }
            CHECK(!ended || ended == quads, "%s: some invocations wait at a barrier, others ended", nx_name(p));
        }
    }
};
thread_local Kernel *Kernel::starting;
} // namespace

thread_local unsigned SoftGpu::self_ = 0;
SoftGpu::~SoftGpu() { for (auto &w : workers_) for (auto &[va, p] : w.programs) nx_destroy(p); }

// Calls f for all rows of tiles, some at a time, on several threads.
void SoftGpu::strips(u32 first, u32 last, u32 *status, const std::function<void(u32, u32, u32 *)> &f) {
    constexpr u32 rows = 4;
    std::atomic<u32> next{first};
    std::mutex m;
    std::optional<Fault> fault;
    const auto work = [&](unsigned self) {
        self_ = self;
        u32 s = 1;
        try {
            for (u32 ty; s == 1 && (ty = next.fetch_add(rows)) <= last;) f(ty, std::min(ty + rows - 1, last), &s);
        } catch (const Fault &x) {
            const std::lock_guard l(m);
            if (!fault || x.va < fault->va) fault = x;
        }
        const std::lock_guard l(m);
        if (s != 1) *status = s;
        Worker &w = worker();
        quads += w.quads, pixels += w.pixels, tiles_loaded += w.loaded, tiles_stored += w.stored;
        instructions += nx_instructions, nx_instructions = 0;
        w.quads = w.pixels = w.loaded = w.stored = 0;
    };
    const unsigned n = std::min({threads, (unsigned)MaxThreads, (last - first) / rows + 1});
    std::vector<std::thread> t;
    for (unsigned i = 1; i < n; i++) t.emplace_back(work, i);
    work(0);
    for (auto &x : t) x.join();
    if (fault) throw *fault;
}

nx_program *SoftGpu::find(u64 descriptor) {
    const u64 at = (descriptor & ~63ull) + 64;
    const auto h = get<mfv9_nir>(at);
    if (h.magic != MFV9_NIR_MAGIC || h.bytes > 16 << 20) return nullptr;
    nx_program *&p = worker().programs[h.hash];
    if (!p) {
        std::vector<char> nir(h.bytes);
        get(at + 64, nir.data(), nir.size());
        p = nx_load(nir.data(), nir.size());
    }
    return p;
}
void *SoftGpu::page(u64 va, bool wr) {
    const u64 tag = va >> 12 << 8 | as_ << 1 | 1 | (u64)wr << 7;
    Entry &e = worker().cache[(va >> 12 ^ (u64)wr << 12) % 8192];
    if (e.tag != tag) {
        const std::lock_guard l(tables_);
        char *h = (char *)translate(as_, va & ~0xfffull, wr);
        if (!h) throw Fault{va};
        e = {tag, h};
    }
    return e.host + (va & 0xfff);
}
void SoftGpu::get(u64 va, void *to, size_t n) {
    for (char *t = (char *)to; n;) {
        const size_t k = std::min<size_t>(n, 4096 - (va & 4095));
        memcpy(t, page(va, false), k);
        t += k, va += k, n -= k;
    }
}
void SoftGpu::put(u64 va, const void *from, size_t n) {
    for (const char *f = (const char *)from; n;) {
        const size_t k = std::min<size_t>(n, 4096 - (va & 4095));
        memcpy(page(va, true), f, k);
        f += k, va += k, n -= k;
    }
}

bool SoftGpu::shade(unsigned as, u64 job, unsigned type, u32 *status, u64 *bad) {
    if (type != G77_JOB_MALLOC_VERTEX && type != G77_JOB_FRAGMENT && type != G77_JOB_COMPUTE) return false;
    as_ = as;
    *status = 1;
    CHECK(job % 128 == 0, "job at %llx", job);
    static const bool idle = getenv("G77_IDLE"); /* no pictures: to time the program that makes the jobs */
    if (idle) return true;
    try {
        if (type == G77_JOB_FRAGMENT) fragment_job(job, status);
        else if (type == G77_JOB_COMPUTE) compute_job(job, status);
        else vertex_job(job, status);
    } catch (const Fault &f) {
        *bad = f.va ? f.va : 1;
    }
    if (*status != 1 || *bad)
        printf("%s job %llx of address space %u: status %x, fault at %llx\n",
               type == G77_JOB_FRAGMENT ? "fragment" : type == G77_JOB_COMPUTE ? "compute" : "vertex", job, as, *status, *bad);
    return true;
}

void SoftGpu::vertex_job(u64 job, u32 *status) {
    u32 j[96];
    get(job, j, sizeof(j));
    const unsigned mode = j[8] & 255, count = j[11], packet = j[13] & 0xffff, attributes = j[13] >> 16;
    const bool varying = bits(j, 8, 18, 1);
    const bool line = g77_is_line(mode), point = mode == G77_POINTS, sized = bits(j, 8, 11, 2);
    CHECK(!sized ? point || line ? as_float(j[28]) > 0 : as_float(j[28]) == 1 : point && bits(j, 8, 11, 2) == 2 && !addr(j, 28), "point size %08x", j[28]);
    CHECK(!point || !bits(j, 32, 17, 2), "a point may not be culled");
    CHECK(mode == G77_TRIANGLES || mode == G77_TRIANGLE_STRIP || line || point, "draw mode %u", mode);
    CHECK(!line || (!bits(j, 8, 15, 1) && bits(j, 32, 13, 1) && !bits(j, 32, 17, 2)), "a line may not be rotated or culled, and its ends are aligned");
    const unsigned type = j[8] >> 8 & 7, instances = j[12];
    const bool restart = bits(j, 8, 19, 1);
    CHECK((!type || type == 2 || type == 3) && (type || !restart) && instances);
    std::vector<u32> index(count);
    if (type) {
        const u64 at = addr(j, 30);
        CHECK(at % (type == 3 ? 4 : 2) == 0);
        std::vector<uint16_t> half(type == 2 ? count : 0);
        if (type == 2) get(at, half.data(), 2 * count), std::copy(half.begin(), half.end(), index.begin());
        else get(at, index.data(), 4 * count);
    } else {
        for (unsigned i = 0; i < count; i++) index[i] = i;
    }
    const u32 none = type == 2 ? 0xffff : ~0u;
    const auto ends = [&](unsigned i) { return restart && index[i] == none; };
    const u32 total = count * instances;
    CHECK(varying ? packet == attributes + 16 : packet == 16 && !attributes);
    // the tiler: its context gets a number for the list that this chain builds
    const u64 context = addr(j, 14);
    CHECK(context && context % 64 == 0);
    u32 t[48], h[8];
    get(context, t, sizeof(t));
    get(addr(t, 6), h, sizeof(h));
    CHECK(addr(h, 2) == addr(h, 4) && addr(h, 6) == addr(h, 2) + h[1] && h[1] && !(h[1] & 0x1fffff) && !(h[2] & 0x1fffff), "tiler heap: whole chunks of 2 MiB");
    u64 list = addr(t, 0), used;
    const u32 W = bits(t, 3, 0, 16) + 1, H = bits(t, 3, 16, 16) + 1;
    if (!list) {
        list = next_list++;
        lists[list].clear();
        used = ((u64)((W + 15) / 16) * ((H + 15) / 16) * 11 + 4095) & ~4095ull; // the lists of 8 levels, about
        CHECK((j[4] >> 16) == 1, "a tiler context starts with the first job of a chain");
        if (lists.size() > 64) lists.erase(lists.begin());
    } else {
        used = t[40]; // kept here by this model only
        CHECK((j[5] >> 16) == (j[4] >> 16) - 1, "tiler jobs wait for one another");
        CHECK((j[4] >> 16) != 1, "a chain begins with the tiler context %llx of another: list %llu, %u bytes", context, list, t[40]);
    }
    // This model keeps one packet for every index, but takes as much of the heap as the hardware does, measured with heap_parts: 10 bytes a
    // vertex for lists and its packet without indices; with indices 13 bytes, and four packets for each group of four neighbouring numbers
    // that was not among the 32 indices before it (which ones the hardware remembers is a guess). G77_HEAP_MODEL=packets: only the packets;
    // =worst: as measured under Linux with another driver, 300 bytes for a vertex without indices, 790 for an index that was not among
    // the 32 before it. G77_HEAP_SILENT: a full heap loses the draw, and the job ends well.
    static const bool worst = getenv("G77_HEAP_MODEL") && !strcmp(getenv("G77_HEAP_MODEL"), "worst"), silent = getenv("G77_HEAP_SILENT");
    const u64 packets = addr(h, 2) + used, start = used;
    u64 size = ((u64)total * packet + 63) & ~63ull;
    static const bool measured = !getenv("G77_HEAP_MODEL");
    if (measured) {
        u64 fresh = 0;
        for (unsigned i = 0; type && i < count; i++) {
            bool have = false;
            for (unsigned k = i < 32 ? 0 : i - 32; k < i && !have; k++) have = index[k] / 4 == index[i] / 4;
            fresh += !have;
        }
        size = std::max(size, ((type ? fresh * 4 * packet + count * 13ull : count * (packet + 10ull)) * instances + 63) & ~63ull);
    }
    if (worst) {
        u64 fresh = 0;
        for (unsigned i = 0; type && i < count; i++) fresh += std::find(index.begin() + (i < 32 ? 0 : i - 32), index.begin() + i, index[i]) == index.begin() + i;
        size = std::max(size, ((type ? fresh * 790 : count * 300ull) * instances + 63) & ~63ull);
    }
    used += size;
    heap_peak = std::max(heap_peak, used);
    if (worst || measured || used > h[1]) // what no packet lies in is written, too
        for (u64 at = start; at < std::min<u64>(used, h[1]); at += 4096) put(addr(h, 2) + at, &worst, 1);
    if (used > h[1]) {
        heaps_full++;
        if (!silent) { *status = 0x60; return; } // out of memory
        const u32 end = h[1];
        put(context, &list, 8), put(context + 160, &end, 4);
        return;
    }
    put(context, &list, 8);
    const u32 mark = (u32)used;
    put(context + 160, &mark, 4);

    std::vector<float> sizes(sized ? total : 0, NAN);
    for (int pass = 0; pass < (varying ? 2 : 1); pass++) {
        VertexStage s(*this);
        if (!s.open(j + (pass ? 80 : 64), G77_STAGE_VERTEX)) { *status = 0x58; return; }
        s.packets = packets, s.stride = packet, s.sizes = &sizes;
        nx_env e = {};
        s.fill_vertex(e);
        e.outputs = pass ? 4 : 3; // the position, and the size of a point
        for (unsigned v = 0; v < total; v += NX_LANES) {
            u32 live = 0;
            for (unsigned l = 0; l < NX_LANES; l++) {
                const u32 at = std::min(v + l, total - 1), i = at % count;
                e.vertex[l] = j[9] + index[i], e.instance[l] = at / count, e.packet[l] = at;
                live |= (u32)(v + l < total && !ends(i)) << l;
            }
            if (live) CHECK(nx_run(s.p, &e, live), "%s", s.error);
        }
        // Index-driven vertex shading takes vertices in groups of four neighbouring index values: where one is used, the others are
        // shaded, too, and read their attributes (Arm GPU Best Practices, "index-driven vertex shading"; Arm advises to pad vertex
        // data for that). Nobody gets their results. G77_GROUPS=0: only the vertices that are used.
        static const bool grouped = !getenv("G77_GROUPS") || atoi(getenv("G77_GROUPS"));
        if (!grouped) continue;
        std::vector<u32> used;
        for (unsigned i = 0; i < count; i++) if (!ends(i)) used.push_back(index[i]);
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        std::vector<u32> more;
        for (size_t i = 0; i < used.size(); i++) {
            if (i && used[i] / 4 == used[i - 1] / 4) continue;
            for (u32 k = used[i] & ~3u, n = 0; n < 4; n++, k++) if (!std::binary_search(used.begin(), used.end(), k)) more.push_back(k);
        }
        s.sizes = nullptr;
        e.vertex_out = [](void *, bool, uint32_t, uint32_t, const void *, uint32_t) { return true; };
        e.store = [](void *, uint64_t, const void *, uint32_t) { return true; };
        for (unsigned n = 0; n < instances; n++)
            for (size_t v = 0; v < more.size(); v += NX_LANES) {
                u32 live = 0;
                for (unsigned l = 0; l < NX_LANES; l++) {
                    e.vertex[l] = j[9] + more[std::min(v + l, more.size() - 1)], e.instance[l] = n, e.packet[l] = 0;
                    live |= (u32)(v + l < more.size()) << l;
                }
                CHECK(nx_run(s.p, &e, live), "%s", s.error);
                extra_vertices += (u64)__builtin_popcount(live);
            }
    }
    vertices += total;
    instructions += nx_instructions, nx_instructions = 0;
    auto &out = lists[list];
    const unsigned n = point ? count : mode == G77_TRIANGLES ? count / 3 : mode == G77_LINES ? count / 2 : mode == G77_LINE_STRIP ? (count ? count - 1 : 0) : count > 2 ? count - 2 : 0;
    const unsigned corners = point ? 1 : line ? 2 : 3, step = mode == G77_TRIANGLE_STRIP || mode == G77_LINE_STRIP ? 1 : corners;
    const bool first = bits(t, 2, 18, 1); // which corner provokes
    for (unsigned instance = 0; instance < instances; instance++)
        for (unsigned i = 0, strip = 0; i + corners <= count;) {
            unsigned end = corners;
            while (end && !ends(i + end - 1)) end--;
            if (end) { i += end, strip = i; continue; } // the next one starts here
            const unsigned odd = mode == G77_TRIANGLE_STRIP ? (i - strip) & 1 : 0; // the first vertex stays, the way around, too
            const unsigned v[3] = {i, corners > 1 ? i + 1 + odd : i, corners > 2 ? i + 2 - odd : corners > 1 ? i + 1 : i};
            Primitive p = {.dcd = job + 128, .x0 = j[26] & 0xffff, .y0 = j[26] >> 16, .x1 = j[27] & 0xffff, .y1 = j[27] >> 16, .varyings = varying, .stride = packet, .line = line};
            for (unsigned k = 0; k < 3; k++) p.packet[k] = packets + (u64)(instance * count + v[k]) * packet;
            if (point) p.point = sized ? sizes[instance * count + i] : as_float(j[28]);
            if (line) p.width = as_float(j[28]);
            CHECK(!point || p.point >= 1, "a point of size %f", p.point);
            p.provokes = first ? 0 : odd ? 1 : (int)corners - 1;
            out.push_back(p);
            i += step;
        }
    primitives += n * instances;
}

void SoftGpu::compute_job(u64 job, u32 *status) {
    u32 j[32];
    get(job, j, sizeof(j));
    const u32 size[3] = {bits(j, 8, 0, 10) + 1, bits(j, 8, 10, 10) + 1, bits(j, 8, 20, 10) + 1};
    const u32 *count = j + 10, n = size[0] * size[1] * size[2];
    CHECK(!j[13] && !j[14] && !j[15], "offsets of groups: what the hardware does with them is not known here");
    CHECK(count[0] && count[1] && count[2] && n <= 1024 && bits(j, 9, 0, 14) == 1 && bits(j, 9, 14, 2) == 2);
    const u64 all = (u64)count[0] * count[1] * count[2];
    CHECK(all < 1u << 30);
    strips(0, (u32)all - 1, status, [&](u32 a, u32 b, u32 *st) {
        Kernel k(*this);
        if (!k.open(j + 16, G77_STAGE_COMPUTE)) { *st = 0x58; return; }
        CHECK(!k.shared || k.shared_instances * n <= 1024 || k.shared_instances == 1);
        for (u32 i = a; i <= b; i++) {
            const u32 id[3] = {i % count[0], i / count[0] % count[1], i / count[0] / count[1]};
            // as if each thread was a core: 23 of them have memory
            k.group(size, id, k.shared ? k.shared + (u64)self_ * k.shared_instances * k.shared_bytes : 0);
        }
    });
    groups += all;
}

void SoftGpu::fragment_job(u64 job, u32 *status) {
    u32 j[32], f[32];
    get(job, j, sizeof(j));
    const u64 tagged = addr(j, 10), fbd = tagged & ~63ull;
    const unsigned count = (tagged >> 2 & 15) + 1;
    get(fbd, f, sizeof(f));
    const bool extension = tagged >> 1 & 1;
    CHECK((tagged & 1) && extension == bits(f, 12, 21, 1) && !(j[9] >> 31), "framebuffer pointer %llx", tagged);
    CHECK(!addr(f, 14) || bits(f, 11, 14, 1) == (get<u32>(addr(f, 14) + 8) >> 18 & 1), "the provoking vertex is another in the tiler");
    CHECK(bits(f, 11, 19, 4) + 1 == count, "number of targets");
    const u32 W = bits(f, 8, 0, 16) + 1, H = bits(f, 8, 16, 16) + 1, tile = 1u << bits(f, 11, 9, 4);
    const u32 bx0 = bits(f, 9, 0, 16), by0 = bits(f, 9, 16, 16), bx1 = bits(f, 10, 0, 16), by1 = bits(f, 10, 16, 16);
    CHECK(bx1 < W && by1 < H && bx0 <= bx1 && by0 <= by1);
    const u32 S = 1u << bits(f, 11, 0, 3);
    u32 places[33];
    get(addr(f, 4), places, sizeof(places));
    CHECK((S == 1 && !bits(f, 11, 3, 3)) || (S == 4 && bits(f, 11, 3, 3) == 2), "%u samples, pattern %u", S, bits(f, 11, 3, 3));
    CHECK(places[32] == (128 | 128 << 16), "origin of the samples");
    for (u32 k = 0; k < S; k++) CHECK(places[k] == (S == 1 ? 128 | 128 << 16 : (u32)(SAMPLE[k][0] | SAMPLE[k][1] << 16)), "place of sample %u: %08x", k, places[k]);
    std::vector<Target> targets(count);
    u32 bytes = 0;
    for (unsigned i = 0; i < count; i++) {
        u32 t[16];
        get(fbd + 128 + 64 * (i + extension), t, 64);
        Target &x = targets[i];
        x.internal = bits(t, 0, 26, 6), x.writeback = bits(t, 1, 3, 5), x.swizzle = bits(t, 1, 16, 12), x.stride = t[10];
        x.base = addr(t, 8), x.store = t[1] & 1, x.clean_store = t[1] >> 31;
        memcpy(x.clear, t + 12, 16);
        CHECK(bits(t, 0, 4, 12) << 4 == bytes, "place in the tile buffer");
        x.layout = bits(t, 1, 8, 4);
        CHECK(x.layout == 1 || x.layout == 2 || x.layout == 12, "layout of a target: %u", x.layout);
        if (x.layout == 12) {
            x.body = t[11], x.mode = bits(t, 2, 10, 6), x.ytr = t[2] & 1, t[11] = 0;
            CHECK(S == 1 && !(x.base & 127) && !(x.stride & 15) && x.stride >= (W + 15) / 16 * 16 && !(x.body & 127) && x.body >= x.stride * ((H + 15) / 16) && !(t[2] & 0x3fe) && !(t[2] >> 16) && !t[3], "AFBC target %llx, row %u, body %u, %08x", x.base, x.stride, x.body, t[2]);
        } else CHECK(!((x.base | x.stride) & 63) && !t[2] && !t[3], "target %llx, stride %u", x.base, x.stride);
        CHECK(x.cpp(), "internal format %u with %u", x.internal, x.writeback);
        x.srgb = bits(t, 1, 14, 1);
        if (x.layout == 1) CHECK(S == 1 && x.stride >= (W + 15) / 16 * 256 * x.cpp(), "tiled target: row %u", x.stride);
        if (x.layout == 12) CHECK(afbc_cpp(x.mode) == x.cpp() && (x.unorm() || x.raw()) && !(x.mode == 11) == (x.internal != 2), "AFBC mode %u of a target of format %u", x.mode, x.internal);
        if (x.layout != 2) CHECK(!bx0 && !by0 && bx1 == W - 1 && by1 == H - 1 && x.clean_store, "blocks that are written in part");
        const u32 how = bits(t, 1, 12, 2);
        CHECK(S == 1 ? !how && !t[11] : (how == 1 && !t[11] && !x.raw() && !(x.internal >= 16 && x.internal <= 20) /* it would average the bits of floats */) || (how == 0 && !t[11] && bits(f, 0, 6, 3)) || (how == 3 && t[11] >= x.stride && !(t[11] & 63)), "samples of a target: %u, %u apart", how, t[11]);
        x.each = how == 3 ? t[11] : 0, x.average = how == 1, x.one = how == 0;
        bytes += tile * x.tile_bytes() * S;
        x.px.resize((size_t)((W + 1) & ~1u) * ((H + 1) & ~1u) * S);
        Pixel c = {};
        if (x.internal == 1) for (int k = 0; k < 4; k++) c.w[k] = as_u32((x.clear[0] >> 8 * k & 255) / 255.0f);
        else if (x.internal == 2) Format(67).read((const uint8_t *)x.clear, c.w);
        else if (x.internal >= 16 && x.internal <= 18) for (int k = 0; k < 4; k++) c.w[k] = as_u32(half_to_float((uint16_t)(x.clear[k / 2] >> 16 * (k & 1))));
        else if (x.internal == 20) Format(89).read((const uint8_t *)x.clear, c.w);
        else memcpy(c.w, x.clear, 16);
        if (x.srgb) for (int k = 0; k < 3; k++) c.w[k] = as_u32(to_linear(as_float(c.w[k])));
        // without a clear the tile buffer starts with whatever was in it: something visible
        if (!x.clean_store) c = x.raw() ? Pixel{{0xa5a5a5a5u, 0xa5a5a5a5u, 0xa5a5a5a5u, 0xa5a5a5a5u}} : Pixel{{as_u32(1), as_u32(0), as_u32(1), as_u32(1)}};
        std::fill(x.px.begin(), x.px.end(), c);
        x.defined.assign(x.px.size(), x.clean_store);
    }
    CHECK(tile * 0 + bits(f, 11, 24, 8) * 1024 >= bytes && bytes <= 4096, "tile buffer: %u bytes", bytes);
    CHECK(tile >= 16 && tile <= 256 && (tile == 256 || tile * 2 * bytes / tile > 4096), "tiles of %u pixels", tile);
    Depth depth;
    const bool has_depth = bits(f, 12, 16, 2) == 2;
    if (has_depth) {
        depth.width = (W + 1) & ~1u;
        depth.samples = S;
        depth.z.assign((size_t)depth.width * ((H + 1) & ~1u) * S, as_float(f[13]));
        depth.s.assign(depth.z.size(), (uint8_t)f[12]);
    }
    const bool z_stored = bits(f, 12, 18, 1), s_stored = bits(f, 12, 8, 1);
    CHECK((z_stored || s_stored) == extension && (has_depth || !extension), "depth target");
    if (extension) {
        u32 t[16];
        get(fbd + 128, t, 64);
        depth.clean = t[0] >> 31;
        if (z_stored) {
            depth.z_base = addr(t, 8), depth.z_stride = t[10];
            depth.z_each = t[11];
            CHECK(S == 1 ? !t[11] && !bits(t, 0, 8, 2) : bits(t, 0, 8, 2) == 3 && t[11] >= t[10], "samples of depth");
            depth.z16 = (t[0] & 15) == 1;
            CHECK((t[0] & 0xff) == ((depth.z16 ? 1 : 14) | 2 << 4) && !((depth.z_base | depth.z_stride) & 63), "depth target");
        }
        if (s_stored) {
            depth.s_base = addr(t, 12), depth.s_stride = t[14];
            depth.s_each = t[15];
            CHECK(S == 1 ? !t[15] && !bits(t, 0, 24, 2) : bits(t, 0, 24, 2) == 3 && t[15] >= t[14], "samples of stencil");
            CHECK((t[0] >> 16 & 0xff) == (1 | 2 << 4) && !((depth.s_base | depth.s_stride) & 63), "stencil target");
        }
    }
    const u32 tw = (W + 15) / 16, th = (H + 15) / 16;
    std::vector<uint8_t> touched(tw * th);
    const u32 tx0 = std::max(bx0 / 16, bits(j, 8, 0, 12)), ty0 = std::max(by0 / 16, bits(j, 8, 16, 12));
    const u32 tx1 = std::min(bx1 / 16, bits(j, 9, 0, 12)), ty1 = std::min(by1 / 16, bits(j, 9, 16, 12));
    tiles_visited += (u64)(tx1 - tx0 + 1) * (ty1 - ty0 + 1);

    std::vector<Primitive> todo;
    if (const u64 context = addr(f, 14)) {
        const u64 list = get<u64>(context);
        CHECK(lists.count(list), "nothing was binned: the vertex chain has not run");
        todo = lists[list];
        CHECK(bits(&get<std::array<u32, 3>>(context)[0], 2, 13, 3) == (S == 4 ? 2 : 0), "the tiler's samples");
        lists.erase(list);
    } else {
        CHECK((f[0] & 7) < 2 && (f[0] >> 3 & 7) < 2, "tiles are loaded for primitives, and there are none");
    }

    strips(ty0, ty1, status, [&](u32 ty0, u32 ty1, u32 *status) {
    const auto once = [&](FragmentStage &s, nx_env &e, u32 only) {
        u32 live = 0;
        for (unsigned l = 0; l < NX_QUAD; l++) e.cover[l] = s.cover[l] & only, e.raster[l] = s.raster[l] & (S == 1 ? 1 : only), live |= (u32)(e.cover[l] != 0) << l;
        if (!live) return;
        s.tested = 0;
        for (unsigned l = 0; l < NX_QUAD; l++) e.pixel_x[l] = s.x + (l & 1), e.pixel_y[l] = s.y + (l >> 1);
        worker().quads++;
        CHECK(nx_run(s.p, &e, live), "%s", s.error);
        CHECK(!s.unannounced, "%s emits depth or stencil, and the descriptor does not say so: the job hangs", nx_name(s.p));
        if (s.zs && (s.kill == 3 || s.update == 3) && !nx_discards(s.p)) CHECK(s.tested == live, "%s has no late test", nx_name(s.p));
    };
    const auto run = [&](FragmentStage &s, nx_env &e) {
        if (!s.per_sample) return once(s, e, 15);
        for (u32 k = 0; k < S; k++) s.sample = e.sample = k, once(s, e, 1u << k);
    };
    const auto samples_of = [&](FragmentStage &s, const u32 *d) {
        s.samples = S, s.per_sample = bits(d, 0, 11, 1), s.alpha_to_coverage = bits(d, 0, 22, 1);
        CHECK(bits(d, 0, 19, 1) == (S == 4) && (S == 4 || (!s.per_sample && !s.alpha_to_coverage)), "a draw's samples");
        CHECK(!s.alpha_to_coverage || (bits(d, 0, 20, 1) && !(d[0] & 1)), "alpha to coverage, and what is below is killed");
    };
    FragmentStage load(*this);
    nx_env load_env = {};
    const unsigned pre = f[0] & 7;
    CHECK(pre <= 2);
    if (pre) {
        u32 d[32];
        CHECK(addr(f, 6) % 128 == 0);
        get(addr(f, 6), d, sizeof(d));
        samples_of(load, d);
        CHECK(S == 1 || load.per_sample, "samples are loaded one by one");
        load.targets = &targets, load.width = (W + 1) & ~1u;
        if (!load.open(d + 16, G77_STAGE_FRAGMENT)) { *status = 0x58; return; }
        load.preload = true;
        // a target that is not loaded must not be named; the shader writes only those it loads
        const unsigned n = bits(d, 12, 0, 4);
        load.blends.resize(n);
        for (unsigned i = 0; i < n; i++) get((addr(d, 12) & ~15ull) + 16 * i, load.blends[i].data(), 16);
        load.fill_fragment(load_env);
    }
    FragmentStage load_depth(*this);
    nx_env load_depth_env = {};
    const unsigned pre_depth = bits(f, 0, 3, 3);
    CHECK(!pre_depth || ((pre_depth == 1 || pre_depth == 2) && has_depth));
    if (pre_depth) {
        u32 d[32];
        get(addr(f, 6) + 128, d, sizeof(d));
        samples_of(load_depth, d);
        CHECK(S == 1 || load_depth.per_sample, "samples are loaded one by one");
        load_depth.targets = &targets, load_depth.width = (W + 1) & ~1u, load_depth.zs = &depth;
        if (!load_depth.open(d + 16, G77_STAGE_FRAGMENT)) { *status = 0x58; return; }
        load_depth.load_depth(d, false);
        load_depth.preload = true;
        CHECK(!bits(d, 12, 0, 4) && nx_emits_depth(load_depth.p) && load_depth.kill == 3);
        load_depth.fill_fragment(load_depth_env);
        load_depth.fill_depth(load_depth_env);
    }
    FragmentStage last(*this);
    nx_env last_env = {};
    const unsigned post = bits(f, 0, 6, 3);
    CHECK(post <= 2);
    if (post) { // runs when a tile is done
        u32 d[32];
        CHECK(addr(f, 6) % 128 == 0);
        get(addr(f, 6) + 256, d, sizeof(d));
        samples_of(last, d);
        CHECK(!(d[0] & 1), "it reads the tile, and kills what is below");
        last.targets = &targets, last.width = (W + 1) & ~1u;
        if (!last.open(d + 16, G77_STAGE_FRAGMENT)) { *status = 0x58; return; }
        last.preload = last.last = true;
        last.blends.resize(bits(d, 12, 0, 4));
        for (unsigned i = 0; i < last.blends.size(); i++) get((addr(d, 12) & ~15ull) + 16 * i, last.blends[i].data(), 16);
        last.fill_fragment(last_env);
    }
    const auto load_tile = [&](u32 tx, u32 ty, bool color, bool zs) {
        worker().loaded++;
        for (u32 y = ty * 16; y < std::min(H, ty * 16 + 16); y += 2)
            for (u32 x = tx * 16; x < std::min(W, tx * 16 + 16); x += 2) {
                const u32 live = 1u | (x + 1 < W) << 1 | (y + 1 < H) << 2 | (x + 1 < W && y + 1 < H) << 3;
                load.x = load_depth.x = x, load.y = load_depth.y = y;
                for (unsigned l = 0; l < NX_QUAD; l++) load.cover[l] = load.raster[l] = load_depth.cover[l] = load_depth.raster[l] = live >> l & 1 ? S == 4 ? 15 : 1 : 0;
                if (color) run(load, load_env);
                if (zs) run(load_depth, load_depth_env);
            }
    };
    const auto touch = [&](u32 tx, u32 ty) { // a primitive comes to this tile for the first time
        if (touched[ty * tw + tx]) return;
        touched[ty * tw + tx] = 1;
        if (pre || pre_depth) load_tile(tx, ty, pre, pre_depth);
    };

    {
        FragmentStage s(*this);
        nx_env e = {};
        u64 open = 0;
        const auto tell = [&](FragmentStage &s) { // each strip as if on a core of its own; some have no such number
            static std::mutex m;
            const std::lock_guard l(m);
            const u64 at = s.count_at + 8 * (ty0 / 4 % 23);
            if (s.counted) { const u64 sum = get<u64>(at) + s.counted; put(at, &sum, 8); }
            s.counted = 0;
        };
        for (const Primitive &p : todo) {
            if (open != p.dcd) {
                tell(s);
                u32 d[32];
                get(p.dcd, d, sizeof(d));
                samples_of(s, d);
                s.targets = &targets, s.width = (W + 1) & ~1u;
                if (!s.open(d + 16, G77_STAGE_FRAGMENT)) { *status = 0x58; return; }
                CHECK(bits(d, 0, 20, 1) == nx_discards(s.p) || !nx_discards(s.p), "%s discards, the draw does not say so", nx_name(s.p));
                s.load_blends(d);
                s.front_ccw = bits(d, 0, 16, 1), s.cull_front = bits(d, 0, 17, 1), s.cull_back = bits(d, 0, 18, 1);
                s.zs = has_depth ? &depth : nullptr;
                s.load_depth(d, has_depth);
                CHECK((get<u32>(p.dcd - 128 + 32) >> 16 & 3) == (bits(s.ds, 4, 22, 1) ? 3 : 0), "the job and its depth descriptor differ about near and far"); // word 8 of the job
                s.fill_fragment(e);
                s.fill_depth(e);
                open = p.dcd;
            }
            float pos[3][4];
            s.provokes = p.provokes;
            for (int k = 0; k < 3; k++) {
                get(p.packet[k], pos[k], 16);
                s.w[k] = pos[k][3], s.z[k] = pos[k][2];
                s.varyings[k].clear();
                if (p.varyings) {
                    const u32 stride = p.stride;
                    s.varyings[k].resize((stride - 16) / 4);
                    get(p.packet[k] + 16, s.varyings[k].data(), stride - 16);
                }
            }
            int64_t X[3], Y[3];
            bool finite = true;
            for (int k = 0; k < 3; k++) {
                finite = finite && std::isfinite(pos[k][0]) && std::isfinite(pos[k][1]) && std::fabs(pos[k][0]) < 1e6f && std::fabs(pos[k][1]) < 1e6f;
                X[k] = finite ? std::llrint((double)pos[k][0] * 256) : 0;
                Y[k] = finite ? std::llrint((double)pos[k][1] * 256) : 0;
            }
            if (!finite) continue;
            int64_t area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
            // a line has 'width' pixels in each column, or row, that it goes through the middle of; its last end is not there
            const int64_t DX = X[1] - X[0], DY = Y[1] - Y[0];
            const bool flat = llabs(DX) >= llabs(DY);
            if (p.line) area = DX || DY ? -1 : 0;
            if (p.point) area = -1;
            if (!area) continue;
            const int sign = area > 0 ? 1 : -1;
            // corners behind the eye (w < 0) are projected through it: a pixel is inside where the weights in space are positive, and w is
            const bool corner_behind = !p.line && !p.point && (s.w[0] < 0 || s.w[1] < 0 || s.w[2] < 0), mirrored = corner_behind && ((s.w[0] < 0) ^ (s.w[1] < 0) ^ (s.w[2] < 0));
            if (corner_behind && s.w[0] < 0 && s.w[1] < 0 && s.w[2] < 0) continue;
            const auto in_front = [&](const auto &b) {
                double q = 0;
                bool in = true;
                for (int k = 0; k < 3; k++) q += b[k] * s.w[k], in = in && b[k] * s.w[k] >= 0;
                return in && q > 0;
            };
            e.front = p.line || p.point || ((area < 0) != mirrored) == s.front_ccw; // y goes down
            if (e.front ? s.cull_front : s.cull_back) continue;
            s.front = e.front;
            if (has_depth) {
                const double ax = pos[1][0] - pos[0][0], ay = pos[1][1] - pos[0][1], bx = pos[2][0] - pos[0][0], by = pos[2][1] - pos[0][1];
                const double az = pos[1][2] - pos[0][2], bz = pos[2][2] - pos[0][2], n = ax * by - bx * ay;
                s.slope = p.point ? 0 : p.line ? (float)std::fabs(az / std::max(std::fabs(ax), std::fabs(ay))) : (float)std::max(std::fabs((az * by - bz * ay) / n), std::fabs((bz * ax - az * bx) / n));
                int exponent;
                std::frexp(std::max({std::fabs(pos[0][2]), std::fabs(pos[1][2]), std::fabs(pos[2][2])}), &exponent);
                s.unit = std::ldexp(1.0f, exponent - 1 - 23);
            }
            area *= sign;
            const int64_t around = std::llrint((p.line ? p.width : p.point) * 128); // half its size
            const auto in_line = [&](double at, int64_t pixel) {
                const int64_t wide = std::max<int64_t>(1, std::llrint(p.width)), from = (int64_t)std::floor(at / 256 - (double)(wide - 1) / 2);
                return pixel >= from && pixel < from + wide;
            };
            int64_t lx = std::max(p.x0, tx0 * 16), ly = std::max(p.y0, ty0 * 16), hx = std::min({p.x1, W - 1, tx1 * 16 + 15}), hy = std::min({p.y1, H - 1, ty1 * 16 + 15});
            if (!corner_behind) {
                lx = std::max<int64_t>(lx, (std::min({X[0], X[1], X[2]}) - 128 - around) >> 8), ly = std::max<int64_t>(ly, (std::min({Y[0], Y[1], Y[2]}) - 128 - around) >> 8);
                hx = std::min<int64_t>(hx, (std::max({X[0], X[1], X[2]}) + 128 + around) >> 8), hy = std::min<int64_t>(hy, (std::max({Y[0], Y[1], Y[2]}) + 128 + around) >> 8);
            }
            for (int64_t y = ly & ~1; y <= hy; y += 2)
                for (int64_t x = lx & ~1; x <= hx; x += 2) {
                    u32 any = 0;
                    for (unsigned l = 0; l < NX_QUAD; l++) {
                        const int64_t px = x + (l & 1), py = y + (l >> 1), sx = px * 256 + 128, sy = py * 256 + 128;
                        const bool inside = px >= lx && px <= hx && py >= ly && py <= hy;
                        bool in = inside;
                        u32 which = 0;
                        for (u32 k = 0; S == 4 && k < 4; k++) { // the same at the samples
                            const int64_t kx = px * 256 + SAMPLE[k][0], ky = py * 256 + SAMPLE[k][1];
                            bool hit = inside;
                            if (p.point) {
                                hit = hit && kx >= X[0] - around && kx < X[0] + around && ky >= Y[0] - around && ky < Y[0] + around;
                                s.sample_bary[k][l][0] = 1, s.sample_bary[k][l][1] = s.sample_bary[k][l][2] = 0;
                            } else if (!p.line) for (int c = 0; c < 3; c++) {
                                const int a = (c + 1) % 3, b = (c + 2) % 3;
                                const int64_t dx = (X[b] - X[a]) * sign, dy = (Y[b] - Y[a]) * sign, v = dx * (ky - Y[a]) - dy * (kx - X[a]);
                                hit = hit && (corner_behind || v > 0 || (v == 0 && (dy < 0 || (dy == 0 && dx > 0))));
                                s.sample_bary[k][l][c] = (double)v / (double)area;
                                s.step[0][c] = -(double)dy * 256 / (double)area, s.step[1][c] = (double)dx * 256 / (double)area;
                            }
                            if (corner_behind) hit = hit && in_front(s.sample_bary[k][l]);
                            which |= (u32)hit << k;
                        }
                        if (p.point) {
                            in = in && sx >= X[0] - around && sx < X[0] + around && sy >= Y[0] - around && sy < Y[0] + around;
                            s.bary[l][0] = 1, s.bary[l][1] = s.bary[l][2] = 0;
                            s.inside[l][0] = (float)(sx - X[0] + around) / (2 * around), s.inside[l][1] = (float)(sy - Y[0] + around) / (2 * around);
                        } else if (p.line) {
                            const double t = flat ? (double)(sx - X[0]) / DX : (double)(sy - Y[0]) / DY;
                            const double at = flat ? Y[0] + t * DY : X[0] + t * DX;
                            in = in && t >= 0 && t < 1 && in_line(at, flat ? py : px);
                            s.bary[l][0] = 1 - t, s.bary[l][1] = t, s.bary[l][2] = 0;
                        } else for (int k = 0; k < 3; k++) {
                            const int a = (k + 1) % 3, b = (k + 2) % 3;
                            const int64_t dx = (X[b] - X[a]) * sign, dy = (Y[b] - Y[a]) * sign;
                            const int64_t v = dx * (sy - Y[a]) - dy * (sx - X[a]);
                            const bool top_left = dy < 0 || (dy == 0 && dx > 0);
                            in = in && (corner_behind || v > 0 || (v == 0 && top_left));
                            s.bary[l][k] = (double)v / (double)area;
                            s.step[0][k] = -(double)dy * 256 / (double)area, s.step[1][k] = (double)dx * 256 / (double)area;
                        }
                        if (corner_behind) in = in && in_front(s.bary[l]);
                        if (S == 1) which = in;
                        else if (p.line) { // as with one sample: what the hardware does is not known here
                            which = in ? 15 : 0;
                            for (int k = 0; k < 4; k++) memcpy(s.sample_bary[k][l], s.bary[l], sizeof(s.bary[l]));
                        }
                        s.cover[l] = s.raster[l] = which, any |= which;
                    }
                    if (!any) continue;
                    touch((u32)x / 16, (u32)y / 16);
                    s.x = (u32)x, s.y = (u32)y;
                    if (s.zs) s.early();
                    for (unsigned l = 0; l < NX_QUAD; l++) s.count(s.cover[l], false);
                    run(s, e);
                }
        }
        tell(s);
    }
    if (pre == 1 || pre_depth == 1) // in every tile. The hardware may count those as drawn on and store them: so does this
        for (u32 ty = ty0; ty <= ty1; ty++)
            for (u32 tx = tx0; tx <= tx1; tx++)
                if (!touched[ty * tw + tx]) load_tile(tx, ty, pre == 1, pre_depth == 1), touched[ty * tw + tx] = 1;
    if (post)
        for (u32 ty = ty0; ty <= ty1; ty++)
            for (u32 tx = tx0; tx <= tx1; tx++) {
                if (post == 2 && !touched[ty * tw + tx]) continue;
                for (u32 y = ty * 16; y < std::min(H, ty * 16 + 16); y += 2)
                    for (u32 x = tx * 16; x < std::min(W, tx * 16 + 16); x += 2) {
                        const u32 live = 1u | (x + 1 < W) << 1 | (y + 1 < H) << 2 | (x + 1 < W && y + 1 < H) << 3;
                        last.x = x, last.y = y;
                        for (unsigned l = 0; l < NX_QUAD; l++) last.cover[l] = last.raster[l] = live >> l & 1 ? S == 4 ? 15 : 1 : 0;
                        run(last, last_env);
                    }
            }
    });
    if (*status != 1) return;

    strips(ty0, ty1, status, [&](u32 ty0, u32 ty1, u32 *) {
    for (u32 ty = ty0; ty <= ty1; ty++)
        for (u32 tx = tx0; tx <= tx1; tx++) {
            bool any = false;
            for (Target &x : targets) {
                if (!x.store || !(touched[ty * tw + tx] || x.clean_store)) continue;
                any = true;
                const u32 x0 = std::max(tx * 16, bx0), x1 = std::min(tx * 16 + 15, bx1);
                u32 undefined = 0;
                for (u32 smp = 0; smp < (x.average || x.one ? 1 : S); smp++)
                for (u32 y = std::max(ty * 16, by0); y <= std::min(ty * 16 + 15, by1); y++) {
                    uint8_t row[16 * 16];
                    for (u32 px = x0; px <= x1; px++) {
                        const size_t at = ((size_t)y * ((W + 1) & ~1u) + px) * S + smp;
                        Pixel mean = x.px[at];
                        undefined += !x.defined[at];
                        if (x.average) for (int k = 0; k < 4; k++) {
                            float sum = 0;
                            for (u32 q = 0; q < S; q++) sum += as_float(x.px[at + q].w[k]) / 4, undefined += !x.defined[at + q];
                            mean.w[k] = as_u32(sum);
                        }
                        const u32 *w = mean.w;
                        uint8_t *o = row + (px - x0) * x.cpp();
                        if (x.internal == 1)
                            for (u32 k = 0; k < x.cpp(); k++) {
                                const u32 from = x.swizzle >> 3 * k & 7;
                                const float v = as_float(w[from]);
                                o[k] = (uint8_t)std::lrint((x.srgb && from < 3 ? to_srgb(v) : v) * 255);
                            }
                        else if (x.internal == 2) {
                            u32 v = (u32)std::lrint(as_float(w[3]) * 3) << 30;
                            for (int k = 0; k < 3; k++) v |= (u32)std::lrint(as_float(w[x.swizzle >> 3 * k & 7]) * 1023) << 10 * k;
                            memcpy(o, &v, 4);
                        } else if (x.internal == 20) Format(89).write(o, w);
                        else if (x.internal <= 18)
                            for (u32 k = 0; k < x.cpp() / 2; k++) { const uint16_t q = float_to_half(as_float(w[k])); memcpy(o + 2 * k, &q, 2); }
                        else memcpy(o, w, x.cpp());
                    }
                    if (x.layout == 1) {
                        for (u32 px = x0; px <= x1; px++) put(x.base + (u64)ty * x.stride + ((u64)tx * 256 + in_tile(px & 15, y & 15)) * x.cpp(), row + (px - x0) * x.cpp(), x.cpp());
                        continue;
                    }
                    if (x.layout == 12) {
                        const Afbc h = {x.body + (ty * (x.stride / 16) + tx) * 256 * x.cpp(), x.cpp(), x.mode, afbc_mark(x.ytr)};
                        put(x.base + (u64)ty * x.stride + tx * 16, &h, 16);
                        put(x.base + h.offset + (u64)(y & 15) * 16 * x.cpp(), row, (size_t)(x1 - x0 + 1) * x.cpp());
                        continue;
                    }
                    put(x.base + (u64)smp * x.each + (u64)y * x.stride + (u64)x0 * x.cpp(), row, (size_t)(x1 - x0 + 1) * x.cpp());
                }
                CHECK(!undefined, "target %zu, tile %u, %u: %u pixels stored that were neither loaded nor drawn", (size_t)(&x - targets.data()), tx, ty, undefined);
            }
            if (extension && (touched[ty * tw + tx] || depth.clean)) {
                any = true;
                const u32 x0 = std::max(tx * 16, bx0), n = std::min(tx * 16 + 15, bx1) - x0 + 1;
                for (u32 smp = 0; smp < S; smp++)
                for (u32 y = std::max(ty * 16, by0); y <= std::min(ty * 16 + 15, by1); y++) {
                    const size_t at = ((size_t)y * depth.width + x0) * S + smp;
                    float z[16];
                    uint8_t st[16];
                    for (u32 k = 0; k < n; k++) z[k] = depth.z[at + k * S], st[k] = depth.s[at + k * S];
                    if (z_stored && depth.z16) {
                        uint16_t h[16];
                        for (u32 k = 0; k < n; k++) h[k] = (uint16_t)(std::min(std::max(z[k], 0.f), 1.f) * 65535.f + .5f);
                        put(depth.z_base + (u64)smp * depth.z_each + (u64)y * depth.z_stride + x0 * 2, h, n * 2);
                    } else if (z_stored) put(depth.z_base + (u64)smp * depth.z_each + (u64)y * depth.z_stride + x0 * 4, z, n * 4);
                    if (s_stored) put(depth.s_base + (u64)smp * depth.s_each + (u64)y * depth.s_stride + x0, st, n);
                }
            }
            worker().stored += any;
        }
    });
}
} // namespace g77
