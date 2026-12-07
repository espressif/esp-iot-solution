/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Regression for #854: a pointer one past the end of a section is a valid
 * R_XTENSA_RELATIVE value. Exercise the real section loader, relocation core
 * and Xtensa relocation handler through both the buffered and streaming
 * entry points, and verify that unmappable values fail instead of writing 0.
 * Also verify that a symbol defined by .text keeps the instruction-bus alias
 * at the section end, while the first byte of an adjacent .rodata or
 * .got.loc section at the same address keeps its data-bus address. */
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/esp_elf.c"

#define SEC_TEXT     1
#define SEC_RODATA   2
#define SEC_DATA     3
#define SEC_DRLRO    4
#define SEC_RELA     5
#define SEC_SYMTAB   6
#define SEC_STRTAB   7
#define SEC_SHSTRTAB 8
#define SEC_COUNT    9

#define NAME_TEXT     (1)
#define NAME_RODATA   (NAME_TEXT + sizeof(".text"))
#define NAME_DATA     (NAME_RODATA + sizeof(".rodata"))
#define NAME_DRLRO    (NAME_DATA + sizeof(".data"))
#define NAME_RELA     (NAME_DRLRO + sizeof(".data.rel.ro"))
#define NAME_SYMTAB   (NAME_RELA + sizeof(".rela.dyn"))
#define NAME_STRTAB   (NAME_SYMTAB + sizeof(".symtab"))
#define NAME_SHSTRTAB (NAME_STRTAB + sizeof(".strtab"))

void *esp_elf_malloc(uint32_t bytes, bool executable)
{
    (void)executable;
    return malloc(bytes);
}

void esp_elf_free(void *ptr)
{
    free(ptr);
}

uintptr_t elf_find_sym_default(const char *name)
{
    (void)name;
    return 0;
}

#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
/* Emulate the ESP32-S3 instruction-bus alias for addresses inside .text.
 * The shared helper is half-open; RELATIVE computes a true .text end from
 * the remapped text base. Compare full host addresses. */
uintptr_t elf_remap_text(esp_elf_t *elf, uintptr_t address)
{
    const esp_elf_sec_t *text = &elf->sec[ELF_SEC_TEXT];
    if (text->addr && text->size && address >= text->addr &&
            address - text->addr < text->size) {
        return address + 0x1000;
    }
    return address;
}
#endif

struct test_image {
    elf32_hdr_t ehdr;
    elf32_shdr_t shdr[SEC_COUNT];
    char names[sizeof("\0.text\0.rodata\0.data\0.data.rel.ro\0.rela.dyn\0.symtab\0.strtab\0.shstrtab")];
    uint8_t text[6];
    uint8_t rodata[8];
    uint32_t data[3];
    uint32_t drlro[2];
    elf32_sym_t symtab[1];
    elf32_rela_t rela[5];
    char strtab[1];
};

/* .rodata ends in a gap, .text is not word-sized, .data ends exactly where
 * .data.rel.ro starts, and .data.rel.ro is the last loaded section. The five
 * relocation words contain: .rodata end, actual .text end, adjacent boundary,
 * .data.rel.ro end, and the unambiguous .rodata start (or an unmappable value
 * in place of the .data.rel.ro end for the failure case). */
