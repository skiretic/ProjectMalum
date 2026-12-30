// SPDX-License-Identifier: MIT
/* The file with the reports: its text, and the thread that writes it, on a file system of this test. */
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mt6893_report.cpp"

namespace {
alignas(16384) uint8_t g_memory[CR_SIZE];
std::string g_file, g_log;
bool g_exists, g_regular = true;
int g_open_errors, g_error = 2, g_wanted = -1, g_opened, g_closed, g_contexts, g_sleeps, g_write_error;
uint64_t g_state_at_write;
uint32_t g_most = ~0u;
void (*g_thread)(void *);
} // namespace

extern "C" {
uintptr_t kpi_ml_io_map(uint64_t at, uint64_t) {
    assert(at == CR_PA);
    return reinterpret_cast<uintptr_t>(g_memory);
}
int kpi_PE_parse_boot_argn(const char *name, void *to, int) {
    assert(!std::strcmp(name, "malum_report"));
    if (g_wanted < 0) return 0;
    std::memcpy(to, &g_wanted, 4u);
    return 1;
}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void kpi_IOSleep(unsigned int) {
    ++g_sleeps;
}
void *kpi_IOCreateThread(void (*f)(void *), void *) {
    g_thread = f;
    return &g_thread;
}
void kpi_clock_get_calendar_microtime(unsigned long *s, uint32_t *us) {
    *s = 1798584334u;
    *us = 0u;
}
void *kpi_vfs_context_create(void *) {
    return ++g_contexts, &g_contexts;
}
int kpi_vfs_context_rele(void *) {
    return --g_contexts, 0;
}
void *kpi_vfs_context_ucred(void *) {
    return &g_contexts;
}
int kpi_vnode_open(const char *path, int mode, int, int, void **file, void *) {
    assert(!std::strcmp(path, "/Library/Logs/Malum-crash-reports.txt") && mode == 0x303);
    if (g_open_errors-- > 0) return g_error;
    ++g_opened;
    g_exists = true;
    *file = &g_file;
    return 0;
}
int kpi_vnode_close(void *, int flags, void *) {
    assert(flags == 3);
    return ++g_closed, 0;
}
int kpi_vnode_isreg(void *) {
    return g_regular;
}
int kpi_vn_rdwr(int rw, void *, void *base, int bytes, int64_t offset, int segment, int flags, void *,
                int *rest, void *) {
    assert(offset == 0 && segment == 2 && flags == (rw ? 4 : 0));
    auto n = static_cast<size_t>(bytes);
    if (rw) {
        g_state_at_write = cr_get(g_memory, CR_STATE);
        if (g_write_error) return g_write_error;
        if (n > g_most) n = g_most;
        if (g_file.size() < n) g_file.resize(n);
        std::memcpy(g_file.data(), base, n);
    } else {
        if (n > g_file.size()) n = g_file.size();
        std::memcpy(base, g_file.data(), n);
    }
    *rest = bytes - static_cast<int>(n);
    return 0;
}
void malum_darwin_iolog_tramp(const char *format, const uint64_t *, size_t) {
    g_log += format;
}
}

namespace {
void report(uint64_t state, const std::string &text, const char *reason = "") {
    std::memset(g_memory, 0, sizeof(g_memory));
    cr_new_page(g_memory);
    cr_set(g_memory, CR_STATE, state);
    cr_set(g_memory, CR_CAUSE, CR_PANIC);
    cr_set(g_memory, CR_ALIVE, 77u);
    cr_reason(g_memory, reason);
    cr_set(g_memory, CR_COUNT, text.size());
    for (size_t i = 0; i < text.size(); ++i)
        g_memory[CR_TEXT + i % CR_TEXT_SIZE] = static_cast<uint8_t>(text[i]);
}
/* A start of macOS. True if it had something to save. */
bool run() {
    g_thread = nullptr;
    g_log.clear();
    g_sleeps = 0;
    malum::mt6893_report::start();
    if (g_thread) g_thread(nullptr);
    assert(g_opened == g_closed && g_contexts == 0);
    return g_thread != nullptr;
}
uint64_t state() {
    return cr_get(g_memory, CR_STATE);
}
} // namespace

