#include <stdint.h>
#include <stddef.h>
#include <lib/misc.h>
#include <sys/cpu.h>
#include <lib/libc.h>
#include <lib/elf.h>
#include <lib/print.h>
#include <lib/rand.h>
#include <lib/elsewhere.h>
#include <mm/pmm.h>
#include <fs/file.h>

#define ET_NONE     0
#define ET_REL      1
#define ET_EXEC     2
#define ET_DYN      3

#define PT_LOAD     0x00000001
#define PT_DYNAMIC  0x00000002
#define PT_INTERP   0x00000003
#define PT_PHDR     0x00000006

#define DT_NULL     0x00000000
#define DT_NEEDED   0x00000001
#define DT_RELA     0x00000007
#define DT_RELASZ   0x00000008
#define DT_RELAENT  0x00000009
#define DT_RELR     0x00000024
#define DT_RELRSZ   0x00000023
#define DT_RELRENT  0x00000025
#define DT_SYMTAB   0x00000006
#define DT_SYMENT   0x0000000b
#define DT_STRTAB   0x00000005
#define DT_PLTREL   0x00000014
#define DT_PLTRELSZ 0x00000002
#define DT_JMPREL   0x00000017
#define DT_FLAGS_1  0x6ffffffb

#define DF_1_PIE    0x08000000

#define ABI_SYSV     0x00
#define ARCH_X86_64  0x3e
#define ARCH_X86_32  0x03
#define ARCH_AARCH64 0xb7
#define ARCH_RISCV   0xf3
#define ARCH_LOONGARCH 0x102
#define BITS_LE      0x01
#define ELFCLASS32   0x01
#define ELFCLASS64   0x02
#define SHT_RELA     0x00000004
#define SHN_UNDEF    0x00000000
#define SHN_ABS      0x0000fff1
#define SHN_XINDEX 0x0000ffff
#define STB_WEAK     0x00000002
#define R_X86_64_NONE      0x00000000
#define R_AARCH64_NONE     0x00000000
#define R_RISCV_NONE       0x00000000
#define R_LARCH_NONE       0x00000000
#define R_X86_64_RELATIVE  0x00000008
#define R_AARCH64_RELATIVE 0x00000403
#define R_RISCV_RELATIVE   0x00000003
#define R_LARCH_RELATIVE   0x00000003
#define R_X86_64_GLOB_DAT  0x00000006
#define R_AARCH64_GLOB_DAT 0x00000401
#define R_X86_64_JUMP_SLOT 0x00000007
#define R_AARCH64_JUMP_SLOT 0x00000402
#define R_RISCV_JUMP_SLOT  0x00000005
#define R_LARCH_JUMP_SLOT  0x00000005
#define R_X86_64_64        0x00000001
#define R_RISCV_64         0x00000002
#define R_LARCH_64         0x00000002
#define R_AARCH64_ABS64    0x00000101

#define R_INTERNAL_RELR    0xfffffff0

/* Indices into identification array */
#define EI_CLASS    4
#define EI_DATA     5
#define EI_VERSION  6
#define EI_OSABI    7

struct elf32_hdr {
    uint8_t  ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t hdr_size;
    uint16_t phdr_size;
    uint16_t ph_num;
    uint16_t shdr_size;
    uint16_t sh_num;
    uint16_t shstrndx;
};

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

struct elf32_phdr {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
};

struct elf64_rela {
    uint64_t r_addr;
    uint32_t r_info;
    uint32_t r_symbol;
    uint64_t r_addend;
};

struct elf32_dyn {
    uint32_t d_tag;
    uint32_t d_un;
};

struct elf64_dyn {
    uint64_t d_tag;
    uint64_t d_un;
};

static bool elf32_validate(struct elf32_hdr *hdr) {
    if (strncmp((char *)hdr->ident, "\177ELF", 4)) {
        panic(true, "elf: Not a valid ELF file.");
    }

    if (hdr->ident[EI_DATA] != BITS_LE) {
        panic(true, "elf: Not a Little-endian ELF file.");
    }

    if (hdr->machine != ARCH_X86_32 || hdr->ident[EI_CLASS] != ELFCLASS32) {
        panic(true, "elf: Not an IA-32 ELF file.");
    }

    // The gABI naturally aligns every structure it defines within the file.
    if (hdr->phoff % 4 != 0 || hdr->phdr_size % 4 != 0
     || hdr->shoff % 4 != 0 || hdr->shdr_size % 4 != 0) {
        panic(true, "elf: Header table is not naturally aligned in the file");
    }

    return true;
}

static bool elf64_validate(struct elf64_hdr *hdr) {
    if (strncmp((char *)hdr->ident, "\177ELF", 4)) {
        panic(true, "elf: Not a valid ELF file.");
    }

    if (hdr->ident[EI_DATA] != BITS_LE) {
        panic(true, "elf: Not a Little-endian ELF file.");
    }

#if defined(__x86_64__) || defined(__i386__)
    if (hdr->machine != ARCH_X86_64 || hdr->ident[EI_CLASS] != ELFCLASS64) {
        panic(true, "elf: Not an x86-64 ELF file.");
    }
#elif defined(__aarch64__)
    if (hdr->machine != ARCH_AARCH64 || hdr->ident[EI_CLASS] != ELFCLASS64) {
        panic(true, "elf: Not an aarch64 ELF file.");
    }
#elif defined(__riscv)
    if (hdr->machine != ARCH_RISCV || hdr->ident[EI_CLASS] != ELFCLASS64) {
        panic(true, "elf: Not a riscv64 ELF file.");
    }
#elif defined(__loongarch64)
    if (hdr->machine != ARCH_LOONGARCH || hdr->ident[EI_CLASS] != ELFCLASS64) {
        panic(true, "elf: Not a loongarch64 ELF file.");
    }
#else
#error Unknown architecture
#endif

    // The gABI naturally aligns every structure it defines within the file.
    if (hdr->phoff % 8 != 0 || hdr->phdr_size % 8 != 0
     || hdr->shoff % 8 != 0 || hdr->shdr_size % 8 != 0) {
        panic(true, "elf: Header table is not naturally aligned in the file");
    }

    return true;
}