static void make_image(struct test_image *image, bool unmappable)
{
    memset(image, 0, sizeof(*image));
    memcpy(image->names,
           "\0.text\0.rodata\0.data\0.data.rel.ro\0.rela.dyn\0.symtab\0.strtab\0.shstrtab",
           sizeof(image->names));

    image->ehdr.ident[0] = 0x7f;
    image->ehdr.ident[1] = 'E';
    image->ehdr.ident[2] = 'L';
    image->ehdr.ident[3] = 'F';
    image->ehdr.ident[4] = 1; /* ELF32 */
    image->ehdr.ident[5] = 1; /* little endian */
    image->ehdr.ident[6] = 1; /* ELF version */
    image->ehdr.type = ELF_ET_EXEC;
    image->ehdr.machine = 94; /* EM_XTENSA */
    image->ehdr.version = 1;
    image->ehdr.entry = 0x1000;
    image->ehdr.shoff = offsetof(struct test_image, shdr);
    image->ehdr.ehsize = sizeof(elf32_hdr_t);
    image->ehdr.phentsize = sizeof(elf32_phdr_t);
    image->ehdr.shentsize = sizeof(elf32_shdr_t);
    image->ehdr.shnum = SEC_COUNT;
    image->ehdr.shstrndx = SEC_SHSTRTAB;

    for (size_t i = 0; i < sizeof(image->text); ++i) {
        image->text[i] = (uint8_t)(0x90 + i);
    }
    for (size_t i = 0; i < sizeof(image->rodata); ++i) {
        image->rodata[i] = (uint8_t)(0x40 + i);
    }

    image->data[0] = 0x1028; /* end of .rodata; nothing starts there */
    image->data[1] = 0x1006; /* end of the actual 6-byte .text */
    image->data[2] = 0x104c; /* .data end and .data.rel.ro start */
    image->drlro[0] = unmappable ? 0x1060 : 0x1054; /* end of .data.rel.ro */
    image->drlro[1] = 0x1020; /* start of the unambiguous .rodata object */

    image->strtab[0] = '\0';

    image->rela[0] = (elf32_rela_t) {
        .offset = 0x1040, .info = ELF_R_INFO(0, 5), .addend = 0,
    };
    image->rela[1] = (elf32_rela_t) {
        .offset = 0x1044, .info = ELF_R_INFO(0, 5), .addend = 0,
    };
    image->rela[2] = (elf32_rela_t) {
        .offset = 0x1048, .info = ELF_R_INFO(0, 5), .addend = 0,
    };
    image->rela[3] = (elf32_rela_t) {
        .offset = 0x104c, .info = ELF_R_INFO(0, 5), .addend = 0,
    };
    image->rela[4] = (elf32_rela_t) {
        .offset = 0x1050, .info = ELF_R_INFO(0, 5), .addend = 0,
    };

    image->shdr[SEC_TEXT] = (elf32_shdr_t) {
        .name = NAME_TEXT,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC | SHF_EXECINSTR,
        .addr = 0x1000,
        .offset = offsetof(struct test_image, text),
        .size = sizeof(image->text),
        .addralign = 4,
    };
    image->shdr[SEC_RODATA] = (elf32_shdr_t) {
        .name = NAME_RODATA,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC,
        .addr = 0x1020,
        .offset = offsetof(struct test_image, rodata),
        .size = sizeof(image->rodata),
        .addralign = 4,
    };
    image->shdr[SEC_DATA] = (elf32_shdr_t) {
        .name = NAME_DATA,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC | SHF_WRITE,
        .addr = 0x1040,
        .offset = offsetof(struct test_image, data),
        .size = sizeof(image->data),
        .addralign = 4,
    };
    image->shdr[SEC_DRLRO] = (elf32_shdr_t) {
        .name = NAME_DRLRO,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC,
        .addr = 0x104c,
        .offset = offsetof(struct test_image, drlro),
        .size = sizeof(image->drlro),
        /* Keep a host-address gap after .rodata so the start/end pair below
         * cannot pass by the two candidate mappings coinciding. */
        .addralign = 16,
    };
    image->shdr[SEC_RELA] = (elf32_shdr_t) {
        .name = NAME_RELA,
        .type = SHT_RELA,
        .offset = offsetof(struct test_image, rela),
        .size = sizeof(image->rela),
        .link = SEC_SYMTAB,
        .addralign = 4,
        .entsize = sizeof(elf32_rela_t),
    };
    image->shdr[SEC_SYMTAB] = (elf32_shdr_t) {
        .name = NAME_SYMTAB,
        .type = SHT_SYMTAB,
        .offset = offsetof(struct test_image, symtab),
        .size = sizeof(image->symtab),
        .link = SEC_STRTAB,
        .info = 1,
        .addralign = 4,
        .entsize = sizeof(elf32_sym_t),
    };
    image->shdr[SEC_STRTAB] = (elf32_shdr_t) {
        .name = NAME_STRTAB,
        .type = SHT_STRTAB,
        .offset = offsetof(struct test_image, strtab),
        .size = sizeof(image->strtab),
        .addralign = 1,
    };
    image->shdr[SEC_SHSTRTAB] = (elf32_shdr_t) {
        .name = NAME_SHSTRTAB,
        .type = SHT_STRTAB,
        .offset = offsetof(struct test_image, names),
        .size = sizeof(image->names),
        .addralign = 1,
    };
}

/* A streamed source with a close counter, used by esp_elf_relocate_source(). */
typedef struct {
    const uint8_t *buffer;
    size_t size;
    unsigned reads;
    unsigned closes;
} test_stream_t;

static size_t test_stream_size(void *ctx)
{
    return ((const test_stream_t *)ctx)->size;
}

