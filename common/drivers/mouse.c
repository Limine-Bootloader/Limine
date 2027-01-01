#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <drivers/mouse.h>
#include <lib/config.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/term.h>
#include <mm/pmm.h>
#include <flanterm.h>
#include <flanterm_backends/fb.h>
#if defined(BIOS)
#   include <lib/real.h>
#   include <sys/cpu.h>
#elif defined(UEFI)
#   include <efi.h>
#endif

static bool mouse_active = false;

// Pointer position is in the resolution of 1/256th of a terminal cell. The
// position and visibility survive the menu data rewind so that the pointer does not
// jump.
static no_unwind int64_t pos_x, pos_y;
static no_unwind int64_t initial_x, initial_y;
static no_unwind bool pointer_pos_valid = false;

// The pointer stays hidden until the mouse is first used; a plugged
// in but unused mouse does not clutter the menu.
static no_unwind bool pointer_shown = false;

static bool left_down, right_down;

// A click is only reported for a press+release pair where the press edge was
// observed after the last flush; this stops clicks buffered before a failed
// boot from being replayed once the menu is re-entered.
static bool seen_released;
static bool press_seen;
static size_t press_row;

static bool moved_pending;
static bool click_pending;
static size_t click_cell_x, click_cell_y;
static int wheel_pending;

static void reset_transient_state(void) {
    moved_pending = false;
    click_pending = false;
    wheel_pending = 0;
    press_seen = false;
    seen_released = !left_down;
}

static void clamp_pointer(void) {
    int64_t max_x = (int64_t)terms[0]->cols * 256 - 1;
    int64_t max_y = (int64_t)terms[0]->rows * 256 - 1;

    if (pos_x < 0) {
        pos_x = 0;
    } else if (pos_x > max_x) {
        pos_x = max_x;
    }
    if (pos_y < 0) {
        pos_y = 0;
    } else if (pos_y > max_y) {
        pos_y = max_y;
    }
}

static void place_pointer(void) {
    if (terms_i == 0) {
        return;
    }
    if (pointer_pos_valid) {
        clamp_pointer();
        return;
    }
    pointer_pos_valid = true;
    pos_x = (int64_t)(terms[0]->cols / 2) * 256;
    pos_y = (int64_t)(terms[0]->rows / 2) * 256;
    initial_x = pos_x;
    initial_y = pos_y;
}

static int move_by(int64_t dx, int64_t dy) {
    if (terms_i == 0) {
        return 0;
    }

    int64_t old_x = pos_x, old_y = pos_y;

    pos_x += dx;
    pos_y += dy;
    clamp_pointer();

    // Allow initial jitter within one cell before activating the pointer.
    if (!pointer_shown
     && pos_x - initial_x > -256 && pos_x - initial_x < 256
     && pos_y - initial_y > -256 && pos_y - initial_y < 256) {
        return 0;
    }

    if (pos_x != old_x || pos_y != old_y) {
        moved_pending = true;
        pointer_shown = true;
        return MOUSE_EVENT_MOVE;
    }
    return 0;
}

static int update_buttons(bool left, bool right) {
    int ev = 0;

    if (left != left_down) {
        ev |= MOUSE_EVENT_BUTTON;
        pointer_shown = true;
        if (left) {
            if (seen_released) {
                press_seen = true;
                press_row = pos_y >> 8;
            }
        } else {
            if (press_seen && press_row == (size_t)(pos_y >> 8)) {
                click_pending = true;
                click_cell_x = pos_x >> 8;
                click_cell_y = pos_y >> 8;
            }
            press_seen = false;
        }
        left_down = left;
    }
    if (!left) {
        seen_released = true;
    }

    if (right != right_down) {
        ev |= MOUSE_EVENT_BUTTON;
        pointer_shown = true;
        right_down = right;
    }

    return ev;
}

static int wheel_by(int steps) {
    if (steps == 0) {
        return 0;
    }
    wheel_pending += steps;
    pointer_shown = true;
    return MOUSE_EVENT_WHEEL;
}

static bool mouse_config_disabled(void) {
    char *conf = config_get_value(NULL, 0, "MOUSE");
    return conf != NULL && strcmp(conf, "no") == 0;
}

bool mouse_present(void) {
    return mouse_active;
}