int elf_bits(uint8_t *elf, size_t file_size) {
    if (file_size < sizeof(struct elf64_hdr)) {
        return -1;
    }

    struct elf64_hdr *hdr = (void *)elf;

    if (strncmp((char *)hdr->ident, "\177ELF", 4)) {
        return -1;
    }

    int bits;
    if (hdr->ident[EI_CLASS] == ELFCLASS64) {
        bits = 64;
    } else if (hdr->ident[EI_CLASS] == ELFCLASS32) {
        bits = 32;
    } else {
        return -1;
    }

    switch (hdr->machine) {
        case ARCH_X86_64:
        case ARCH_AARCH64:
            return bits == 64 ? 64 : -1;
        case ARCH_RISCV:
        case ARCH_LOONGARCH:
            return bits;
        case ARCH_X86_32:
            return bits == 32 ? 32 : -1;
        default:
            return -1;
    }
}

// The gABI moves a section count or name string table index that reaches
// SHN_LORESERVE into section header 0, as its sh_size or sh_link.
static bool elf64_section_numbering(uint8_t *elf, size_t file_size, struct elf64_hdr *hdr,
        uint32_t *sh_num, uint32_t *shstrndx) {
    *sh_num = hdr->sh_num;
    *shstrndx = hdr->shstrndx;

    if (hdr->shoff == 0 || (hdr->sh_num != 0 && hdr->shstrndx != SHN_XINDEX)) {
        return true;
    }

    if (hdr->shdr_size < sizeof(struct elf64_shdr)
     || hdr->shoff > file_size || sizeof(struct elf64_shdr) > file_size - hdr->shoff) {
        return false;
    }

    struct elf64_shdr *shdr = (void *)elf + hdr->shoff;

    if (hdr->sh_num == 0) {
        if (shdr->sh_size > UINT32_MAX) {
            return false;
        }
        *sh_num = shdr->sh_size;
    }

    if (hdr->shstrndx == SHN_XINDEX) {
        *shstrndx = shdr->sh_link;
    }

    return true;
}

static bool elf32_section_numbering(uint8_t *elf, size_t file_size, struct elf32_hdr *hdr,
        uint32_t *sh_num, uint32_t *shstrndx) {
    *sh_num = hdr->sh_num;
    *shstrndx = hdr->shstrndx;

    if (hdr->shoff == 0 || (hdr->sh_num != 0 && hdr->shstrndx != SHN_XINDEX)) {
        return true;
    }

    if (hdr->shdr_size < sizeof(struct elf32_shdr)
     || hdr->shoff > file_size || sizeof(struct elf32_shdr) > file_size - hdr->shoff) {
        return false;
    }

    struct elf32_shdr *shdr = (void *)elf + hdr->shoff;

    if (hdr->sh_num == 0) {
        *sh_num = shdr->sh_size;
    }

    if (hdr->shstrndx == SHN_XINDEX) {
        *shstrndx = shdr->sh_link;
    }

    return true;
}

struct elf_section_hdr_info elf64_section_hdr_info(uint8_t *elf, size_t file_size) {
    struct elf_section_hdr_info info = {0};

    struct elf64_hdr *hdr = (void *)elf;

    elf64_validate(hdr);

    uint32_t sh_num, shstrndx;
    if (!elf64_section_numbering(elf, file_size, hdr, &sh_num, &shstrndx)) {
        return info;
    }

    if (CHECKED_ADD((uint64_t)sh_num * hdr->shdr_size,
            hdr->shoff, return info) > file_size) {
        return info;
    }

    info.num = sh_num;
    info.section_entry_size = hdr->shdr_size;
    info.str_section_idx = shstrndx;
    info.section_offset = hdr->shoff;

    return info;
}

struct elf_section_hdr_info elf32_section_hdr_info(uint8_t *elf, size_t file_size) {
    struct elf_section_hdr_info info = {0};

    struct elf32_hdr *hdr = (void *)elf;

    elf32_validate(hdr);

    uint32_t sh_num, shstrndx;
    if (!elf32_section_numbering(elf, file_size, hdr, &sh_num, &shstrndx)) {
        return info;
    }

    if (CHECKED_ADD((uint64_t)sh_num * hdr->shdr_size,
            hdr->shoff, return info) > file_size) {
        return info;
    }

    info.num = sh_num;
    info.section_entry_size = hdr->shdr_size;
    info.str_section_idx = shstrndx;
    info.section_offset = hdr->shoff;

    return info;
}

static bool elf64_is_relocatable(uint8_t *elf, struct elf64_hdr *hdr) {
    if (hdr->phdr_size < sizeof(struct elf64_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf64_phdr)");
    }

    if (hdr->type != ET_DYN) {
        return false;
    }

    // Find PT_DYNAMIC segment
    for (size_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_DYNAMIC) {
            continue;
        }

        if (phdr->p_filesz == 0) {
            panic(true, "elf: ELF file type is ET_DYN, but PT_DYNAMIC segment has 0 size");
        }

        return true;
    }

    panic(true, "elf: ELF file type is ET_DYN, but PT_DYNAMIC segment missing");
}

// Translate a virtual address to a file offset using the phdr table.
// Returns false if the vaddr is not found in any PT_LOAD segment or the
// translated offset exceeds file bounds.
static bool elf64_translate_vaddr(uint8_t *elf, size_t file_size,
        struct elf64_hdr *hdr, uint64_t *offset, uint64_t size_hint,
        uint64_t *out_seg_size) {
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        uint64_t seg_end = CHECKED_ADD(phdr->p_vaddr, phdr->p_filesz, continue);

        if (phdr->p_vaddr <= *offset && seg_end > *offset) {
            // Bound the whole containing segment within the file.
            if (CHECKED_ADD(phdr->p_offset, phdr->p_filesz, return false) > file_size) {
                return false;
            }

            if (out_seg_size != NULL) {
                *out_seg_size = phdr->p_filesz - (*offset - phdr->p_vaddr);
            }
            *offset -= phdr->p_vaddr;
            *offset += phdr->p_offset;

            // Validate translated offset + size_hint is within file
            if (CHECKED_ADD(*offset, size_hint, return false) > file_size) {
                return false;
            }
            return true;
        }
    }
    return false;
}

static void elf64_add_relocation_count(size_t *count, uint64_t add) {
    if (add > SIZE_MAX - *count) {
        panic(true, "elf: relocation count overflow");
    }

    *count += (size_t)add;
}

// The relocation array and the symbol tables it resolves against depend only
// on the file, so they are built once and applied to each segment in turn.
struct elf64_reloc_state {
    struct elf64_rela **relocs;
    size_t relocs_i;
    // RELR encodes addresses only, so an entry is synthesised per relocation.
    struct elf64_rela *relr_pool;
    size_t relr_count;
    uint64_t symtab_offset;
    uint64_t symtab_ent;
    uint64_t symtab_size;
    uint64_t strtab_offset;
    uint64_t strtab_size;
};

