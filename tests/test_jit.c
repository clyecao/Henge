#include "harness.h"

#include <stdlib.h>

DECLARE_PROGRAM(arith);
DECLARE_PROGRAM(loop);
DECLARE_PROGRAM(condbr);
DECLARE_PROGRAM(csel_ops);
DECLARE_PROGRAM(bl_sub);
DECLARE_PROGRAM(simd_fp);
DECLARE_PROGRAM(stolen);
DECLARE_PROGRAM(pcrel);
DECLARE_PROGRAM(long_block);
DECLARE_PROGRAM(pstate_bits);
DECLARE_PROGRAM(pac);
DECLARE_PROGRAM(hop);
DECLARE_PROGRAM(ret_elsewhere);
DECLARE_PROGRAM(far_pages);
extern const char jit_programs_begin[], jit_programs_finish[];

static const TestProgram programs[] = {
    TEST_PROGRAM(arith),   TEST_PROGRAM(loop),   TEST_PROGRAM(condbr),
    TEST_PROGRAM(csel_ops), TEST_PROGRAM(bl_sub), TEST_PROGRAM(simd_fp),
    TEST_PROGRAM(stolen),  TEST_PROGRAM(pcrel),  TEST_PROGRAM(long_block), TEST_PROGRAM(pstate_bits), TEST_PROGRAM(hop),
    TEST_PROGRAM(ret_elsewhere), TEST_PROGRAM(far_pages),
};

/* EL0, so the indirect-branch cache takes these low (user) addresses. */
static void at_el0(HvCpu *cpu) {
    cpu->el = 0;
    cpu->spsel = 0;
}

/* Start with an empty two-segment ring. Pad each translation past half a
   segment so the backward branch must live outside its target's segment,
   regardless of host instruction sizes or the guest program's alignment. */