bool mouse_state_pending(void) {
    return mouse_active && (moved_pending || click_pending || wheel_pending != 0);
}

void mouse_get_state(struct mouse_state *state) {
    state->x = pos_x >> 8;
    state->y = pos_y >> 8;
    state->wheel = wheel_pending;
    state->moved = moved_pending;
    state->click = click_pending;
    state->click_x = click_cell_x;
    state->click_y = click_cell_y;

    wheel_pending = 0;
    moved_pending = false;
    click_pending = false;
}

#define POINTER_W 16
#define POINTER_H 16
#define POINTER_HOT_X 0
#define POINTER_HOT_Y 0

static const char *pointer_shape[POINTER_H] = {
    "#               ",
    "##              ",
    "#.#             ",
    "#..#            ",
    "#...#           ",
    "#....#          ",
    "#.....#         ",
    "#......#        ",
    "#.......#       ",
    "#........#      ",
    "#......##       ",
    "#...#..#        ",
    "#.## #..#       ",
    "##   #..#       ",
    "      #..#      ",
    "      ####      ",
};

struct pointer_backing {
    struct flanterm_fb_context *fb_ctx;
    uint32_t *pixels;
    size_t pixels_size;
    bool drawn;
    size_t x, y, w, h;
};

static struct pointer_backing *backings;
static size_t backings_count;

static void free_backings(void) {
    if (backings == NULL) {
        return;
    }
    for (size_t i = 0; i < backings_count; i++) {
        if (backings[i].pixels != NULL) {
            pmm_free(backings[i].pixels, backings[i].pixels_size);
        }
    }
    pmm_free(backings, backings_count * sizeof(struct pointer_backing));
    backings = NULL;
    backings_count = 0;
}

static void init_backings(void) {
    free_backings();

    backings_count = terms_i;
    backings = ext_mem_alloc_counted(backings_count, sizeof(struct pointer_backing));

    for (size_t i = 0; i < terms_i; i++) {
        if (term_backend != GTERM) {
            continue;
        }
        struct flanterm_fb_context *ctx = (struct flanterm_fb_context *)terms[i];
        backings[i].fb_ctx = ctx;
        backings[i].pixels_size = POINTER_W * ctx->font_scale_x
                                * POINTER_H * ctx->font_scale_y
                                * sizeof(uint32_t);
        backings[i].pixels = ext_mem_alloc(backings[i].pixels_size);
    }
}

// The sprite bypasses flanterm to write the framebuffer directly, so it has to
// apply the same rotation flanterm does. Logical coordinates in, physical out.
static void pointer_phys(struct flanterm_fb_context *ctx, size_t x, size_t y,
                         size_t *px, size_t *py) {
    switch (ctx->rotation) {
        default:
        case FLANTERM_FB_ROTATE_0: {
            *px = x;
            *py = y;
            break;
        }
        case FLANTERM_FB_ROTATE_90: {
            *px = ctx->height - 1 - y;
            *py = x;
            break;
        }
        case FLANTERM_FB_ROTATE_180: {
            *px = ctx->width - 1 - x;
            *py = ctx->height - 1 - y;
            break;
        }
        case FLANTERM_FB_ROTATE_270: {
            *px = y;
            *py = ctx->width - 1 - x;
            break;
        }
    }
}

// A logical row is only contiguous at 0 and 180, so flush by physical row.
static void pointer_flush_box(struct flanterm_fb_context *ctx,
                              size_t x, size_t y, size_t w, size_t h) {
    if (ctx->flush_callback == NULL || w == 0 || h == 0) {
        return;
    }

    size_t stride = ctx->pitch / sizeof(uint32_t);
    size_t ax, ay, bx, by;
    pointer_phys(ctx, x, y, &ax, &ay);
    pointer_phys(ctx, x + w - 1, y + h - 1, &bx, &by);

    size_t x0 = ax < bx ? ax : bx, x1 = ax < bx ? bx : ax;
    size_t y0 = ay < by ? ay : by, y1 = ay < by ? by : ay;

    for (size_t py = y0; py <= y1; py++) {
        ctx->flush_callback(ctx->framebuffer + py * stride + x0,
                            (x1 - x0 + 1) * sizeof(uint32_t));
    }
}