static int test_stream_read(void *ctx, size_t offset, void *buf, size_t len)
{
    test_stream_t *stream = ctx;

    if (offset > stream->size || len > stream->size - offset) {
        return -EINVAL;
    }
    memcpy(buf, stream->buffer + offset, len);
    ++stream->reads;
    return 0;
}

static void test_stream_close(void *ctx)
{
    ++((test_stream_t *)ctx)->closes;
}

static uintptr_t expected_text_end(const esp_elf_t *elf)
{
    uintptr_t text_end = elf->sec[ELF_SEC_TEXT].addr + 6;
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
    text_end += 0x1000;
#endif
    return text_end;
}

static void check_loaded_image(esp_elf_t *elf)
{
    assert(elf->ptext != NULL);
    assert(elf->sec[ELF_SEC_TEXT].size == 6); /* ELF range, not the aligned span */
    assert(elf->text_alloc_size == 8);
    assert(elf->ptext[6] == 0 && elf->ptext[7] == 0);
    assert(elf->sec[ELF_SEC_RODATA].addr != 0);
    assert(elf->sec[ELF_SEC_DATA].addr != 0);
    assert(elf->sec[ELF_SEC_DRLRO].addr != 0);

    const uint32_t *data = (const uint32_t *)(const void *)elf->sec[ELF_SEC_DATA].addr;
    const uint32_t *drlro = (const uint32_t *)(const void *)elf->sec[ELF_SEC_DRLRO].addr;

    /* .rodata has no adjacent successor: its end maps to addr + size. */
    assert(data[0] == (uint32_t)(elf->sec[ELF_SEC_RODATA].addr + 8));

    /* The real .text end is a valid relocation target; the cache-offset
     * handler remaps the selected .text result to the executable alias. */
    assert(data[1] == (uint32_t)expected_text_end(elf));

    /* .data ends where .data.rel.ro starts: the containing section wins. */
    assert(data[2] == (uint32_t)elf->sec[ELF_SEC_DRLRO].addr);
    assert(data[2] != (uint32_t)(elf->sec[ELF_SEC_DATA].addr + 12));

    /* .data.rel.ro is the last loaded section: its end maps to addr + size. */
    assert(drlro[0] == (uint32_t)(elf->sec[ELF_SEC_DRLRO].addr + 8));

    /* A RELATIVE pair over the same unambiguous .rodata object must preserve
     * the distance between its start and its one-past-the-end address. */
    assert(drlro[1] == (uint32_t)elf->sec[ELF_SEC_RODATA].addr);
    assert(data[0] == drlro[1] + 8);

    /* The raw mapper reports section-end addresses without cache remapping. */
    assert(esp_elf_map_sym(elf, 0x1028) == elf->sec[ELF_SEC_RODATA].addr + 8);
    assert(esp_elf_map_sym(elf, 0x1006) == elf->sec[ELF_SEC_TEXT].addr + 6);
    /* 0x1008 is past the real .text end even though the allocation rounds up. */
    assert(esp_elf_map_sym(elf, 0x1008) == 0);
    assert(esp_elf_map_sym(elf, 0x104c) == elf->sec[ELF_SEC_DRLRO].addr);
    assert(esp_elf_map_sym(elf, 0x1050) == elf->sec[ELF_SEC_DRLRO].addr + 4);
    assert(esp_elf_map_sym(elf, 0x1054) == elf->sec[ELF_SEC_DRLRO].addr + 8);
    assert(esp_elf_map_sym(elf, 0x1055) == 0);
    assert(esp_elf_map_sym(elf, 0x1060) == 0);
}

static void run_buffered(bool unmappable)
{
    struct test_image image;
    make_image(&image, unmappable);

    esp_elf_t elf;
    assert(esp_elf_init(&elf) == 0);
    int ret = esp_elf_relocate(&elf, (const uint8_t *)&image, sizeof(image));
    if (unmappable) {
        assert(ret == -EINVAL);
        const uint32_t *data = (const uint32_t *)(const void *)elf.sec[ELF_SEC_DATA].addr;
        const uint32_t *drlro = (const uint32_t *)(const void *)elf.sec[ELF_SEC_DRLRO].addr;
        assert(data[0] == (uint32_t)(elf.sec[ELF_SEC_RODATA].addr + 8));
        assert(data[1] == (uint32_t)expected_text_end(&elf));
        assert(data[2] == (uint32_t)elf.sec[ELF_SEC_DRLRO].addr);
        assert(drlro[0] == 0x1060); /* unmappable word was not overwritten */
        assert(drlro[1] == 0x1020); /* later relocation was not applied */
    } else {
        assert(ret == 0);
        check_loaded_image(&elf);
    }
    esp_elf_deinit(&elf);
}