static bool elf64_prepare_relocations(uint8_t *elf, size_t file_size, struct elf64_hdr *hdr, struct elf64_reloc_state *st) {
    if (hdr->phdr_size < sizeof(struct elf64_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf64_phdr)");
    }

    uint64_t symtab_offset = 0;
    uint64_t symtab_ent = 0;
    uint64_t symtab_size = 0;  // Size of symbol table (if known)
    uint64_t strtab_offset = 0;
    uint64_t strtab_size = 0;  // Size of string table (if known)

    uint64_t dt_pltrel = 0;
    uint64_t dt_pltrelsz = 0;
    uint64_t dt_jmprel = 0;

    uint64_t relr_offset = 0;
    uint64_t relr_size = 0;
    uint64_t relr_ent = 0;

    uint64_t rela_offset = 0;
    uint64_t rela_size = 0;
    uint64_t rela_ent = 0;

    // Validate phdr table is within file bounds
    if (CHECKED_ADD(hdr->phoff, CHECKED_MUL((uint64_t)hdr->ph_num, (uint64_t)hdr->phdr_size,
            return false), return false) > file_size) {
        return false;
    }

    // Find DYN segment
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_DYNAMIC)
            continue;

        // Validate PT_DYNAMIC segment is within file bounds
        if (CHECKED_ADD(phdr->p_offset, phdr->p_filesz, return false) > file_size) {
            return false;
        }

        // The gABI naturally aligns every structure it defines within the file.
        if (phdr->p_offset % 8 != 0) {
            return false;
        }

        for (uint64_t j = 0; j < phdr->p_filesz / sizeof(struct elf64_dyn); j++) {
            struct elf64_dyn *dyn = (void *)elf + (phdr->p_offset + j * sizeof(struct elf64_dyn));

            switch (dyn->d_tag) {
                case DT_RELA:
                    rela_offset = dyn->d_un;
                    break;
                case DT_RELAENT:
                    rela_ent = dyn->d_un;
                    break;
                case DT_RELASZ:
                    rela_size = dyn->d_un;
                    break;
                case DT_RELR:
                    relr_offset = dyn->d_un;
                    break;
                case DT_RELRENT:
                    relr_ent = dyn->d_un;
                    break;
                case DT_RELRSZ:
                    relr_size = dyn->d_un;
                    break;
                case DT_SYMTAB:
                    symtab_offset = dyn->d_un;
                    break;
                case DT_STRTAB:
                    strtab_offset = dyn->d_un;
                    break;
                case DT_SYMENT:
                    symtab_ent = dyn->d_un;
                    if (symtab_ent < sizeof(struct elf64_sym)) {
                        panic(true, "elf: symtab_ent < sizeof(struct elf64_sym)");
                    }
                    break;
                case DT_PLTREL:
                    dt_pltrel = dyn->d_un;
                    break;
                case DT_PLTRELSZ:
                    dt_pltrelsz = dyn->d_un;
                    break;
                case DT_JMPREL:
                    dt_jmprel = dyn->d_un;
                    break;
                case DT_NEEDED:
                    panic(true, "elf: ELF file attempts to load a dynamically linked library");
                case DT_NULL:
                    goto end_of_pt_segment;
            }
        }

        break;
    }
end_of_pt_segment:

    // The stride feeds the DT_RELA walk, which dereferences a full struct
    // elf64_rela at every step.
    if (rela_ent != 0 && rela_ent < sizeof(struct elf64_rela)) {
        panic(true, "elf: rela_ent < sizeof(struct elf64_rela)");
    }

    if (rela_offset != 0) {
        if (!elf64_translate_vaddr(elf, file_size, hdr, &rela_offset, rela_size, NULL)) {
            panic(true, "elf: RELA vaddr translation failed or out of bounds");
        }
    } else if (rela_size != 0) {
        panic(true, "elf: DT_RELASZ without DT_RELA");
    }

    if (relr_offset != 0) {
        if (!elf64_translate_vaddr(elf, file_size, hdr, &relr_offset, relr_size, NULL)) {
            panic(true, "elf: RELR vaddr translation failed or out of bounds");
        }
    } else if (relr_size != 0) {
        panic(true, "elf: DT_RELRSZ without DT_RELR");
    }

    if (symtab_offset != 0) {
        if (!elf64_translate_vaddr(elf, file_size, hdr, &symtab_offset, 0, &symtab_size)) {
            panic(true, "elf: SYMTAB vaddr translation failed or out of bounds");
        }
    }

    if (strtab_offset != 0) {
        if (!elf64_translate_vaddr(elf, file_size, hdr, &strtab_offset, 0, &strtab_size)) {
            panic(true, "elf: STRTAB vaddr translation failed or out of bounds");
        }
    }

    if (dt_jmprel != 0) {
        if (!elf64_translate_vaddr(elf, file_size, hdr, &dt_jmprel, dt_pltrelsz, NULL)) {
            panic(true, "elf: JMPREL vaddr translation failed or out of bounds");
        }
    } else if (dt_pltrelsz != 0) {
        panic(true, "elf: DT_PLTRELSZ without DT_JMPREL");
    }

    // Both the table and, where the file supplies it, the stride the walk
    // steps by.
    if (rela_offset % 8 != 0 || rela_ent % 8 != 0
     || relr_offset % 8 != 0
     || symtab_offset % 8 != 0 || symtab_ent % 8 != 0
     || dt_jmprel % 8 != 0) {
        panic(true, "elf: Dynamic table is not naturally aligned in the file");
    }

    size_t relocs_i = 0;
    if (relr_size != 0) {
        if (relr_ent != 8) {
            panic(true, "elf: relr_ent != 8");
        }
        for (size_t i = 0; i < relr_size / relr_ent; i++) {
            uint64_t entry = *((uint64_t *)(elf + relr_offset + i * relr_ent));

            if ((entry & 1) == 0) {
                elf64_add_relocation_count(&relocs_i, 1);
            } else {
                elf64_add_relocation_count(&relocs_i, __builtin_popcountll(entry) - 1);
            }
        }
    }
    size_t relr_count = relocs_i;
    if (rela_size != 0) {
        if (rela_ent == 0) {
            panic(true, "elf: rela_size != 0 but rela_ent == 0");
        }
        if (rela_size % rela_ent != 0) {
            panic(true, "elf: rela_size not a multiple of rela_ent");
        }
        elf64_add_relocation_count(&relocs_i, rela_size / rela_ent);
    }
    // DT_RELAENT need only accompany DT_RELA, and DT_PLTREL already gives the
    // entry type, whose size is fixed.
    size_t jmprel_start = relocs_i;
    if (dt_pltrelsz != 0) {
        if (dt_pltrel != DT_RELA) {
            panic(true, "elf: dt_pltrel != DT_RELA");
        }
        if (dt_pltrelsz % sizeof(struct elf64_rela) != 0) {
            panic(true, "elf: dt_pltrelsz not a multiple of sizeof(struct elf64_rela)");
        }
        elf64_add_relocation_count(&relocs_i, dt_pltrelsz / sizeof(struct elf64_rela));
    }
    struct elf64_rela **relocs = ext_mem_alloc_counted(relocs_i, sizeof(struct elf64_rela *));

    struct elf64_rela *relr_pool = NULL;
    if (relr_size != 0) {
        size_t relr_i;
        if (relr_count != 0) {
            relr_pool = ext_mem_alloc_counted(relr_count, sizeof(struct elf64_rela));
        }
        for (relr_i = 0; relr_i < relr_count; relr_i++) {
            relocs[relr_i] = &relr_pool[relr_i];
            relocs[relr_i]->r_info = R_INTERNAL_RELR;
        }

        // This logic is partially lifted from https://maskray.me/blog/2021-10-31-relative-relocations-and-relr
        uint64_t where = 0;
        relr_i = 0;
        for (size_t i = 0; i < relr_size / relr_ent; i++) {
            uint64_t entry = *((uint64_t *)(elf + relr_offset + i * relr_ent));

            if ((entry & 1) == 0) {
                where = entry;
                relocs[relr_i++]->r_addr = where;
                where += 8;
            } else {
                for (size_t j = 0; (entry >>= 1) != 0; j++) {
                    if ((entry & 1) != 0) {
                        relocs[relr_i++]->r_addr = where + j * 8;
                    }
                }
                where += 63 * 8;
            }
        }
    }

    if (rela_size != 0) {
        for (uint64_t i = relr_count, offset = 0; offset < rela_size; offset += rela_ent) {
            relocs[i++] = (void *)elf + (rela_offset + offset);
        }
    }

    if (dt_pltrelsz != 0) {
        for (uint64_t i = jmprel_start, offset = 0; offset < dt_pltrelsz; offset += sizeof(struct elf64_rela)) {
            relocs[i++] = (void *)elf + (dt_jmprel + offset);
        }
    }


    st->relocs = relocs;
    st->relocs_i = relocs_i;
    st->relr_pool = relr_pool;
    st->relr_count = relr_count;
    st->symtab_offset = symtab_offset;
    st->symtab_ent = symtab_ent;
    st->symtab_size = symtab_size;
    st->strtab_offset = strtab_offset;
    st->strtab_size = strtab_size;

    return true;
}

