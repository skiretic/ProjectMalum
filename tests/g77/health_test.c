/* SPDX-License-Identifier: MIT */
/* gpu_health.h: when the GPU is given up and when it is tried again */
#include "gpu_health.h"
#include <stdio.h>
static int bad;
static void expect(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
}
#define S GPU_HEALTH_S
int main(void) {
    struct gpu_health h = {0};
    uint64_t job = 0, t = 100 * S;
    expect(!gpu_health_off(&h, t), "on at the start");
    bool off = false;
    for (int i = 0; i < 50; i++) off |= gpu_health_failed(&h, ++job, t += 21 * S);
    expect(!off, "a failure every 21 s: stays on");
    h = (struct gpu_health){0};
    for (int i = 0; i < 9; i++) off |= gpu_health_failed(&h, 7, t);
    expect(!off, "nine that wait for one job are one failure");
    expect(!gpu_health_failed(&h, 8, t += 2 * S) && !gpu_health_failed(&h, 9, t += 2 * S), "three failures: on");
    expect(gpu_health_failed(&h, 10, t += 2 * S) && gpu_health_off(&h, t), "the fourth within a minute: off");
    expect(!gpu_health_failed(&h, 11, t) && gpu_health_off(&h, t + 29 * S), "off for 30 s, whatever still fails");
    expect(!gpu_health_off(&h, t += 30 * S), "then tried again");
    expect(gpu_health_failed(&h, 12, t += 2 * S) && gpu_health_off(&h, t + 59 * S), "one failure: off for a minute");
    expect(!gpu_health_off(&h, t += 60 * S), "tried again");
    gpu_health_worked(&h);
    expect(!gpu_health_failed(&h, 13, t += 2 * S) && !gpu_health_off(&h, t), "a job worked: one failure is no more than that");
    uint64_t pause = 0;
    for (int i = 0; i < 12; i++) {
        while (!gpu_health_off(&h, t)) gpu_health_failed(&h, 100 + ++job, ++t);
        pause = h.retry_at - t;
        t = h.retry_at;
    }
    expect(pause == GPU_PAUSE_LONGEST, "no pause is longer than 15 minutes");
    (void)gpu_health_off(&h, t);
    gpu_health_worked(&h);
    t += GPU_PAUSE_LONGEST;
    for (int i = 0; i < 4; i++) gpu_health_failed(&h, 1000 + i, ++t);
    expect(gpu_health_off(&h, t) && h.retry_at - t == GPU_PAUSE_FIRST, "after 15 good minutes the pauses begin anew");
    h.gone = true;
    expect(gpu_health_off(&h, t + 10 * GPU_PAUSE_LONGEST), "a GPU that the kernel has given up stays off");
    printf("%s\n", bad ? "FAILED" : "PASS");
    return bad != 0;
}