static void pointer_erase_sprite(struct pointer_backing *bk) {
    struct flanterm_fb_context *ctx = bk->fb_ctx;

    if (!bk->drawn) {
        return;
    }
    bk->drawn = false;

    size_t stride = ctx->pitch / sizeof(uint32_t);

    for (size_t row = 0; row < bk->h; row++) {
        for (size_t col = 0; col < bk->w; col++) {
            size_t fbx, fby;
            pointer_phys(ctx, bk->x + col, bk->y + row, &fbx, &fby);
            ctx->framebuffer[fby * stride + fbx] = bk->pixels[row * bk->w + col];
        }
    }

    pointer_flush_box(ctx, bk->x, bk->y, bk->w, bk->h);
}

static void pointer_draw_sprite(struct pointer_backing *bk) {
    struct flanterm_fb_context *ctx = bk->fb_ctx;

    size_t sx = ctx->font_scale_x, sy = ctx->font_scale_y;

    // Anchor the arrow tip on the pointer position
    int64_t px = (int64_t)(ctx->offset_x + (size_t)pos_x * ctx->glyph_width / 256)
               - (int64_t)(POINTER_HOT_X * sx);
    int64_t py = (int64_t)(ctx->offset_y + (size_t)pos_y * ctx->glyph_height / 256)
               - (int64_t)(POINTER_HOT_Y * sy);
    size_t clip_x = px < 0 ? -px : 0;
    size_t clip_y = py < 0 ? -py : 0;
    size_t x = px < 0 ? 0 : (size_t)px;
    size_t y = py < 0 ? 0 : (size_t)py;

    if (x >= ctx->width || y >= ctx->height
     || clip_x >= POINTER_W * sx || clip_y >= POINTER_H * sy) {
        return;
    }

    // Flanterm points each shift at the top 8 bits of its channel.
    uint32_t white = (0xffu << ctx->red_mask_shift)
                   | (0xffu << ctx->green_mask_shift)
                   | (0xffu << ctx->blue_mask_shift);
    uint32_t black = 0;

    size_t w = POINTER_W * sx - clip_x, h = POINTER_H * sy - clip_y;
    if (x + w > ctx->width) {
        w = ctx->width - x;
    }
    if (y + h > ctx->height) {
        h = ctx->height - y;
    }

    bk->x = x;
    bk->y = y;
    bk->w = w;
    bk->h = h;

    size_t stride = ctx->pitch / sizeof(uint32_t);

    for (size_t row = 0; row < h; row++) {
        const char *shape_row = pointer_shape[(row + clip_y) / sy];
        for (size_t col = 0; col < w; col++) {
            size_t fbx, fby;
            pointer_phys(ctx, x + col, y + row, &fbx, &fby);
            volatile uint32_t *pixel = ctx->framebuffer + fby * stride + fbx;
            bk->pixels[row * w + col] = *pixel;
            char c = shape_row[(col + clip_x) / sx];
            if (c == '#') {
                *pixel = black;
            } else if (c == '.') {
                *pixel = white;
            }
        }
    }

    pointer_flush_box(ctx, x, y, w, h);

    bk->drawn = true;
}

void mouse_erase_pointer(void) {
    if (!mouse_active) {
        return;
    }
    for (size_t i = 0; i < backings_count && i < terms_i; i++) {
        if (backings[i].pixels != NULL) {
            pointer_erase_sprite(&backings[i]);
        } else {
            terms[i]->cursor_enabled = false;
        }
    }
}

static void render_pointer(bool sprites_only) {
    if (!mouse_active || !pointer_shown) {
        return;
    }
    for (size_t i = 0; i < backings_count && i < terms_i; i++) {
        if (backings[i].pixels != NULL) {
            pointer_erase_sprite(&backings[i]);
            pointer_draw_sprite(&backings[i]);
        } else if (!sprites_only) {
            flanterm_set_cursor_pos(terms[i], pos_x >> 8, pos_y >> 8);
            terms[i]->cursor_enabled = true;
            terms[i]->double_buffer_flush(terms[i]);
        }
    }
}

void mouse_render_pointer(void) {
    render_pointer(false);
}

void mouse_render_pointer_overlay(void) {
    render_pointer(true);
}

#if defined(BIOS)

#define I8042_DATA 0x60
#define I8042_STATUS 0x64
#define I8042_COMMAND 0x64

#define I8042_STATUS_OUT_FULL 0x01
#define I8042_STATUS_IN_FULL 0x02
#define I8042_STATUS_AUX_DATA 0x20

