/* Lightweight helper fast path: runs with the guest's SIMD registers (q0..q31)
   still live in host registers. Compiled with -mgeneral-regs-only and makes no
   libc or FP calls so scalar helpers (SVC, ERET, PAC HVC, MRS, simple MSR,
   CLREX) avoid 1 KB of SIMD save/restore traffic on every call.

   Return values to host/enter.S (_hv_helper_light_entry):
     0: handled; resume at cpu->helper_ret (q0..q31 untouched)
     1: handled, but leave to dispatcher (asm saves q0..q31 then jumps to Lrestore_host)
     2: not handled here; asm saves q0..q31 and falls back to full hv_helper */

#include "cpu.h"
#include "exception.h"
#include "machine.h"
#include "mmu.h"
#include "translate.h"

#define R(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

#define PSTATE_EXTRA_MASK ((1ull << 22) | (1ull << 23) | (1ull << 12) | (1ull << 24) | (1ull << 25))

#define ID_AA64PFR0  0x1100000001110011ull
#define ID_AA64ISAR0 0x0011100110212120ull
#define ID_AA64ISAR1 0x0000001110211011ull
#define ID_AA64MMFR0 0x0000000000100025ull
#define ID_AA64MMFR1 0x0000000000111000ull
#define ID_AA64DFR0  0x0000000000000006ull
#define MIDR         0x611f0220ull
#define CTR_EL0      0x9444c004ull
#define CLIDR        0x0a200023ull
#define CNTFRQ       24000000ull

#define COMMPAGE_TIMEBASE_OFFSET 0xfffffc088ull
#define COMMPAGE_TIMEBASE_TYPE   0xfffffc090ull

static inline uint64_t read_host_counter(int *ok) {
    uint8_t type = *(volatile uint8_t *)(uintptr_t)COMMPAGE_TIMEBASE_TYPE;
    if (type == 0) {
        *ok = 0;
        return 0;
    }
    uint64_t cnt;
    if (type == 1) __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
    else if (type == 2) __asm__ volatile("mrs %0, S3_3_C14_C0_6" : "=r"(cnt));
    else __asm__ volatile("mrs %0, S3_4_C15_C10_6" : "=r"(cnt));
    *ok = 1;
    return cnt + *(volatile uint64_t *)(uintptr_t)COMMPAGE_TIMEBASE_OFFSET;
}

static inline uint32_t block_flags_light(const HvCpu *cpu) {
    uint32_t flags = cpu->el ? HV_BLOCK_EL1 : 0;
    if (cpu->el && cpu->spsel) flags |= HV_BLOCK_SPX;
    if (cpu->el && (cpu->pstate_extra & HV_PSTATE_PAN)) flags |= HV_BLOCK_PAN;
    uint32_t fpen = (cpu->cpacr_el1 >> 20) & 3;
    if (fpen == 0 || fpen == 2 || (fpen == 1 && cpu->el == 0)) flags |= HV_BLOCK_FPOFF;
    return flags;
}

static inline void sp_switch_light(HvCpu *cpu, uint32_t el, uint32_t spsel) {
    if (cpu->el == 0 || cpu->spsel == 0) cpu->sp_el0 = cpu->sp;
    else cpu->sp_el1 = cpu->sp;
    cpu->el = el;
    cpu->spsel = el ? spsel : 0;
    cpu->sp = cpu->spsel ? cpu->sp_el1 : cpu->sp_el0;
}

static inline uint64_t pstate_get_light(const HvCpu *cpu) {
    return (cpu->nzcv & 0xf0000000) | (cpu->daif & HV_PSTATE_DAIF) | (cpu->pstate_extra & PSTATE_EXTRA_MASK) |
           (uint64_t)cpu->el << 2 | (cpu->el ? cpu->spsel : 0);
}

static inline void pstate_set_light(HvCpu *cpu, uint64_t spsr) {
    uint32_t m = spsr & 0x1f;
    uint32_t el = (m >> 2) & 3;
    if ((m & 0x10) || el > 1) el = 1;
    cpu->nzcv = spsr & 0xf0000000;
    cpu->daif = spsr & HV_PSTATE_DAIF;
    cpu->pstate_extra = spsr & PSTATE_EXTRA_MASK;
    sp_switch_light(cpu, el, m & 1);
}