static void elf64_free_relocations(struct elf64_reloc_state *st) {
    pmm_free(st->relr_pool, st->relr_count * sizeof(struct elf64_rela));
    pmm_free(st->relocs, st->relocs_i * sizeof(struct elf64_rela *));
}

// r_offset is the executable's to choose and real toolchains emit misaligned
// DT_RELR targets, so these go a byte at a time: riscv64 without Zicclsm and
// loongarch64 without UAL may trap a wide unaligned access, and neither a
// packed type nor memcpy stops one being emitted on both.
static uint64_t reloc_load(const void *p) {
    const volatile uint8_t *s = p;
    uint64_t v = 0;

    for (size_t i = 0; i < sizeof(v); i++) {
        v |= (uint64_t)s[i] << (i * 8);
    }

    return v;
}

static void reloc_store(void *p, uint64_t v) {
    volatile uint8_t *d = p;

    for (size_t i = 0; i < sizeof(v); i++) {
        d[i] = (uint8_t)(v >> (i * 8));
    }
}

static bool elf64_apply_relocations(const struct elf64_reloc_state *st, uint8_t *elf, void *buffer, uint64_t vaddr, size_t size, uint64_t slide) {
    struct elf64_rela **relocs = st->relocs;
    size_t relocs_i = st->relocs_i;
    uint64_t symtab_offset = st->symtab_offset;
    uint64_t symtab_ent = st->symtab_ent;
    uint64_t symtab_size = st->symtab_size;
    uint64_t strtab_offset = st->strtab_offset;
    uint64_t strtab_size = st->strtab_size;

    for (size_t i = 0; i < relocs_i; i++) {
        struct elf64_rela *relocation = relocs[i];

        // Relocation is before buffer
        if (relocation->r_addr < vaddr)
            continue;

        // Relocation is after buffer
        if (size < 8 || relocation->r_addr > vaddr + size - 8)
            continue;

        // It's inside it, calculate where it is
        void *ptr = buffer + (relocation->r_addr - vaddr);

        switch (relocation->r_info) {
#if defined(__x86_64__) || defined(__i386__)
            case R_X86_64_NONE:
#elif defined(__aarch64__)
            case R_AARCH64_NONE:
#elif defined(__riscv)
            case R_RISCV_NONE:
#elif defined(__loongarch64)
            case R_LARCH_NONE:
#endif
            {
                break;
            }
#if defined(__x86_64__) || defined(__i386__)
            case R_X86_64_RELATIVE:
#elif defined(__aarch64__)
            case R_AARCH64_RELATIVE:
#elif defined(__riscv)
            case R_RISCV_RELATIVE:
#elif defined(__loongarch64)
            case R_LARCH_RELATIVE:
#endif
            {
                reloc_store(ptr, slide + relocation->r_addend);
                break;
            }
            case R_INTERNAL_RELR:
            {
                reloc_store(ptr, reloc_load(ptr) + slide);
                break;
            }
#if defined(__x86_64__) || defined(__i386__)
            case R_X86_64_GLOB_DAT:
            case R_X86_64_JUMP_SLOT:
#elif defined(__aarch64__)
            case R_AARCH64_GLOB_DAT:
            case R_AARCH64_JUMP_SLOT:
#elif defined(__riscv)
            case R_RISCV_JUMP_SLOT:
#elif defined(__loongarch64)
            case R_LARCH_JUMP_SLOT:
#endif
            {
                if (symtab_offset == 0 || symtab_ent == 0) {
                    panic(true, "elf: Relocation requires symbol table but none present");
                }
                if (symtab_size == 0) {
                    panic(true, "elf: Symtab vaddr translation failed");
                }
                // Validate symbol index is within bounds
                uint64_t sym_offset = CHECKED_MUL(symtab_ent, (uint64_t)relocation->r_symbol,
                    panic(true, "elf: Symbol offset overflow"));
                if (symtab_size < sizeof(struct elf64_sym)
                 || sym_offset > symtab_size - sizeof(struct elf64_sym)) {
                    panic(true, "elf: Symbol index %u out of bounds", relocation->r_symbol);
                }
                struct elf64_sym *s = (void *)elf + symtab_offset + sym_offset;
                if (s->st_shndx == SHN_UNDEF) {
                    if ((s->st_info >> 4) == STB_WEAK) {
#if defined(__aarch64__)
                        reloc_store(ptr, relocation->r_addend);
#else
                        reloc_store(ptr, 0);
#endif
                        break;
                    }
                    if (strtab_size == 0) {
                        panic(true, "elf: Strtab vaddr translation failed");
                    }
                    // Validate string table access
                    if (s->st_name >= strtab_size) {
                        panic(true, "elf: Symbol name offset out of bounds");
                    }
                    const char *name = (const char *)elf + strtab_offset + s->st_name;
                    size_t name_length = strnlen(name, strtab_size - s->st_name);
                    panic(true, "elf: Unresolved symbol \"%S\"", name, name_length);
                }
                uint64_t value = s->st_value;
                if (s->st_shndx != SHN_ABS) {
                    value += slide;
                }
#if defined(__aarch64__)
                value += relocation->r_addend;
#endif
                reloc_store(ptr, value);
                break;
            }
#if defined(__x86_64__) || defined(__i386__)
            case R_X86_64_64:
#elif defined(__aarch64__)
            case R_AARCH64_ABS64:
#elif defined(__riscv)
            case R_RISCV_64:
#elif defined(__loongarch64)
            case R_LARCH_64:
#endif
            {
                if (symtab_offset == 0 || symtab_ent == 0) {
                    panic(true, "elf: Relocation requires symbol table but none present");
                }
                if (symtab_size == 0) {
                    panic(true, "elf: Symtab vaddr translation failed");
                }
                // Validate symbol index is within bounds
                uint64_t sym_offset = CHECKED_MUL(symtab_ent, (uint64_t)relocation->r_symbol,
                    panic(true, "elf: Symbol offset overflow"));
                if (symtab_size < sizeof(struct elf64_sym)
                 || sym_offset > symtab_size - sizeof(struct elf64_sym)) {
                    panic(true, "elf: Symbol index %u out of bounds", relocation->r_symbol);
                }
                struct elf64_sym *s = (void *)elf + symtab_offset + sym_offset;
                if (s->st_shndx == SHN_UNDEF) {
                    if ((s->st_info >> 4) == STB_WEAK) {
                        reloc_store(ptr, relocation->r_addend);
                        break;
                    }
                    if (strtab_size == 0) {
                        panic(true, "elf: Strtab vaddr translation failed");
                    }
                    // Validate string table access
                    if (s->st_name >= strtab_size) {
                        panic(true, "elf: Symbol name offset out of bounds");
                    }
                    const char *name = (const char *)elf + strtab_offset + s->st_name;
                    size_t name_length = strnlen(name, strtab_size - s->st_name);
                    panic(true, "elf: Unresolved symbol \"%S\"", name, name_length);
                }
                uint64_t value = s->st_value;
                if (s->st_shndx != SHN_ABS) {
                    value += slide;
                }
                reloc_store(ptr, value + relocation->r_addend);
                break;
            }
            default: {
                panic(true, "elf: Unknown relocation type: %x", relocation->r_info);
            }
        }
    }


    return true;
}