#define COMMAND_BYTE_KEYBOARD_OFF 0x10

// Default PS/2 resolution is 4 counts/mm; use 8 counts (2mm) per cell
// horizontally and 16 counts (4mm) vertically.
#define COUNTS_TO_FIXED_X(d) ((int64_t)(d) * 256 / 8)
#define COUNTS_TO_FIXED_Y(d) ((int64_t)(d) * 256 / 16)

static bool wheel_packets;
static uint8_t packet[4];
static size_t packet_index;
// The firmware's byte exists nowhere else once the modified one is written,
// so it has to outlive the state rewind that the rest of this file relies on.
static no_unwind uint8_t saved_command_byte;
static no_unwind bool have_saved_command_byte;
// Whether the firmware left the keyboard enabled.
static bool keyboard_was_enabled;

static bool i8042_wait_write(void) {
    for (size_t i = 0; i < 10000; i++) {
        if ((inb(I8042_STATUS) & I8042_STATUS_IN_FULL) == 0) {
            return true;
        }
        stall(10);
    }
    return false;
}

static bool i8042_command(uint8_t command) {
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_COMMAND, command);
    return true;
}

static int i8042_read_data(bool *is_aux) {
    for (size_t i = 0; i < 10000; i++) {
        uint8_t status = inb(I8042_STATUS);
        if (status & I8042_STATUS_OUT_FULL) {
            *is_aux = (status & I8042_STATUS_AUX_DATA) != 0;
            return inb(I8042_DATA);
        }
        stall(10);
    }
    return -1;
}

// A byte that is not from the mouse.
static int i8042_read_answer(size_t tries) {
    for (size_t i = 0; i < tries; i++) {
        uint8_t status = inb(I8042_STATUS);
        if ((status & I8042_STATUS_OUT_FULL) != 0) {
            uint8_t b = inb(I8042_DATA);
            if ((status & I8042_STATUS_AUX_DATA) == 0) {
                return b;
            }
        }
        stall(10);
    }
    return -1;
}

static int aux_read(void) {
    // Discard interleaved keyboard bytes, only mouse init reads these.
    for (size_t i = 0; i < 16; i++) {
        bool is_aux;
        int b = i8042_read_data(&is_aux);
        if (b == -1) {
            return -1;
        }
        if (is_aux) {
            return b;
        }
    }
    return -1;
}

static bool aux_write(uint8_t val) {
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_COMMAND, 0xd4);
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_DATA, val);
    return true;
}

static bool aux_command(uint8_t val) {
    if (!aux_write(val)) {
        return false;
    }
    // Tolerate stale motion bytes queued ahead of the acknowledge.
    for (size_t i = 0; i < 64; i++) {
        int b = aux_read();
        if (b == -1 || b == 0xfe || b == 0xfc) {
            return false;
        }
        if (b == 0xfa) {
            return true;
        }
    }
    return false;
}

static void aux_drain(void) {
    size_t idle_us = 0;

    for (size_t i = 0; i < 512 && idle_us < 5000; i++) {
        if (inb(I8042_STATUS) & I8042_STATUS_OUT_FULL) {
            inb(I8042_DATA);
            idle_us = 0;
            continue;
        }
        stall(100);
        idle_us += 100;
    }

    packet_index = 0;
}

// Has the BIOS take the keys that wait or are on their way, and on request
// disables the keyboard, which then holds further ones back: during an
// exchange with the mouse, they would be lost.
static void keyboard_settle(bool disable) {
    for (size_t i = 0; i < 16; i++) {
        // The BIOS may enable the keyboard around taking a key.
        if (disable && !i8042_command(0xad)) {
            return;
        }
        // A byte that was on its way can still arrive.
        stall(2000);
        uint8_t status = inb(I8042_STATUS);
        if ((status & I8042_STATUS_OUT_FULL) == 0) {
            return;
        }
        if ((status & I8042_STATUS_AUX_DATA) != 0) {
            inb(I8042_DATA);
            continue;
        }
        // Interrupts are on during a BIOS call, so IRQ 1 has the BIOS take it.
        struct rm_regs r = { .eax = 0x0200 };
        rm_int(0x16, &r, &r);
    }
    // What the BIOS never takes would pass for an answer.
    aux_drain();
}

