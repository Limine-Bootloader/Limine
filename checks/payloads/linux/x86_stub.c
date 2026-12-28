// A stand-in for an x86 Linux kernel: reports, on port 0xe9, the registers it
// was entered with and what the zero page (struct boot_params) holds. Built
// twice: 32-bit for the 32-bit boot protocol, 64-bit and position independent
// for the 64-bit one, which may load it anywhere.

#include <stdint.h>
#include <stddef.h>
#include <stdalign.h>
#include <stdbool.h>
#if defined(__x86_64__)
#   include <cc.h>
#endif

// Register snapshot the entry code takes: eax ebx ecx edx esi edi ebp esp,
// eflags, cs ds es fs gs ss, cr0, cr4, efer, gdtr base, gdtr limit, own base.
uint64_t x86_regs[24] __attribute__((section(".data")));

static void putc_(char c) {
    asm volatile ("outb %0, $0xe9" :: "a"(c));
}

static void puts_(const char *s) {
    while (*s != 0) {
        putc_(*s++);
    }
}

static void hex(uint64_t v) {
    puts_("0x");
    bool started = false;
    for (int i = 60; i >= 0; i -= 4) {
        unsigned d = (v >> i) & 15;
        if (d != 0 || started || i == 0) {
            putc_("0123456789abcdef"[d]);
            started = true;
        }
    }
}

static void fact(const char *k, uint64_t v) {
    puts_("K ");
    puts_(k);
    putc_('=');
    hex(v);
    putc_('\n');
}

static void escaped(const char *s, size_t max) {
    for (size_t i = 0; i < max && s[i] != 0; i++) {
        uint8_t c = s[i];
        if (c >= 0x20 && c < 0x7f && c != '\\') {
            putc_(c);
        } else {
            puts_("\\x");
            putc_("0123456789abcdef"[c >> 4]);
            putc_("0123456789abcdef"[c & 15]);
        }
    }
}

static uint64_t fnv1a(const volatile uint8_t *p, uint64_t len) {
    uint64_t h = 0xcbf29ce484222325;
    for (uint64_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3;
    }
    return h;
}

static uint8_t rd8(uint64_t a) {
    return *(volatile uint8_t *)(uintptr_t)a;
}

static uint16_t rd16(uint64_t a) {
    return rd8(a) | (rd8(a + 1) << 8);
}

static uint32_t rd32(uint64_t a) {
    return rd16(a) | ((uint32_t)rd16(a + 2) << 16);
}

static uint64_t rd64(uint64_t a) {
    return rd32(a) | ((uint64_t)rd32(a + 4) << 32);
}

static uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    asm volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return lo | ((uint64_t)hi << 32);
}

// The configuration tables of the EFI system table efi_info names, in its
// 32-bit form ("EL32") or its 64-bit one ("EL64"): each GUID, what the
// kernel's TPM event log table holds (its first event names the log format),
// and the size of its random seed table.
static void dump_efi_tables(uint64_t bp) {
    bool is64 = rd32(bp + 0x1c0) == 0x34364c45;
    uint64_t systab = rd32(bp + 0x1c4) | ((uint64_t)rd32(bp + 0x1d8) << 32);
    if (systab == 0) {
        return;
    }
    uint64_t count = is64 ? rd64(systab + 104) : rd32(systab + 64);
    uint64_t tables = is64 ? rd64(systab + 112) : rd32(systab + 68);
    uint64_t stride = is64 ? 24 : 20;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t g = tables + i * stride;
        uint64_t t = is64 ? rd64(g + 16) : rd32(g + 16);
        puts_("K efi.table=");
        hex(rd32(g));
        putc_(' ');
        hex(rd16(g + 4));
        putc_(' ');
        hex(rd16(g + 6));
        putc_('\n');
        if (rd32(g) == 0xb7799cb0 && rd16(g + 4) == 0xeca2 && rd16(g + 6) == 0x4943) {
            fact("tpm_log.size", rd32(t));
            fact("tpm_log.final_events_preboot_size", rd32(t + 4));
            fact("tpm_log.version", rd8(t + 8));
            puts_("K tpm_log.first_event=");
            escaped((const char *)(uintptr_t)(t + 9 + 32), 16);
            putc_('\n');
        } else if (rd32(g) == 0x1ce1e5bc && rd16(g + 4) == 0x7ceb && rd16(g + 6) == 0x42f2) {
            // struct linux_efi_random_seed: a 32-bit size, then the seed.
            fact("rng_seed.size", rd32(t));
        }
    }
}