static void *fast_resume_light(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (m->no_fast_resume || !m->chain || !p || cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2 || cpu->halted || cpu->off)
        return NULL;
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED) || __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED))
        return NULL;
    if ((p->irq_line && !(cpu->daif & HV_PSTATE_I)) || (p->fiq_line && !(cpu->daif & HV_PSTATE_F)))
        return NULL;
    if (cpu->timer_due) {
        int ok = 0;
        uint64_t now = read_host_counter(&ok);
        if (!ok || now >= cpu->timer_due) return NULL;
    }
    uint32_t flags = block_flags_light(cpu);
    int kernel = flags & HV_BLOCK_EL1;
    uint64_t va = cpu->pc;
    if ((int)((va >> 55) & 1) != kernel || (va & 3)) return NULL;
    uint64_t tag = va ^ cpu->ijc_salt[kernel];
    uint64_t *ent = p->ijc + (size_t)(flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8) + (size_t)hv_ijc_index(tag) * 2;
    void *code = ent[0] == tag ? (void *)(uintptr_t)ent[1] : ent[2] == tag ? (void *)(uintptr_t)ent[3] : NULL;
    if (!code) code = hv_ijc_resolve(cpu, va, flags);
    if (code) cpu->exit_reason = HV_EXIT_BRANCH;
    return code;
}

static int el0_mrs_allowed_light(const HvCpu *cpu, uint32_t reg) {
    uint64_t k = cpu->cntkctl_el1;
    switch (reg) {
    case R(3, 3, 4, 2, 0):
    case R(3, 3, 13, 0, 2):
    case R(3, 3, 4, 2, 5):
    case R(3, 3, 4, 2, 6):
    case R(3, 3, 13, 0, 3):
    case R(3, 3, 0, 0, 7):
        return 1;
    case R(3, 3, 4, 2, 1): return (cpu->sctlr_el1 >> 9) & 1;
    case R(3, 3, 0, 0, 1): return (cpu->sctlr_el1 >> 15) & 1;
    case R(3, 3, 14, 0, 0): return (k & 3) != 0;
    case R(3, 3, 14, 3, 2): return (k >> 8) & 1;
    case R(3, 3, 14, 2, 2): return (k >> 9) & 1;
    default: return 0;
    }
}

