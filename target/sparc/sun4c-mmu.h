/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SPARC_SUN4C_MMU_H
#define SPARC_SUN4C_MMU_H
typedef struct Sun4cMMU {
    uint8_t *ram;
    size_t ram_size;
    uint8_t context, enable, interrupt_enable;
    int64_t prom_deadline;
    uint32_t prom_insns, rtc_poll_budget;
    uint8_t segment[16][4096];
    uint32_t pte[256][64];
    bool fp_pending;
    bool parity_fault;
    uint32_t error[16];
    uint32_t tags[2048];
    uint8_t data[65536];
} Sun4cMMU;

static inline uint32_t *sun4c_pte(Sun4cMMU *m, uint32_t va)
{
    unsigned group = m->segment[m->context & 15][(va >> 18) & 4095];
    return &m->pte[group][(va >> 12) & 63];
}

/*
 * An SS2 VAC hit supplies instruction bytes independently of backing RAM.
 * Restrict execution to mapped cacheable RAM with the current privilege.
 */
static inline bool sun4c_cached_insn(Sun4cMMU *m, uint32_t pc, bool user,
                                     uint32_t *word, uint32_t *pa)
{
    uint32_t tag, pte;

    if ((m->enable & 0x90) != 0x90 || (pc & 3)) {
        return false;
    }
    tag = m->tags[(pc >> 5) & 2047];
    if ((tag & 0x0008fffc) != (0x80000 | ((pc >> 14) & 0xfffc)) ||
        ((tag & 0x00100000) ? user :
         ((tag >> 22) & 15) != (m->context & 15))) {
        return false;
    }
    pte = *sun4c_pte(m, pc);
    *pa = ((pte & 0xffff) << 12) | (pc & 0xfff);
    if ((pte & 0x9c000000) != 0x80000000 || (user && (pte & 0x20000000)) ||
        *pa + 4 > m->ram_size) {
        return false;
    }
    *word = ldl_be_p(m->data + (pc & 0xffff));
    return true;
}

#endif
