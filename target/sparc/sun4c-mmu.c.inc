/* SPDX-License-Identifier: GPL-2.0-or-later */
static int sun4c_translate(CPUSPARCState *env, CPUTLBEntryFull *full,
                           int *access_index, target_ulong address,
                           int rw, bool is_user)
{
    Sun4cMMU *m = env->sun4c;
    uint32_t *pte = sun4c_pte(m, address);

    full->lg_page_size = TARGET_PAGE_BITS;
    *access_index = ((rw & 1) << 2) | (rw & 2) | !is_user;
    if (!is_user && rw == MMU_INST_FETCH && !(m->enable & 0x80)) {
        full->phys_addr = env->prom_addr | (address & 0x7ffff);
        full->prot = PAGE_EXEC;
        return 0;
    }
    /* VA bits 31:30 must be the sign extension of bit 29. */
    if ((address >= 0x20000000 && address < 0xe0000000) ||
        !(*pte & 0x80000000)) {
        return 4;
    }
    if ((is_user && (*pte & 0x20000000)) ||
        (rw == MMU_DATA_STORE && !(*pte & 0x40000000))) {
        return 8;
    }
    *pte |= 0x02000000;
    full->phys_addr = ((*pte & 0xffff) << 12) |
                      ((*pte & 0x0c000000) << 2) | (address & 4095);
    full->prot = PAGE_READ;
    if ((m->enable & 0x80) || is_user) {
        full->prot |= PAGE_EXEC;
    }
    if (rw == MMU_DATA_STORE) {
        *pte |= 0x01000000;
        full->prot |= PAGE_WRITE;
    }
    return 0;
}
