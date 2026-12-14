#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <lib/fb.h>
#include <lib/fb_quirks.h>
#include <lib/misc.h>
#include <drivers/vbe.h>
#include <drivers/gop.h>
#include <mm/pmm.h>
#include <mm/mtrr.h>
#include <mm/efi_pt.h>
#include <sys/cpu.h>
#include <lib/bgrt.h>

struct fb_info *fb_fbs;
size_t fb_fbs_count = 0;

void fb_init(struct fb_info **ret, size_t *_fbs_count,
             uint64_t target_width, uint64_t target_height, uint16_t target_bpp,
             bool preserve_screen, bool keep_wc, bool corrected) {
    if (quiet) {
        preserve_screen = true;
    }

#if defined(BIOS)
    *ret = ext_mem_alloc(sizeof(struct fb_info));
    if (init_vbe(*ret, target_width, target_height, target_bpp)) {
        *_fbs_count = 1;

        (*ret)->edid = get_edid_info();
        size_t mode_count;
        (*ret)->mode_list = vbe_get_mode_list(&mode_count);
        (*ret)->mode_count = mode_count;
    } else {
        *_fbs_count = 0;
        pmm_free(*ret, sizeof(struct fb_info));
        *ret = NULL;
    }
#elif defined(UEFI)
    init_gop(ret, _fbs_count, target_width, target_height, target_bpp);
#endif

    fb_fbs = *ret;
    fb_fbs_count = *_fbs_count;

    // Limine draws by a corrected copy, the caller keeping the firmware's
    // description. The copy goes without the modes, whose list it would share.
    if (!corrected && fb_fbs_count != 0) {
        fb_fbs = ext_mem_alloc_counted(fb_fbs_count, sizeof(struct fb_info));
        for (size_t i = 0; i < fb_fbs_count; i++) {
            fb_fbs[i] = (*ret)[i];
            fb_fbs[i].mode_count = 0;
            fb_fbs[i].mode_list = NULL;
        }
    }

    fb_quirks_apply(fb_fbs, fb_fbs_count);

    // Map the framebuffers as write-combining so the clear (and, when kept,
    // terminal rendering) is fast. keep_wc leaves it active for the caller.
    bool want_wc = keep_wc || !preserve_screen;

#if defined(__i386__) || defined(__x86_64__)
    if (want_wc) {
        for (size_t i = 0; i < *_fbs_count; i++) {
            uint64_t fb_size = CHECKED_MUL((uint64_t)fb_fbs[i].framebuffer_pitch,
                                           (uint64_t)fb_fbs[i].framebuffer_height, continue);
            if (fb_size == 0) {
                continue;
            }
#if defined(__x86_64__) && defined(UEFI)
            efi_pt_set_fb_wc(fb_fbs[i].framebuffer_addr, fb_size);
#else
            mtrr_wc_add_fb_range(fb_fbs[i].framebuffer_addr, fb_size);
#endif
        }
    }
#endif

    if (!preserve_screen) {
        for (size_t i = 0; i < *_fbs_count; i++) {
            fb_clear(&fb_fbs[i]);
        }
    }

#if defined(__i386__) || defined(__x86_64__)
    if (want_wc && !keep_wc) {
#if defined(__x86_64__) && defined(UEFI)
        efi_pt_restore();
#else
        mtrr_restore();
#endif
    }
#else
    (void)want_wc;
#endif

#if defined(UEFI)
    if (!preserve_screen && *_fbs_count > 0) {
        bgrt_restore(fb_fbs[0].framebuffer_width, fb_fbs[0].framebuffer_height);
    }
#endif
}

void fb_clear(struct fb_info *fb) {
    for (size_t y = 0; y < fb->framebuffer_height; y++) {
        switch (fb->framebuffer_bpp) {
            case 32: {
                uint32_t *fbp = (void *)(uintptr_t)fb->framebuffer_addr;
                size_t row = (y * fb->framebuffer_pitch) / 4;
                for (size_t x = 0; x < fb->framebuffer_width; x++) {
                    fbp[row + x] = 0;
                }
                break;
            }
            case 16: {
                uint16_t *fbp = (void *)(uintptr_t)fb->framebuffer_addr;
                size_t row = (y * fb->framebuffer_pitch) / 2;
                for (size_t x = 0; x < fb->framebuffer_width; x++) {
                    fbp[row + x] = 0;
                }
                break;
            }
            default: {
                uint8_t *fbp = (void *)(uintptr_t)fb->framebuffer_addr;
                size_t row = y * fb->framebuffer_pitch;
                size_t row_bytes = fb->framebuffer_width * (fb->framebuffer_bpp / 8);
                for (size_t x = 0; x < row_bytes; x++) {
                    fbp[row + x] = 0;
                }
                break;
            }
        }
    }

    fb_flush((volatile void *)(uintptr_t)fb->framebuffer_addr,
             (size_t)fb->framebuffer_pitch * fb->framebuffer_height);
}

