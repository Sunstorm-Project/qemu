/*
 * SuperSPARC external cache timing for the SS-20.
 * Sun-4M System Architecture rev. 50, B.III.2.3 and B.III.5.4.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "accel/tcg/probe.h"
#include "exec/tlb-flags.h"

#define MXCC_CE         (1U << 2)
#define MXCC_PF         (1U << 5)
#define MXCC_RC         (1U << 9)
#define MXCC_CACHEABLE  (1ULL << 36)
#define MXCC_TAG_PA     0xffff80000ULL
#define MXCC_TAG_MASK   (MXCC_TAG_PA | 0xffff)
#define MXCC_STREAM_PA  0xfffffffe0ULL

static unsigned mxcc_index(hwaddr addr)
{
    return (addr >> 7) & 8191;
}

/*
 * The on-chip caches filter references to the external cache. Use MRU
 * order within a set. An instruction tag covers two 32-byte sectors.
 * All addresses fit in 36 bits. A stale L1 entry is never accepted
 * unless the corresponding inclusive external sector is still valid.
 */
static bool mxcc_l1(CPUSPARCState *env, hwaddr pa, bool fetch)
{
    uint32_t *set;
    uint32_t tag, valid, mask;
    unsigned ways, i;
    bool hit = false;

    if (fetch) {
        set = env->mxcc.insn[(pa >> 6) & 63];
        ways = 5;
        tag = (pa >> 6) << 2;
        valid = 1 << ((pa >> 5) & 1);
        mask = ~3U;
    } else {
        set = env->mxcc.data[(pa >> 5) & 127];
        ways = 4;
        tag = (pa >> 5) << 1;
        valid = 1;
        mask = ~1U;
    }

    for (i = 0; i < ways; i++) {
        if ((set[i] & mask) == tag) {
            hit = set[i] & valid;
            tag |= set[i];
            break;
        }
    }
    for (i = MIN(i, ways - 1); i; i--) {
        set[i] = set[i - 1];
    }
    set[0] = tag | valid;
    return hit;
}

/* Invalidate only the matching physical sector on the other modules. */
static void mxcc_snoop(CPUSPARCState *env, hwaddr pa, unsigned shift)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        CPUSPARCState *peer = cpu_env(cpu);
        uint64_t *slot = &peer->mxcc.tags[mxcc_index(pa)];
        uint64_t tag;

        if (peer == env) {
            continue;
        }
        do {
            tag = qatomic_read(slot);
            if (((tag ^ pa) & MXCC_TAG_PA) || !(tag & (2U << shift))) {
                break;
            }
        } while (qatomic_cmpxchg(slot, tag, tag & ~(15U << shift)) != tag);
    }
}

static unsigned mxcc_bus_ns(CPUSPARCState *env)
{
    /* Estimate a 32-byte memory transaction at 17 MBus clocks. */
    return DIV_ROUND_UP(17000, env->def.mbus_mhz);
}