bool elf64_load_section(uint8_t *elf, size_t file_size, void *buffer, const char *name, size_t limit, uint64_t slide) {
    struct elf64_hdr *hdr = (void *)elf;

    elf64_validate(hdr);

    uint32_t sh_num, shstrndx;
    if (!elf64_section_numbering(elf, file_size, hdr, &sh_num, &shstrndx) || sh_num == 0) {
        return false;
    }

    if (hdr->shdr_size < sizeof(struct elf64_shdr)) {
        panic(true, "elf: shdr_size < sizeof(struct elf64_shdr)");
    }

    if (shstrndx == SHN_UNDEF || shstrndx >= sh_num) {
        return false;
    }

    // Validate section header table is within file bounds
    uint64_t shdr_table_end = CHECKED_ADD(hdr->shoff,
        CHECKED_MUL((uint64_t)sh_num, (uint64_t)hdr->shdr_size, return false),
        return false);
    if (shdr_table_end > file_size) {
        return false;
    }

    struct elf64_shdr *shstrtab = (void *)elf + (hdr->shoff + (uint64_t)shstrndx * hdr->shdr_size);

    // Validate shstrtab offset and size are within file bounds
    if (shstrtab->sh_offset >= file_size || shstrtab->sh_size > file_size - shstrtab->sh_offset) {
        return false;
    }

    char *names = (void *)elf + shstrtab->sh_offset;

    for (uint64_t i = 0; i < sh_num; i++) {
        struct elf64_shdr *section = (void *)elf + (hdr->shoff + i * hdr->shdr_size);

        // Validate sh_name is within the string table
        if (section->sh_name >= shstrtab->sh_size) {
            continue;
        }

        // Ensure the string is NUL-terminated within the string table
        if (!memchr(&names[section->sh_name], '\0', shstrtab->sh_size - section->sh_name)) {
            continue;
        }

        if (strcmp(&names[section->sh_name], name) == 0) {
            // Validate section data is within file bounds
            if (section->sh_offset >= file_size || section->sh_size > file_size - section->sh_offset) {
                return false;
            }

            if (limit == 0) {
                *(void **)buffer = ext_mem_alloc(section->sh_size);
                buffer = *(void **)buffer;
                limit = section->sh_size;
            }
            if (section->sh_size > limit) {
                return false;
            }
            memcpy(buffer, elf + section->sh_offset, section->sh_size);
            struct elf64_reloc_state st;
            if (!elf64_prepare_relocations(elf, file_size, hdr, &st)) {
                return false;
            }

            bool ok = elf64_apply_relocations(&st, elf, buffer, section->sh_addr, section->sh_size, slide);
            elf64_free_relocations(&st);
            return ok;
        }
    }

    return false;
}

static uint64_t elf64_max_align(uint8_t *elf) {
    uint64_t ret = 0;
    size_t loadable = 0;

    struct elf64_hdr *hdr = (void *)elf;

    if (hdr->phdr_size < sizeof(struct elf64_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf64_phdr)");
    }

    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }

        if (phdr->p_align > 1 && (phdr->p_align & (phdr->p_align - 1)) != 0) {
            panic(true, "elf: p_align is not a power of 2");
        }

