/* Focused VM micro-benchmarks for tracking optimization batches in CI. */
#include "harness.h"

#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>

#include "gicv3.h"
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"

DECLARE_PROGRAM(perf_svc_eret);
DECLARE_PROGRAM(perf_sysreg_helper);
DECLARE_PROGRAM(perf_stack_stolen);
DECLARE_PROGRAM(perf_stolen_loop);
extern const char perf_programs_begin[], perf_programs_finish[];
extern const char perf_vectors[];

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

/* ---- 16 KB page table helper for realistic EL0/EL1 MMU benchmarks ---- */
#define PT_PA 0x80000000ull
#define PT_SIZE (2u << 20)
#define UVA_BASE 0x0000000100000000ull
#define KVA_BASE 0xffffff8000000000ull
#define AF (1ull << 10)
#define PAGE 3ull
#define AP_EL0_RW (1ull << 6)
#define AP_EL1_RW (0ull << 6)

static uint8_t *pt_mem;
static uint64_t pt_off;

static uint64_t *pt_host(uint64_t pa) {
    return (uint64_t *)(pt_mem + (pa - PT_PA));
}

static uint64_t pt_alloc(void) {
    uint64_t pa = PT_PA + pt_off;
    pt_off += 16384;
    memset(pt_host(pa), 0, 16384);
    return pa;
}

static void pt_map16k(uint64_t root, int inputsize, uint64_t va, uint64_t pa, uint64_t attrs) {
    int g = 14, stride = 11;
    int levels = (inputsize - g + stride - 1) / stride;
    uint64_t table = root;
    for (int level = 4 - levels;; level++) {
        int shift = g + stride * (3 - level);
        int idx_bits = level == 4 - levels ? inputsize - shift : stride;
        uint64_t *e = &pt_host(table)[(va >> shift) & ((1ull << idx_bits) - 1)];
        if (level == 3) {
            *e = (pa & ~0x3fffull) | PAGE | AF | attrs;
            return;
        }
        if (!(*e & 1)) *e = pt_alloc() | 3;
        table = *e & 0x0000ffffffffc000ull;
    }
}

