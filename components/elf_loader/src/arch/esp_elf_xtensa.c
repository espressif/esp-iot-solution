/*
 * SPDX-FileCopyrightText: 2023-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <sys/errno.h>
#include "esp_elf.h"
#include "esp_log.h"
#include "private/elf_platform.h"

/** @brief Xtensa relocations defined by the ABIs */

#define R_XTENSA_NONE           0
#define R_XTENSA_32             1
#define R_XTENSA_RTLD           2
#define R_XTENSA_GLOB_DAT       3
#define R_XTENSA_JMP_SLOT       4
#define R_XTENSA_RELATIVE       5
#define R_XTENSA_PLT            6
#define R_XTENSA_OP0            8
#define R_XTENSA_OP1            9
#define R_XTENSA_OP2            10
#define R_XTENSA_ASM_EXPAND     11
#define R_XTENSA_ASM_SIMPLIFY   12
#define R_XTENSA_GNU_VTINHERIT  15
#define R_XTENSA_GNU_VTENTRY    16
#define R_XTENSA_DIFF8          17
#define R_XTENSA_DIFF16         18
#define R_XTENSA_DIFF32         19
#define R_XTENSA_SLOT0_OP       20
#define R_XTENSA_SLOT1_OP       21
#define R_XTENSA_SLOT2_OP       22
#define R_XTENSA_SLOT3_OP       23
#define R_XTENSA_SLOT4_OP       24
#define R_XTENSA_SLOT5_OP       25
#define R_XTENSA_SLOT6_OP       26
#define R_XTENSA_SLOT7_OP       27
#define R_XTENSA_SLOT8_OP       28
#define R_XTENSA_SLOT9_OP       29
#define R_XTENSA_SLOT10_OP      30
#define R_XTENSA_SLOT11_OP      31
#define R_XTENSA_SLOT12_OP      32
#define R_XTENSA_SLOT13_OP      33
#define R_XTENSA_SLOT14_OP      34
#define R_XTENSA_SLOT0_ALT      35
#define R_XTENSA_SLOT1_ALT      36
#define R_XTENSA_SLOT2_ALT      37
#define R_XTENSA_SLOT3_ALT      38
#define R_XTENSA_SLOT4_ALT      39
#define R_XTENSA_SLOT5_ALT      40
#define R_XTENSA_SLOT6_ALT      41
#define R_XTENSA_SLOT7_ALT      42
#define R_XTENSA_SLOT8_ALT      43
#define R_XTENSA_SLOT9_ALT      44
#define R_XTENSA_SLOT10_ALT     45
#define R_XTENSA_SLOT11_ALT     46
#define R_XTENSA_SLOT12_ALT     47
#define R_XTENSA_SLOT13_ALT     48
#define R_XTENSA_SLOT14_ALT     49

static const char *TAG = "elf_arch";

/**
 * @brief Relocates target architecture symbol of ELF
 *
 * @param elf         - ELF object pointer
 * @param rela        - Relocated symbol data
 * @param sym         - ELF symbol table
 * @param addr        - Jumping target address
 * @param sym_section - ELF_SEC_TEXT if @p sym is defined by the loaded .text
 *                      section, -1 otherwise
 *
 * @return ESP_OK if success or other if failed.
 */
int esp_elf_arch_relocate(esp_elf_t *elf, const elf32_rela_t *rela,
                          const elf32_sym_t *sym, uint32_t addr,
                          int sym_section)
{
    uint32_t *where;

    assert(elf && rela);

    /* Check the complete relocation word, not just its first mapped byte. */
    where = NULL;
    for (size_t i = 0; i < ELF_SECS; ++i) {
        const esp_elf_sec_t *sec = &elf->sec[i];
        if (sec->addr && rela->offset >= sec->v_addr) {
            uintptr_t displacement = rela->offset - sec->v_addr;
            if (displacement <= sec->size && sizeof(*where) <= sec->size - displacement) {
                where = (uint32_t *)(sec->addr + displacement);
                break;
            }
        }
    }
    if (!where || ((uintptr_t)where & (sizeof(*where) - 1))) {
        return -EINVAL;
    }

    ESP_LOGD(TAG, "type: %d, where=%p addr=0x%x offset=0x%x\n",
             ELF_R_TYPE(rela->info), where, (int)addr, (int)rela->offset);

    switch (ELF_R_TYPE(rela->info)) {
    case R_XTENSA_RELATIVE: {
        uintptr_t mapped;
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
        int section = -1;
        int ret = esp_elf_map_sym_checked(elf, *where, &mapped, &section);
#else
        int ret = esp_elf_map_sym_checked(elf, *where, &mapped, NULL);
#endif
        if (ret) {
            ESP_LOGE(TAG, "Can't map relative address 0x%x", (unsigned)*where);
            return ret;
        }
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
        /* Only a value that belongs to .text uses the instruction-bus alias.
         * A non-text section end can numerically coincide with .text's
         * loaded base and must keep its data-bus address. Compute the alias
         * from the remapped text base so the real one-past-the-end address
         * is covered without widening elf_remap_text()'s half-open range. */
        if (section == ELF_SEC_TEXT) {
            const esp_elf_sec_t *text = &elf->sec[ELF_SEC_TEXT];
            *where = (uint32_t)(elf_remap_text(elf, text->addr) +
                                (mapped - text->addr));
        } else {
            *where = (uint32_t)mapped;
        }
#else
        *where = (uint32_t)mapped;
#endif
        break;
    }
    case R_XTENSA_RTLD:
        break;
    case R_XTENSA_GLOB_DAT:
    case R_XTENSA_JMP_SLOT: {
        /* S + A: e.g. a C++ vtable is referenced at its address point, _ZTV... + 8 */
        const esp_elf_sec_t *text = &elf->sec[ELF_SEC_TEXT];
        if (sym_section == ELF_SEC_TEXT && sym && text->addr &&
                sym->value >= text->v_addr &&
                sym->value - text->v_addr <= text->size) {
            /* The section that defines the symbol decides its bus, not the
             * address value. A .text symbol keeps the instruction-bus alias
             * even at the section end, whose address can coincide with the
             * first byte of an adjacent .rodata or .got.loc section, which
             * must stay on the data bus. */
            const uintptr_t offset = sym->value - text->v_addr;
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
            *where = (uint32_t)(elf_remap_text(elf, text->addr) + offset +
                                rela->addend);
#else
            *where = (uint32_t)(text->addr + offset + rela->addend);
#endif
        } else {
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
            *where = elf_remap_text(elf, addr + rela->addend);
#else
            *where = addr + rela->addend;
#endif
        }
        break;
    }
    default:
        ESP_LOGE(TAG, "info=%d is not supported", ELF_R_TYPE(rela->info));
        return -EINVAL;
    }

    return 0;
}