static void keyboard_restore(void) {
    if (keyboard_was_enabled) {
        i8042_command(0xae);
    }
}

// Saves the command byte as the firmware left it, disables the keyboard, and
// returns the byte as it then is, or -1. It has to be read before that, for
// whether the keyboard was enabled, but keys can arrive beside that answer.
static int save_command_byte(void) {
    uint8_t bytes[16];
    size_t count = 0, saved = 0;

    keyboard_was_enabled = false;
    keyboard_settle(false);
    int b = i8042_command(0x20) ? i8042_read_answer(10000) : -1;
    if (b == -1) {
        return -1;
    }
    i8042_command(0xad);
    while (b != -1 && count < sizeof(bytes)) {
        bytes[count++] = b;
        b = i8042_read_answer(200);
    }
    // No key was on its way, so only an enabled keyboard can have sent more.
    keyboard_was_enabled = count > 1 || (bytes[0] & COMMAND_BYTE_KEYBOARD_OFF) == 0;

    // This answer comes alone, and tells which byte was the first one.
    b = i8042_command(0x20) ? i8042_read_answer(10000) : -1;
    if (b == -1) {
        return -1;
    }
    saved_command_byte = b & ~COMMAND_BYTE_KEYBOARD_OFF;
    if (!keyboard_was_enabled) {
        saved_command_byte |= COMMAND_BYTE_KEYBOARD_OFF;
    }
    while (saved < count && bytes[saved] != saved_command_byte) {
        saved++;
    }
    if (saved == count) {
        // Only keys came.
        keyboard_was_enabled = true;
        return -1;
    }
    have_saved_command_byte = true;

    // The rest are keys, which the controller hands out again.
    for (size_t i = 0; i < count; i++) {
        if (i != saved && i8042_command(0xd2) && i8042_wait_write()) {
            outb(I8042_DATA, bytes[i]);
            keyboard_settle(true);
        }
    }
    return b;
}

static bool restore_command_byte(void) {
    if (!have_saved_command_byte) {
        return true;
    }
    have_saved_command_byte = false;
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_COMMAND, 0x60);
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_DATA, saved_command_byte);
    return true;
}

static bool aux_init(void) {
    bool is_aux;
    int b;

    int command_byte = save_command_byte();
    if (command_byte == -1) {
        return false;
    }
    aux_drain();

    // Aux interface test
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_COMMAND, 0xa9);
    // Some controllers answer 0xfa rather than 0x00 for a working port.
    b = i8042_read_data(&is_aux);
    if (b != 0x00 && b != 0xfa) {
        return false;
    }

    // Aux IRQ off (bit 1) so the BIOS cannot steal packets
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_COMMAND, 0x60);
    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_DATA, (command_byte & ~0x22));

    if (!i8042_wait_write()) {
        return false;
    }
    outb(I8042_COMMAND, 0xa8);

    if (!aux_command(0xf5)) {
        return false;
    }
    aux_drain();
    if (!aux_command(0xf6)) {
        return false;
    }

    // IntelliMouse magic sample rate sequence to unlock the wheel.
    // from here: https://wiki.osdev.org/PS/2_Mouse
    wheel_packets = false;
    if (aux_command(0xf3) && aux_command(200)
     && aux_command(0xf3) && aux_command(100)
     && aux_command(0xf3) && aux_command(80)
     && aux_command(0xf2)) {
        wheel_packets = aux_read() == 3;
    }

    // Seed current button state so a button held across a failed boot does
    // not turn into a click on release
    left_down = false;
    right_down = false;
    if (aux_command(0xe9)) {
        b = aux_read();
        if (b != -1) {
            // The status byte orders the buttons unlike a movement packet.
            left_down = (b & 0x04) != 0;
            right_down = (b & 0x01) != 0;
        }
        aux_read();
        aux_read();
    }

    if (!aux_command(0xf4)) {
        return false;
    }

    aux_drain();
    return true;
}

bool mouse_init(void) {
    mouse_deinit();

    if (mouse_config_disabled() || terms_i == 0) {
        return false;
    }

    if (inb(I8042_STATUS) == 0xff) {
        return false;
    }

    bool found = aux_init();
    if (!found) {
        restore_command_byte();
    }
    keyboard_restore();
    if (!found) {
        return false;
    }

    reset_transient_state();
    place_pointer();
    moved_pending = pointer_shown;
    init_backings();
    mouse_active = true;
    return true;
}

