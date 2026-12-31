#ifndef LIB__FB_H
#define LIB__FB_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <drivers/edid.h>

struct resolution {
    uint64_t width;
    uint64_t height;
    uint16_t bpp;
};

struct fb_info {
    uint64_t framebuffer_pitch;
    uint64_t framebuffer_width;
    uint64_t framebuffer_height;
    uint16_t framebuffer_bpp;
    uint8_t memory_model;
    uint8_t red_mask_size;
    uint8_t red_mask_shift;
    uint8_t green_mask_size;
    uint8_t green_mask_shift;
    uint8_t blue_mask_size;
    uint8_t blue_mask_shift;

    uint64_t framebuffer_addr;

    struct edid_info_struct *edid;
    size_t edid_size;

    uint64_t mode_count;
    struct fb_info *mode_list;

    // The clockwise turn, one of FLANTERM_FB_ROTATE_*, that what is drawn
    // needs to look upright.
    int upright_rotation;
};

// The framebuffers as they are laid out, whatever fb_init() handed its caller.
extern struct fb_info *fb_fbs;
extern size_t fb_fbs_count;

// Without corrected, *ret describes the framebuffers as the firmware reports
// them, for a kernel that corrects what the firmware is known to misreport
// itself.
void fb_init(struct fb_info **ret, size_t *_fbs_count,
             uint64_t target_width, uint64_t target_height, uint16_t target_bpp,
             bool preserve_screen, bool keep_wc, bool corrected);

void fb_clear(struct fb_info *fb);

bool fb_flush_reliable(void);

// False means no mechanism exists, not that a flush was attempted and failed.
bool fb_flush(volatile void *base, size_t length);

// flanterm's callback type has no return value.
void fb_flush_cb(volatile void *base, size_t length);

#endif