#if defined(__aarch64__)
static bool fb_flush_aarch64(volatile void *base, size_t length) {
    clean_dcache_poc((uintptr_t)base, CHECKED_ADD((uintptr_t)base, length, return false));
    return true;
}
#elif defined(__riscv)
static bool fb_flush_riscv(volatile void *base, size_t length) {
    const size_t cbom_block_size = riscv_cbom_block_size();
    uintptr_t start = ALIGN_DOWN((uintptr_t)base, cbom_block_size);
    uintptr_t end = ALIGN_UP(CHECKED_ADD((uintptr_t)base, length, return false), cbom_block_size, return false);
    for (uintptr_t ptr = start; ptr < end; ptr += cbom_block_size) {
        // cbo.flush (a0), encoded by hand for toolchains that lack Zicbom.
        register uintptr_t a0 asm ("a0") = ptr;
        asm volatile (".4byte 0x0025200f" :: "r"(a0) : "memory");
    }
    asm volatile ("fence rw, rw" ::: "memory");
    return true;
}

#elif defined(__loongarch64)
// cacop's code[2:0] names a cache in the order CPUCFG 0x10 lists them, one leaf
// per present bit (manual section 4.2.3.1), so the numbering is a property of
// the part rather than of the architecture.
#define LOONGARCH_CACHE_CFG 0x10
#define LOONGARCH_L1_IU_PRESENT ((uint32_t)1 << 0)
#define LOONGARCH_L1_IU_UNIFY ((uint32_t)1 << 1)
#define LOONGARCH_L1_D_PRESENT ((uint32_t)1 << 2)
// Levels two and up repeat one layout every seven bits from bit 3, for L2 and
// L3 alone: the word defines nothing above bit 16.
#define LOONGARCH_LX_FIRST_BIT 3
#define LOONGARCH_LX_BITS 7
#define LOONGARCH_LX_LEVELS 2
#define LOONGARCH_LX_IU_PRESENT ((uint32_t)1 << 0)
#define LOONGARCH_LX_IU_UNIFY ((uint32_t)1 << 1)
#define LOONGARCH_LX_D_PRESENT ((uint32_t)1 << 4)
#define LOONGARCH_MAX_LEAVES 6
// Only four caches carry a size word: 0x11 is the one 0x10's L1 IU Present
// names, 0x12 its L1 D, 0x13 its L2 IU and 0x14 its L3 IU. Each holds
// log2(line bytes) in bits 30:24.
#define LOONGARCH_L2_IU_PRESENT ((uint32_t)1 << LOONGARCH_LX_FIRST_BIT)
#define LOONGARCH_L3_IU_PRESENT ((uint32_t)1 << (LOONGARCH_LX_FIRST_BIT + LOONGARCH_LX_BITS))
#define LOONGARCH_LINESIZE_SHIFT 24
#define LOONGARCH_LINESIZE_MASK 0x7f

// Where a writeback lands is decided by the inclusion relations between levels,
// so maintaining one leaf does not reach memory by itself. An instruction cache
// holds no data and is never written back. The manual does not say an inclusive
// level writes its inner copies back rather than merely invalidating them, so
// every data leaf is maintained.
static uint32_t loongarch_writeback_leaves(void) {
    uint32_t cfg = loongarch_cpucfg(LOONGARCH_CACHE_CFG);
    uint32_t mask = 0;
    unsigned leaf = 0;

    if (cfg & LOONGARCH_L1_IU_PRESENT) {
        if (cfg & LOONGARCH_L1_IU_UNIFY) {
            mask |= (uint32_t)1 << leaf;
        }
        leaf++;
    }

    if (cfg & LOONGARCH_L1_D_PRESENT) {
        mask |= (uint32_t)1 << leaf;
        leaf++;
    }

    for (unsigned level = 0; level < LOONGARCH_LX_LEVELS; level++) {
        uint32_t lx = cfg >> (LOONGARCH_LX_FIRST_BIT + level * LOONGARCH_LX_BITS);

        if (lx & LOONGARCH_LX_IU_PRESENT) {
            if (lx & LOONGARCH_LX_IU_UNIFY) {
                mask |= (uint32_t)1 << leaf;
            }
            leaf++;
        }

        if (lx & LOONGARCH_LX_D_PRESENT) {
            mask |= (uint32_t)1 << leaf;
            leaf++;
        }
    }

    return mask;
}

