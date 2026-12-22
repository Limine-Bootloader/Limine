#if defined(UEFI)

#include <stdint.h>
#include <stddef.h>
#include <efi.h>
#include <lib/misc.h>
#include <lib/term.h>
#include <drivers/gop.h>
#include <drivers/edid.h>
#include <lib/libc.h>
#include <lib/print.h>
#include <mm/pmm.h>

static uint16_t linear_masks_to_bpp(uint32_t red_mask, uint32_t green_mask,
                                    uint32_t blue_mask, uint32_t alpha_mask) {
    uint32_t compound_mask = red_mask | green_mask | blue_mask | alpha_mask;
    uint16_t ret = 32;
    while ((compound_mask & (1U << 31)) == 0) {
        ret--;
        compound_mask <<= 1;
    }
    // Round up to whole bytes: a 5/5/5 mask occupies 2 bytes, not 15 bits.
    return (ret + 7) & ~7;
}

static void linear_mask_to_mask_shift(
                uint8_t *mask, uint8_t *shift, uint32_t linear_mask) {
    *shift = 0;
    *mask = 0;
    if (linear_mask == 0) {
        return;
    }
    while ((linear_mask & 1) == 0) {
        (*shift)++;
        linear_mask >>= 1;
    }
    while ((linear_mask & 1) == 1) {
        (*mask)++;
        linear_mask >>= 1;
    }
}

static bool validate_pitch(struct fb_info *ret, size_t mode) {
    uint64_t bytes_per_pixel = ret->framebuffer_bpp / 8;
    if (ret->framebuffer_width == 0
     || ret->framebuffer_height == 0
     || bytes_per_pixel == 0
     || ret->framebuffer_pitch % bytes_per_pixel != 0
     || ret->framebuffer_pitch < ret->framebuffer_width * bytes_per_pixel) {
        printv("gop: Mode %u has invalid pitch %u (width=%u, bpp=%u), skipping.\n",
               (uint32_t)mode, (uint32_t)ret->framebuffer_pitch,
               (uint32_t)ret->framebuffer_width, (uint32_t)ret->framebuffer_bpp);
        return false;
    }
    return true;
}

// Some firmware returns EFI_SUCCESS from QueryMode() without writing its
// outputs, so mode information left NULL counts as a failure.
static efi_status query_mode(
    struct efi_graphics_output_protocol *gop,
    uint32_t mode,
    struct efi_graphics_output_mode_information **info
) {
    size_t info_size;
    *info = NULL;
    efi_status status = gop->query_mode(gop, mode, &info_size, info);
    if (status == EFI_SUCCESS && *info == NULL) {
        return EFI_DEVICE_ERROR;
    }
    return status;
}

// Most of this code taken from https://wiki.osdev.org/GOP

