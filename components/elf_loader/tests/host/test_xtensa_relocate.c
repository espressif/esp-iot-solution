/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_elf.h"
#include "private/elf_platform.h"

/* Minimal host section mapper mirroring the loader's checked mapping rules. */
int esp_elf_map_sym_checked(esp_elf_t *elf, uintptr_t sym, uintptr_t *mapped,
                            int *section)
{
    if (section) {
        *section = -1;
    }
    if (!mapped) {
        return -EINVAL;
    }
    *mapped = 0;
    if (!elf) {
        return -EINVAL;
    }

    for (size_t i = 0; i < ELF_SECS; ++i) {
        if (elf->sec[i].addr && elf->sec[i].size && sym >= elf->sec[i].v_addr &&
                sym - elf->sec[i].v_addr < elf->sec[i].size) {
            *mapped = sym - elf->sec[i].v_addr + elf->sec[i].addr;
            if (section) {
                *section = (int)i;
            }
            return 0;
        }
    }
    for (size_t i = 0; i < ELF_SECS; ++i) {
        if (elf->sec[i].addr && elf->sec[i].size && sym >= elf->sec[i].v_addr &&
                sym - elf->sec[i].v_addr == elf->sec[i].size) {
            *mapped = elf->sec[i].addr + elf->sec[i].size;
            if (section) {
                *section = (int)i;
            }
            return 0;
        }
    }
    return -EINVAL;
}

int main(void)
{
    uint32_t text[4] = {0};
    esp_elf_t elf = {0};
    elf.sec[ELF_SEC_TEXT].v_addr = 0x2000;
    elf.sec[ELF_SEC_TEXT].addr = (uintptr_t)text;
    elf.sec[ELF_SEC_TEXT].size = sizeof(text);

    elf32_rela_t rela = {
        .offset = 0x2004,
        .info = ELF_R_INFO(0, 4), /* R_XTENSA_JMP_SLOT */
    };

    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0x12345678, -1) == 0);
    assert(text[1] == 0x12345678);

    /* GLOB_DAT with an addend, e.g. a C++ vtable referenced at its address point (_ZTV... + 8) */
    elf32_rela_t glob_dat = {
        .offset = 0x2008,
        .info = ELF_R_INFO(0, 3), /* R_XTENSA_GLOB_DAT */
        .addend = 8,
    };
    assert(esp_elf_arch_relocate(&elf, &glob_dat, NULL, 0x3f800000, -1) == 0);
    assert(text[2] == 0x3f800008);
    text[2] = 0;

    /* Aligned offset, but only 2 bytes remain in the loaded section. */
    elf.sec[ELF_SEC_TEXT].size = 6;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) < 0);
    assert(text[1] == 0x12345678);
    elf.sec[ELF_SEC_TEXT].size = sizeof(text);

    rela.offset = 0x1ffc; /* not mapped */
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) < 0);
    rela.offset = 0x2010; /* past allocation */
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) < 0);
    rela.offset = 0x2005; /* unaligned */
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) < 0);
    rela.offset = 0x2000;
    rela.info = ELF_R_INFO(0, 0xff); /* unsupported */
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) < 0);
    assert(text[0] == 0 && text[2] == 0 && text[3] == 0);
    assert(text[1] == 0x12345678);

    /* A relative relocation may point one past the end of a section, e.g.
     * the end iterator of a range-based for loop over the last .rodata object. */
    rela.info = ELF_R_INFO(0, 5); /* R_XTENSA_RELATIVE */
    text[0] = 0x2010;             /* end of the 16-byte .text section */
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == 0);
    assert(text[0] == (uint32_t)((uintptr_t)text + sizeof(text)));

    /* An address that no section contains or ends at must fail without
     * overwriting the relocation word. */
    text[0] = 0x3000;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == -EINVAL);
    assert(text[0] == 0x3000);
    text[0] = 0;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == -EINVAL);
    assert(text[0] == 0);

    /* A section starting where the previous one ends takes precedence. */
    uint32_t adjacent[1] = {0};
    elf.sec[ELF_SEC_RODATA].v_addr = 0x2010;
    elf.sec[ELF_SEC_RODATA].addr = (uintptr_t)adjacent;
    elf.sec[ELF_SEC_RODATA].size = sizeof(adjacent);
    uintptr_t mapped = 0;
    int section = -1;
    assert(esp_elf_map_sym_checked(&elf, 0x2010, &mapped, &section) == 0);
    assert(mapped == (uintptr_t)adjacent);
    assert(section == ELF_SEC_RODATA);
    assert(esp_elf_map_sym_checked(&elf, 0x2014, &mapped, &section) == 0);
    assert(mapped == (uintptr_t)adjacent + sizeof(adjacent));
    assert(section == ELF_SEC_RODATA);

    /* Empty sections never claim their start address. */
    elf.sec[ELF_SEC_BSS].v_addr = 0x2020;
    elf.sec[ELF_SEC_BSS].addr = (uintptr_t)adjacent;
    elf.sec[ELF_SEC_BSS].size = 0;
    assert(esp_elf_map_sym_checked(&elf, 0x2020, &mapped, &section) == -EINVAL);
    assert(mapped == 0 && section == -1);
    assert(esp_elf_map_sym_checked(NULL, 0x2000, &mapped, NULL) == -EINVAL);
    assert(esp_elf_map_sym_checked(&elf, 0x2000, NULL, NULL) == -EINVAL);
    return 0;
}