static int mrs_light(HvCpu *cpu, uint32_t insn) {
    uint32_t reg = (insn >> 5) & 0xffff;
    int rt = insn & 0x1f;
    if (cpu->el == 0 && !el0_mrs_allowed_light(cpu, reg)) return 2;
    uint64_t v = 0;
    switch (reg) {
    case R(3, 3, 4, 2, 0): v = cpu->nzcv & 0xf0000000; break;
    case R(3, 3, 4, 2, 1): v = cpu->daif; break;
    case R(3, 0, 4, 2, 2): v = (uint64_t)cpu->el << 2; break;
    case R(3, 0, 4, 2, 0): v = cpu->spsel; break;
    case R(3, 0, 4, 2, 3): v = cpu->pstate_extra & (1u << 22); break;
    case R(3, 0, 4, 2, 4): v = cpu->pstate_extra & (1u << 23); break;
    case R(3, 3, 4, 2, 5): v = cpu->pstate_extra & (1u << 24); break;
    case R(3, 3, 4, 2, 6): v = cpu->pstate_extra & (1u << 12); break;
    case R(3, 0, 4, 1, 0): v = cpu->spsel ? cpu->sp_el0 : cpu->sp; break;
    case R(3, 0, 4, 0, 0): v = cpu->spsr_el1; break;
    case R(3, 0, 4, 0, 1): v = cpu->elr_el1; break;
    case R(3, 0, 1, 0, 0): v = cpu->sctlr_el1; break;
    case R(3, 0, 1, 0, 1): v = cpu->actlr_el1; break;
    case R(3, 0, 1, 0, 2): v = cpu->cpacr_el1; break;
    case R(3, 0, 2, 0, 0): v = cpu->ttbr0_el1; break;
    case R(3, 0, 2, 0, 1): v = cpu->ttbr1_el1; break;
    case R(3, 0, 2, 0, 2): v = cpu->tcr_el1; break;
    case R(3, 0, 5, 1, 0): v = cpu->afsr0_el1; break;
    case R(3, 0, 5, 1, 1): v = cpu->afsr1_el1; break;
    case R(3, 0, 5, 2, 0): v = cpu->esr_el1; break;
    case R(3, 0, 6, 0, 0): v = cpu->far_el1; break;
    case R(3, 0, 7, 4, 0): v = cpu->par_el1; break;
    case R(3, 0, 10, 2, 0): v = cpu->mair_el1; break;
    case R(3, 0, 10, 3, 0): v = cpu->amair_el1; break;
    case R(3, 0, 12, 0, 0): v = cpu->vbar_el1; break;
    case R(3, 0, 12, 1, 0):
        v = (cpu->pc_state && cpu->pc_state->irq_line ? 1u << 7 : 0) |
            (cpu->pc_state && cpu->pc_state->fiq_line ? 1u << 6 : 0);
        break;
    case R(3, 0, 13, 0, 1): v = cpu->contextidr_el1; break;
    case R(3, 0, 13, 0, 4): v = cpu->tpidr_el1; break;
    case R(3, 3, 13, 0, 2): v = cpu->tpidr_el0; break;
    case R(3, 3, 13, 0, 3): v = cpu->tpidrro_el0; break;
    case R(3, 0, 14, 1, 0): v = cpu->cntkctl_el1; break;
    case R(2, 0, 0, 2, 2): v = cpu->mdscr_el1; break;
    case R(2, 0, 1, 1, 4): v = 0x8; break;
    case R(3, 2, 0, 0, 0): v = cpu->csselr_el1; break;
    case R(3, 0, 0, 0, 0): v = MIDR; break;
    case R(3, 0, 0, 0, 5): v = cpu->mpidr; break;
    case R(3, 0, 0, 0, 6): v = 0; break;
    case R(3, 0, 0, 4, 0): v = ID_AA64PFR0; break;
    case R(3, 0, 0, 5, 0): v = ID_AA64DFR0; break;
    case R(3, 0, 0, 6, 0): v = ID_AA64ISAR0; break;
    case R(3, 0, 0, 6, 1): v = ID_AA64ISAR1; break;
    case R(3, 0, 0, 7, 0): v = ID_AA64MMFR0; break;
    case R(3, 0, 0, 7, 1): v = ID_AA64MMFR1; break;
    case R(3, 3, 0, 0, 1): v = CTR_EL0; break;
    case R(3, 3, 0, 0, 7): v = 4; break;
    case R(3, 1, 0, 0, 1): v = CLIDR; break;
    case R(3, 1, 0, 0, 7): v = 0; break;
    case R(3, 1, 0, 0, 0):
        v = (cpu->csselr_el1 >> 1) == 0 ? (127u << 13 | 7u << 3 | 2) : (2047u << 13 | 15u << 3 | 2);
        break;
    case R(3, 3, 14, 0, 0): v = CNTFRQ; break;
    case R(3, 3, 14, 2, 2): v = cpu->cntp_cval; break;
    case R(3, 3, 14, 3, 2): v = cpu->cntv_cval; break;
    default:
        /* PAuth keys, remaining ID regs, debug, PMU, and Apple impdef regs read as zero. */
        if ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 2 &&
            ((reg >> 3) & 15) >= 1 && ((reg >> 3) & 15) <= 3) {
            v = 0;
            break;
        }
        if ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 0 && ((reg >> 3) & 15) >= 1) {
            v = 0;
            break;
        }
        if ((reg >> 14) == 2 || (((reg >> 7) & 15) == 9 && (reg >> 14) == 3)) {
            v = 0;
            break;
        }
        if ((reg >> 14) == 3 && ((reg >> 7) & 15) == 15) {
            v = 0;
            break;
        }
        return 2;
    }
    if (rt != 31) cpu->x[rt] = v;
    return 0;
}