void mouse_stop(void) {
    if (mouse_active) {
        mouse_erase_pointer();
        mouse_active = false;
        keyboard_settle(true);
        aux_command(0xf5);
        aux_drain();
        keyboard_restore();
    }
    restore_command_byte();
}

void mouse_deinit(void) {
    mouse_stop();
    free_backings();
}

static int process_packet_byte(uint8_t b) {
    // First byte of a packet must have bit 3 set; drop bytes until it does
    // so that a missed byte resynchronises the stream.
    if (packet_index == 0 && (b & 0x08) == 0) {
        return 0;
    }

    packet[packet_index++] = b;
    if (packet_index < (wheel_packets ? 4u : 3u)) {
        return 0;
    }
    packet_index = 0;

    int ev = 0;

    if ((packet[0] & 0xc0) == 0) {
        int dx = packet[1] - ((packet[0] << 4) & 0x100);
        int dy = packet[2] - ((packet[0] << 3) & 0x100);
        // PS/2 positive Y means "up", screen Y grows downwards.
        ev |= move_by(COUNTS_TO_FIXED_X(dx), COUNTS_TO_FIXED_Y(-dy));
    }

    ev |= update_buttons((packet[0] & 0x01) != 0, (packet[0] & 0x02) != 0);

    if (wheel_packets) {
        ev |= wheel_by((int8_t)packet[3]);
    }

    return ev;
}

int mouse_process_pending(void) {
    int ev = 0;

    if (!mouse_active) {
        return 0;
    }

    for (size_t i = 0; i < 256; i++) {
        uint8_t status = inb(I8042_STATUS);
        if ((status & (I8042_STATUS_OUT_FULL | I8042_STATUS_AUX_DATA))
         != (I8042_STATUS_OUT_FULL | I8042_STATUS_AUX_DATA)) {
            break;
        }
        ev |= process_packet_byte(inb(I8042_DATA));
    }

    return ev;
}

void mouse_flush(void) {
    if (!mouse_active) {
        return;
    }
    keyboard_settle(true);
    aux_drain();
    keyboard_restore();
    reset_transient_state();
}

#elif defined(UEFI)

#define MAX_POINTERS 8

// 2mm per cell horizontally, 4mm per cell vertically.
#define MM_PER_CELL_X 2
#define MM_PER_CELL_Y 4

struct pointer_source {
    struct efi_guid guid;
    void *console;
    bool poll;
};

static struct pointer_source relative = { .guid = EFI_SIMPLE_POINTER_PROTOCOL_GUID };
static struct pointer_source absolute = { .guid = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID };
static const struct pointer_source *left_source;
static uintptr_t left_device;

// A driver can close WaitForInput and free its interface in WaitForEvent().
// Only wait on the console splitter. Find and read individual pointers at
// TPL_CALLBACK to defer disconnection until the read finishes.
static size_t locate_pointers(struct pointer_source *source, void *out[static MAX_POINTERS]) {
    if (source->console != NULL) {
        out[0] = source->console;
        return 1;
    }

    struct efi_guid *guid = &source->guid;
    efi_handle local[MAX_POINTERS], *handles = local;
    size_t size = sizeof(local);
    efi_status status = gBS->locate_handle(EFI_BY_PROTOCOL, guid, NULL, &size, handles);
    size_t count = size / sizeof(efi_handle);
    if (status == EFI_BUFFER_TOO_SMALL) {
        status = gBS->locate_handle_buffer(EFI_BY_PROTOCOL, guid, NULL, &count, &handles);
    }
    if (status != EFI_SUCCESS) {
        count = 0;
    }

    bool left_present = false;
    size_t n = 0;
    for (size_t i = 0; i < count && n < MAX_POINTERS; i++) {
        if (gBS->handle_protocol(handles[i], guid, &out[n]) == EFI_SUCCESS) {
            if ((uintptr_t)out[n] == left_device) {
                left_present = true;
            }
            n++;
        }
    }
    if (status == EFI_SUCCESS && handles != local) {
        gBS->free_pool(handles);
    }
    if (left_down && source == left_source && !left_present) {
        left_down = false;
        press_seen = false;
    }
    return n;
}