static bool mode_to_fb_info(
    struct fb_info *ret,
    struct efi_graphics_output_protocol *gop,
    size_t mode
) {
    struct efi_graphics_output_mode_information *mode_info;

    if (query_mode(gop, mode, &mode_info) != EFI_SUCCESS) {
        return false;
    }

    bool ok = false;

    switch (mode_info->pixel_format) {
        case EFI_PIXEL_BLUE_GREEN_RED_RESERVED_8_BIT_PER_COLOR: {
            ret->framebuffer_bpp = 32;
            ret->red_mask_size = 8;
            ret->red_mask_shift = 16;
            ret->green_mask_size = 8;
            ret->green_mask_shift = 8;
            ret->blue_mask_size = 8;
            ret->blue_mask_shift = 0;
            break;
        }
        case EFI_PIXEL_RED_GREEN_BLUE_RESERVED_8_BIT_PER_COLOR: {
            ret->framebuffer_bpp = 32;
            ret->red_mask_size = 8;
            ret->red_mask_shift = 0;
            ret->green_mask_size = 8;
            ret->green_mask_shift = 8;
            ret->blue_mask_size = 8;
            ret->blue_mask_shift = 16;
            break;
        }
        case EFI_PIXEL_BIT_MASK: {
            if ((mode_info->pixel_information.red_mask
               | mode_info->pixel_information.green_mask
               | mode_info->pixel_information.blue_mask
               | mode_info->pixel_information.reserved_mask) == 0) {
                goto out;
            }
            ret->framebuffer_bpp = linear_masks_to_bpp(
                                      mode_info->pixel_information.red_mask,
                                      mode_info->pixel_information.green_mask,
                                      mode_info->pixel_information.blue_mask,
                                      mode_info->pixel_information.reserved_mask);
            linear_mask_to_mask_shift(&ret->red_mask_size,
                                      &ret->red_mask_shift,
                                      mode_info->pixel_information.red_mask);
            linear_mask_to_mask_shift(&ret->green_mask_size,
                                      &ret->green_mask_shift,
                                      mode_info->pixel_information.green_mask);
            linear_mask_to_mask_shift(&ret->blue_mask_size,
                                      &ret->blue_mask_shift,
                                      mode_info->pixel_information.blue_mask);
            break;
        }
        default:
            goto out;
    }

    ret->memory_model = 0x06;
    ret->framebuffer_pitch = mode_info->pixels_per_scan_line * (ret->framebuffer_bpp / 8);
    ret->framebuffer_width = mode_info->horizontal_resolution;
    ret->framebuffer_height = mode_info->vertical_resolution;

    ok = validate_pitch(ret, mode);

out:
    // UEFI calls this buffer callee allocated and says nothing about freeing
    // it, so leave one the protocol is still pointing at alone.
    if (gop->mode == NULL || mode_info != gop->mode->info) {
        gBS->free_pool(mode_info);
    }
    return ok;
}

bool gop_force_16 = false;

static bool try_mode(struct fb_info *ret, struct efi_graphics_output_protocol *gop,
                     size_t mode, uint64_t width, uint64_t height, int bpp,
                     struct fb_info *fbs, size_t fbs_count) {
    if (gop->mode == NULL) {
        return false;
    }

    efi_status status;

    if (!mode_to_fb_info(ret, gop, mode)) {
        return false;
    }

    if (width != 0 && height != 0 && bpp != 0) {
        if (ret->framebuffer_width != width
         || ret->framebuffer_height != height
         || ret->framebuffer_bpp != bpp) {
            return false;
        }
    }

    if (gop_force_16) {
        if (ret->framebuffer_width >= 65536
         || ret->framebuffer_height >= 65536
         || ret->framebuffer_pitch >= 65536) {
            return false;
        }
    }

    for (size_t i = 0; i < fbs_count; i++) {
        if (gop->mode->frame_buffer_base == fbs[i].framebuffer_addr) {
            return false;
        }
    }

    printv("gop: Found matching mode %X, attempting to set...\n", (uint64_t)mode);

    if (mode == gop->mode->mode) {
        printv("gop: Mode was already set, perfect!\n");
    } else {
        status = gop->set_mode(gop, mode);

        if (status) {
            printv("gop: Failed to set video mode %X, moving on...\n", (uint64_t)mode);
            return false;
        }
    }

    if (gop->mode == NULL || gop->mode->info == NULL) {
        return false;
    }

    // Recalculate pitch from gop->Mode->Info, as some firmware (e.g. Apple
    // Macs) report incorrect PixelsPerScanLine via QueryMode.
    ret->framebuffer_pitch = gop->mode->info->pixels_per_scan_line * (ret->framebuffer_bpp / 8);

    if (!validate_pitch(ret, mode)) {
        return false;
    }

    ret->framebuffer_addr = gop->mode->frame_buffer_base;
    if (ret->framebuffer_addr == 0) {
        return false;
    }

    for (size_t i = 0; i < fbs_count; i++) {
        if (ret->framebuffer_addr == fbs[i].framebuffer_addr) {
            return false;
        }
    }

    return true;
}