#if defined(__x86_64__)
#define CR0_WP ((uint64_t)1 << 16)
#define CR4_LA57 ((uint64_t)1 << 12)

static uint64_t read_cr0(void) {
    uint64_t cr0;
    asm volatile ("movq %%cr0, %[cr0]" : [cr0] "=r"(cr0) :: "memory");
    return cr0;
}

static void write_cr0(uint64_t cr0) {
    asm volatile ("movq %[cr0], %%cr0" :: [cr0] "r"(cr0) : "memory");
}

static uint64_t read_cr3(void) {
    uint64_t cr3;
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(cr3) :: "memory");
    return cr3;
}

static size_t paging_levels(void) {
    uint64_t cr4;
    asm volatile ("movq %%cr4, %[cr4]" : [cr4] "=r"(cr4) :: "memory");
    return (cr4 & CR4_LA57) != 0 ? 5 : 4;
}

static uint64_t entry_marks(uint64_t entry) {
    return entry & (cc_private_bit | cc_shared_bit);
}

static uintptr_t entry_address(uint64_t entry) {
    return (entry ^ entry_marks(entry)) & 0x000ffffffffff000;
}

// Maps a page by an entry of a page table of its own, which the last entry of
// the top-level one leads to, as that one may be mapped as read-only.
static uintptr_t map_shared_by(size_t index, uint64_t physical) {
    static alignas(0x1000) uint64_t tables[4][512];
    size_t levels = paging_levels();
    volatile uint64_t *top_level = (volatile uint64_t *)entry_address(read_cr3());

    if (entry_address(top_level[511]) != (uintptr_t)tables) {
        // Nothing zeroes the .bss of a flat binary.
        for (size_t i = 0; i < 4 * 512; i++) {
            tables[i / 512][i % 512] = 0;
        }
        for (size_t i = 0; i < levels - 2; i++) {
            tables[i][0] = (uintptr_t)tables[i + 1] | cc_private_bit | 3;
        }

        uint64_t cr0 = read_cr0();
        write_cr0(cr0 & ~CR0_WP);
        top_level[511] = (uintptr_t)tables | cc_private_bit | 3;
        write_cr0(cr0);
    }

    uintptr_t page = (~(uintptr_t)0 << (levels * 9 + 3)) + index * 0x1000;
    tables[levels - 2][index] = physical | cc_shared_bit | 3;
    asm volatile ("invlpg (%[page])" :: [page] "r"(page) : "memory");
    return page;
}

static uintptr_t map_shared(uint64_t physical) {
    return map_shared_by(0, physical);
}

struct page_walk {
    uint64_t physical;
    uint64_t page_size;
    uint64_t marks;
    bool is_writable;
    bool is_executable;
    bool is_cached;
};

// Walks page tables of 4 or 5 levels (Intel SDM 325462-093 Vol. 3A, Tables
// 5-15 to 5-20).
static bool walk(uint64_t va, struct page_walk *w) {
    uint64_t entry = read_cr3();
    w->is_writable = true;
    w->is_executable = true;

    for (size_t level = paging_levels(); ; level--) {
        w->page_size = (uint64_t)1 << (level * 9 + 3);
        entry = rd64(entry_address(entry) + va / w->page_size % 512 * 8);
        if ((entry & 1) == 0) {
            return false;
        }
        w->is_writable = w->is_writable && (entry & 2) != 0;
        w->is_executable = w->is_executable && entry >> 63 == 0;
        if (level == 1 || (level <= 3 && (entry & 0x80) != 0)) {
            break;
        }
    }

    uint64_t offset_mask = w->page_size - 1;
    w->physical = (entry_address(entry) & ~offset_mask) | (va & offset_mask);
    w->marks = entry_marks(entry);
    // The first entry of the PAT is write-back.
    w->is_cached = (entry & 0x18) == 0;
    return true;
}