static void run_streamed(bool unmappable)
{
    struct test_image image;
    make_image(&image, unmappable);

    test_stream_t stream = {
        .buffer = (const uint8_t *) &image,
        .size = sizeof(image),
    };
    const elf_source_t src = {
        .size = test_stream_size,
        .read = test_stream_read,
        .close = test_stream_close,
        .ctx = &stream,
    };

    esp_elf_t elf;
    assert(esp_elf_init(&elf) == 0);
    int ret = esp_elf_relocate_source(&elf, &src);
    if (unmappable) {
        assert(ret == -EINVAL);
        const uint32_t *data = (const uint32_t *)(const void *)elf.sec[ELF_SEC_DATA].addr;
        const uint32_t *drlro = (const uint32_t *)(const void *)elf.sec[ELF_SEC_DRLRO].addr;
        assert(data[0] == (uint32_t)(elf.sec[ELF_SEC_RODATA].addr + 8));
        assert(data[1] == (uint32_t)expected_text_end(&elf));
        assert(data[2] == (uint32_t)elf.sec[ELF_SEC_DRLRO].addr);
        assert(drlro[0] == 0x1060);
        assert(drlro[1] == 0x1020);
    } else {
        assert(ret == 0);
        check_loaded_image(&elf);
    }
    assert(stream.reads > 0);
    assert(stream.closes == 1);
    esp_elf_deinit(&elf);
}

/* A second layout where .rodata starts exactly at the real .text end
 * (0x1006, alignment 1), so the aligned .text allocation must not claim it. */
#define ADJ_TEXT     1
#define ADJ_RODATA   2
#define ADJ_DATA     3
#define ADJ_RELA     4
#define ADJ_SYMTAB   5
#define ADJ_STRTAB   6
#define ADJ_SHSTRTAB 7
#define ADJ_COUNT    8

struct adjacent_image {
    elf32_hdr_t ehdr;
    elf32_shdr_t shdr[ADJ_COUNT];
    char names[sizeof("\0.text\0.rodata\0.data\0.data.rel.ro\0.rela.dyn\0.symtab\0.strtab\0.shstrtab")];
    uint8_t text[0x18];
    uint8_t rodata[8];
    uint32_t data[2];
    elf32_sym_t symtab[3];
    elf32_rela_t rela[2];
    char strtab[sizeof("\0_etext\0section_start")];
};