static unsigned mxcc_reference(CPUSPARCState *env, hwaddr pa,
                               MMUAccessType type, bool stream)
{
    uint32_t ctl = qatomic_read(&env->mxccregs[3]);
    bool store = type == MMU_DATA_STORE;
    bool fetch = type == MMU_INST_FETCH;
    uint64_t *slot = &env->mxcc.tags[mxcc_index(pa)];
    unsigned shift = ((pa >> 5) & 3) * 4;
    uint64_t tag, next, count;
    unsigned ns, cycles;
    bool hit, local = false;

    if (!(ctl & MXCC_CE)) {
        return stream ? mxcc_bus_ns(env) : 0;
    }
    if (!stream && (env->mmuregs[0] & (fetch ? 0x200 : 0x100))) {
        local = mxcc_l1(env, pa, fetch);
    }

    /*
     * Physical tag and four S/O/V/P nibbles. Only metadata is cached.
     * Normal loads and stores still go through QEMU's coherent RAM.
     */
    do {
        tag = qatomic_read(slot);
        next = ((tag ^ pa) & MXCC_TAG_PA) ? pa & MXCC_TAG_PA : tag;
        hit = next & (2U << shift);
        if (hit && local && !store) {
            return 0;
        }
        next |= (store ? 6U : 2U) << shift;
        if (!hit && !store && !stream && (ctl & MXCC_PF) && shift < 12) {
            next |= 2U << (shift + 4);
        }
    } while (next != tag && qatomic_cmpxchg(slot, tag, next) != tag);
    if (store) {
        mxcc_snoop(env, pa, shift);
    }

    /* CMC and CRC are independent 32-bit counters. CRC[31] freezes both. */
    if (!(ctl & MXCC_RC) || !store) {
        count = qatomic_read(&env->mxccregs[2]);
        if (!(count & 0x80000000U)) {
            qatomic_set(&env->mxccregs[2], count + 1 + (!hit ? 1ULL << 32 : 0));
        }
    }

    /*
     * Sun Performance Tuning Overview, pp. 60-61. Critical word first
     * on a load, or three cycles then one per doubleword on a write.
     */
    cycles = stream ? (store ? 7 : 6) : 4;
    ns = DIV_ROUND_UP(cycles * 1000, env->def.mxcc_mhz);
    if (!hit) {
        ns += mxcc_bus_ns(env);
        if ((tag ^ pa) & MXCC_TAG_PA) {
            /* Each displaced owned sector needs a writeback. */
            ns += ctpop32(tag & 0x4444) * mxcc_bus_ns(env);
        }
    }
    return ns;
}

void helper_mxcc_access(CPUSPARCState *env, target_ulong addr,
                        uint32_t idx, uint32_t type)
{
    const CPUTLBEntryFull *full;
    hwaddr pa;
    int64_t now;

    /* Inspect only successful accesses. Never repeat a page walk or I/O. */
    full = tlb_lookup_full(env_cpu(env), addr, idx, type);
    if (!full || !full->extra.sparc.cacheable ||
        (full->slow_flags[type] & TLB_MMIO)) {
        return;
    }
    pa = full->phys_addr | (addr & ~TARGET_PAGE_MASK);
    env->mxcc.cost_ns += mxcc_reference(env, pa, type, false);
    if (env->mxcc.cost_ns < 50000) {
        return;
    }
    /*
     * Batch short delays. Never hold a shared lock while pacing a vCPU.
     * Under icount the instruction clock owns virtual time.
     */
    if (!icount_enabled() && !bql_locked() &&
        !cpu_in_exclusive_context(env_cpu(env))) {
        now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (env->mxcc.deadline > now) {
            g_usleep((env->mxcc.deadline - now) / 1000);
        }
        env->mxcc.deadline = MAX(now, env->mxcc.deadline) + env->mxcc.cost_ns;
    }
    env->mxcc.cost_ns = 0;
}

/*
 * A source and a destination share one stream data register. QEMU already
 * copies data in program order. Serialize the completion times as well.
 */
static void mxcc_stream(CPUSPARCState *env, uint64_t val, bool store)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t end = MAX(qatomic_read(&env->mxcc.stream_end[0]),
                      qatomic_read(&env->mxcc.stream_end[1]));
    unsigned ns;

    if (val & MXCC_CACHEABLE) {
        ns = mxcc_reference(env, val & MXCC_STREAM_PA,
                            store ? MMU_DATA_STORE : MMU_DATA_LOAD, true);
    } else {
        ns = mxcc_bus_ns(env);
    }
    qatomic_set(&env->mxccregs[store], val & (MXCC_STREAM_PA | MXCC_CACHEABLE));
    qatomic_set(&env->mxcc.stream_end[store], MAX(now, end) + ns);
}

uint64_t sparc_mxcc_stream_status(CPUSPARCState *env, unsigned index)
{
    int64_t end = qatomic_read(&env->mxcc.stream_end[index]);
    uint64_t val = qatomic_read(&env->mxccregs[index]);

    val &= MXCC_STREAM_PA | MXCC_CACHEABLE;
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= end) {
        val |= 1ULL << 63;
    }
    return val;
}
