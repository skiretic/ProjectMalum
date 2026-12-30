// SPDX-License-Identifier: MIT
// The software GPU of a macOS in QEMU: an address space that is set up while a long picture is drawn serves the job that is
// sent to the other slot after that. macOS saw a page fault at the first byte of a program's first job otherwise.
#define main qemu_gpu_main
#include "qemu_gpu.cpp"
#undef main

namespace {
constexpr u64 Picture = 0x2000000, Kernel = 0x235a000;
struct Test : Hardware {
    using Hardware::Hardware;
    u64 root = 0;
    void tell(u32 reg, u32 value) { u32 none; ask(reg | 1, value, none); }
    void space(unsigned as, u64 table) {
        const u32 b = 0x2400 + as * 0x40;
        tell(b, (u32)table), tell(b + 4, (u32)(table >> 32)), tell(b + 8, 0x8f4c), tell(b + 0x30, 0x420001c6), tell(b + 0x18, 1);
    }
    void start(unsigned slot, u64 chain, unsigned as) {
        const u32 b = 0x1840 + slot * 0x80;
        tell(b, (u32)chain), tell(b + 4, 0), tell(b + 0x10, 0x660067), tell(b + 0x18, as), tell(b + 0x20, 1);
    }
    bool draw(unsigned, u64, unsigned type, u32 *status, u64 *) override { // what the kext does meanwhile
        if (type != G77_JOB_FRAGMENT) return false;
        space(1, root);
        start(1, Kernel, 1);
        *status = 1;
        return true;
    }
};
} // namespace

int main() {
    static Memory memory(64);
    static Test gpu(memory);
    gpu.first_job_lost = false;
    gpu.tell(0xf00, 15u << 16);
    for (u32 reg : {0x1a0, 0x180, 0x190}) gpu.tell(reg, reg == 0x180 ? 0x660067 : 1);
    PageTable tables[2];
    const u64 at[] = {Picture, Kernel};
    for (int i = 0; i < 2; i++) {
        const u64 pa = memory.alloc();
        ((u32 *)memory.at(pa))[4] = (i ? G77_JOB_NULL : G77_JOB_FRAGMENT) << 1;
        memory.clean(memory.at(pa), 512);
        CHECK(tables[i].init(memory) && tables[i].map(at[i], pa, 4096, MapWrite | MapExecute));
    }
    gpu.root = tables[1].root();
    gpu.space(0, tables[0].root());
    gpu.start(0, Picture, 0);
    for (int i = 0; i < 10; i++) gpu.work();
    CHECK(!gpu.mmu_raw, "page fault at %x", gpu.r[0x2400 + 0x40 + 0x20]);
    for (int n = 0; n < 2; n++) CHECK(!gpu.s[n].active && gpu.s[n].status == gpu.idle_status, "slot %d: status %x", n, gpu.s[n].status);
    printf("simulator in QEMU: %s\n", errors ? "FAILED" : "PASSED");
    return errors != 0;
}