static int msr_light(HvCpu *cpu, uint32_t insn) {
    if (((insn >> 19) & 3) == 0 || cpu->el == 0) return 2;
    uint32_t reg = (insn >> 5) & 0xffff;
    int rt = insn & 0x1f;
    uint64_t v = rt == 31 ? 0 : cpu->x[rt];
    switch (reg) {
    case R(3, 0, 4, 2, 4): cpu->pstate_extra = (cpu->pstate_extra & ~(1ull << 23)) | (v & (1u << 23)); break;
    case R(3, 3, 4, 2, 5): cpu->pstate_extra = (cpu->pstate_extra & ~(1ull << 24)) | (v & (1u << 24)); break;
    case R(3, 3, 4, 2, 6): cpu->pstate_extra = (cpu->pstate_extra & ~(1ull << 12)) | (v & (1u << 12)); break;
    case R(3, 0, 4, 0, 0): cpu->spsr_el1 = v; break;
    case R(3, 0, 4, 0, 1): cpu->elr_el1 = v; break;
    case R(3, 0, 1, 0, 1): cpu->actlr_el1 = v; break;
    case R(3, 0, 5, 1, 0): cpu->afsr0_el1 = v; break;
    case R(3, 0, 5, 1, 1): cpu->afsr1_el1 = v; break;
    case R(3, 0, 5, 2, 0): cpu->esr_el1 = v; break;
    case R(3, 0, 6, 0, 0): cpu->far_el1 = v; break;
    case R(3, 0, 7, 4, 0): cpu->par_el1 = v; break;
    case R(3, 0, 10, 3, 0): cpu->amair_el1 = v; break;
    case R(3, 0, 12, 0, 0): cpu->vbar_el1 = v & ~0x7ffull; break;
    case R(3, 0, 13, 0, 1): cpu->contextidr_el1 = v; break;
    case R(3, 0, 13, 0, 4): cpu->tpidr_el1 = v; break;
    case R(3, 3, 13, 0, 2): cpu->tpidr_el0 = v; break;
    case R(3, 3, 13, 0, 3): cpu->tpidrro_el0 = v; break;
    case R(3, 0, 14, 1, 0): cpu->cntkctl_el1 = v; cpu->el0_cnt = (uint32_t)(v & 3); break;
    case R(2, 0, 0, 2, 2): cpu->mdscr_el1 = v; break;
    case R(3, 2, 0, 0, 0): cpu->csselr_el1 = v & 0xf; break;
    default:
        /* PAuth key regs, debug, PMU, and Apple impdef regs: ignored. */
        if ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 2 &&
            ((reg >> 3) & 15) >= 1 && ((reg >> 3) & 15) <= 3)
            break;
        if ((reg >> 14) == 2 || (((reg >> 7) & 15) == 9 && (reg >> 14) == 3))
            break;
        if ((reg >> 14) == 3 && ((reg >> 7) & 15) == 15)
            break;
        return 2;
    }
    HvPerCpu *p = cpu->pc_state;
    if (p && ((p->irq_line && !(cpu->daif & HV_PSTATE_I)) || (p->fiq_line && !(cpu->daif & HV_PSTATE_F))))
        __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED);
    return 0;
}

uint32_t hv_helper_light(HvCpu *cpu, const HvHelperInfo *info) {
    HvMachine *m = cpu->m;
    if (m->stats_interval || m->trace || m->log || m->gen_checks) return 2;
    uint32_t op = info->op & 0x7fu;
    switch (op) {
    case HV_OP_CLREX:
        cpu->excl_addr = ~0ull;
        return 0;
    case HV_OP_ERET: {
        cpu->pc = cpu->elr_el1;
        pstate_set_light(cpu, cpu->spsr_el1);
        cpu->excl_addr = ~0ull;
        void *code = fast_resume_light(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
        return 1;
    }
    case HV_OP_EXCEPTION: {
        uint32_t insn = info->insn;
        uint32_t opc = (insn >> 21) & 7, ll = insn & 3;
        if (opc == 0 && ll == 1) { /* SVC */
            m->stats.exceptions++;
            uint64_t spsr = pstate_get_light(cpu);
            uint64_t offset = cpu->el == 0 ? 0x400 : cpu->spsel ? 0x200 : 0x000;
            cpu->spsr_el1 = spsr;
            cpu->elr_el1 = info->pc + 4;
            cpu->esr_el1 = HV_EC_SVC64 << 26 | 1u << 25 | ((insn >> 5) & 0xffff);
            sp_switch_light(cpu, 1, 1);
            cpu->daif = HV_PSTATE_DAIF;
            uint64_t extra = cpu->pstate_extra;
            if (!((cpu->sctlr_el1 >> 23) & 1)) extra |= HV_PSTATE_PAN;
            extra &= ~(1ull << 12);
            if ((cpu->sctlr_el1 >> 44) & 1) extra |= 1ull << 12;
            cpu->pstate_extra = extra;
            cpu->excl_addr = ~0ull;
            cpu->pc = (cpu->vbar_el1 & ~0x7ffull) + offset;
            cpu->exit_reason = HV_EXIT_EXCEPTION;
            void *code = fast_resume_light(cpu);
            if (code) {
                cpu->helper_ret = (uint64_t)(uintptr_t)code;
                return 0;
            }
            return 1;
        }
        if (opc == 0 && ll == 2 && cpu->el == 1 && !m->psci_log) { /* vmapple PAC HVC */
            uint32_t fn = (uint32_t)cpu->x[0];
            if (fn == 0xc1000000u || (fn >= 0xc1000002u && fn <= 0xc1000006u) || fn == 0xc10000f0u) {
                cpu->x[0] = 0;
                return 0;
            }
            if (fn == 0xc1000001u) {
                cpu->x[2] = 0x524f50;
                cpu->x[3] = 0x4a4f50;
                cpu->x[0] = 0;
                return 0;
            }
        }
        return 2;
    }
    case HV_OP_MRS:
        return (uint32_t)mrs_light(cpu, info->insn);
    case HV_OP_MSR:
        return (uint32_t)msr_light(cpu, info->insn);
    default:
        return 2;
    }
}