static int cross_segment_exit(HvMachine *m) {
    static _Alignas(16384) uint32_t code[4096] = {
        0x91000400, /* add x0, x0, #1 */
        0xd503201f, /* stop PC */
        0x17fffffe, /* b back to add */
    };
    static HvCpu cpu;
    const uint64_t pa = 0x10000;
    if (hv_machine_add_ram(m, pa, sizeof code, code, 1)) return 1;
    hv_cpu_reset(&cpu, m);
    m->stop_pc = pa + 4;
    int pad = hv_knob[HV_K_TEST1];
    hv_knob[HV_K_TEST1] = (int)(m->jit.seg_words / 2);
    cpu.pc = pa;
    int ok = hv_run(&cpu) == HV_EXIT_HALT && cpu.x[0] == 1;
    cpu.pc = pa + 8;
    ok = ok && hv_run(&cpu) == HV_EXIT_HALT && cpu.x[0] == 2;
    hv_knob[HV_K_TEST1] = pad;
    if (!ok || !m->tseg_head[0] || m->stats.evictions) return 1;
    hv_evict_blocks(m);
    if (m->stats.evict_unchained != 1 || m->tseg_head[0]) return 1;
    cpu.pc = pa + 8;
    return hv_run(&cpu) != HV_EXIT_HALT || cpu.x[0] != 3;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static HvMachine m;
    if (hv_machine_init(&m, 4 << 20) != 0) {
        printf("machine init failed\n");
        return 1;
    }
    /* The programs' own text is guest RAM at PA = host address, so ADR and
       pointer values agree with the native run. */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    uint8_t *stack = aligned_alloc(16384, 65536);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;

    m.trace = getenv("HV_TRACE") != NULL;
    int failed = 0;
    size_t count = sizeof programs / sizeof programs[0];
    for (size_t i = 0; i < count; i++) {
        const TestProgram *p = &programs[i];
        /* Two seeds per program: one with flags clear, one with NZCV set going in. */
        for (int variant = 0; variant < 2; variant++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + variant + 1, sp);
            if (variant) init.nzcv = 0xa0000000;
            run_native(p, &init, &native, NULL);
            int bad = run_jit(&m, p, &init, &jit, NULL);
            if (!bad) bad = compare_cpus(p->name, &native, &jit);
            printf("%-12s seed %d: %s\n", p->name, variant, bad ? "FAIL" : "ok");
            failed += bad != 0;
        }
    }
    /* Again at EL0, twice each: the second run finds the blocks chained, but a new CPU's empty TLB. */
    for (size_t i = 0; i < count; i++) {
        if (programs[i].native == (const void *)pstate_bits_native) continue; /* EL1 only */
        for (int run = 0; run < 2; run++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + 1, sp);
            run_native(&programs[i], &init, &native, NULL);
            int bad = run_jit(&m, &programs[i], &init, &jit, at_el0);
            if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
            printf("%-12s EL0 run %d: %s\n", programs[i].name, run, bad ? "FAIL" : "ok");
            failed += bad != 0;
        }
    }
    /* And from an address that is not the host's, where a branch to another page is chained with a check of that
       page's mapping. On the second run the check fails (a new CPU's TLB is empty) and the exit looks the page up. */
    {
        static HvCpu init, native, jit;
        static const TestProgram far = TEST_PROGRAM(far_pages);
        const uint64_t at = 0x40000000, moved = at - (uint64_t)(uintptr_t)jit_programs_begin;
        hv_machine_add_ram(&m, at, jit_programs_finish - jit_programs_begin, (void *)jit_programs_begin, 1);
        TestProgram there = far;
        there.start = (const void *)(uintptr_t)((uint64_t)(uintptr_t)far.start + moved);
        there.end = (const void *)(uintptr_t)((uint64_t)(uintptr_t)far.end + moved);
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 7, sp);
        run_native(&far, &init, &native, NULL);
        native.x[30] += moved; /* it still says where the last call came from */
        for (int run = 0; run < 2; run++) {
            int bad = run_jit(&m, &there, &init, &jit, at_el0);
            if (!bad) bad = compare_cpus("far_pages", &native, &jit);
            printf("%-12s moved run %d: %s\n", "far_pages", run, bad ? "FAIL" : "ok");
            failed += bad != 0;
        }
    }
    /* PAC: compare against the inputs, with canonical pointers in the registers. */
    {
        static HvCpu init, jit;
        static const TestProgram pac_prog = TEST_PROGRAM(pac);
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 99, sp);
        for (int r = 0; r < 31; r++) init.x[r] = r & 1 ? 0xfffffe0007123450ull + r * 8 : 0x100004000ull + r * 8;
        int bad = run_jit(&m, &pac_prog, &init, &jit, NULL);
        static HvCpu want;
        want = init;
        want.x[4] = 0;
        want.x[9] = init.x[30];  /* RETAB came back here, so x30 was restored */
        want.x[10] = init.x[30];
        if (!bad) bad = compare_cpus("pac", &want, &jit);
        printf("%-12s       : %s\n", "pac", bad ? "FAIL" : "ok");
        failed += bad != 0;
    }
    /* Again with a JIT region so small that it fills (and everything is flushed)
       in the middle of a program, chains pending and all. */
    {
        static HvMachine small;
        /* Split mappings require at least 4 KB. Keep a full host page mapped,
           but expose only 1 KB to the allocator in either mapping mode. */
        if (hv_machine_init(&small, 16 << 10) != 0) {
            printf("small-cache machine init failed\n");
            return 1;
        }
        /* Full flushes reset the tuning limit, so reduce the logical capacity.
           munmap still rounds this sub-page capacity to the mapped host page. */
        small.jit.capacity = 1024 / sizeof(uint32_t);
        hv_jit_ring(&small.jit, 1);
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1);
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
        for (size_t i = 0; i < count; i++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + 1, sp);
            run_native(&programs[i], &init, &native, NULL);
            int bad = run_jit(&small, &programs[i], &init, &jit, NULL);
            if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
            if (bad) printf("%-12s with a full JIT region: FAIL\n", programs[i].name);
            failed += bad != 0;
        }
        printf("with a 1 KB JIT region: %llu flushes\n", (unsigned long long)small.stats.block_flushes);
        if (small.stats.block_flushes < 2) {
            printf("small cache: expected repeated full flushes: FAIL\n");
            failed++;
        }
    }
    /* Again with the code cache a ring of two 32 KB segments (whatever HV_JIT_SEGMENTS says), the programs' pages
       invalidated after every round so they are translated again and the ring comes round about once a round:
       segments taken back in the middle of programs, with exits chained into their blocks from blocks that stay. */
    {
        static HvMachine ring;
        if (hv_machine_init(&ring, 64 << 10) != 0) {
            printf("ring-cache machine init failed\n");
            return 1;
        }
        hv_jit_ring(&ring.jit, 2);
        hv_machine_add_ram(&ring, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1);
        hv_machine_add_ram(&ring, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
        int bad_rounds = 0;
        if (cross_segment_exit(&ring)) {
            printf("ring: branch must detach and run again after target eviction: FAIL\n");
            return 1;
        }
        uint64_t initial_evictions = ring.stats.evictions;
        for (int round = 0; round < 64; round++) {
            for (size_t i = 0; i < count; i++) {
                static HvCpu init, native, jit;
                memset(&init, 0, sizeof init);
                seed_cpu(&init, i * 2 + 1 + (size_t)round, sp);
                run_native(&programs[i], &init, &native, NULL);
                int bad = run_jit(&ring, &programs[i], &init, &jit, NULL);
                if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
                if (bad) printf("%-12s with a ring, round %d: FAIL\n", programs[i].name, round);
                bad_rounds += bad != 0;
            }
            uint64_t from = (uint64_t)(uintptr_t)jit_programs_begin & ~16383ull, to = (uint64_t)(uintptr_t)jit_programs_finish;
            for (uint64_t pa = from; pa < to; pa += 16384) hv_invalidate_code(&ring, pa < (uint64_t)(uintptr_t)jit_programs_begin ? (uint64_t)(uintptr_t)jit_programs_begin : pa);
        }
        printf("with a 64 KB ring of %u segments: %llu evictions (%llu blocks dropped, %llu exits unchained), %llu full flushes\n",
               ring.jit.nseg, (unsigned long long)ring.stats.evictions, (unsigned long long)ring.stats.evict_blocks,
               (unsigned long long)ring.stats.evict_unchained, (unsigned long long)ring.stats.block_flushes);
        if (ring.stats.evictions == initial_evictions || ring.stats.block_flushes) {
            printf("ring: expected further evictions and no full flush: FAIL\n");
            bad_rounds++;
        }
        failed += bad_rounds;
    }
    printf("%zu programs x 2 seeds, %d failures, %d blocks translated\n", count, failed, m.nblocks);
    return failed != 0;
}
