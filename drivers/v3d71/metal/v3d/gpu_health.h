/* When to stop using a GPU that does not do its jobs, and when to try it again.
 *
 * One failed job costs a picture some of its parts and up to two seconds. GPU_BAD_JOBS of them within a minute switch the
 * GPU off, so that the CPU draws. After a pause one job is let through: the GPU stays on if that works, else the next pause
 * is twice as long. The pauses begin anew once the GPU has worked for as long as the longest of them. */
#ifndef GPU_HEALTH_H
#define GPU_HEALTH_H
#include <stdbool.h>
#include <stdint.h>

enum { GPU_BAD_JOBS = 4 };
#define GPU_HEALTH_S 1000000000ull
#define GPU_BAD_WINDOW (60 * GPU_HEALTH_S)
#define GPU_PAUSE_FIRST (30 * GPU_HEALTH_S)
#define GPU_PAUSE_LONGEST (15 * 60 * GPU_HEALTH_S)

struct gpu_health {
    uint64_t failed_at[GPU_BAD_JOBS]; /* a ring; 0: none */
    uint64_t retry_at, pause, back_at, last_job;
    unsigned next;
    bool off, on_trial, gone; /* gone: the kernel takes no more jobs, until the next start */
};

static inline bool gpu_health_off(struct gpu_health *h, uint64_t now) {
    if (h->gone) return true;
    if (h->off && now >= h->retry_at) {
        h->off = false;
        h->on_trial = true;
        h->back_at = now;
    }
    return h->off;
}

/* 'job': its number, since several may wait for the same one. True: this switches the GPU off. */
static inline bool gpu_health_failed(struct gpu_health *h, uint64_t job, uint64_t now) {
    if (job == h->last_job) return false;
    h->last_job = job;
    h->failed_at[h->next] = now;
    h->next = (h->next + 1) % GPU_BAD_JOBS;
    const uint64_t oldest = h->failed_at[h->next]; /* of the last GPU_BAD_JOBS, with this one */
    if (h->off || (!h->on_trial && (!oldest || now - oldest > GPU_BAD_WINDOW))) return false;
    if (h->back_at && now - h->back_at >= GPU_PAUSE_LONGEST) h->pause = 0;
    h->pause = !h->pause                          ? GPU_PAUSE_FIRST
               : h->pause * 2 < GPU_PAUSE_LONGEST ? h->pause * 2
                                                  : GPU_PAUSE_LONGEST;
    h->retry_at = now + h->pause;
    h->off = true;
    h->on_trial = false;
    for (int i = 0; i < GPU_BAD_JOBS; i++)
        h->failed_at[i] = 0;
    return true;
}

static inline void gpu_health_worked(struct gpu_health *h) {
    if (!h->off) h->on_trial = false;
}
#endif
