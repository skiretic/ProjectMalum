// SPDX-License-Identifier: MIT
// The display driver's turning job (drivers/experimental/mt6893/mt6893_turn.hpp) on the software GPU: every value of a half float, both formats, a picture in
// the middle of a larger one, the bytes around the panel's pixels, and its place in the queue behind another owner's drawing.
#include "iokit_host.h"
#include "mt6893_display_proto.hpp"
#include "mt6893_gpu_burn.hpp"
#include "mt6893_turn.hpp"
#include <vector>

using namespace g77;
namespace disp = malum::mt6893_display;
namespace turn = malum::mt6893_turn;

namespace {
constexpr u64 Desktop = 1, Turner = 7;
Host &h = host();
struct Mem { u32 handle, va; uint8_t *cpu; };
Mem make(u64 bytes, u64 owner) {
    Mem m{};
    CHECK(h.service.create(bytes, owner, m.handle, m.va) == Result::Ok);
    Pages *p = h.service.pages(m.handle, owner);
    p->cpu_mapped = true;
    m.cpu = ((HostMemory::Block *)p->object)->cpu;
    return m;
}
void sync(const Mem &m, u64 owner) { CHECK(h.service.sync(m.handle, owner, 0, 0) == Result::Ok); }
u64 submit(const Mem &job, std::initializer_list<Mem> uses) {
    MalumQueuedCsd q = {};
    q.csd.cfg[0] = job.va + turn::kJobAt;
    q.bo_handles[q.bo_count++] = job.handle;
    for (const Mem &m : uses) q.bo_handles[q.bo_count++] = m.handle;
    u64 number = 0;
    CHECK(h.service.submit(q, Turner, number) == Result::Ok);
    return number;
}

void picture(bool half, u32 pitch, u32 x0, u32 y0) {
    const u32 texel = half ? 8 : 4;
    const Mem job = make(turn::kBytes, Turner), source = make((u64)pitch * (disp::kHeight + y0), Turner), panel = make(disp::kFrameBytes, Turner);
    disp::HalfTable table;
    table.fill();
    std::vector<u32> want(disp::kWidth * disp::kHeight);
    for (u32 y = 0; y < disp::kHeight; y++)
        for (u32 x = 0; x < disp::kWidth; x++) {
            uint8_t *at = source.cpu + (u64)(y + y0) * pitch + (x + x0) * texel;
            const u32 n = y * disp::kWidth + x;
            if (half) { // all of them, but no "not a number"
                u64 p = 0;
                for (u32 c = 0; c < 4; c++) {
                    u32 v = n * (c + 1) + 977 * c;
                    if ((v & 0x7fff) > 0x7c00) v &= 0x83ff;
                    p |= (u64)(v & 0xffff) << 16 * c;
                }
                memcpy(at, &p, 8);
                want[n] = table.pixel(p);
            } else {
                const u32 p = n * 2654435761u;
                memcpy(at, &p, 4);
                want[n] = p | 0xff000000;
            }
        }
    memset(panel.cpu, 0x5a, disp::kFrameBytes);
    turn::write_programs(job.cpu, job.va);
    turn::write_job(job.cpu, job.va, {source.va + y0 * pitch + x0 * texel, pitch, panel.va, disp::kPanelPitch, half});
    for (const Mem &m : {job, source, panel}) sync(m, Turner);
    const u64 number = submit(job, {source, panel});
    h.progress(true);
    CHECK(h.service.status(number).done && !h.service.status(number).failed);
    sync(panel, Turner);
    u32 wrong = 0;
    for (u32 row = 0; row < disp::kPanelHeight; row++)
        for (u32 col = 0; col < disp::kPanelPitch / 4; col++) {
            u32 got;
            memcpy(&got, panel.cpu + row * disp::kPanelPitch + col * 4, 4);
            const u32 expected = col < disp::kPanelWidth ? want[(disp::kPanelWidth - 1 - col) * disp::kWidth + row] : 0x5a5a5a5a;
            if (got != expected && !wrong++) printf("%s: panel %u,%u is %08x, not %08x\n", half ? "half" : "bytes", col, row, got, expected);
        }
    CHECK(!wrong, "%u pixels", wrong);
    for (const Mem &m : {job, source, panel}) CHECK(h.service.destroy(m.handle, Turner) == Result::Ok);
}

// WindowServer's last pass has been sent but not drawn when the display driver sends its job, from another address space: the hardware may
// not start it before that pass has ended.
void after_the_drawing() {
    const Mem job = make(turn::kBytes, Turner), source = make((u64)disp::kWidth * 4 * disp::kHeight, Turner), panel = make(disp::kFrameBytes, Turner);
    turn::write_programs(job.cpu, job.va);
    turn::write_job(job.cpu, job.va, {source.va, disp::kWidth * 4, panel.va, disp::kPanelPitch, false});
    sync(job, Turner);
    const Mem draws = make(16384, Desktop);
    for (u32 i = 0; i < 2; i++) g77_job_header((u32 *)(draws.cpu + 128 * i), G77_JOB_NULL, 1, 0, 0, 0, 0);
    sync(draws, Desktop);
    MalumQueuedCl q = {};
    q.cl.bcl_start = draws.va, q.cl.bcl_end = draws.va + 128, q.cl.rcl_start = draws.va + 128;
    q.bo_count = 1, q.bo_handles[0] = draws.handle;
    u64 drawing = 0;
    CHECK(h.service.submit(q, Desktop, drawing) == Result::Ok);
    const u64 before = h.soft.groups, number = submit(job, {source, panel});
    const auto interrupts = [] {
        h.memory.lock_gpu();
        h.gpu.job_interrupt();
        h.memory.unlock_gpu();
        h.service.collect();
    };
    for (int i = 0; i < 50; i++) h.soft.step(Vertex), interrupts(); // the fragment core stands still
    CHECK(h.soft.groups == before && !h.service.status(number).done && !h.service.status(drawing).done);
    h.progress(true);
    CHECK(h.soft.groups > before && h.service.status(number).done && !h.service.status(number).failed && !h.service.status(drawing).failed);
    for (const Mem &m : {job, source, panel}) CHECK(h.service.destroy(m.handle, Turner) == Result::Ok);
    CHECK(h.service.destroy(draws.handle, Desktop) == Result::Ok);
}

// The load of the clock's test: the results that the kernel driver takes for right.
void load() {
    namespace burn = malum::mt6893_burn;
    const Mem job = make(burn::kBytes, Turner), out = make(burn::words(true) * 4, Turner);
    burn::write(job.cpu, job.va, out.va, true);
    for (const Mem &m : {job, out}) sync(m, Turner);
    const u64 number = submit(job, {out});
    h.progress(true);
    CHECK(h.service.status(number).done && !h.service.status(number).failed);
    sync(out, Turner);
    const u32 sum = burn::sum((const u32 *)out.cpu, burn::words(true));
    CHECK(sum == burn::right_sum(true), "sum %#x, not %#x", sum, burn::right_sum(true));
    for (const Mem &m : {job, out}) CHECK(h.service.destroy(m.handle, Turner) == Result::Ok);
}
} // namespace

int main() {
    h.service.desktop(Turner);
    load();
    after_the_drawing();
    picture(true, disp::kWidth * 8 + 48, 0, 0);
    picture(false, disp::kWidth * 4 + 8, 0, 0);
    picture(true, 1600 * 8, 24, 5);
    puts(errors ? "FAILED" : "turn: PASSED");
    return errors != 0;
}
