/* SPDX-License-Identifier: MIT
 *
 * The kernel's scheduler and the two kinds of cores: see sched_big.h. Called by the stubs in cave.S, all with interrupts off and with the
 * set of cores locked, as the kernel does it. Takes no lock and calls nothing. */
#include "sched_big.h"

extern volatile uint64_t sched_big_word, sched_big_moves, sched_big_missed, sched_big_pulls;
extern void *const processor_array[];

void sched_prefer(void *pset, const void *hint, const void *thread) {
    (void)hint;
    sb_prefer(pset, thread, sched_big_word);
}

/* For csw_check_locked(), which decides whether the running thread is interrupted. */
int sched_should_leave(const void *processor, const void *thread) {
    return sb_should_leave(processor, thread, sched_big_word);
}

/* For thread_select(), which then gives the core to another thread; the kernel sends the old one through choose_processor(). */
int sched_leaves(const void *processor, const void *thread, const uint32_t *reason) {
    if ((*reason & 0x10) != 0 || !sb_should_leave(processor, thread, sched_big_word))
        return 0; /* AST_YIELD */
    sched_big_moves = sched_big_moves + 1;
    return 1;
}

/* After thread_select() took a thread from the queue. Counts only. */
void sched_took(const void *pset, const void *processor, const void *thread) {
    if (sb_missed(pset, processor, thread, sched_big_word)) sched_big_missed = sched_big_missed + 1;
}

/* thread_select() has found nothing for this core and marked it idle. The core to interrupt once the set is unlocked, or null. */
void *sched_pull(const void *pset, const void *processor) {
    const int from = sb_pull_from(pset, processor, processor_array, sched_big_word);
    if (from < 0) return 0;
    sched_big_pulls = sched_big_pulls + 1;
    return processor_array[from];
}