static void make_adjacent_image(struct adjacent_image *image, bool rodata_present)
{
    memset(image, 0, sizeof(*image));
    memcpy(image->names,
           "\0.text\0.rodata\0.data\0.data.rel.ro\0.rela.dyn\0.symtab\0.strtab\0.shstrtab",
           sizeof(image->names));

    image->ehdr.ident[0] = 0x7f;
    image->ehdr.ident[1] = 'E';
    image->ehdr.ident[2] = 'L';
    image->ehdr.ident[3] = 'F';
    image->ehdr.ident[4] = 1;
    image->ehdr.ident[5] = 1;
    image->ehdr.ident[6] = 1;
    image->ehdr.type = ELF_ET_EXEC;
    image->ehdr.machine = 94; /* EM_XTENSA */
    image->ehdr.version = 1;
    image->ehdr.entry = 0x1000;
    image->ehdr.shoff = offsetof(struct adjacent_image, shdr);
    image->ehdr.ehsize = sizeof(elf32_hdr_t);
    image->ehdr.phentsize = sizeof(elf32_phdr_t);
    image->ehdr.shentsize = sizeof(elf32_shdr_t);
    image->ehdr.shnum = ADJ_COUNT;
    image->ehdr.shstrndx = ADJ_SHSTRTAB;

    for (size_t i = 0; i < sizeof(image->text); ++i) {
        image->text[i] = (uint8_t)(0x90 + i);
    }
    for (size_t i = 0; i < sizeof(image->rodata); ++i) {
        image->rodata[i] = (uint8_t)(0x40 + i);
    }

    image->data[0] = 0x1006; /* real .text end and .rodata start */
    image->data[1] = 0x1008; /* inside .rodata, or past .text when it is empty */
    image->strtab[0] = '\0';

    image->rela[0] = (elf32_rela_t) {
        .offset = 0x1020, .info = ELF_R_INFO(0, 5), .addend = 0,
    };
    image->rela[1] = (elf32_rela_t) {
        .offset = 0x1024, .info = ELF_R_INFO(0, 5), .addend = 0,
    };

    image->shdr[ADJ_TEXT] = (elf32_shdr_t) {
        .name = NAME_TEXT,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC | SHF_EXECINSTR,
        .addr = 0x1000,
        .offset = offsetof(struct adjacent_image, text),
        .size = 6, /* run_adjacent() keeps the original 6-byte .text */
        .addralign = 1,
    };
    image->shdr[ADJ_RODATA] = (elf32_shdr_t) {
        .name = NAME_RODATA,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC,
        .addr = 0x1006,
        .offset = offsetof(struct adjacent_image, rodata),
        .size = rodata_present ? sizeof(image->rodata) : 0,
        .addralign = 1,
    };
    image->shdr[ADJ_DATA] = (elf32_shdr_t) {
        .name = NAME_DATA,
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC | SHF_WRITE,
        .addr = 0x1020,
        .offset = offsetof(struct adjacent_image, data),
        .size = sizeof(image->data),
        .addralign = 4,
    };
    image->shdr[ADJ_RELA] = (elf32_shdr_t) {
        .name = NAME_RELA,
        .type = SHT_RELA,
        .offset = offsetof(struct adjacent_image, rela),
        .size = sizeof(image->rela),
        .link = ADJ_SYMTAB,
        .addralign = 4,
        .entsize = sizeof(elf32_rela_t),
    };
    image->shdr[ADJ_SYMTAB] = (elf32_shdr_t) {
        .name = NAME_SYMTAB,
        .type = SHT_SYMTAB,
        .offset = offsetof(struct adjacent_image, symtab),
        .size = sizeof(image->symtab),
        .link = ADJ_STRTAB,
        .info = 1,
        .addralign = 4,
        .entsize = sizeof(elf32_sym_t),
    };
    image->shdr[ADJ_STRTAB] = (elf32_shdr_t) {
        .name = NAME_STRTAB,
        .type = SHT_STRTAB,
        .offset = offsetof(struct adjacent_image, strtab),
        .size = sizeof(image->strtab),
        .addralign = 1,
    };
    image->shdr[ADJ_SHSTRTAB] = (elf32_shdr_t) {
        .name = NAME_SHSTRTAB,
        .type = SHT_STRTAB,
        .offset = offsetof(struct adjacent_image, names),
        .size = sizeof(image->names),
        .addralign = 1,
    };
}

static void run_adjacent(bool rodata_present, bool streamed)
{
    struct adjacent_image image;
    make_adjacent_image(&image, rodata_present);

    test_stream_t stream = {
        .buffer = (const uint8_t *) &image,
        .size = sizeof(image),
    };
    const elf_source_t src = {
        .size = test_stream_size,
        .read = test_stream_read,
        .close = test_stream_close,
        .ctx = &stream,
    };

    esp_elf_t elf;
    assert(esp_elf_init(&elf) == 0);
    int ret = streamed ? esp_elf_relocate_source(&elf, &src) :
              esp_elf_relocate(&elf, (const uint8_t *)&image, sizeof(image));
    const uint32_t *data = (const uint32_t *)(const void *)elf.sec[ELF_SEC_DATA].addr;

    if (rodata_present) {
        assert(ret == 0);
        assert(elf.sec[ELF_SEC_TEXT].size == 6);
        assert(elf.text_alloc_size == 8);
        assert(elf.sec[ELF_SEC_RODATA].addr != 0);
        /* The containing .rodata section wins over .text's aligned padding. */
        assert(data[0] == (uint32_t)elf.sec[ELF_SEC_RODATA].addr);
        assert(data[1] == (uint32_t)(elf.sec[ELF_SEC_RODATA].addr + 2));
        assert(esp_elf_map_sym(&elf, 0x1006) == elf.sec[ELF_SEC_RODATA].addr);
        assert(esp_elf_map_sym(&elf, 0x1008) == elf.sec[ELF_SEC_RODATA].addr + 2);
    } else {
        /* No .rodata: 0x1006 is the real .text end, but 0x1008 is past it. */
        assert(ret == -EINVAL);
        uintptr_t text_end = elf.sec[ELF_SEC_TEXT].addr + 6;
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
        text_end += 0x1000;
#endif
        assert(data[0] == (uint32_t)text_end);
        assert(data[1] == 0x1008); /* unmappable word was not overwritten */
        assert(elf.sec[ELF_SEC_RODATA].addr == 0);
        assert(esp_elf_map_sym(&elf, 0x1006) == elf.sec[ELF_SEC_TEXT].addr + 6);
        assert(esp_elf_map_sym(&elf, 0x1008) == 0);
    }

    if (streamed) {
        assert(stream.reads > 0);
        assert(stream.closes == 1);
    }
    esp_elf_deinit(&elf);
}