static void bench_svc_and_sysreg(void) {
    static HvMachine m;
    static HvCpu cpu;
    if (hv_machine_init(&m, 16 << 20) != 0) exit(1);
    m.chain = 1;

    pt_mem = aligned_alloc(16384, PT_SIZE);
    pt_off = 0;
    uint8_t *stack = aligned_alloc(16384, 65536);
    uint64_t prog_pa = (uint64_t)(uintptr_t)perf_programs_begin;
    uint64_t prog_sz = (uint64_t)(perf_programs_finish - perf_programs_begin);

    hv_machine_add_ram(&m, PT_PA, PT_SIZE, pt_mem, 0);
    hv_machine_add_ram(&m, prog_pa, prog_sz, (void *)perf_programs_begin, 1);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);

    uint64_t r0 = pt_alloc(), r1 = pt_alloc();
    for (uint64_t o = 0; o < prog_sz; o += 16384) {
        pt_map16k(r0, 48, UVA_BASE + o, prog_pa + o, AP_EL0_RW);
        pt_map16k(r1, 39, KVA_BASE + o, prog_pa + o, AP_EL1_RW);
    }
    for (uint64_t o = 0; o < 65536; o += 16384) {
        pt_map16k(r0, 48, UVA_BASE + 0x100000 + o, (uint64_t)(uintptr_t)stack + o, AP_EL0_RW);
        pt_map16k(r1, 39, KVA_BASE + 0x100000 + o, (uint64_t)(uintptr_t)stack + o, AP_EL1_RW);
    }

    /* Benchmark 1: EL0 -> EL1 SVC + ERET (100,000 round trips) */
    double best_svc = 1e9;
    for (int k = 0; k < 4; k++) {
        hv_cpu_reset(&cpu, &m);
        cpu.cpacr_el1 = 3u << 20;
        cpu.ttbr0_el1 = r0 | (1ull << 48);
        cpu.ttbr1_el1 = r1;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        cpu.vbar_el1 = KVA_BASE + (uint64_t)(perf_vectors - perf_programs_begin);
        cpu.sp_el1 = KVA_BASE + 0x108000;
        cpu.sp = UVA_BASE + 0x104000;
        cpu.el = 0;
        cpu.spsel = 0;
        cpu.x[24] = 0;
        hv_ijc_switch(&cpu);
        cpu.pc = UVA_BASE + (uint64_t)((const char *)perf_svc_eret - perf_programs_begin);
        m.stop_pc = UVA_BASE + (uint64_t)((const char *)perf_svc_eret_end - perf_programs_begin);
        double t0 = now_ms();
        int r = hv_run(&cpu);
        double dt = now_ms() - t0;
        if (r != HV_EXIT_HALT || cpu.x[0] != 100000 || cpu.x[24] != 100000) {
            printf("perf_svc_eret FAILED: r=%d x0=%llu x24=%llu\n", r, (unsigned long long)cpu.x[0], (unsigned long long)cpu.x[24]);
            exit(1);
        }
        if (k && dt < best_svc) best_svc = dt;
    }
    printf("perf_svc_eret       %7.3f ms  (%.2f M/s)\n", best_svc, 100000.0 / (best_svc * 1e3));

    /* Benchmark 2: EL1 MRS helper (200,000 helper calls) */
    double best_sr = 1e9;
    for (int k = 0; k < 4; k++) {
        hv_cpu_reset(&cpu, &m);
        cpu.cpacr_el1 = 3u << 20;
        cpu.ttbr0_el1 = r0 | (1ull << 48);
        cpu.ttbr1_el1 = r1;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        cpu.sp = KVA_BASE + 0x108000;
        cpu.el = 1;
        cpu.spsel = 1;
        hv_ijc_switch(&cpu);
        cpu.pc = KVA_BASE + (uint64_t)((const char *)perf_sysreg_helper - perf_programs_begin);
        m.stop_pc = KVA_BASE + (uint64_t)((const char *)perf_sysreg_helper_end - perf_programs_begin);
        double t0 = now_ms();
        int r = hv_run(&cpu);
        double dt = now_ms() - t0;
        if (r != HV_EXIT_HALT) {
            printf("perf_sysreg_helper FAILED: r=%d\n", r);
            exit(1);
        }
        if (k && dt < best_sr) best_sr = dt;
    }
    printf("perf_sysreg_helper  %7.3f ms  (%.2f M/s)\n", best_sr, 200000.0 / (best_sr * 1e3));

    /* Benchmark 3 & 4: stack-frame memory groups + stolen registers + stolen loop */
    static const TestProgram progs[] = {
        TEST_PROGRAM(perf_stack_stolen),
        TEST_PROGRAM(perf_stolen_loop),
    };
    for (size_t i = 0; i < 2; i++) {
        const TestProgram *p = &progs[i];
        double best = 1e9;
        for (int k = 0; k < 4; k++) {
            hv_cpu_reset(&cpu, &m);
            cpu.cpacr_el1 = 3u << 20;
            cpu.ttbr0_el1 = r0 | (1ull << 48);
            cpu.ttbr1_el1 = r1;
            cpu.mair_el1 = 0x00ff;
            cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
            cpu.sctlr_el1 |= 1;
            cpu.sp = UVA_BASE + 0x108000;
            cpu.el = 0;
            cpu.spsel = 0;
            hv_ijc_switch(&cpu);
            cpu.pc = UVA_BASE + (uint64_t)((const char *)p->start - perf_programs_begin);
            m.stop_pc = UVA_BASE + (uint64_t)((const char *)p->end - perf_programs_begin);
            double t0 = now_ms();
            int r = hv_run(&cpu);
            double dt = now_ms() - t0;
            if (r != HV_EXIT_HALT) {
                printf("%s FAILED: r=%d\n", p->name, r);
                exit(1);
            }
            if (k && dt < best) best = dt;
        }
        printf("%-19s %7.3f ms\n", p->name, best);
    }

    hv_machine_free(&m);
    free(pt_mem);
    free(stack);
}