// cacop takes the cache as an immediate, so each leaf needs its own loop.
#define LOONGARCH_WRITEBACK(code) \
    for (uintptr_t ptr = start; ptr < end; ptr += clsz) { \
        asm volatile ("cacop " code ", %0, 0" :: "r"(ptr) : "memory"); \
    }

static uint32_t loongarch_leaves(void) {
    static uint32_t leaves = 0;
    static bool probed = false;

    if (!probed) {
        leaves = loongarch_writeback_leaves();
        probed = true;
    }

    return leaves;
}

// A maintained L2 or L3 *data* cache has no size word at all, so its line cannot
// be read. Striding by the smallest line any present cache reports covers every
// line of all of them; a larger stride would leave every other line dirty.
static size_t loongarch_line_size(void) {
    static size_t clsz = 0;

    if (clsz != 0) {
        return clsz;
    }

    static const uint32_t present[4] = {
        LOONGARCH_L1_IU_PRESENT, LOONGARCH_L1_D_PRESENT,
        LOONGARCH_L2_IU_PRESENT, LOONGARCH_L3_IU_PRESENT
    };
    uint32_t cfg = loongarch_cpucfg(LOONGARCH_CACHE_CFG);

    for (unsigned i = 0; i < 4; i++) {
        if (!(cfg & present[i])) {
            continue;
        }

        uint32_t word = loongarch_cpucfg(0x11 + i);
        unsigned log2 = (word >> LOONGARCH_LINESIZE_SHIFT) & LOONGARCH_LINESIZE_MASK;

        // A line narrower than a pointer, or wider than any plausible cache, is
        // a field this part does not populate rather than a size.
        if (log2 < 3 || log2 > 12) {
            continue;
        }

        size_t line = (size_t)1 << log2;
        if (clsz == 0 || line < clsz) {
            clsz = line;
        }
    }

    if (clsz == 0) {
        clsz = 64;
    }

    return clsz;
}

static bool fb_flush_loongarch64(volatile void *base, size_t length) {
    uint32_t leaves = loongarch_leaves();

    // No data cache and a CPUCFG word the part does not implement both read as
    // zero here, so a flush cannot be promised even where none was needed.
    if (leaves == 0) {
        return false;
    }

    const size_t clsz = loongarch_line_size();
    uintptr_t start = ALIGN_DOWN((uintptr_t)base, clsz);
    uintptr_t end = ALIGN_UP(CHECKED_ADD((uintptr_t)base, length, return false), clsz, return false);

    // Hit-mode cacop probes the cache like a load and acts only on a hit, and the
    // manual gives no ordering between it and prior stores, so drain them first.
    asm volatile ("dbar 0" ::: "memory");

    for (unsigned leaf = 0; leaf < LOONGARCH_MAX_LEAVES; leaf++) {
        if (!(leaves & ((uint32_t)1 << leaf))) {
            continue;
        }

        switch (leaf) {
            case 0: {
                LOONGARCH_WRITEBACK("0x10");
                break;
            }
            case 1: {
                LOONGARCH_WRITEBACK("0x11");
                break;
            }
            case 2: {
                LOONGARCH_WRITEBACK("0x12");
                break;
            }
            case 3: {
                LOONGARCH_WRITEBACK("0x13");
                break;
            }
            case 4: {
                LOONGARCH_WRITEBACK("0x14");
                break;
            }
            case 5: {
                LOONGARCH_WRITEBACK("0x15");
                break;
            }
            default: {
                break;
            }
        }
    }

    asm volatile ("dbar 0" ::: "memory");
    return true;
}
#endif

bool fb_flush_reliable(void) {
    static bool probed = false;
    static bool reliable = true;

    if (!probed) {
#if defined(__riscv)
        reliable = riscv_check_isa_extension("zicbom", NULL, NULL);
#elif defined(__loongarch64)
        reliable = loongarch_leaves() != 0;
#endif
        probed = true;
    }

    return reliable;
}

bool fb_flush(volatile void *base, size_t length) {
    typedef bool (*flush_fn)(volatile void *, size_t);
    static flush_fn fn = NULL;
    static bool probed = false;

    if (!probed) {
        probed = true;
#if defined(__aarch64__)
        fn = fb_flush_aarch64;
#elif defined(__riscv)
        if (riscv_check_isa_extension("zicbom", NULL, NULL)) {
            fn = fb_flush_riscv;
        }
#elif defined(__loongarch64)
        fn = fb_flush_loongarch64;
#endif
    }

    if (fn != NULL) {
        return fn(base, length);
    }

    // Coherent by construction, or with no way to get there.
    return fb_flush_reliable();
}

void fb_flush_cb(volatile void *base, size_t length) {
    (void)fb_flush(base, length);
}
