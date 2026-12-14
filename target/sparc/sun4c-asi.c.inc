/* SPDX-License-Identifier: GPL-2.0-or-later */
/* sun4c reuses the ASIs that sun4m assigns to SRMMU diagnostics. */
/* Hardware flushes scan one 4 KiB slice. Software flushes select a line. */
static void sun4c_flush(Sun4cMMU *m, uint32_t va, int asi)
{
    unsigned start = (va >> 5) & 2047;
    unsigned count = 1;
    uint32_t mask = 0;
    uint32_t context = (m->context & 15) << 22;

    if (asi == 0xf || asi <= ASI_HWFLUSHCONTEXT) {
        start &= ~127u;
        count = 128;
    }
    if (asi == ASI_HWFLUSHSEG || asi == ASI_FLUSHSEG) {
        mask = 0xfff0;
    } else if (asi == ASI_HWFLUSHPAGE || asi == ASI_FLUSHPG) {
        mask = 0xfffc;
    }
    for (unsigned i = start; i < start + count; i++) {
        uint32_t tag = m->tags[i];
        bool supervisor = tag & 0x00100000;
        bool same_context = (tag & 0x03c00000) == context;

        if (asi == 0xf || ((supervisor ? mask != 0 : same_context) &&
                           !((tag ^ (va >> 14)) & mask))) {
            m->tags[i] &= ~0x00080000;
        }
    }
}

static uint32_t sun4c_asi(CPUState *cs, Sun4cMMU *m, uint32_t va, int asi,
                          bool store, uint32_t value)
{
    uint8_t *byte = NULL;
    uint32_t *word = NULL;

    if (asi == ASI_SEGMAP) {
        byte = &m->segment[m->context & 15][(va >> 18) & 4095];
    } else if (asi == ASI_PTE) {
        word = sun4c_pte(m, va);
        value &= 0xff00ffff;
    } else if (asi == ASI_CONTROL) {
        switch (va >> 28) {
        case 3:
            byte = &m->context;
            break;
        case 4:
            if (store && (value & 0x04)) {
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
                return 0;
            }
            value &= 0xb0;
            byte = &m->enable;
            break;
        case 6: {
            unsigned reg = (va >> 2) & 15;
            uint32_t old = m->error[reg];
            if (!store) {
                m->error[reg] = 0;
                if (reg == 2) {
                    BQL_LOCK_GUARD();
                    CPUSPARCState *env = cpu_env(cs);
                    env->pil_in &= ~(1 << 15);
                    cpu_check_irqs(env);
                }
                return old;
            }
            switch (reg) {
            case 0:
                /* Solaris saves and restores SER during trap entry. */
                value &= 0x80ff;
                break;
            case 2:
                value &= 0x3f3;
                break;
            }
            m->error[reg] = value;
            return 0;
        }
        case 15:
            if (store) {
                address_space_stb(cs->as, 0x11000000 | (va & 6), value, MEMTXATTRS_UNSPECIFIED, NULL);
                return 0;
            }
            return address_space_ldub(cs->as, 0x11000000 | (va & 6), MEMTXATTRS_UNSPECIFIED, NULL);
        case 8:
            value &= 0x03f8fffc;
            word = &m->tags[(va >> 5) & 2047];
            break;
        }
    }
    if (byte) {
        if (store) {
            *byte = value;
        }
        return *byte;
    }
    if (word) {
        if (store) {
            *word = value;
        }
        return *word;
    }
    qemu_log_mask(LOG_UNIMP, "sun4c ASI %x at %08x\n", asi, va);
    return 0;
}

/*
 * 64 KiB virtual, direct-mapped, write-through cache with 32-byte lines.
 * Normal QEMU accesses have already checked permissions and updated RAM.
 * Never duplicate a device access when filling a cache line.
 */
uint64_t helper_sun4c_vac(CPUSPARCState *env, uint32_t va, uint64_t data,
                          uint32_t op)
{
    Sun4cMMU *m = env->sun4c;
    unsigned access = op >> 8;
    uint32_t pte, pa, tag, old;
    uint8_t *line, *bytes;
    unsigned slot = (va >> 5) & 2047;
    unsigned size = 1u << (op & MO_SIZE);
    uint64_t value;

    if (!(m->enable & 0x10) ||
        (access == MMU_INST_FETCH && !(m->enable & 0x80))) {
        return data;
    }
    /* SPARC permits 4-byte-aligned FP doublewords spanning two lines. */
    if (size == 8 && (va & 31) == 28) {
        uint32_t half = (access << 8) | MO_32;
        uint64_t hi = helper_sun4c_vac(env, va, data >> 32, half);
        uint32_t lo = helper_sun4c_vac(env, va + 4, (uint32_t)data, half);

        return (hi << 32) | lo;
    }
    if ((va & 31) + size > 32) {
        return data;
    }
    pte = *sun4c_pte(m, va);
    pa = ((pte & 0xffff) << 12) | (va & 0xfe0);
    if ((pte & 0x9c000000) != 0x80000000 || pa + 32 > m->ram_size) {
        return data;
    }
    tag = ((m->context & 15) << 22) | ((pte >> 9) & 0x00300000) |
          0x80000 | ((va >> 14) & 0xfffc);
    old = m->tags[slot];
    line = m->data + slot * 32;
    if (((old ^ tag) & 0x0008fffc) ||
        (!(old & 0x00100000) && ((old ^ tag) & 0x03c00000))) {
        if (access == MMU_DATA_STORE) {
            m->tags[slot] &= ~0x80000;
            return data;
        }
        memcpy(line, m->ram + pa, 32);
        m->tags[slot] = tag;
    }
    if (access == MMU_INST_FETCH) {
        return data;
    }
    bytes = line + (va & 31);
    if (access == MMU_DATA_STORE) {
        stn_be_p(bytes, size, data);
        return data;
    }
    value = ldn_be_p(bytes, size);
    return value;
}

