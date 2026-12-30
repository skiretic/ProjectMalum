// SPDX-License-Identifier: MIT
/* Writes the report that the loader has kept in memory (crash_report.h) to a file, when macOS runs again.
 *
 * Nothing here runs in a panic, and no disk is written past the file system: it is an ordinary file on the volume that macOS
 * started from. A run that ends badly while the file is written is not tried again (CR_HELD), so a fault here cannot
 * end every start. */

#include "mt6893_report.hpp"

#include "malum_platform.hpp"
#include "mt6893_report_text.hpp"
#include "vma2_kpi.hpp"

/* build_mt6893_kext.py, EXTRA_KPI. The types and numbers are those of the Kernel framework's sys/vnode.h and sys/fcntl.h. */
extern "C" {
int kpi_vnode_open(const char *path, int fmode, int cmode, int flags, void **vnode, void *context);
int kpi_vnode_close(void *vnode, int flags, void *context);
int kpi_vnode_isreg(void *vnode);
int kpi_vn_rdwr(int rw, void *vnode, void *base, int bytes, int64_t offset, int segment, int flags,
                void *credentials, int *rest, void *process);
void *kpi_vfs_context_create(void *context);
int kpi_vfs_context_rele(void *context);
void *kpi_vfs_context_ucred(void *context);
}

namespace malum::mt6893_report {
namespace {

constexpr char kPath[] = "/Library/Logs/Malum-crash-reports.txt";
constexpr int kRead = 0x1, kWrite = 0x2, kNoFollow = 0x100, kCreate = 0x200;
constexpr int kUioRead = 0, kUioWrite = 1, kSystemSpace = 2, kSync = 0x4;
constexpr uint32_t kEveryMs = 5000u, kTries = 120u; /* ten minutes: the volume is mounted late */

MmioRegion g_page;

class File {
  public:
    File() noexcept : context_(kpi_vfs_context_create(nullptr)) {}
    ~File() noexcept {
        if (file_) (void)kpi_vnode_close(file_, kRead | kWrite, context_);
        if (context_) (void)kpi_vfs_context_rele(context_);
    }
    File(const File &) = delete;
    File &operator=(const File &) = delete;

    int open() noexcept {
        constexpr int kNoMemory = 12, kNotAFile = 22;
        if (!context_) return kNoMemory;
        const int error =
            kpi_vnode_open(kPath, kRead | kWrite | kCreate | kNoFollow, 0644, 0, &file_, context_);
        if (error) file_ = nullptr;
        return error ? error : kpi_vnode_isreg(file_) ? 0 : kNotAFile;
    }
    /* From the start of the file. `bytes`: in, how many; out, how many there were. */
    int all(bool write, char *data, uint32_t &bytes) noexcept {
        int rest = 0;
        const int error =
            kpi_vn_rdwr(write ? kUioWrite : kUioRead, file_, data, static_cast<int>(bytes), 0, kSystemSpace,
                        write ? kSync : 0, kpi_vfs_context_ucred(context_), &rest, nullptr);
        bytes -= static_cast<uint32_t>(rest);
        return error;
    }

  private:
    void *context_, *file_ = nullptr;
};

uint64_t unix_time() noexcept {
    unsigned long seconds = 0u;
    uint32_t us = 0u;
    kpi_clock_get_calendar_microtime(&seconds, &us);
    return seconds;
}

/* An error number of XNU, 0: done. -1: the file is not ours. `begin` is called once the file is open. */
int save(char *file, char *old, void (*begin)()) noexcept {
    File f;
    if (const int error = f.open()) return error;
    begin();
    uint32_t had = kFileBytes;
    if (const int error = f.all(false, old, had)) return error;
    if (!is_ours(old, had)) return -1;
    Writer out(file, kFileBytes);
    out.word(kFirstLine);
    write(out, g_page.raw(), unix_time());
    const uint32_t bytes = append_old(file, out.used(), old, had);
    uint32_t written = bytes;
    const int error = f.all(true, file, written);
    return error ? error : written == bytes ? 0 : 28; /* ENOSPC */
}

void saver(void *) noexcept {
    auto *memory = static_cast<char *>(kpi_IOMallocData(2u * kFileBytes));
    if (!memory) return;
    int error = 0;
    for (uint32_t i = 0u; i < kTries; ++i) {
        kpi_IOSleep(kEveryMs);
        error = save(memory, memory + kFileBytes, [] { g_page.wr64(CR_STATE, CR_SAVING); });
        if (error <= 0) break;
        g_page.wr64(CR_STATE, CR_NEW);
    }
    g_page.wr64(CR_STATE, error == 0 ? CR_SAVED : CR_NEW);
    kpi_IOFreeData(memory, 2u * kFileBytes);
    if (error == 0)
        klog("[MT6893-REPORT] saved in %s\n", kPath);
    else
        klog("[MT6893-REPORT] NOT SAVED (%d), it stays in memory: %s\n", error, kPath);
}

} // namespace

void start() noexcept {
    int wanted = 1; /* a number is stored as 32 bits, whatever the buffer */
    if (kpi_PE_parse_boot_argn("malum_report", &wanted, sizeof(wanted)) && wanted == 0) return;
    if (!g_page.map(CR_PA, CR_SIZE) || !cr_like(g_page.rd64(CR_MAGIC), CR_MAGIC_VALUE)) return;
    const uint64_t state = g_page.rd64(CR_STATE);
    if (state != CR_NEW && state != CR_HELD) return;
    klog("[MT6893-REPORT] the last run did not end well: %s, %llu s after its start%s\n",
         cr_cause(g_page.rd64(CR_CAUSE)), g_page.rd64(CR_ALIVE),
         state == CR_HELD ? ". Not saved: the run before ended badly while it saved one" : "");
    if (state == CR_NEW && !kpi_IOCreateThread(saver, nullptr)) klog("[MT6893-REPORT] no thread\n");
}

} // namespace malum::mt6893_report