/* Reproduce the reporter's ELF: .text is 0x16 bytes, so its end is not
 * word-aligned, and _etext has st_shndx = .text. The next section starts
 * either after a gap or at the exact .text end, where its first byte shares
 * .text's one-past-the-end address. GLOB_DAT/JMP_SLOT must relocate _etext
 * through its own section (I-bus base plus the original .text length when the
 * cache offset is enabled) and keep the next section's symbol on the D-bus. */
static bool check_symbol_boundary(const char *layout, bool adjacent, bool got_loc)
{
    struct adjacent_image image;
    make_adjacent_image(&image, true);
    elf32_shdr_t *text = &image.shdr[ADJ_TEXT];
    elf32_shdr_t *next = &image.shdr[ADJ_RODATA];

    /* An adjacent .got.loc requires a word-aligned start, so its layout uses
     * 0x18 bytes; the .rodata layouts keep the reporter's 0x16-byte .text. */
    text->size = got_loc ? 0x18 : 0x16;
    const uint32_t text_end = text->addr + text->size;
    next->addr = adjacent ? text_end : text_end + 2;
    if (got_loc) {
        /* Use the unused .data.rel.ro string slot for the longer name. */
        next->name = NAME_DRLRO;
        memcpy(image.names + NAME_DRLRO, ".got.loc", sizeof(".got.loc"));
        next->addralign = 4;
    }

    memcpy(image.strtab, "\0_etext\0section_start", sizeof(image.strtab));
    image.symtab[1] = (elf32_sym_t) {
        .name = 1, .value = text_end, .info = ELF_ST_INFO(STB_GLOBAL, STT_NOTYPE),
        .shndx = ADJ_TEXT,
    };
    image.symtab[2] = (elf32_sym_t) {
        .name = 1 + sizeof("_etext"), .value = next->addr,
        .info = ELF_ST_INFO(STB_GLOBAL, STT_OBJECT), .shndx = ADJ_RODATA,
    };
    image.rela[0].info = ELF_R_INFO(1, 3); /* R_XTENSA_GLOB_DAT for _etext */
    image.rela[1].info = ELF_R_INFO(2, 4); /* R_XTENSA_JMP_SLOT for the next section */

    esp_elf_t elf;
    assert(esp_elf_init(&elf) == 0);
    assert(esp_elf_relocate(&elf, (const uint8_t *)&image, sizeof(image)) == 0);
    const uint32_t *data = (const uint32_t *)elf.sec[ELF_SEC_DATA].addr;
    const uint32_t dbus = (uint32_t)elf.sec[ELF_SEC_TEXT].addr;
    uint32_t ibus = dbus;
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
    ibus += 0x1000; /* The host test alias, matching elf_remap_text() above. */
#endif
    const uint32_t expected_etext = ibus + text->size;
    const uint32_t expected_next =
        (uint32_t)elf.sec[got_loc ? ELF_SEC_GOT_LOC : ELF_SEC_RODATA].addr;
    const bool ok = data[0] == expected_etext && data[1] == expected_next;
    printf("%s %-20s .text size=0x%" PRIx32 " D-bus=0x%08" PRIx32
           " I-bus=0x%08" PRIx32 " _etext=0x%08" PRIx32 " expected=0x%08" PRIx32
           " next=0x%08" PRIx32 " expected=0x%08" PRIx32 "\n",
           ok ? "PASS" : "FAIL", layout, text->size, dbus, ibus,
           data[0], expected_etext, data[1], expected_next);
    esp_elf_deinit(&elf);
    return ok;
}

/* Direct mapper and handler checks that do not depend on an ELF image.
 * A fixed backing buffer keeps every section address deterministic and lets
 * one case make a non-text section end coincide with the physical .text base. */