static size_t drain_pointers(struct pointer_source *source, bool reset) {
    if (reset) {
        void *iface;
        source->console = NULL;
        if (gST->console_in_handle != NULL
         && gBS->handle_protocol(gST->console_in_handle, &source->guid, &iface) == EFI_SUCCESS) {
            source->console = iface;
        }
    }

    void *pointers[MAX_POINTERS];
    efi_tpl tpl = EFI_TPL_APPLICATION;
    if (source->console == NULL) {
        tpl = gBS->raise_tpl(EFI_TPL_CALLBACK);
    }
    size_t count = locate_pointers(source, pointers);
    for (size_t i = 0; i < count; i++) {
        if (source == &relative) {
            struct efi_simple_pointer_protocol *p = pointers[i];
            if (reset) {
                p->reset(p, false);
            }
            // GetState() reports motion since its last call (UEFI 2.11 section
            // 12.5.3), which Reset() is not said to clear.
            struct efi_simple_pointer_state state;
            p->get_state(p, &state);
        } else {
            struct efi_absolute_pointer_protocol *p = pointers[i];
            if (reset) {
                p->reset(p, false);
            } else {
                struct efi_absolute_pointer_state state;
                p->get_state(p, &state);
            }
        }
    }
    if (source->console == NULL) {
        gBS->restore_tpl(tpl);
    }
    if (reset) {
        source->poll = source->console == NULL && count != 0;
    }
    return count;
}

bool mouse_init(void) {
    mouse_deinit();

    if (mouse_config_disabled() || terms_i == 0 || efi_boot_services_exited) {
        return false;
    }

    size_t rel_count = drain_pointers(&relative, true);
    size_t abs_count = drain_pointers(&absolute, true);
    if (rel_count + abs_count == 0) {
        return false;
    }

    left_down = false;
    right_down = false;
    reset_transient_state();
    seen_released = false;
    place_pointer();
    moved_pending = pointer_shown;
    init_backings();
    mouse_active = true;
    return true;
}

void mouse_deinit(void) {
    if (mouse_active) {
        mouse_erase_pointer();
    }
    mouse_active = false;
    free_backings();
}

bool mouse_get_efi_events(efi_event events[static 2]) {
    if (!mouse_active) {
        return false;
    }
    struct efi_simple_pointer_protocol *rel = relative.console;
    struct efi_absolute_pointer_protocol *tablet = absolute.console;
    events[0] = rel != NULL ? rel->wait_for_input : NULL;
    events[1] = tablet != NULL ? tablet->wait_for_input : NULL;
    return relative.poll || absolute.poll;
}

// The inverse of pointer_phys(): physical coordinates in, logical out.
static void pointer_logical(struct flanterm_fb_context *ctx, size_t px, size_t py,
                            size_t *x, size_t *y) {
    switch (ctx->rotation) {
        default:
        case FLANTERM_FB_ROTATE_0: {
            *x = px;
            *y = py;
            break;
        }
        case FLANTERM_FB_ROTATE_90: {
            *x = py;
            *y = ctx->height - 1 - px;
            break;
        }
        case FLANTERM_FB_ROTATE_180: {
            *x = ctx->width - 1 - px;
            *y = ctx->height - 1 - py;
            break;
        }
        case FLANTERM_FB_ROTATE_270: {
            *x = ctx->width - 1 - py;
            *y = px;
            break;
        }
    }
}

