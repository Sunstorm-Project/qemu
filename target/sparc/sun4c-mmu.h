/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SPARC_SUN4C_MMU_H
#define SPARC_SUN4C_MMU_H
typedef struct Sun4cMMU {
    uint8_t context, enable, interrupt_enable;
    uint8_t segment[16][4096];
    uint32_t pte[256][64];
    bool parity_fault;
    uint32_t error[16];
    uint32_t tags[2048], data[16384];
} Sun4cMMU;

static inline uint32_t *sun4c_pte(Sun4cMMU *m, uint32_t va)
{
    unsigned group = m->segment[m->context & 15][(va >> 18) & 4095];
    return &m->pte[group][(va >> 12) & 63];
}

#endif