static void check_mapper_and_handler(void)
{
    static uint32_t backing[0x100]; /* 0x400 bytes, word aligned */
    uint8_t *base = (uint8_t *)backing;
    memset(backing, 0, sizeof(backing));

    esp_elf_t elf = {0};
    uintptr_t text_addr = (uintptr_t)(base + 0x100);
    uintptr_t rodata_addr = (uintptr_t)(base + 0x000);
    uintptr_t data_addr = (uintptr_t)(base + 0x008);
    uintptr_t drlro_addr = (uintptr_t)(base + 0x200);

    elf.sec[ELF_SEC_TEXT] = (esp_elf_sec_t) {
        .v_addr = 0x1000, .addr = text_addr, .size = 4,
    };
    elf.sec[ELF_SEC_RODATA] = (esp_elf_sec_t) {
        .v_addr = 0x1020, .addr = rodata_addr, .size = 8,
    };
    elf.sec[ELF_SEC_DATA] = (esp_elf_sec_t) {
        .v_addr = 0x1028, .addr = data_addr, .size = 4,
    };
    elf.sec[ELF_SEC_DRLRO] = (esp_elf_sec_t) {
        .v_addr = 0x1060, .addr = drlro_addr, .size = 4,
    };
    /* An empty section at the real .text end must not shadow .text. */
    elf.sec[ELF_SEC_BSS] = (esp_elf_sec_t) {
        .v_addr = 0x1004, .addr = (uintptr_t)(base + 0x300), .size = 0,
    };

    uintptr_t mapped = 0xdead;
    int section = -1;
    assert(esp_elf_map_sym_checked(&elf, 0x1000, &mapped, &section) == 0);
    assert(mapped == text_addr && section == ELF_SEC_TEXT);
    /* The actual size is already word-aligned: its end still belongs to .text. */
    assert(esp_elf_map_sym_checked(&elf, 0x1004, &mapped, &section) == 0);
    assert(mapped == text_addr + 4 && section == ELF_SEC_TEXT);
    assert(esp_elf_map_sym_checked(&elf, 0x1005, &mapped, &section) == -EINVAL);
    assert(mapped == 0 && section == -1);

    assert(esp_elf_map_sym_checked(&elf, 0x1020, &mapped, &section) == 0);
    assert(mapped == rodata_addr && section == ELF_SEC_RODATA);
    /* .data starts where .rodata ends: containment takes precedence. */
    assert(esp_elf_map_sym_checked(&elf, 0x1028, &mapped, &section) == 0);
    assert(mapped == data_addr && section == ELF_SEC_DATA);
    assert(esp_elf_map_sym_checked(&elf, 0x102c, &mapped, &section) == 0);
    assert(mapped == data_addr + 4 && section == ELF_SEC_DATA);

    /* The empty section does not claim the .text end address. */
    assert(esp_elf_map_sym_checked(&elf, 0x1004, &mapped, &section) == 0);
    assert(mapped == text_addr + 4 && section == ELF_SEC_TEXT);

    /* A non-empty section with addr == 0 was never loaded. */
    elf.sec[ELF_SEC_FINI] = (esp_elf_sec_t) {
        .v_addr = 0x1080, .addr = 0, .size = 4,
    };
    assert(esp_elf_map_sym_checked(&elf, 0x1080, &mapped, &section) == -EINVAL);
    assert(mapped == 0 && section == -1);

    /* A section end with no adjacent successor. */
    assert(esp_elf_map_sym_checked(&elf, 0x1064, &mapped, &section) == 0);
    assert(mapped == drlro_addr + 4 && section == ELF_SEC_DRLRO);
    assert(esp_elf_map_sym_checked(&elf, 0x1065, &mapped, &section) == -EINVAL);
    assert(esp_elf_map_sym_checked(&elf, 0x0fff, &mapped, &section) == -EINVAL);
    assert(esp_elf_map_sym_checked(NULL, 0x1000, &mapped, &section) == -EINVAL);
    assert(section == -1);
    assert(esp_elf_map_sym_checked(&elf, 0x1000, NULL, NULL) == -EINVAL);

    assert(esp_elf_map_sym(&elf, 0x1004) == text_addr + 4);
    assert(esp_elf_map_sym(&elf, 0x1005) == 0);
    assert(esp_elf_map_sym(&elf, 0x1028) == data_addr);
    assert(esp_elf_map_sym(&elf, 0x102c) == data_addr + 4);
    assert(esp_elf_map_sym(&elf, 0x1064) == drlro_addr + 4);
    assert(esp_elf_map_sym(&elf, 0x1065) == 0);
    assert(esp_elf_map_sym(NULL, 0x1000) == 0);

    uint32_t *data = (uint32_t *)(void *)data_addr;
    elf32_rela_t rela = {
        .offset = 0x1028, .info = ELF_R_INFO(0, 5), .addend = 0,
    };

    /* A true .text end gets the I-bus alias when cache offset is enabled. */
    data[0] = 0x1004;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == 0);
    uintptr_t expected_text_end = text_addr + 4;
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
    expected_text_end += 0x1000;