// The first page of [base, base + len) not identity mapped, or ~0 if none.
static uint64_t first_unmapped(uint64_t base, uint64_t len) {
    uint64_t va = base & ~(uint64_t)0xfff;
    while (va < base + len) {
        struct page_walk w;
        if (!walk(va, &w) || w.physical != va) {
            return va;
        }
        va = (va | (w.page_size - 1)) + 1;
    }
    return ~(uint64_t)0;
}

// Returns whether all of [base, top) that the page tables can map is mapped at
// its own address, as writable, executable, and write-back, and in
// confidential computing guests, as private but for what the firmware shares
// below 4GiB.
static bool check_mapping(uint64_t base, uint64_t top) {
    uint64_t limit = (uint64_t)1 << (paging_levels() * 9 + 11);
    top = top < limit ? top : limit;

    while (base < top) {
        struct page_walk w = { 0 };
        bool is_mapped = walk(base, &w) && w.physical == base;
        bool is_shared = w.marks != cc_private_bit;
        bool is_right = w.is_writable && w.is_executable && w.is_cached;
        if (!is_mapped || (is_shared ? base >> 32 != 0 : !is_right)) {
            puts_("K tables.wrong=");
            hex(base);
            putc_(' ');
            hex(w.physical);
            puts_(w.is_writable ? " writable" : " read-only");
            puts_(w.is_executable ? " executable" : " not-executable");
            puts_(w.is_cached ? " cached" : " uncached");
            puts_(is_shared ? " shared\n" : " private\n");
            return false;
        }
        base = (base | (w.page_size - 1)) + 1;
    }
    return true;
}

// What the firmware shares stays as it is.
static void report_shared(void) {
    for (uintptr_t base = 0; base < (uintptr_t)1 << 32; ) {
        struct page_walk w = { 0 };
        if (walk(base, &w) && w.marks != cc_private_bit && !w.is_executable) {
            fact("tables.shared_not_executable", base);
        }
        base = (base | (w.page_size - 1)) + 1;
    }
}

static void check_page_tables(uint64_t bp) {
    uint64_t map = rd32(bp + 0x1d0) | (uint64_t)rd32(bp + 0x1dc) << 32;
    size_t size = rd32(bp + 0x1d4);
    size_t stride = rd32(bp + 0x1c8);

    fact("tables.levels", paging_levels());
    report_shared();
    bool ok = true;
    for (size_t offset = 0; ok && stride != 0 && offset + stride <= size; offset += stride) {
        // These are the types from EfiLoaderCode to EfiConventionalMemory,
        // EfiACPIReclaimMemory, EfiACPIMemoryNVS, and EfiUnacceptedMemoryType.
        uint32_t type = rd32(map + offset);
        uint64_t base = rd64(map + offset + 8);
        struct page_walk w;
        if ((type >= 1 && type <= 7) || type == 9 || type == 10 || type == 15) {
            ok = check_mapping(base, base + rd64(map + offset + 24) * 0x1000);
        } else if (walk(base, &w)) {
            puts_("K tables.other=");
            hex(base);
            putc_('\n');
        }
    }
    fact("tables.ok", ok ? 1 : 0);
}

// Kernels change the number of page table levels by code in the last page of
// usable memory below 1MiB.
static void run_low_code(uint64_t bp) {
    // leaq -7(%rip), %rax and retq, which return the code's address
    static const uint8_t code[] = { 0x48, 0x8d, 0x05, 0xf9, 0xff, 0xff, 0xff, 0xc3 };
    uintptr_t page = 0;

    for (size_t i = 0; i < rd8(bp + 0x1e8); i++) {
        uint64_t entry = bp + 0x2d0 + i * 20;
        uint64_t base = rd64(entry);
        uint64_t top = (base + rd64(entry + 8)) & ~(uint64_t)0xfff;
        top = top < 0x100000 ? top : 0x100000;
        if (rd32(entry + 16) == 1 && base + 0x1000 <= top && top - 0x1000 > page) {
            page = top - 0x1000;
        }
    }

    fact("low_code.page", page);
    struct page_walk w;
    if (page == 0 || !walk(page, &w) || !w.is_writable || !w.is_executable) {
        return;
    }
    for (size_t i = 0; i < sizeof(code); i++) {
        ((volatile uint8_t *)page)[i] = code[i];
    }
    fact("low_code.ran_at", ((uintptr_t (*)(void))page)());
}