#if defined(__i386__)
        // The allocator takes the alignment as a size_t, so a wider value
        // truncates to zero and every base it computes comes out zero.
        if (phdr->p_align > SIZE_MAX) {
            panic(true, "elf: p_align is too large for a 32-bit port");
        }
#endif

        loadable++;

        if (phdr->p_align > ret) {
            ret = phdr->p_align;
        }
    }

    if (loadable == 0) {
        panic(true, "elf: Executable has no loadable segments");
    }

    // The gABI permits a p_align of 0 or 1, meaning no alignment required, but
    // this is also the allocation and KASLR slide granularity and the pagemap
    // is built by the page.
    if (ret < 4096) {
        ret = 4096;
    }

    return ret;
}

static void elf64_get_ranges(uint8_t *elf, uint64_t slide, struct mem_range **_ranges, uint64_t *_ranges_count) {
    struct elf64_hdr *hdr = (void *)elf;

    uint64_t ranges_count = 0;

    if (hdr->phdr_size < sizeof(struct elf64_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf64_phdr)");
    }

    bool is_reloc = elf64_is_relocatable(elf, hdr);

    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }

        if (phdr->p_vaddr < FIXED_HIGHER_HALF_OFFSET_64) {
            if (!is_reloc) {
                continue;
            }
        }

        ranges_count++;
    }

    if (ranges_count == 0) {
        panic(true, "elf: No higher half PHDRs exist");
    }

    struct mem_range *ranges = ext_mem_alloc_counted(ranges_count, sizeof(struct mem_range));

    size_t r = 0;
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }

        if (phdr->p_vaddr < FIXED_HIGHER_HALF_OFFSET_64) {
            if (!is_reloc) {
                continue;
            }
        }

        uint64_t load_addr = phdr->p_vaddr + slide;
        uint64_t this_top = CHECKED_ADD(load_addr, phdr->p_memsz,
            panic(true, "elf: p_vaddr + p_memsz overflow in PHDR %u", i));

        // p_align is an alignment, not an extent; the gABI loads by the page.
        uint64_t base = ALIGN_DOWN(load_addr, 4096);
        uint64_t top = ALIGN_UP(this_top, 4096, panic(true, "elf: Alignment overflow"));

        ranges[r].base = base;
        ranges[r].length = top - base;

        if (phdr->p_flags & ELF_PF_X) {
            ranges[r].permissions |= MEM_RANGE_X;
        }

        if (phdr->p_flags & ELF_PF_W) {
            ranges[r].permissions |= MEM_RANGE_W;
        }

        if (phdr->p_flags & ELF_PF_R) {
            ranges[r].permissions |= MEM_RANGE_R;
        }

        r++;
    }

    *_ranges_count = ranges_count;
    *_ranges = ranges;
}

bool elf64_load(uint8_t *elf, size_t file_size, uint64_t *entry_point, uint64_t *_slide, uint32_t alloc_type, bool kaslr, struct mem_range **ranges, uint64_t *ranges_count, uint64_t *physical_base, uint64_t *virtual_base, uint64_t *_image_size, uint64_t *_image_size_before_bss, bool *is_reloc) {
    struct elf64_hdr *hdr = (void *)elf;

    elf64_validate(hdr);

    if (hdr->type != ET_EXEC && hdr->type != ET_DYN) {
        panic(true, "elf: ELF file not of type ET_EXEC nor ET_DYN");
    }

    if (hdr->phdr_size < sizeof(struct elf64_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf64_phdr)");
    }

    uint64_t phdr_table_end = CHECKED_ADD(
        CHECKED_MUL((uint64_t)hdr->ph_num, (uint64_t)hdr->phdr_size,
            panic(true, "elf: Program header table size overflow")),
        hdr->phoff,
        panic(true, "elf: Program header table size overflow"));

    if (phdr_table_end > file_size) {
        panic(true, "elf: Program header table extends beyond file bounds");
    }

    if (is_reloc) {
        *is_reloc = false;
    }
    if (elf64_is_relocatable(elf, hdr)) {
        if (is_reloc) {
            *is_reloc = true;
        }
    }

    uint64_t slide = 0;
    size_t try_count = 0;
    size_t max_simulated_tries = 0x10000;

    uint64_t entry = hdr->entry;

    uint64_t max_align = elf64_max_align(elf);

    uint64_t image_size = 0;

    bool lower_to_higher = false;
    bool higher_half = false;

    uint64_t min_vaddr = (uint64_t)-1;
    uint64_t max_vaddr = 0;
    uint64_t prev_top = 0;
    uint64_t prev_rounded_top = 0;
    uint32_t prev_flags = 0;
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }

        if (phdr->p_vaddr < FIXED_HIGHER_HALF_OFFSET_64) {
            if (!is_reloc || !*is_reloc) {
                panic(true, "elf: Lower half PHDRs are not allowed");
            }
            if (higher_half) {
                panic(true, "elf: Mix of lower and higher half PHDRs in relocatable kernel");
            }
            lower_to_higher = true;
        } else {
            if (lower_to_higher) {
                panic(true, "elf: Mix of lower and higher half PHDRs in relocatable kernel");
            }
            higher_half = true;
        }

        uint64_t phdr_end = CHECKED_ADD(phdr->p_vaddr, phdr->p_memsz,
            panic(true, "elf: p_vaddr + p_memsz overflow in PHDR %u", i));

        // The gABI has loadable segments in ascending p_vaddr order, so one
        // starting below the previous top overlaps it or the table is misordered.
        // Nesting cannot hide from this: it would already have failed the pair
        // before, so comparing against the previous segment alone suffices.
        if (phdr->p_vaddr < prev_top) {
            panic(true, "elf: Attempted to load ELF file with overlapping or out of order PHDRs (%u)", i);
        }

        uint64_t rounded_base = ALIGN_DOWN(phdr->p_vaddr, 4096);

        if (ranges != NULL
         && rounded_base < prev_rounded_top
         && (phdr->p_flags & 0b111) != prev_flags) {
            panic(true, "elf: Attempted to load ELF file with PHDRs with different permissions sharing the same memory page.");
        }

        prev_top = phdr_end;
        prev_rounded_top = ALIGN_UP(phdr_end, 4096, panic(true, "elf: PHDR alignment overflow"));
        prev_flags = phdr->p_flags & 0b111;

        if (phdr->p_vaddr < min_vaddr) {
            min_vaddr = phdr->p_vaddr;
        }

        if (phdr_end > max_vaddr) {
            max_vaddr = phdr_end;
        }
    }

    if (min_vaddr == (uint64_t)-1) {
        panic(true, "elf: No usable PHDRs exist");
    }

    // Precedes the slide, which is derived from min_vaddr and must agree.
    min_vaddr = ALIGN_DOWN(min_vaddr, 4096);

    // Only a slide by a multiple of max_align keeps every segment as aligned
    // as it asks to be, in physical memory as well.
    uint64_t misalignment = min_vaddr % max_align;
    uint64_t higher_half_slide = FIXED_HIGHER_HALF_OFFSET_64 - (min_vaddr - misalignment);

    if (lower_to_higher) {
        slide = higher_half_slide;
    }

    image_size = max_vaddr - min_vaddr;

    uint64_t alloc_size = CHECKED_ADD(
        image_size, misalignment, panic(true, "elf: Image size overflow")
    );
    void *alloc = ext_mem_alloc_type_aligned(alloc_size, alloc_type, max_align);
    *physical_base = (uintptr_t)alloc + misalignment;
    *virtual_base = min_vaddr;

    if (_image_size) {
        *_image_size = image_size;
    }