/* Benchmark 5: TLB flush + stash remote drop (16K pages, 8 stashes of 512 entries). */
static void bench_mmu_tlb(void) {
    static HvMachine m;
    static HvCpu cpu[2];
    if (hv_machine_init(&m, 4 << 20) != 0) exit(1);
    uint8_t *ram = aligned_alloc(16384, 32 << 20);
    hv_machine_add_ram(&m, 0x40000000ull, 32 << 20, ram, 0);
    hv_cpu_reset_index(&cpu[0], &m, 0);
    hv_cpu_reset_index(&cpu[1], &m, 1);

    /* Populate 8 stashes on cpu[1] with 512 entries each. */
    HvPerCpu *p1 = cpu[1].pc_state;
    for (int s = 0; s < HV_STASHES; s++) {
        p1->stash[s].ttbr0 = 0x40000000ull | ((uint64_t)(s + 1) << 48);
        p1->stash[s].saved_gen = p1->stash[s].gen;
        p1->stash[s].n = 512;
        for (uint32_t k = 0; k < 512; k++) {
            uint64_t va = 0x100000000ull + ((uint64_t)s << 26) + ((uint64_t)k << 14);
            p1->stash[s].slot[k] = (uint16_t)hv_tlb_code((uint32_t)(va >> 14) & (HV_TLB_SIZE - 1), 0);
            p1->stash[s].ent[k].read_tag = va - HV_TLB_ADJ;
            p1->stash[s].ent[k].write_tag = va - HV_TLB_ADJ;
            p1->stash[s].ent[k].exec_tag = HV_TLB_INVALID;
            p1->stash[s].ent[k].addend = (int64_t)((uintptr_t)ram - va);
        }
        hv_tlb_stash_seal(&p1->stash[s]);
    }

    double t0 = now_ms();
    for (int i = 0; i < 20000; i++) {
        uint64_t va = 0x200000000ull + ((uint64_t)(i & 1023) << 14);
        hv_tlbi_drop_remote_va(&cpu[1], va, -1);
    }
    double dt_remote = now_ms() - t0;
    printf("perf_tlbi_remote_va %7.3f ms  (20K remote drops across 8x512 stashes)\n", dt_remote);

    /* Range TLBI remote drop: 2000 ranges of 32 pages. */
    t0 = now_ms();
    for (int i = 0; i < 2000; i++) {
        uint64_t va = 0x300000000ull + ((uint64_t)(i & 255) << 19);
        if (hv_knob[HV_K_RANGEDROP] > 0) {
            hv_tlbi_drop_remote_range(&cpu[1], va, 32, -1);
        } else {
            for (int p = 0; p < 32; p++) hv_tlbi_drop_remote_va(&cpu[1], va + ((uint64_t)p << 14), -1);
        }
    }
    double dt_range = now_ms() - t0;
    printf("perf_tlbi_range32   %7.3f ms  (2K x 32-page remote drops)\n", dt_range);

    /* Whole-TLB flush after overflow (> HV_USER_FILLS). */
    t0 = now_ms();
    for (int i = 0; i < 2000; i++) {
        cpu[0].nuser_fills = HV_USER_FILLS + 1;
        hv_tlb_flush(&cpu[0]);
    }
    double dt_flush = now_ms() - t0;
    printf("perf_tlb_flush_ovf  %7.3f ms  (2K overflowed full TLB flushes)\n", dt_flush);

    hv_machine_free(&m);
    free(ram);
}

/* Benchmark 6: GICv3 4-CPU PPI + IAR1 + EOIR1 throughput. */
static void bench_gicv3(void) {
    static HvMachine m;
    static HvCpu cpus[4];
    if (hv_machine_init(&m, 1 << 20) != 0) exit(1);
    HvGic *g = hv_gicv3_create(&m, 0x10000000, 0x10100000);
    for (int i = 0; i < 4; i++) hv_cpu_reset_index(&cpus[i], &m, (uint32_t)i);

    uint32_t v = 3;
    hv_phys_write(&m, 0x10000000, &v, 4); /* GICD_CTLR enable grp0/1 */
    for (int i = 0; i < 4; i++) {
        uint64_t rbase = 0x10100000 + (uint64_t)i * 0x20000;
        uint32_t g1 = 1u << 27;
        hv_phys_write(&m, rbase + 0x10080, &g1, 4); /* PPI 27 group 1 */
        hv_phys_write(&m, rbase + 0x10100, &g1, 4); /* PPI 27 enable */
        m.icc_write(&m, &cpus[i], (3u << 14 | 0u << 11 | 4u << 7 | 6u << 3 | 0u), 0xff); /* PMR */
        m.icc_write(&m, &cpus[i], (3u << 14 | 0u << 11 | 12u << 7 | 12u << 3 | 7u), 1);   /* IGRPEN1 */
    }
    const uint32_t ICC_IAR1 = (3u << 14 | 0u << 11 | 12u << 7 | 12u << 3 | 0u);
    const uint32_t ICC_EOIR1 = (3u << 14 | 0u << 11 | 12u << 7 | 12u << 3 | 1u);

    double t0 = now_ms();
    for (int i = 0; i < 200000; i++) {
        int c = i & 3;
        hv_gicv3_set_ppi(g, c, 27, 1);
        uint64_t irq = m.icc_read(&m, &cpus[c], ICC_IAR1);
        hv_gicv3_set_ppi(g, c, 27, 0);
        m.icc_write(&m, &cpus[c], ICC_EOIR1, irq);
    }
    double dt = now_ms() - t0;
    printf("perf_gicv3_ppi      %7.3f ms  (200K 4-CPU PPI+IAR+EOI)\n", dt);

    pthread_mutex_destroy(&g->mu);
    free(g);
    hv_machine_free(&m);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    bench_svc_and_sysreg();
    bench_mmu_tlb();
    bench_gicv3();
    return 0;
}