/*
 * Validate at execution time, including chained TBs and delay slots.
 * A miss fills the unified VAC. A mismatched translation must exit before
 * the instruction takes effect, restoring both PC and nPC for redispatch.
 */
void helper_sun4c_fetch(CPUSPARCState *env, uint32_t pc, uint32_t ram_insn,
                        uint32_t decoded)
{
    uint32_t insn, pa;

    if (!sun4c_cached_insn(env->sun4c, pc, !env->psrs, &insn, &pa)) {
        helper_sun4c_vac(env, pc, 0, MO_32 | (MMU_INST_FETCH << 8));
        insn = ram_insn;
    }
    if (unlikely(insn != decoded)) {
        cpu_loop_exit_restore(env_cpu(env), GETPC());
    }
}

/* A valid virtual tag can satisfy a load even without a valid PTE. */
uint64_t helper_sun4c_load(CPUSPARCState *env, uint32_t va, uint32_t oi)
{
    Sun4cMMU *m = env->sun4c;
    MemOp op = get_memop(oi);
    unsigned size = 1u << (op & MO_SIZE);
    uint32_t tag = m->tags[(va >> 5) & 2047];
    bool supervisor = tag & 0x00100000;
    uint64_t value;
    uintptr_t ra = GETPC();

    /* Pace mapped PROM only while it is polling the M48T02 clock. */
    if ((va & 0xff8) == 0x7f8 &&
        (*sun4c_pte(m, va) & 0x8c00ffff) == 0x84002000) {
        m->rtc_poll_budget = 4096;
    }
    if ((m->enable & 0x10) && !(va & (size - 1)) &&
        (tag & 0x0008fffc) == (0x80000 | ((va >> 14) & 0xfffc)) &&
        (supervisor ? get_mmuidx(oi) != MMU_USER_IDX :
         ((tag >> 22) & 15) == (m->context & 15))) {
        value = ldn_be_p(m->data + (va & 0xffff), size);
    } else {
        switch (size) {
        case 1:
            value = cpu_ldb_mmu(env, va, oi, ra);
            break;
        case 2:
            value = cpu_ldw_mmu(env, va, oi, ra);
            break;
        case 4:
            value = cpu_ldl_mmu(env, va, oi, ra);
            break;
        case 8:
            value = cpu_ldq_mmu(env, va, oi, ra);
            break;
        default:
            g_assert_not_reached();
        }
        value = helper_sun4c_vac(env, va, value, op & MO_SIZE);
    }
    return op & MO_SIGN ? sextract64(value, 0, 8 * size) : value;
}

/*
 * PROM fetches pass through the narrow firmware bus. Unpaced TCG can
 * exhaust an entire firmware polling loop before the timer or RTC ticks.
 * Account for ROM instruction fetches in batches; guest RAM runs at native
 * TCG speed. Explicit icount selects its own virtual clock model.
 */
void helper_sun4c_boot_clock(CPUSPARCState *env, void *opaque)
{
    const TranslationBlock *tb = opaque;
    Sun4cMMU *m = env->sun4c;
    int64_t now, ns;

    if (icount_enabled()) {
        return;
    }
    if (m->enable & 0x80) {
        if (!m->rtc_poll_budget) {
            return;
        }
        m->rtc_poll_budget -= MIN(m->rtc_poll_budget, tb->icount);
    }
    m->prom_insns += tb->icount;
    if (m->prom_insns < 1024) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    /*
     * Approximate the uncached byte-wide boot path and the faster mapped
     * PROM path. The former must allow a 262143 us timeout to expire in
     * 393216 instructions; the latter must span a full RTC second in
     * roughly 3.4 million instructions. These are effective fetch costs,
     * not a change to the 1 MHz counter frequency.
     */
    ns = (m->enable & 0x80) ? 350 : 800;
    m->prom_deadline = MAX(now - 1000000, m->prom_deadline) +
                       ns * m->prom_insns;
    m->prom_insns = 0;
    if (m->prom_deadline > now) {
        g_usleep((m->prom_deadline - now) / 1000);
    }
}