static bool starts_with(uint64_t string, const char *prefix) {
    for (size_t i = 0; prefix[i] != 0; i++) {
        if (rd8(string + i) != (uint8_t)prefix[i]) {
            return false;
        }
    }
    return true;
}

// Reports how many of the 4KiB pages above 4GiB that e820 calls usable keep
// what is written to them, and how many of 2MiB the host of a TD maps them by.
// The kernel must not be there.
static void report_high_pages(uint64_t bp) {
    uint64_t good = 0;
    uint64_t huge = 0;

    for (size_t i = 0; i < rd8(bp + 0x1e8); i++) {
        uint64_t entry = bp + 0x2d0 + i * 20;
        uintptr_t base = rd64(entry);
        uintptr_t top = base + rd64(entry + 8);
        if (rd32(entry + 16) != 1 || base < (uint64_t)1 << 32) {
            continue;
        }

        for (uintptr_t page = base; page < top; page += 0x1000) {
            *(volatile uint64_t *)page = page;
        }
        for (uintptr_t page = base; page < top; page += 0x1000) {
            good += rd64(page) == page;
        }
        for (uintptr_t page = base; page + 0x200000 <= top; page += 0x200000) {
            huge += cc_td_is_2mib_page(page);
        }
    }

    fact("e820.high_pages", good);
    fact("e820.high_2mib_pages", huge);
}

// Returns the EFI configuration table whose GUID starts so, or 0.
static uintptr_t find_efi_table(uint64_t bp, uint32_t guid_start) {
    uintptr_t systab = rd32(bp + 0x1c4) | (uint64_t)rd32(bp + 0x1d8) << 32;

    for (size_t i = 0; systab != 0 && i < rd64(systab + 104); i++) {
        uintptr_t entry = rd64(systab + 112) + i * 24;
        if (rd32(entry) == guid_start) {
            return rd64(entry + 16);
        }
    }
    return 0;
}

// Reports the table's version, unit size, base, and size, and the units that
// are unaccepted, which are accepted if the kernel is to use all memory.
static void report_unaccepted(uint64_t bp, bool accept) {
    uintptr_t table = find_efi_table(bp, 0xd5d1de3c);
    if (table == 0) {
        return;
    }

    uint32_t unit_size = rd32(table + 4);
    uintptr_t base = rd64(table + 8);
    size_t size = rd64(table + 16);
    fact("unaccepted.table_at", table);
    puts_("K unaccepted.table=");
    hex(rd32(table));
    putc_(' ');
    hex(unit_size);
    putc_(' ');
    hex(base);
    putc_(' ');
    hex(size);
    putc_('\n');

    uintptr_t blob = find_efi_table(bp, 0x067b1f5f);
    if (blob != 0) {
        cc_find_svsm((const uint64_t *)blob);
    }
    size_t wrong = 0;
    for (size_t i = 0; i < size * 8; i++) {
        uintptr_t unit = base + i * unit_size;
        if ((rd8(table + 24 + i / 8) >> i % 8 & 1) == 0) {
            continue;
        }
        fact("unaccepted.unit", unit);
        for (uintptr_t page = unit; accept && page < unit + unit_size; page += 0x1000) {
            wrong += !cc_accept_page(page);
        }
    }
    fact("unaccepted.wrong", wrong);
}

// Reports the EFI memory map, as "K efi.mmap=TYPE BASE PAGES".
static void dump_efi_memmap(uint64_t bp) {
    uint64_t map = rd32(bp + 0x1d0) | (uint64_t)rd32(bp + 0x1dc) << 32;
    size_t size = rd32(bp + 0x1d4);
    size_t stride = rd32(bp + 0x1c8);
    for (size_t offset = 0; stride != 0 && offset + stride <= size; offset += stride) {
        puts_("K efi.mmap=");
        hex(rd32(map + offset));
        putc_(' ');
        hex(rd64(map + offset + 8));
        putc_(' ');
        hex(rd64(map + offset + 24));
        putc_('\n');
    }
}
#endif

