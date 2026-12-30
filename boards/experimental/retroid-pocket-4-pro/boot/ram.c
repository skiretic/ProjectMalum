/* SPDX-License-Identifier: MIT
 *
 * Keeps the kernel out of the holes in its memory (ram.h). Four places in the kernel are changed, see el1_only.py:
 *
 * - arm_vm_physmap_slide() maps all of the kernel's memory, cacheable. ram_map() stands before the function that it calls
 *   and leaves the holes out. No other cacheable mapping of them is ever made, so no core reads ahead into them.
 * - pmap_startup() gives every page to the list of free pages. ram_release() keeps the holes' pages. They stay as the kernel
 *   creates them: in no list and in no object, so vm_page_find_contiguous() does not take them either.
 *   A mapping of theirs that names no cache mode is one for a device, as for all memory that is not the kernel's.
 * - a76_cache.S cleans the caches for each page that is mapped uncached. ram_clean (cave.S) leaves the holes out.
 * - _start maps memory for the time before the kernel has its own page tables, and for each core that starts later. It
 *   takes the size from BA_EARLY_MAP instead of memSize, and pack.py lets it end before the first hole. */
#include <stdint.h>
#include "ram.h"

extern uint64_t gVirtBase, gPhysBase, vm_pages, vm_first_phys;
extern uint16_t *pp_attr_table;
extern uint32_t vm_pages_first_pnum;
extern void arm_vm_page_granular_prot(uint64_t start, uint64_t size, uint64_t pa_offset, uint64_t a,
                                      uint64_t b, uint64_t c, uint64_t d, uint64_t e);
extern void vm_page_release_startup(const uint64_t *list, uint64_t options);
extern void panic(const char *text) __attribute__((noreturn));
/* In cave.S, because only .text is taken from here. */
extern const uint64_t ram_holes[][2];
extern const char ram_steal_panic[];

#define PAGE_SHIFT 14
#define VM_PAGE_BYTES 48u
#define VM_WIMG_IO 7u

void ram_map(uint64_t start, uint64_t size, uint64_t pa_offset, uint64_t a, uint64_t b, uint64_t c,
             uint64_t d, uint64_t e) {
    const uint64_t to_pa = gPhysBase - gVirtBase - pa_offset;
    uint64_t pa = start + to_pa;
    const uint64_t end = pa + size;
    for (const uint64_t (*hole)[2] = ram_holes; (*hole)[1]; ++hole) {
        if ((*hole)[1] <= pa || (*hole)[0] >= end) continue;
        if ((*hole)[0] > pa) arm_vm_page_granular_prot(pa - to_pa, (*hole)[0] - pa, pa_offset, a, b, c, d, e);
        pa = (*hole)[1];
    }
    if (pa < end) arm_vm_page_granular_prot(pa - to_pa, end - pa, pa_offset, a, b, c, d, e);
}

/* The list has one page. */
void ram_release(const uint64_t *list, uint64_t options) {
    const uint64_t index = (list[0] - vm_pages) / VM_PAGE_BYTES, pa = (vm_pages_first_pnum + index)
                                                                      << PAGE_SHIFT;
    for (const uint64_t (*hole)[2] = ram_holes; (*hole)[1]; ++hole) {
        /* The pages before the first free one have been used up already, without asking anybody. */
        if (index == 0 && (*hole)[1] > gPhysBase && (*hole)[0] < pa) panic(ram_steal_panic);
        if (pa >= (*hole)[0] && pa < (*hole)[1]) {
            pp_attr_table[(pa - vm_first_phys) >> PAGE_SHIFT] = VM_WIMG_IO;
            return;
        }
    }
    vm_page_release_startup(list, options);
}
