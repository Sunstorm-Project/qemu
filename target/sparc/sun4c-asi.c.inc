/* SPDX-License-Identifier: GPL-2.0-or-later */
/* sun4c reuses the ASIs that sun4m assigns to SRMMU diagnostics. */
/* Hardware flushes scan one 4 KiB slice. Software flushes select a line. */
static void sun4c_flush(Sun4cMMU *m, uint32_t va, int asi)
{
    unsigned start = (va >> 5) & 2047;
    unsigned count = 1;
    uint32_t mask = 0;
    uint32_t context = (m->context & 15) << 22;

    if (asi == 0xf) {
        start = 0;
        count = ARRAY_SIZE(m->tags);
    } else if (asi <= ASI_HWFLUSHCONTEXT) {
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
        case 9:
            word = &m->data[(va >> 2) & 16383];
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