#endif
    assert(data[0] == (uint32_t)expected_text_end);

    /* A non-text section end may numerically equal the physical .text base;
     * it must keep its data-bus address and not receive the I-bus offset. */
    elf.sec[ELF_SEC_BSS] = (esp_elf_sec_t) {
        .v_addr = 0x1140, .addr = (uintptr_t)base, .size = 0x100,
    };
    assert(esp_elf_map_sym_checked(&elf, 0x1240, &mapped, &section) == 0);
    assert(mapped == text_addr && section == ELF_SEC_BSS);
    data[0] = 0x1240;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == 0);
    assert(data[0] == (uint32_t)text_addr);

    /* An unmappable relative value must fail without changing the word. */
    data[0] = 0x2000;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == -EINVAL);
    assert(data[0] == 0x2000);

    /* Zero is not a mapped address for this image. */
    data[0] = 0;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == -EINVAL);
    assert(data[0] == 0);
}

/* .text and .got.loc are directly adjacent: .got.loc's first byte has the
 * same address as .text's one-past-end. GLOB_DAT/JMP_SLOT must keep that
 * byte on the data bus; only RELATIVE values that hit .text use the alias.
 * The arch API takes a 32-bit symbol address, so use 32-bit text/got.loc
 * addresses and keep the relocation word in a real buffer. */
static void check_got_loc_symbol_relocation(void)
{
    uint32_t data_word = 0;
    esp_elf_t elf = {0};
    elf.sec[ELF_SEC_TEXT] = (esp_elf_sec_t) {
        .v_addr = 0x1000, .addr = 0x10000000, .size = 4,
    };
    elf.sec[ELF_SEC_GOT_LOC] = (esp_elf_sec_t) {
        .v_addr = 0x1004, .addr = 0x10000004, .size = 4,
    };
    elf.sec[ELF_SEC_DATA] = (esp_elf_sec_t) {
        .v_addr = 0x1020, .addr = (uintptr_t)&data_word, .size = 4,
    };

    elf32_rela_t rela = {
        .offset = 0x1020, .info = ELF_R_INFO(0, 3), .addend = 0,
    };

    /* GLOB_DAT with S = .got.loc start, which is .text's one-past-end. */
    data_word = 0;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0x10000004, -1) == 0);
    assert(data_word == 0x10000004);

    /* The same address belongs to .text: the handler must use the defining
     * section, so the one-past-the-end address gets the I-bus alias. */
    elf32_sym_t etext = {
        .value = 0x1004, /* one past the 4-byte .text */
        .info = ELF_ST_INFO(STB_GLOBAL, STT_NOTYPE),
        .shndx = 1,
    };
    data_word = 0;
    assert(esp_elf_arch_relocate(&elf, &rela, &etext, 0x10000004, ELF_SEC_TEXT) == 0);
#ifdef CONFIG_ELF_LOADER_CACHE_OFFSET
    assert(data_word == 0x10001004);
#else
    assert(data_word == 0x10000004);
#endif

    /* JMP_SLOT must behave the same. */
    rela.info = ELF_R_INFO(0, 4);
    data_word = 0;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0x10000004, -1) == 0);
    assert(data_word == 0x10000004);

    /* The same target through RELATIVE hits .got.loc, not .text. */
    rela.info = ELF_R_INFO(0, 5);
    data_word = 0x1004;
    assert(esp_elf_arch_relocate(&elf, &rela, NULL, 0, -1) == 0);
    assert(data_word == 0x10000004);
}

int main(void)
{
    check_mapper_and_handler();
    check_got_loc_symbol_relocation();
    run_buffered(false);
    run_streamed(false);
    run_buffered(true);
    run_streamed(true);
    run_adjacent(true, false);
    run_adjacent(true, true);
    run_adjacent(false, false);
    run_adjacent(false, true);
    assert(check_symbol_boundary("gap before .rodata", false, false));
    assert(check_symbol_boundary("adjacent .rodata", true, false));
    assert(check_symbol_boundary("adjacent .got.loc", true, true));
    return EXIT_SUCCESS;
}