static int set_absolute_position(struct efi_absolute_pointer_mode *mode,
                                 struct efi_absolute_pointer_state *state) {
    if (terms_i == 0
     || mode->absolute_max_x <= mode->absolute_min_x
     || mode->absolute_max_y <= mode->absolute_min_y) {
        return 0;
    }

    uint64_t abs_x = state->current_x - mode->absolute_min_x;
    uint64_t abs_y = state->current_y - mode->absolute_min_y;
    uint64_t range_x = mode->absolute_max_x - mode->absolute_min_x;
    uint64_t range_y = mode->absolute_max_y - mode->absolute_min_y;

    // The firmware's console is never turned.
    if (term_backend != GTERM) {
        int64_t new_x = (int64_t)(abs_x * ((uint64_t)terms[0]->cols * 256) / range_x);
        int64_t new_y = (int64_t)(abs_y * ((uint64_t)terms[0]->rows * 256) / range_y);
        return move_by(new_x - pos_x, new_y - pos_y);
    }

    // The axes are those of the screen as the firmware drives it, the
    // framebuffer as laid out, whatever turn the interface is drawn at.
    struct flanterm_fb_context *ctx = (struct flanterm_fb_context *)terms[0];
    bool sideways = ctx->rotation == FLANTERM_FB_ROTATE_90
                 || ctx->rotation == FLANTERM_FB_ROTATE_270;
    size_t width = sideways ? ctx->height : ctx->width;
    size_t height = sideways ? ctx->width : ctx->height;
    size_t px = MIN(abs_x * width / range_x, width - 1);
    size_t py = MIN(abs_y * height / range_y, height - 1);

    size_t x, y;
    pointer_logical(ctx, px, py, &x, &y);
    int64_t new_x = ((int64_t)x - (int64_t)ctx->offset_x) * 256 / (int64_t)ctx->glyph_width;
    int64_t new_y = ((int64_t)y - (int64_t)ctx->offset_y) * 256 / (int64_t)ctx->glyph_height;
    return move_by(new_x - pos_x, new_y - pos_y);
}

static int read_pointer(const struct pointer_source *source, void *iface) {
    int ev;
    bool left, right;
    if (source == &relative) {
        struct efi_simple_pointer_protocol *p = iface;
        struct efi_simple_pointer_state state;
        if (p->get_state(p, &state) != EFI_SUCCESS) {
            return 0;
        }

        int64_t res_x = p->mode->resolution_x != 0 ? p->mode->resolution_x : 4;
        int64_t res_y = p->mode->resolution_y != 0 ? p->mode->resolution_y : 4;
        ev = move_by(
            (int64_t)state.relative_movement_x * 256 / (res_x * MM_PER_CELL_X),
            (int64_t)state.relative_movement_y * 256 / (res_y * MM_PER_CELL_Y)
        );

        if (p->mode->resolution_z != 0 && state.relative_movement_z != 0) {
            int steps = state.relative_movement_z / (int64_t)p->mode->resolution_z;
            if (steps == 0) {
                steps = state.relative_movement_z > 0 ? 1 : -1;
            }
            // Z follows the Wheel usage (HID Usage Tables 1.7 section 4.3):
            // positive means rolled away from the user, so scrolling up.
            ev |= wheel_by(-steps);
        }

        left = state.left_button != 0;
        right = state.right_button != 0;
    } else {
        struct efi_absolute_pointer_protocol *p = iface;
        struct efi_absolute_pointer_state state;
        if (p->get_state(p, &state) != EFI_SUCCESS) {
            return 0;
        }

        ev = set_absolute_position(p->mode, &state);
        left = (state.active_buttons & EFI_ABSP_TOUCH_ACTIVE) != 0;
        right = (state.active_buttons & EFI_ABS_ALT_ACTIVE) != 0;
    }

    // A release from another pointer must not complete a click.
    if (left_down && left_device != (uintptr_t)iface) {
        left_down = false;
        press_seen = false;
    }
    if (left) {
        left_source = source;
        left_device = (uintptr_t)iface;
    }
    return ev | update_buttons(left, right);
}

int mouse_handle_efi_event(size_t index) {
    struct pointer_source *source = index == 0 ? &relative : &absolute;
    if (!mouse_active || index >= 2 || source->console == NULL) {
        return 0;
    }
    return read_pointer(source, source->console);
}

static int poll_pointers(struct pointer_source *source) {
    if (!source->poll) {
        return 0;
    }
    void *pointers[MAX_POINTERS];
    efi_tpl tpl = gBS->raise_tpl(EFI_TPL_CALLBACK);
    size_t count = locate_pointers(source, pointers);
    int ev = 0;
    for (size_t i = 0; i < count && ev == 0; i++) {
        ev = read_pointer(source, pointers[i]);
    }
    gBS->restore_tpl(tpl);
    return ev;
}

int mouse_poll_efi(void) {
    if (!mouse_active) {
        return 0;
    }
    int ev = poll_pointers(&relative);
    return ev != 0 ? ev : poll_pointers(&absolute);
}

void mouse_flush(void) {
    if (!mouse_active) {
        return;
    }
    drain_pointers(&relative, false);
    drain_pointers(&absolute, false);
    reset_transient_state();
    seen_released = false;
}

#endif