int main() {
    using namespace malum::mt6893_report;
    char text[64];
    for (const auto &[t, want] : {std::pair<uint64_t, const char *>{0u, "1970-01-01 00:00:00 UTC"},
                                  {951782400u, "2000-02-29 00:00:00 UTC"},
                                  {1798584334u, "2026-12-29 22:45:34 UTC"},
                                  {1798761599u, "2026-12-31 23:59:59 UTC"},
                                  {1709251199u, "2024-02-29 23:59:59 UTC"}}) {
        Writer w(text, sizeof(text));
        w.time(t);
        assert(std::string(text, w.used()) == want);
    }

    /* Nothing to report, saved already, switched off, no page: no thread and no file. */
    for (const uint64_t s : {CR_NONE, CR_SAVED, CR_SAVING, CR_HELD}) {
        report(s, "[UFS] x\n");
        assert(!run() && state() == s && !g_exists);
    }
    g_wanted = 0;
    report(CR_NEW, "[UFS] x\n");
    assert(!run() && state() == CR_NEW);
    g_wanted = -1;
    std::memset(g_memory, 0, sizeof(g_memory));
    assert(!run());

    /* The volume comes late. */
    report(CR_NEW, "[UFS] x\n", "panic(cpu 1): why");
    g_open_errors = 4;
    assert(run() && state() == CR_SAVED && g_sleeps == 5 && g_state_at_write == CR_SAVING);
    const std::string first = std::string(kFirstLine) +
                              "\n=== 2026-12-29 22:45:34 UTC, found after the next start: kernel panic, "
                              "77 s after its start\n=== panic(cpu 1): why\n[UFS] x\n";
    assert(g_file == first);
    assert(!run()); /* once only */

    /* The newest first; the text is a ring; what is not a character does not get in. */
    std::string lines;
    while (lines.size() < CR_TEXT_SIZE + 100u)
        lines += "[UFS] line " + std::to_string(lines.size()) + "\n";
    lines.replace(lines.size() - 3u, 2u, "\x01\xff");
    report(CR_NEW, lines);
    cr_set(g_memory, CR_LOST, 2u);
    assert(run() && state() == CR_SAVED);
    assert(g_file.starts_with(kFirstLine) && g_file.ends_with(first.substr(kFirstBytes)));
    assert(g_file.find("nothing is left: 2\n[UFS] line ") != std::string::npos);
    assert(g_file.find("??\n") != std::string::npos && g_file.find('\xff') == std::string::npos);

    /* It stops growing, and is never shorter than before. */
    size_t before = g_file.size();
    for (int i = 0; i < 12; ++i) {
        report(CR_NEW, lines);
        assert(run() && state() == CR_SAVED && g_file.size() >= before && g_file.size() <= kFileBytes);
        before = g_file.size();
    }
    assert(before == kFileBytes && g_file.starts_with(kFirstLine));

    /* What cannot be written stays in memory; somebody else's file stays as it is. */
    g_file = "mine";
    report(CR_NEW, "[UFS] x\n");
    assert(run() && state() == CR_NEW && g_file == "mine" && g_sleeps == 1);
    g_file = first;
    g_regular = false;
    assert(run() && state() == CR_NEW && g_file == first && g_sleeps == 120);
    g_regular = true;
    g_open_errors = 1000, g_error = 30;
    assert(run() && state() == CR_NEW && g_log.find("NOT SAVED") != std::string::npos);
    g_open_errors = 0;
    g_write_error = 5;
    assert(run() && state() == CR_NEW && g_file == first);
    g_write_error = 0;
    g_most = 10u; /* the disk is full */
    assert(run() && state() == CR_NEW);
    std::puts("ok");
    return 0;
}