again:
    if (is_reloc && *is_reloc && kaslr) {
        slide = (safe_rand32() & ~(max_align - 1)) + (lower_to_higher ? higher_half_slide : 0);

        if (*virtual_base + slide + image_size < 0xffffffff80000000 /* this comparison relies on overflow */) {
            if (++try_count == max_simulated_tries) {
                panic(true, "elf: Image wants to load too high");
            }
            goto again;
        }
    }

    uint64_t bss_size = 0;

    struct elf64_reloc_state reloc_state;
    if (!elf64_prepare_relocations(elf, file_size, hdr, &reloc_state)) {
        panic(true, "elf: Failed to apply relocations");
    }

    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }

        // Sanity checks
        if (phdr->p_filesz > phdr->p_memsz) {
            panic(true, "elf: p_filesz > p_memsz");
        }

        // Validate p_offset + p_filesz doesn't overflow or exceed file size
        uint64_t offset_end = CHECKED_ADD(phdr->p_offset, phdr->p_filesz,
            panic(true, "elf: p_offset + p_filesz overflow"));
        if (offset_end > file_size) {
            panic(true, "elf: p_offset + p_filesz exceeds file size");
        }

        uint64_t load_addr = *physical_base + (phdr->p_vaddr - *virtual_base);

        (void)CHECKED_ADD(
            load_addr, phdr->p_memsz, panic(true, "elf: load_addr + p_memsz overflow")
        );

        memcpy((void *)(uintptr_t)load_addr, elf + (phdr->p_offset), phdr->p_filesz);

        if (phdr->p_vaddr + phdr->p_memsz == max_vaddr) {
            bss_size = phdr->p_memsz - phdr->p_filesz;
        }

        if (!elf64_apply_relocations(&reloc_state, elf, (void *)(uintptr_t)load_addr, phdr->p_vaddr, phdr->p_memsz, slide)) {
            panic(true, "elf: Failed to apply relocations");
        }

#if !defined(__i386__) && !defined(__x86_64__)
        uint64_t align = phdr->p_align <= 1 ? 1 : phdr->p_align;
        sync_icache_range(load_addr & ~(align - 1), load_addr + phdr->p_memsz);
#endif
    }

    elf64_free_relocations(&reloc_state);

    if (_image_size_before_bss != NULL) {
        *_image_size_before_bss = image_size - bss_size;
    }

    *virtual_base += slide;
    *entry_point = entry + slide;
    if (_slide) {
        *_slide = slide;
    }

    if (ranges_count != NULL && ranges != NULL) {
        elf64_get_ranges(elf, slide, ranges, ranges_count);
    }

    return true;
}

static void sift_down(struct elsewhere_range *ranges, size_t root, size_t count) {
    for (;;) {
        size_t child = root * 2 + 1;
        if (child >= count) {
            return;
        }
        if (child + 1 < count && ranges[child + 1].target > ranges[child].target) {
            child++;
        }
        if (ranges[root].target >= ranges[child].target) {
            return;
        }
        struct elsewhere_range tmp = ranges[root];
        ranges[root] = ranges[child];
        ranges[child] = tmp;
        root = child;
    }
}

// Heapsort, as a file can hold 65535 segments.
static void sort_ranges(struct elsewhere_range *ranges, size_t count) {
    for (size_t i = count / 2; i-- > 0; ) {
        sift_down(ranges, i, count);
    }
    for (size_t end = count; end-- > 1; ) {
        struct elsewhere_range tmp = ranges[0];
        ranges[0] = ranges[end];
        ranges[end] = tmp;
        sift_down(ranges, 0, end);
    }
}

