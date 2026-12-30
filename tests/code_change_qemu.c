/* SPDX-License-Identifier: MIT */
/* What the EL1 shim may do to a program's code when it meets a FlagM instruction, on the machine of tests/lse2_qemu.c: programs at EL0
 * behind page tables, with the shim behind their traps.
 *
 * A trap costs a hundred times the instruction, so it is tempting to put something faster in its place for good. In memory that
 * a program can write that has to stay right when the program changes the code around it, copies it, maps it elsewhere or shares
 * it, and nothing may ever be written to a page that the program may only read. An earlier shim put a branch there: over the
 * second of two CFINV, or to code in a place that the kext found (word 6 of the ABI, offered here as well). It fails here.
 *
 * tests/test_code_change.py builds and runs it. */
#define test_main lse2_test_main
#include "lse2_qemu.c"
#undef test_main

#define CFINV 0xd500401fu
#define RMIF_X5 0xba0004afu    /* RMIF X5, #0, #15 */
#define MRS_X7 0xd53b4207u     /* MRS X7, NZCV */
#define CLEAR_FLAGS 0xd51b421fu /* MSR NZCV, XZR */
#define END 0xd4000001u        /* SVC #0 */
#define CMP 0xeb01001fu        /* CMP X0, X1 */

#define POOL 3u  /* the page that the kext offers for the code to branch to */
#define COPY_AT 4u
#define ALIAS 5u

static uint64_t kept[TRAP_ABI_FLAGM_KEPT_SLOTS];
static uint64_t offer; /* what the kext answers */
IN_FAKE_KEXT static uint64_t fake_slot(uint64_t pc) {
    (void)pc;
    return offer;
}

static void begin(uint32_t rights, const uint32_t *code, uint32_t n) {
    memset(kept, 0, sizeof kept);
    memset(phys, 0, sizeof phys);
    fake_abi[0] = TRAP_ABI_MAGIC;
    fake_abi[1] = 0;
    fake_abi[2] = TRAP_ABI_FLAG_FLAGM_NOP;
    fake_abi[3] = (uint64_t)kept;
    fake_abi[6] = (uint64_t)&fake_slot;
    offer = 0;
    self()->translated = 0;
    self()->bound = 1;
    for (uint32_t p = 0; p < PAGES; ++p) {
        on_fault[p] = SEGV;
        map(p, phys[p], p == CODE ? rights : RW);
    }
    set_code(code, n);
}
static uint32_t word(uint32_t page, uint32_t i) {
    return ((volatile uint32_t *)phys[page])[i];
}
static void flush(void) {
    __asm__ volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
}
/* Run the code at pc with these flags. Does it end with SVC, and the wanted flags in X7? */
static int gives(uint64_t pc, uint32_t flags, uint32_t want) {
    static arm_saved_state64_t ss;
    random_state(&ss);
    ss.pc = pc;
    ss.cpsr = flags << 28;
    set_reg(&ss, 5, flags);
    return run(&ss) == DONE && get_reg(&ss, 7) == (uint64_t)want << 28;
}
static void result(int ok, const char *name) {
    print(ok ? "ok   " : "FAIL ");
    print(name);
    print("\n");
    bad += !ok;
}

/* The program puts another instruction in the place of the second CFINV. */
static void second_changes(void) {
    const uint32_t code[] = {CFINV, CFINV, MRS_X7, END};
    begin(RW, code, 4);
    int ok = gives(USER, 10u, 10u) && gives(USER, 5u, 5u);
    ((volatile uint32_t *)phys[CODE])[1] = CLEAR_FLAGS;
    flush();
    result(ok && gives(USER, 10u, 0u), "a pair whose second CFINV changes");
}
/* The program has put a file that it may only read where the kext had room for code. */
static void file_in_the_pool(void) {
    static const uint32_t insns[] = {CFINV, RMIF_X5};
    int ok = 1;
    for (uint32_t i = 0; i < 2u; ++i) {
        const uint32_t code[] = {insns[i], MRS_X7, END};
        begin(RW, code, 3);
        memset(phys[POOL], 0x5a, PAGE);
        map(POOL, phys[POOL], RO);
        offer = USER + POOL * PAGE + 64u;
        ok &= gives(USER, 4u, i ? 4u : 6u);
        for (uint32_t k = 0; k < PAGE / 4u; ++k)
            ok &= word(POOL, k) == 0x5a5a5a5au;
    }
    result(ok, "a file that the program may only read");
}
static void begin_with_room(void) {
    const uint32_t code[] = {CFINV, MRS_X7, END};
    begin(RW, code, 3);
    offer = USER + POOL * PAGE + 64u;
}
/* Another program has the same page, but not the memory that the first one got. */
static void shared_page(void) {
    begin_with_room();
    int ok = gives(USER, 4u, 6u) && gives(USER, 4u, 6u);
    map(POOL, phys[POOL], NONE);
    result(ok && gives(USER, 6u, 4u), "a page shared with another program");
}
/* The same page at two addresses of one program. */
static void second_address(void) {
    begin_with_room();
    int ok = gives(USER, 4u, 6u) && gives(USER, 4u, 6u);
    map(ALIAS, phys[CODE], RO);
    result(ok && gives(USER + ALIAS * PAGE, 6u, 4u), "a page at a second address");
}
/* The program copies its code after it has run. */
static void moved_code(void) {
    begin_with_room();
    int ok = gives(USER, 4u, 6u) && gives(USER, 4u, 6u);
    memcpy(phys[COPY_AT], phys[CODE], PAGE);
    flush();
    result(ok && gives(USER + COPY_AT * PAGE, 6u, 4u), "code that is copied");
}
/* The program reads its own code, for a checksum. */
static void reads_itself(void) {
    begin_with_room();
    result(gives(USER, 4u, 6u) && word(CODE, 0) == CFINV, "code that reads itself");
}
/* Where nobody reads the flags of an instruction in translated code that EL0 cannot write, a NOP takes its place, as before;
 * not in a program for this processor, whose pages are signed, and not where the program can write. */
static void dead_flags(void) {
    const uint32_t code[] = {CFINV, CMP, MRS_X7, END};
    int ok = 1;
    for (uint32_t translated = 0; translated < 2u; ++translated) {
        for (uint32_t writable = 0; writable < 2u; ++writable) {
            static arm_saved_state64_t ss;
            begin(writable ? RW : RO, code, 4);
            self()->translated = translated;
            for (uint32_t turn = 0; turn < 2u; ++turn) {
                random_state(&ss);
                ss.pc = USER;
                set_reg(&ss, 0, 1);
                set_reg(&ss, 1, 1);
                ok &= run(&ss) == DONE && get_reg(&ss, 7) == 6ull << 28;
            }
            ok &= word(CODE, 0) == (translated && !writable ? 0xd503201fu /* NOP */ : CFINV);
        }
    }
    self()->translated = 0;
    result(ok, "a NOP for dead flags, only in translated code");
}

void test_main(void) {
    __asm__ volatile("msr tpidr_el1, %0\nisb" ::"r"(&threads[0]));
    second_changes();
    file_in_the_pool();
    shared_page();
    second_address();
    moved_code();
    reads_itself();
    dead_flags();
    print(bad ? "code_change: FAIL\n" : "code_change: PASS\n");
    register uint64_t x0 __asm__("x0") = 0x84000008; /* PSCI SYSTEM_OFF */
    __asm__ volatile("hvc #0" : "+r"(x0));
}
