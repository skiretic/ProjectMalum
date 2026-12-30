// SPDX-License-Identifier: MIT
// The software Mali-G77 as the GPU of a macOS that runs in QEMU: qemu_gpu RAM-FILE [SECONDS].
// QEMU keeps the guest's memory in a file (-object memory-backend-file,share=on), or in shared memory: shm:/NAME. The kext finds no registers there but
// a page (boards/experimental/retroid-pocket-4-pro/boot/pack.py QEMU_GPU_PA, drivers/experimental/mt6893/mt6893_gpu.cpp GpuIo::ask) through which it asks for every
// register access. This answers, walks the guest's own page tables, and runs the job chains that WindowServer made.
// To see what the guest does with a GPU that fails: SIGUSR1 hangs the next job, SIGUSR2 lets it fault, SIGHUP hangs all
// from then on, or no more. SIGWINCH: the next job hangs, and no reset helps.
// Prints the counters every SECONDS (10), and whatever the software GPU complains about. Ends with QEMU's file's owner:
// kill it, or let it notice that nobody asks for ten minutes.
#include "soft_gpu.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace g77;
int errors;

namespace {
constexpr u64 RamBase = 0x40000000, Page = 0x7EFC8000; // of QEMU's machine "virt"; pack.py QEMU_GPU_PA

std::atomic<int> hang_next, fault_next;
std::atomic<bool> hang_all, dead;

struct Guest : Memory {
    char *ram;
    u64 bytes;
    Guest(char *r, u64 n) : Memory(1), ram(r), bytes(n) {}
    void *gpu(u64 pa) override { return pa >= RamBase && pa - RamBase < bytes ? ram + (pa - RamBase) : nullptr; }
};

// A chain runs for seconds, and the kext asks with its interrupts off: registers are answered meanwhile. Only what
// changes translations waits for the end of the chain. That is as good as on the hardware, since the kext never
// takes away memory that a queued job uses.
struct Hardware : SoftGpu {
    using SoftGpu::SoftGpu;
    const bool no_clock = (power.at_once(), true); // the kext's waits do not come here
    std::mutex lock;
    bool drawing = false;
    std::vector<std::pair<u32, u32>> later;
    u64 chains = 0;
    double seconds = 0;

    virtual bool draw(unsigned as, u64 job, unsigned type, u32 *status, u64 *bad) { return SoftGpu::shade(as, job, type, status, bad); }
    bool shade(unsigned as, u64 job, unsigned type, u32 *status, u64 *bad) override {
        reset_fails = dead;
        if (hang_all || dead || hang_next > 0) {
            if (!hang_all && !dead) hang_next--;
            printf("job %llx hangs\n", job);
            return s[type == G77_JOB_FRAGMENT ? 0 : 1].stuck = true;
        }
        if (fault_next > 0) {
            fault_next--;
            printf("job %llx faults\n", job);
            *bad = 0x1000;
            return true;
        }
        drawing = true;
        lock.unlock();
        const auto t = std::chrono::steady_clock::now();
        const bool known = draw(as, job, type, status, bad);
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
        lock.lock();
        drawing = false;
        chains++;
        seconds += took;
        return known;
    }
    void ask(u32 what, u32 value, u32 &answer) {
        std::lock_guard l(lock);
        const u32 reg = what & ~3u;
        if (!(what & 1))
            answer = read(reg);
        else if (drawing && (reg == 0x30 || (reg >= 0x2400 && reg < 0x2800)))
            later.push_back({reg, value});
        else
            write(reg, value);
    }
    bool work() {
        std::lock_guard l(lock);
        bool moved = false;
        for (unsigned n : {0, 1}) {
            moved |= step(n);
            // Before the other slot goes on: it may have been given a job in an address space that was set up meanwhile.
            for (auto [reg, value] : later) write(reg, value);
            later.clear();
        }
        return moved;
    }
};
} // namespace

int main(int argc, char **argv) {
    const int fd = argc < 2 ? -1 : strncmp(argv[1], "shm:", 4) ? open(argv[1], O_RDWR) : shm_open(argv[1] + 4, O_RDWR);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size < (off_t)(Page - RamBase + 4096)) {
        fprintf(stderr, "qemu_gpu RAM-FILE [SECONDS]: %s\n", fd < 0 ? "no such file" : "the file is too small");
        return 2;
    }
    char *ram = (char *)mmap(nullptr, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ram == MAP_FAILED) return perror("mmap"), 2;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    go_on = true, error_limit = 300;
    signal(SIGUSR1, [](int) { hang_next++; });
    signal(SIGUSR2, [](int) { fault_next++; });
    signal(SIGHUP, [](int) { hang_all = !hang_all; });
    signal(SIGWINCH, [](int) { dead = !dead; });
    Guest memory(ram, st.st_size);
    static Hardware gpu(memory);
    const int every = argc > 2 ? atoi(argv[2]) : 10;
    std::atomic<bool> end = false;
    std::thread worker([&] {
        while (!end)
            if (!gpu.work()) usleep(200);
    });
    auto *page = (std::atomic<u32> *)(ram + (Page - RamBase)); // request, register, value, answered, answer
    u32 done = page[3].load();
    u64 asked = 0, told = 0;
    auto last = std::chrono::steady_clock::now(), report = last;
    printf("software GPU ready, %lld MiB of guest memory\n", (long long)st.st_size >> 20);
    for (unsigned idle = 0;;) {
        const u32 request = page[0].load(std::memory_order_acquire);
        const auto now = std::chrono::steady_clock::now();
        if (request != done) {
            u32 answer = 0;
            gpu.ask(page[1].load(), page[2].load(), answer);
            page[4].store(answer);
            page[3].store(done = request, std::memory_order_release);
            asked++, idle = 0, last = now;
        } else if (++idle > 2000) {
            usleep(50);
            if (now - last > std::chrono::minutes(10)) break;
        }
        if (now - report > std::chrono::seconds(every)) {
            report = now;
            if (asked == told) continue;
            told = asked;
            std::lock_guard l(gpu.lock);
            printf("%llu register accesses, %u resets; %llu shaded jobs in %.1f s: %llu triangles, %llu quads, %llu pixels, tiles %llu loaded "
                   "%llu stored, heap up to %llu KiB; %d complaints\n",
                   asked, gpu.resets, gpu.chains, gpu.seconds, gpu.primitives, gpu.quads, gpu.pixels, gpu.tiles_loaded, gpu.tiles_stored,
                   gpu.heap_peak >> 10, errors);
        }
    }
    end = true;
    worker.join();
    return errors != 0;
}