bool elf32_load_elsewhere(uint8_t *elf, size_t file_size, uint64_t max_image_size,
                          uint64_t *entry_point, struct elsewhere_range **ranges,
                          uint64_t *ranges_count) {
    struct elf32_hdr *hdr = (void *)elf;

    elf32_validate(hdr);

    if (hdr->type != ET_EXEC && hdr->type != ET_DYN) {
        panic(true, "elf: ELF file not of type ET_EXEC nor ET_DYN");
    }

    *entry_point = hdr->entry;
    bool entry_adjusted = false;

    if (hdr->phdr_size < sizeof(struct elf32_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf32_phdr)");
    }

    uint64_t phdr_table_size32 = (uint64_t)hdr->ph_num * hdr->phdr_size;
    if (hdr->phoff > file_size || phdr_table_size32 > file_size - hdr->phoff) {
        panic(true, "elf: Program header table extends beyond file bounds");
    }

    uint64_t min_paddr = (uint64_t)-1;
    uint64_t max_paddr = 0;
    size_t num_loadable = 0;
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf32_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0)
            continue;

        num_loadable++;

        if (phdr->p_paddr < min_paddr) {
            min_paddr = phdr->p_paddr;
        }

        uint64_t top = CHECKED_ADD((uint64_t)phdr->p_paddr, phdr->p_memsz,
            panic(true, "elf: p_paddr + p_memsz overflow"));
        if (top > max_paddr) {
            max_paddr = top;
        }
    }
    if (num_loadable == 0) {
        panic(true, "elf: No loadable segments");
    }
    uint64_t image_size_64 = max_paddr - min_paddr;
    // ext_mem_alloc() panics unrecoverably and the extent comes from the file,
    // so the caller's ceiling applies before any buffer is taken.
    if (image_size_64 > max_image_size) {
        panic(true, "elf: Image extent exceeds the load limit");
    }
    if (image_size_64 > SIZE_MAX) {
        panic(true, "elf: Image size exceeds address space");
    }

    *ranges = ext_mem_alloc_counted(num_loadable, sizeof(struct elsewhere_range));
    *ranges_count = num_loadable;

    size_t loadable_idx = 0;
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf32_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0)
            continue;

        // Sanity checks
        if (phdr->p_filesz > phdr->p_memsz) {
            panic(true, "elf: p_filesz > p_memsz");
        }
        uint64_t offset_end = CHECKED_ADD((uint64_t)phdr->p_offset, phdr->p_filesz,
            panic(true, "elf: p_offset + p_filesz overflow"));
        if (offset_end > file_size) {
            panic(true, "elf: p_offset + p_filesz exceeds file size");
        }

        (*ranges)[loadable_idx].elsewhere = i;
        (*ranges)[loadable_idx].target = phdr->p_paddr;
        (*ranges)[loadable_idx].length = phdr->p_memsz;
        loadable_idx++;

        if (!entry_adjusted
         && *entry_point >= phdr->p_vaddr
         && *entry_point < CHECKED_ADD(phdr->p_vaddr, phdr->p_memsz, continue)) {
            *entry_point -= phdr->p_vaddr;
            *entry_point += phdr->p_paddr;
            entry_adjusted = true;
        }
    }

    sort_ranges(*ranges, num_loadable);

    for (size_t i = 1; i < num_loadable; i++) {
        if ((*ranges)[i].target < (*ranges)[i - 1].target + (*ranges)[i - 1].length) {
            panic(true, "elf: Overlapping loadable segments");
        }
    }

    return true;
}

bool elf64_load_elsewhere(uint8_t *elf, size_t file_size, uint64_t max_image_size,
                          uint64_t *entry_point, struct elsewhere_range **ranges,
                          uint64_t *ranges_count) {
    struct elf64_hdr *hdr = (void *)elf;

    elf64_validate(hdr);

    if (hdr->type != ET_EXEC && hdr->type != ET_DYN) {
        panic(true, "elf: ELF file not of type ET_EXEC nor ET_DYN");
    }

    *entry_point = hdr->entry;
    bool entry_adjusted = false;

    if (hdr->phdr_size < sizeof(struct elf64_phdr)) {
        panic(true, "elf: phdr_size < sizeof(struct elf64_phdr)");
    }

    uint64_t phdr_table_size64 = (uint64_t)hdr->ph_num * hdr->phdr_size;
    if (hdr->phoff > file_size || phdr_table_size64 > file_size - hdr->phoff) {
        panic(true, "elf: Program header table extends beyond file bounds");
    }

    uint64_t min_paddr = (uint64_t)-1;
    uint64_t max_paddr = 0;
    size_t num_loadable = 0;
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0)
            continue;

        num_loadable++;

        if (phdr->p_paddr < min_paddr) {
            min_paddr = phdr->p_paddr;
        }

        uint64_t top = CHECKED_ADD(phdr->p_paddr, phdr->p_memsz,
            panic(true, "elf: p_paddr + p_memsz overflow"));
        if (top > max_paddr) {
            max_paddr = top;
        }
    }
    if (num_loadable == 0) {
        panic(true, "elf: No loadable segments");
    }
    uint64_t image_size = max_paddr - min_paddr;
    // ext_mem_alloc() panics unrecoverably and the extent comes from the file,
    // so the caller's ceiling applies before any buffer is taken.
    if (image_size > max_image_size) {
        panic(true, "elf: Image extent exceeds the load limit");
    }
    if (image_size > SIZE_MAX) {
        panic(true, "elf: Image size exceeds address space");
    }

    *ranges = ext_mem_alloc_counted(num_loadable, sizeof(struct elsewhere_range));
    *ranges_count = num_loadable;

    size_t loadable_idx = 0;
    for (uint16_t i = 0; i < hdr->ph_num; i++) {
        struct elf64_phdr *phdr = (void *)elf + (hdr->phoff + i * hdr->phdr_size);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0)
            continue;

        // Sanity checks
        if (phdr->p_filesz > phdr->p_memsz) {
            panic(true, "elf: p_filesz > p_memsz");
        }
        uint64_t offset_end = CHECKED_ADD(phdr->p_offset, phdr->p_filesz,
            panic(true, "elf: p_offset + p_filesz overflow"));
        if (offset_end > file_size) {
            panic(true, "elf: p_offset + p_filesz exceeds file size");
        }

        (*ranges)[loadable_idx].elsewhere = i;
        (*ranges)[loadable_idx].target = phdr->p_paddr;
        (*ranges)[loadable_idx].length = phdr->p_memsz;
        loadable_idx++;

        if (!entry_adjusted
         && *entry_point >= phdr->p_vaddr
         && *entry_point < CHECKED_ADD(phdr->p_vaddr, phdr->p_memsz, continue)) {
            *entry_point -= phdr->p_vaddr;
            *entry_point += phdr->p_paddr;
            entry_adjusted = true;
        }
    }

    sort_ranges(*ranges, num_loadable);

    for (size_t i = 1; i < num_loadable; i++) {
        if ((*ranges)[i].target < (*ranges)[i - 1].target + (*ranges)[i - 1].length) {
            panic(true, "elf: Overlapping loadable segments");
        }
    }

    return true;
}

void elf_stage_elsewhere(uint8_t *elf, struct elsewhere_range *ranges, uint64_t ranges_count) {
    struct elf64_hdr *hdr64 = (void *)elf;
    struct elf32_hdr *hdr32 = (void *)elf;

    for (size_t i = 0; i < ranges_count; i++) {
        uint64_t index = ranges[i].elsewhere;
        uint64_t offset, filesz;
        if (hdr64->ident[EI_CLASS] == ELFCLASS64) {
            struct elf64_phdr *phdr = (void *)elf + hdr64->phoff + index * hdr64->phdr_size;
            offset = phdr->p_offset;
            filesz = phdr->p_filesz;
        } else {
            struct elf32_phdr *phdr = (void *)elf + hdr32->phoff + index * hdr32->phdr_size;
            offset = phdr->p_offset;
            filesz = phdr->p_filesz;
        }

        void *elsewhere = ext_mem_alloc(ranges[i].length);
        memcpy(elsewhere, elf + offset, filesz);
        ranges[i].elsewhere = (uintptr_t)elsewhere;
    }
}