static struct fb_info *get_mode_list(size_t *count, struct efi_graphics_output_protocol *gop) {
    size_t modes_count = gop->mode->max_mode;

    struct fb_info *ret = ext_mem_alloc_counted(modes_count, sizeof(struct fb_info));

    size_t actual_count = 0;
    for (size_t i = 0; i < modes_count; i++) {
        if (mode_to_fb_info(&ret[actual_count], gop, i)) {
            actual_count++;
        }
    }

    struct fb_info *tmp = ext_mem_alloc_counted(actual_count, sizeof(struct fb_info));
    memcpy(tmp, ret, actual_count * sizeof(struct fb_info));

    pmm_free(ret, modes_count * sizeof(struct fb_info));
    ret = tmp;

    *count = actual_count;
    return ret;
}

#define MAX_PRESET_MODES 128
no_unwind static int preset_modes[MAX_PRESET_MODES];
no_unwind static bool preset_modes_initialised = false;

void init_gop(struct fb_info **ret, size_t *_fbs_count,
              uint64_t target_width, uint64_t target_height, uint16_t target_bpp) {
    if (preset_modes_initialised == false) {
        for (size_t i = 0; i < MAX_PRESET_MODES; i++) {
            preset_modes[i] = -1;
        }
        preset_modes_initialised = true;
    }

    efi_status status;

    efi_handle tmp_handles[1];

    efi_handle *handles = tmp_handles;
    size_t handles_size = sizeof(efi_handle);
    struct efi_guid gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;

    status = gBS->locate_handle(EFI_BY_PROTOCOL, &gop_guid, NULL, &handles_size, handles);

    if (status != EFI_SUCCESS && status != EFI_BUFFER_TOO_SMALL) {
        *ret = NULL;
        *_fbs_count = 0;
        return;
    }

    size_t handles_alloc = handles_size;
    handles = ext_mem_alloc(handles_alloc);

    status = gBS->locate_handle(EFI_BY_PROTOCOL, &gop_guid, NULL, &handles_size, handles);
    if (status != EFI_SUCCESS) {
        pmm_free(handles, handles_alloc);
        *ret = NULL;
        *_fbs_count = 0;
        return;
    }

    size_t handles_count = handles_size / sizeof(efi_handle);

    // A handle without a device path is not a display's own, but may share the
    // display's framebuffer. It comes last, so as not to be taken in its place
    // and hide its EDID.
    size_t displays_count = 0;
    for (size_t i = 0; i < handles_count; i++) {
        struct efi_guid path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
        void *path = NULL;

        if (gBS->handle_protocol(handles[i], &path_guid, &path) != EFI_SUCCESS) {
            continue;
        }

        efi_handle display = handles[i];
        memmove(
            &handles[displays_count + 1], &handles[displays_count],
            (i - displays_count) * sizeof(efi_handle)
        );
        handles[displays_count++] = display;
    }

    *ret = ext_mem_alloc_counted(handles_count, sizeof(struct fb_info));

    const struct resolution fallback_resolutions[] = {
        { 0,    0,   0  },   // Overridden by EDID
        { 0,    0,   0  },   // Overridden by preset
        { 1024, 768, 32 },
        { 800,  600, 32 },
        { 640,  480, 32 },
        { 1024, 768, 24 },
        { 800,  600, 24 },
        { 640,  480, 24 },
        { 1024, 768, 16 },
        { 800,  600, 16 },
        { 640,  480, 16 }
    };

    size_t fbs_count = 0;
    for (size_t i = 0; i < handles_count && i < MAX_PRESET_MODES; i++) {
        struct fb_info *fb = &(*ret)[fbs_count];

        uint64_t _target_width = target_width;
        uint64_t _target_height = target_height;
        uint64_t _target_bpp = target_bpp;

        struct efi_graphics_output_protocol *gop;

        status = gBS->handle_protocol(handles[i], &gop_guid, (void **)&gop);
        if (status != EFI_SUCCESS) {
            continue;
        }

        // A GOP with no modes has none to query (UEFI 2.11 section 12.9.2.1),
        // and the firmware of some GPUs with no display attached returns
        // EFI_SUCCESS from QueryMode() for it without writing its outputs.
        if (gop->mode != NULL && gop->mode->max_mode == 0) {
            printv("gop: No modes, skipping this GOP.\n");
            continue;
        }

        struct efi_graphics_output_mode_information *mode_info;

        status = query_mode(gop, gop->mode == NULL ? 0 : gop->mode->mode, &mode_info);

        if (status == EFI_NOT_STARTED) {
            if (fbs_count > 0) {
                continue;
            }
            status = gop->set_mode(gop, 0);
            if (status) {
                continue;
            }
            status = query_mode(gop, gop->mode == NULL ? 0 : gop->mode->mode, &mode_info);
        }

        if (status) {
            continue;
        }

        uint32_t mode_width = mode_info->horizontal_resolution;
        uint32_t mode_height = mode_info->vertical_resolution;

        if (gop->mode == NULL) {
            gBS->free_pool(mode_info);
            continue;
        }

        if (mode_info != gop->mode->info) {
            gBS->free_pool(mode_info);
        }

        // A GPU with no display attached can report a 0x0 current mode. There
        // is nothing to draw on, so leave it be.
        if (mode_width == 0 || mode_height == 0) {
            printv("gop: Current mode is 0x0, skipping this GOP.\n");
            continue;
        }

        if (preset_modes[i] == -1) {
            preset_modes[i] = gop->mode->mode;
        }

        fb->edid = get_edid_info(handles[i]);

        size_t modes_count = gop->mode->max_mode;

        size_t current_fallback = 0;

        if (!_target_width || !_target_height || !_target_bpp) {
            goto fallback;
        } else {
            printv("gop: Requested resolution of %Ux%Ux%U\n",
                   _target_width, _target_height, _target_bpp);
        }

retry:
        for (size_t j = 0; j < modes_count; j++) {
            if (try_mode(fb, gop, j, _target_width, _target_height, _target_bpp, *ret, fbs_count)) {
                goto success;
            }
        }

fallback:
        if (current_fallback == 0) {
            current_fallback++;

            if (fb->edid != NULL) {
                uint64_t edid_width = (uint64_t)fb->edid->det_timing_desc1[2];
                         edid_width += ((uint64_t)fb->edid->det_timing_desc1[4] & 0xf0) << 4;
                uint64_t edid_height = (uint64_t)fb->edid->det_timing_desc1[5];
                         edid_height += ((uint64_t)fb->edid->det_timing_desc1[7] & 0xf0) << 4;
                if (edid_width >= mode_width
                 && edid_height >= mode_height) {
                    _target_width = edid_width;
                    _target_height = edid_height;
                    _target_bpp = 32;
                    goto retry;
                }
            }
        }

        if (current_fallback == 1) {
            current_fallback++;

            if (try_mode(fb, gop, preset_modes[i], 0, 0, 0, *ret, fbs_count)) {
                goto success;
            }
        }

        if (current_fallback < SIZEOF_ARRAY(fallback_resolutions)) {
            _target_width = fallback_resolutions[current_fallback].width;
            _target_height = fallback_resolutions[current_fallback].height;
            _target_bpp = fallback_resolutions[current_fallback].bpp;

            current_fallback++;
            goto retry;
        }

        if (fb->edid != NULL) {
            pmm_free(fb->edid, sizeof(struct edid_info_struct));
            fb->edid = NULL;
        }

        continue;

success:;
        size_t mode_count;
        fb->mode_list = get_mode_list(&mode_count, gop);
        fb->mode_count = mode_count;

        fbs_count++;
    }

    pmm_free(handles, handles_alloc);

    if (fbs_count == 0) {
        pmm_free(*ret, handles_count * sizeof(struct fb_info));
        *ret = NULL;
    }

    gop_force_16 = false;

    *_fbs_count = fbs_count;
}

#endif