#if defined(__x86_64__)
// The page tables may not map the register as shared memory.
static uint32_t read_register(uint64_t physical) {
    uintptr_t address = map_shared_by(1, physical & ~(uint64_t)0xfff) + physical % 0x1000;
    return cc_mmio_read((const volatile uint32_t *)address, physical);
}

// The command line has "vtd" or "amdvi", for a q35 machine.
static void report_iommu(uint64_t cmdline) {
    if (starts_with(cmdline, "vtd")) {
        fact("vtd.gsts", read_register(0xfed9001c));
        // In a guest, the queue that the host names is private memory.
        uintptr_t queue = read_register(0xfed90090) & 0xfffff000;
        fact("vtd.queue", queue != 0 ? rd64(queue) : 0);
    } else if (starts_with(cmdline, "amdvi")) {
        fact("amdvi.control", read_register(0xfed80018));
    }
}
#endif

void stub_main(void) {
#if defined(__x86_64__)
    cc_init(map_shared);
#endif
    puts_("\nB LINUX-X86-STUB\n");
#if defined(__x86_64__)
    puts_("K mode=64\n");
#else
    puts_("K mode=32\n");
#endif
    fact("reg.ebx", x86_regs[1]);
    fact("reg.esi", x86_regs[4]);
    fact("reg.edi", x86_regs[5]);
    fact("reg.ebp", x86_regs[6]);
    fact("reg.eflags", x86_regs[8]);
    fact("reg.cs", x86_regs[9]);
    fact("reg.ds", x86_regs[10]);
    fact("reg.es", x86_regs[11]);
    fact("reg.fs", x86_regs[12]);
    fact("reg.gs", x86_regs[13]);
    fact("reg.ss", x86_regs[14]);
    fact("reg.cr0", x86_regs[15]);
    fact("reg.cr4", x86_regs[16]);
    fact("reg.efer", x86_regs[17]);
    fact("load_address", x86_regs[20]);
    fact("apic_base", rdmsr(0x1b));

    uint64_t gdt = x86_regs[18];
    for (int sel = 0x10; sel <= 0x18; sel += 8) {
        puts_(sel == 0x10 ? "K gdt.10=" : "K gdt.18=");
        hex(rd64(gdt + sel));
        putc_('\n');
    }

    uint64_t bp = x86_regs[4];
    // Zero page offsets, Linux Documentation/arch/x86/zero-page.rst.
    fact("bp.sentinel", rd8(bp + 0x1ef));
    fact("bp.type_of_loader", rd8(bp + 0x210));
    fact("bp.code32_start", rd32(bp + 0x214));
    fact("bp.kernel_alignment", rd32(bp + 0x230));
    fact("bp.relocatable_kernel", rd8(bp + 0x234));
    fact("bp.pref_address", rd64(bp + 0x258));
    fact("bp.init_size", rd32(bp + 0x260));
    fact("bp.loadflags", rd8(bp + 0x211));
    fact("bp.vid_mode", rd16(bp + 0x1fa));
    fact("bp.version", rd16(bp + 0x206));
    uint64_t cmdline = rd32(bp + 0x228) | ((uint64_t)rd32(bp + 0x0c8) << 32);
    fact("bp.cmd_line_ptr", cmdline);
    uint64_t cmdline_len = 0;
    if (cmdline != 0) {
        puts_("K cmdline=");
        escaped((const char *)(uintptr_t)cmdline, 4096);
        putc_('\n');
        while (rd8(cmdline + cmdline_len) != 0) {
            cmdline_len++;
        }
    }
#if defined(__x86_64__)
    // The 64-bit protocol identity maps the init_size window from the load
    // address, the zero page, and the command line.
    fact("idmap.kernel", first_unmapped(x86_regs[20], rd32(bp + 0x260)));
    fact("idmap.zero_page", first_unmapped(bp, 4096));
    fact("idmap.cmdline", first_unmapped(cmdline, cmdline_len + 1));
    check_page_tables(bp);
    run_low_code(bp);
#endif
    uint64_t rd_image = rd32(bp + 0x218) | ((uint64_t)rd32(bp + 0x0c0) << 32);
    uint64_t rd_size = rd32(bp + 0x21c) | ((uint64_t)rd32(bp + 0x0c4) << 32);
    fact("bp.ramdisk_image", rd_image);
    fact("bp.ramdisk_size", rd_size);
    if (rd_size != 0) {
        fact("ramdisk.hash", fnv1a((const volatile uint8_t *)(uintptr_t)rd_image, rd_size));
    }
    fact("bp.initrd_addr_max", rd32(bp + 0x22c));
    fact("bp.acpi_rsdp_addr", rd64(bp + 0x070));
    uint64_t rsdp = rd64(bp + 0x070);
    if (rsdp != 0) {
        fact("rsdp.signature", rd64(rsdp));
    }

    // screen_info at 0.
    fact("si.isvga", rd8(bp + 0x0f));
    fact("si.width", rd16(bp + 0x12));
    fact("si.height", rd16(bp + 0x14));
    fact("si.depth", rd16(bp + 0x16));
    fact("si.base", rd32(bp + 0x18) | ((uint64_t)rd32(bp + 0x3a) << 32));
    fact("si.size", rd32(bp + 0x1c));
    fact("si.linelength", rd16(bp + 0x24));
    fact("si.red", rd8(bp + 0x26) | (rd8(bp + 0x27) << 8));
    fact("si.green", rd8(bp + 0x28) | (rd8(bp + 0x29) << 8));
    fact("si.blue", rd8(bp + 0x2a) | (rd8(bp + 0x2b) << 8));
    fact("si.capabilities", rd32(bp + 0x36));
    fact("si.flags", rd8(bp + 0x08));
    fact("si.orig_video_mode", rd8(bp + 0x06));
    fact("si.orig_video_cols", rd8(bp + 0x07));
    fact("si.orig_video_lines", rd8(bp + 0x0e));
    fact("edid.hash", fnv1a((const volatile uint8_t *)(uintptr_t)(bp + 0x140), 128));

    // efi_info at 0x1c0.
    fact("efi.loader_signature", rd32(bp + 0x1c0));
    fact("efi.systab", rd32(bp + 0x1c4) | ((uint64_t)rd32(bp + 0x1d8) << 32));
    fact("efi.memdesc_size", rd32(bp + 0x1c8));
    fact("efi.memdesc_version", rd32(bp + 0x1cc));
    fact("efi.memmap", rd32(bp + 0x1d0) | ((uint64_t)rd32(bp + 0x1dc) << 32));
    fact("efi.memmap_size", rd32(bp + 0x1d4));
    fact("bp.secure_boot", rd8(bp + 0x1ec));

    unsigned n = rd8(bp + 0x1e8);
    fact("e820.count", n);
    for (unsigned i = 0; i < n; i++) {
        uint64_t e = bp + 0x2d0 + i * 20;
        puts_("K e820=");
        hex(rd64(e));
        putc_(' ');
        hex(rd64(e + 8));
        putc_(' ');
        hex(rd32(e + 16));
        putc_('\n');
    }
    uint64_t sd = rd64(bp + 0x250);
    while (sd != 0) {
        uint32_t type = rd32(sd + 8), len = rd32(sd + 12);
        puts_("K setup_data=");
        hex(type);
        putc_(' ');
        hex(len);
        putc_('\n');
        if (type == 1) {
            for (uint32_t off = 0; off + 20 <= len; off += 20) {
                uint64_t e = sd + 16 + off;
                puts_("K e820=");
                hex(rd64(e));
                putc_(' ');
                hex(rd64(e + 8));
                putc_(' ');
                hex(rd32(e + 16));
                putc_('\n');
            }
        }
        sd = rd64(sd);
    }
    dump_efi_tables(bp);
#if defined(__x86_64__)
    dump_efi_memmap(bp);
    bool uses_high_pages = starts_with(cmdline, "highpages");
    report_unaccepted(bp, uses_high_pages);
    report_iommu(cmdline);
    if (uses_high_pages) {
        report_high_pages(bp);
    }
#endif
    puts_("E DONE\n");
}
