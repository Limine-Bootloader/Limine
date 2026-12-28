#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdnoreturn.h>
#include <config.h>
#include <menu.h>
#include <lib/bli.h>
#include <lib/print.h>
#include <lib/misc.h>
#include <lib/libc.h>
#include <lib/config.h>
#if defined(UEFI)
#  include <lib/tpm.h>
#endif
#include <lib/term.h>
#include <lib/gterm.h>
#include <lib/getchar.h>
#include <lib/uri.h>
#include <mm/pmm.h>
#include <drivers/vbe.h>
#include <drivers/vga_textmode.h>
#include <drivers/serial.h>
#include <drivers/mouse.h>
#include <protos/linux.h>
#include <protos/chainload.h>
#include <protos/multiboot1.h>
#include <protos/multiboot2.h>
#include <protos/efi_boot_entry.h>
#include <protos/limine.h>
#include <sys/cpu.h>
#include <lib/misc.h>

#if defined(UEFI)
struct efi_guid limine_efi_vendor_guid =
    { 0x03884334, 0x1756, 0x4978, { 0x9c, 0x8c, 0x86, 0xfb, 0x89, 0x98, 0xb4, 0xea } };
#endif

#define EDITOR_MAX_BUFFER_SIZE 4096
#define TOK_KEY 0
#define TOK_EQUALS 1
#define TOK_VALUE 2
#define TOK_BADKEY 3
#define TOK_COMMENT 4
#define TIMEOUT_MAX_MS (UINT64_C(9999) * 1000)

static char interface_help_colour[24] = "\e[38;2;0;170;0m";
static char interface_help_colour_bright[24] = "\e[38;2;85;255;85m";
static char menu_branding_colour[24] = "\e[38;2;0;170;170m";

static char *menu_branding = NULL;

int current_keyboard_layout = KEYBOARD_LAYOUT_UNKNOWN;

// Horizontal and vertical anchoring both reduce to start, center, or end.
#define MENU_PLACEMENT_START 0
#define MENU_PLACEMENT_CENTER 1
#define MENU_PLACEMENT_END 2

static int menu_anchor_h = MENU_PLACEMENT_CENTER;
static int menu_anchor_v = MENU_PLACEMENT_CENTER;
static int menu_align = MENU_PLACEMENT_START;
static int64_t menu_offset_x = 0;
static int64_t menu_offset_y = 0;

static int64_t parse_signed_dec(const char *str) {
    bool neg = *str == '-';

    if (*str == '-' || *str == '+') {
        str++;
    }

    int64_t val = 0;

    while (isdigit((unsigned char)*str)) {
        if (val <= (INT64_MAX - 9) / 10) {
            val = val * 10 + (*str - '0');
        }
        str++;
    }

    return neg ? -val : val;
}

static size_t offset_x(size_t x, size_t max_x) {
    // Bound the nudge before adding it to avoid signed overflow.
    int64_t limit = (int64_t)max_x;
    int64_t delta = menu_offset_x;

    if (delta > limit) {
        delta = limit;
    } else if (delta < -limit) {
        delta = -limit;
    }

    int64_t off = (int64_t)x + delta;

    if (off < 0) {
        off = 0;
    }
    if (off > limit) {
        off = limit;
    }

    return (size_t)off;
}

// The offsets nudge every anchored row, so that the branding, help, comment,
// and countdown rows travel with the menu instead of drifting away from it.
static size_t anchored_text_x(size_t width, size_t leading) {
    // A line as wide as the screen starts at its left edge, and a wider one
    // loses its tail to the wrap; neither can afford a margin.
    if (width >= terms[0]->cols) {
        return 0;
    }

    size_t max_x = terms[0]->cols - width;
    size_t x;

    switch (menu_anchor_h) {
        case MENU_PLACEMENT_START: {
            x = 0;
            break;
        }
        case MENU_PLACEMENT_END: {
            x = max_x;
            break;
        }
        default: {
            // Center the text after the entry marker. The whole row still
            // determines how far it can move in either direction.
            x = max_x > leading ? (max_x - leading) / 2 : 1;
            break;
        }
    }

    return offset_x(x, max_x);
}

static size_t anchored_x(size_t width) {
    return anchored_text_x(width, 0);
}

static void keyboard_layout_init(void) {
    char *layout = config_get_value(NULL, 0, "keyboard_layout");
    if (layout != NULL && strcasecmp(layout, "dvorak") == 0) {
        current_keyboard_layout = KEYBOARD_LAYOUT_DVORAK;
    } else if (layout != NULL && strcasecmp(layout, "azerty") == 0) {
        current_keyboard_layout = KEYBOARD_LAYOUT_AZERTY;
    } else if (layout != NULL && strcasecmp(layout, "qwertz") == 0) {
        current_keyboard_layout = KEYBOARD_LAYOUT_QWERTZ;
    } else {
        current_keyboard_layout = KEYBOARD_LAYOUT_QWERTY;
    }
}

static char *append_uint_dec(char *p, uint64_t val) {
    char buf[20];
    size_t i = 0;

    do {
        buf[i++] = '0' + (val % 10);
        val /= 10;
    } while (val != 0);

    while (i != 0) {
        *p++ = buf[--i];
    }
    *p = '\0';
    return p;
}

static char *write_uint8_dec(char *p, uint8_t v) {
    if (v >= 100) {
        *p++ = '0' + v / 100;
        *p++ = '0' + (v / 10) % 10;
        *p++ = '0' + v % 10;
    } else if (v >= 10) {
        *p++ = '0' + v / 10;
        *p++ = '0' + v % 10;
    } else {
        *p++ = '0' + v;
    }
    return p;
}

static uint64_t parse_timeout_ms(const char *str) {
    uint64_t seconds = 0;
    uint64_t milliseconds = 0;
    bool any = false;

    while (isdigit(*str)) {
        any = true;
        if (seconds <= TIMEOUT_MAX_MS / 1000) {
            seconds *= 10;
            seconds += *str - '0';
        }
        str++;
    }

    if (*str == '.') {
        uint64_t multiplier = 100;

        str++;

        while (isdigit(*str)) {
            any = true;

            if (multiplier != 0) {
                milliseconds += (*str - '0') * multiplier;
                multiplier /= 10;
            } else if (*str != '0' && milliseconds < 999) {
                milliseconds++;
            }

            str++;
        }
    }

    if (!any) {
        return 0;
    }

    if (seconds > TIMEOUT_MAX_MS / 1000) {
        return UINT64_MAX;
    }

    return seconds * 1000 + milliseconds;
}

static size_t format_timeout_ms(char *buf, uint64_t milliseconds) {
    char *p = append_uint_dec(buf, milliseconds / 1000);
    uint64_t subsecond = milliseconds % 1000;

    if (subsecond != 0) {
        char *last;

        *p++ = '.';
        *p++ = '0' + subsecond / 100;
        *p++ = '0' + (subsecond / 10) % 10;
        *p++ = '0' + subsecond % 10;

        last = p - 1;
        while (*last == '0') {
            last--;
        }
        p = last + 1;
    }

    *p = '\0';
    return p - buf;
}

static void format_fg_rgb_escape(char *buf, uint32_t rgb) {
    char *p = buf;
    *p++ = '\e'; *p++ = '['; *p++ = '3'; *p++ = '8'; *p++ = ';';
    *p++ = '2'; *p++ = ';';
    p = write_uint8_dec(p, (rgb >> 16) & 0xff);
    *p++ = ';';
    p = write_uint8_dec(p, (rgb >> 8) & 0xff);
    *p++ = ';';
    p = write_uint8_dec(p, rgb & 0xff);
    *p++ = 'm';
    *p = '\0';
}

static size_t help_action_len(const char *label) {
    return 2 + strlen(label);
}

static void add_help_action_len(size_t *len, size_t *count, const char *label) {
    *len += help_action_len(label);
    if ((*count)++ != 0) {
        *len += 4;
    }
}

static void print_help_action(const char *key, const char *label, bool *need_separator) {
    if (*need_separator) {
        print("    ");
    }
    *need_separator = true;
    print("%s%s\e[0m %s", interface_help_colour, key, label);
}

static void print_secondary_help(size_t row, bool firmware_setup, bool uefi_shell, bool blank_entry) {
    const char *firmware_setup_label = "Firmware Setup";
    const char *uefi_shell_label = "UEFI Shell";
    const char *blank_entry_label = "Blank Entry";

    size_t len = 0;
    size_t count = 0;

    if (firmware_setup) {
        add_help_action_len(&len, &count, firmware_setup_label);
    }
    if (uefi_shell) {
        add_help_action_len(&len, &count, uefi_shell_label);
    }
    if (blank_entry) {
        add_help_action_len(&len, &count, blank_entry_label);
    }

    if (len > terms[0]->cols) {
        firmware_setup_label = "Setup";
        uefi_shell_label = "Shell";
        blank_entry_label = "Blank";

        len = 0;
        count = 0;
        if (firmware_setup) {
            add_help_action_len(&len, &count, firmware_setup_label);
        }
        if (uefi_shell) {
            add_help_action_len(&len, &count, uefi_shell_label);
        }
        if (blank_entry) {
            add_help_action_len(&len, &count, blank_entry_label);
        }
    }

    set_cursor_pos_helper(anchored_x(len), row);

    bool need_separator = false;
    if (firmware_setup) {
        print_help_action("S", firmware_setup_label, &need_separator);
    }
    if (uefi_shell) {
        print_help_action("U", uefi_shell_label, &need_separator);
    }
    if (blank_entry) {
        print_help_action("B", blank_entry_label, &need_separator);
    }
}

struct cell_interval {
    uint32_t first;
    uint32_t last;
};

// Unicode 17.0.0 East_Asian_Width W and F, the codepoints the terminal draws
// two cells wide: a replacement glyph and a space. Taken from the same table
// Flanterm uses, so a label is measured the width it is drawn.
static const struct cell_interval wide_cells[] = {
    { 0x1100, 0x115f }, { 0x231a, 0x231b }, { 0x2329, 0x232a },
    { 0x23e9, 0x23ec }, { 0x23f0, 0x23f0 }, { 0x23f3, 0x23f3 },
    { 0x25fd, 0x25fe }, { 0x2614, 0x2615 }, { 0x2630, 0x2637 },
    { 0x2648, 0x2653 }, { 0x267f, 0x267f }, { 0x268a, 0x268f },
    { 0x2693, 0x2693 }, { 0x26a1, 0x26a1 }, { 0x26aa, 0x26ab },
    { 0x26bd, 0x26be }, { 0x26c4, 0x26c5 }, { 0x26ce, 0x26ce },
    { 0x26d4, 0x26d4 }, { 0x26ea, 0x26ea }, { 0x26f2, 0x26f3 },
    { 0x26f5, 0x26f5 }, { 0x26fa, 0x26fa }, { 0x26fd, 0x26fd },
    { 0x2705, 0x2705 }, { 0x270a, 0x270b }, { 0x2728, 0x2728 },
    { 0x274c, 0x274c }, { 0x274e, 0x274e }, { 0x2753, 0x2755 },
    { 0x2757, 0x2757 }, { 0x2795, 0x2797 }, { 0x27b0, 0x27b0 },
    { 0x27bf, 0x27bf }, { 0x2b1b, 0x2b1c }, { 0x2b50, 0x2b50 },
    { 0x2b55, 0x2b55 }, { 0x2e80, 0x2e99 }, { 0x2e9b, 0x2ef3 },
    { 0x2f00, 0x2fd5 }, { 0x2ff0, 0x303e }, { 0x3041, 0x3096 },
    { 0x3099, 0x30ff }, { 0x3105, 0x312f }, { 0x3131, 0x318e },
    { 0x3190, 0x31e5 }, { 0x31ef, 0x321e }, { 0x3220, 0x3247 },
    { 0x3250, 0xa48c }, { 0xa490, 0xa4c6 }, { 0xa960, 0xa97c },
    { 0xac00, 0xd7a3 }, { 0xf900, 0xfaff }, { 0xfe10, 0xfe19 },
    { 0xfe30, 0xfe52 }, { 0xfe54, 0xfe66 }, { 0xfe68, 0xfe6b },
    { 0xff01, 0xff60 }, { 0xffe0, 0xffe6 },
    { 0x16fe0, 0x16fe4 }, { 0x16ff0, 0x16ff6 },
    { 0x17000, 0x18cd5 }, { 0x18cff, 0x18d1e }, { 0x18d80, 0x18df2 },
    { 0x1aff0, 0x1aff3 }, { 0x1aff5, 0x1affb },
    { 0x1affd, 0x1affe }, { 0x1b000, 0x1b122 }, { 0x1b132, 0x1b132 },
    { 0x1b150, 0x1b152 }, { 0x1b155, 0x1b155 }, { 0x1b164, 0x1b167 },
    { 0x1b170, 0x1b2fb }, { 0x1d300, 0x1d356 }, { 0x1d360, 0x1d376 },
    { 0x1f004, 0x1f004 }, { 0x1f0cf, 0x1f0cf }, { 0x1f18e, 0x1f18e },
    { 0x1f191, 0x1f19a }, { 0x1f200, 0x1f202 }, { 0x1f210, 0x1f23b },
    { 0x1f240, 0x1f248 }, { 0x1f250, 0x1f251 }, { 0x1f260, 0x1f265 },
    { 0x1f300, 0x1f320 }, { 0x1f32d, 0x1f335 }, { 0x1f337, 0x1f37c },
    { 0x1f37e, 0x1f393 }, { 0x1f3a0, 0x1f3ca }, { 0x1f3cf, 0x1f3d3 },
    { 0x1f3e0, 0x1f3f0 }, { 0x1f3f4, 0x1f3f4 }, { 0x1f3f8, 0x1f43e },
    { 0x1f440, 0x1f440 }, { 0x1f442, 0x1f4fc }, { 0x1f4ff, 0x1f53d },
    { 0x1f54b, 0x1f54e }, { 0x1f550, 0x1f567 }, { 0x1f57a, 0x1f57a },
    { 0x1f595, 0x1f596 }, { 0x1f5a4, 0x1f5a4 }, { 0x1f5fb, 0x1f64f },
    { 0x1f680, 0x1f6c5 }, { 0x1f6cc, 0x1f6cc }, { 0x1f6d0, 0x1f6d2 },
    { 0x1f6d5, 0x1f6d8 }, { 0x1f6dc, 0x1f6df }, { 0x1f6eb, 0x1f6ec },
    { 0x1f6f4, 0x1f6fc }, { 0x1f7e0, 0x1f7eb }, { 0x1f7f0, 0x1f7f0 },
    { 0x1f90c, 0x1f93a }, { 0x1f93c, 0x1f945 }, { 0x1f947, 0x1f9ff },
    { 0x1fa70, 0x1fa7c }, { 0x1fa80, 0x1fa8a }, { 0x1fa8e, 0x1fac6 },
    { 0x1fac8, 0x1fac8 }, { 0x1facd, 0x1fadc }, { 0x1fadf, 0x1faea },
    { 0x1faef, 0x1faf8 }, { 0x20000, 0x2fffd }, { 0x30000, 0x3fffd }
};

// Unicode 17.0.0 non-spacing characters, the codepoints the terminal draws
// without advancing: combining marks and format characters. Also from the
// table Flanterm measures with, and tested before the wide one, as the two
// overlap, and a mark is drawn over the cell before it.
static const struct cell_interval zero_cells[] = {
    { 0x0300, 0x036f }, { 0x0483, 0x0489 }, { 0x0591, 0x05bd },
    { 0x05bf, 0x05bf }, { 0x05c1, 0x05c2 }, { 0x05c4, 0x05c5 },
    { 0x05c7, 0x05c7 }, { 0x0610, 0x061a }, { 0x061c, 0x061c },
    { 0x064b, 0x065f }, { 0x0670, 0x0670 }, { 0x06d6, 0x06dc },
    { 0x06df, 0x06e4 }, { 0x06e7, 0x06e8 }, { 0x06ea, 0x06ed },
    { 0x0711, 0x0711 }, { 0x0730, 0x074a }, { 0x07a6, 0x07b0 },
    { 0x07eb, 0x07f3 }, { 0x07fd, 0x07fd }, { 0x0816, 0x0819 },
    { 0x081b, 0x0823 }, { 0x0825, 0x0827 }, { 0x0829, 0x082d },
    { 0x0859, 0x085b }, { 0x0897, 0x089f }, { 0x08ca, 0x08e1 },
    { 0x08e3, 0x0902 }, { 0x093a, 0x093a }, { 0x093c, 0x093c },
    { 0x0941, 0x0948 }, { 0x094d, 0x094d }, { 0x0951, 0x0957 },
    { 0x0962, 0x0963 }, { 0x0981, 0x0981 }, { 0x09bc, 0x09bc },
    { 0x09c1, 0x09c4 }, { 0x09cd, 0x09cd }, { 0x09e2, 0x09e3 },
    { 0x09fe, 0x09fe }, { 0x0a01, 0x0a02 }, { 0x0a3c, 0x0a3c },
    { 0x0a41, 0x0a42 }, { 0x0a47, 0x0a48 }, { 0x0a4b, 0x0a4d },
    { 0x0a51, 0x0a51 }, { 0x0a70, 0x0a71 }, { 0x0a75, 0x0a75 },
    { 0x0a81, 0x0a82 }, { 0x0abc, 0x0abc }, { 0x0ac1, 0x0ac5 },
    { 0x0ac7, 0x0ac8 }, { 0x0acd, 0x0acd }, { 0x0ae2, 0x0ae3 },
    { 0x0afa, 0x0aff }, { 0x0b01, 0x0b01 }, { 0x0b3c, 0x0b3c },
    { 0x0b3f, 0x0b3f }, { 0x0b41, 0x0b44 }, { 0x0b4d, 0x0b4d },
    { 0x0b55, 0x0b56 }, { 0x0b62, 0x0b63 }, { 0x0b82, 0x0b82 },
    { 0x0bc0, 0x0bc0 }, { 0x0bcd, 0x0bcd }, { 0x0c00, 0x0c00 },
    { 0x0c04, 0x0c04 }, { 0x0c3c, 0x0c3c }, { 0x0c3e, 0x0c40 },
    { 0x0c46, 0x0c48 }, { 0x0c4a, 0x0c4d }, { 0x0c55, 0x0c56 },
    { 0x0c62, 0x0c63 }, { 0x0c81, 0x0c81 }, { 0x0cbc, 0x0cbc },
    { 0x0cbf, 0x0cbf }, { 0x0cc6, 0x0cc6 }, { 0x0ccc, 0x0ccd },
    { 0x0ce2, 0x0ce3 }, { 0x0d00, 0x0d01 }, { 0x0d3b, 0x0d3c },
    { 0x0d41, 0x0d44 }, { 0x0d4d, 0x0d4d }, { 0x0d62, 0x0d63 },
    { 0x0d81, 0x0d81 }, { 0x0dca, 0x0dca }, { 0x0dd2, 0x0dd4 },
    { 0x0dd6, 0x0dd6 }, { 0x0e31, 0x0e31 }, { 0x0e34, 0x0e3a },
    { 0x0e47, 0x0e4e }, { 0x0eb1, 0x0eb1 }, { 0x0eb4, 0x0ebc },
    { 0x0ec8, 0x0ece }, { 0x0f18, 0x0f19 }, { 0x0f35, 0x0f35 },
    { 0x0f37, 0x0f37 }, { 0x0f39, 0x0f39 }, { 0x0f71, 0x0f7e },
    { 0x0f80, 0x0f84 }, { 0x0f86, 0x0f87 }, { 0x0f8d, 0x0f97 },
    { 0x0f99, 0x0fbc }, { 0x0fc6, 0x0fc6 }, { 0x102d, 0x1030 },
    { 0x1032, 0x1037 }, { 0x1039, 0x103a }, { 0x103d, 0x103e },
    { 0x1058, 0x1059 }, { 0x105e, 0x1060 }, { 0x1071, 0x1074 },
    { 0x1082, 0x1082 }, { 0x1085, 0x1086 }, { 0x108d, 0x108d },
    { 0x109d, 0x109d }, { 0x1160, 0x11ff }, { 0x135d, 0x135f },
    { 0x1712, 0x1714 }, { 0x1732, 0x1733 }, { 0x1752, 0x1753 },
    { 0x1772, 0x1773 }, { 0x17b4, 0x17b5 }, { 0x17b7, 0x17bd },
    { 0x17c6, 0x17c6 }, { 0x17c9, 0x17d3 }, { 0x17dd, 0x17dd },
    { 0x180b, 0x180f }, { 0x1885, 0x1886 }, { 0x18a9, 0x18a9 },
    { 0x1920, 0x1922 }, { 0x1927, 0x1928 }, { 0x1932, 0x1932 },
    { 0x1939, 0x193b }, { 0x1a17, 0x1a18 }, { 0x1a1b, 0x1a1b },
    { 0x1a56, 0x1a56 }, { 0x1a58, 0x1a5e }, { 0x1a60, 0x1a60 },
    { 0x1a62, 0x1a62 }, { 0x1a65, 0x1a6c }, { 0x1a73, 0x1a7c },
    { 0x1a7f, 0x1a7f }, { 0x1ab0, 0x1add }, { 0x1ae0, 0x1aeb },
    { 0x1b00, 0x1b03 }, { 0x1b34, 0x1b34 }, { 0x1b36, 0x1b3a },
    { 0x1b3c, 0x1b3c }, { 0x1b42, 0x1b42 }, { 0x1b6b, 0x1b73 },
    { 0x1b80, 0x1b81 }, { 0x1ba2, 0x1ba5 }, { 0x1ba8, 0x1ba9 },
    { 0x1bab, 0x1bad }, { 0x1be6, 0x1be6 }, { 0x1be8, 0x1be9 },
    { 0x1bed, 0x1bed }, { 0x1bef, 0x1bf1 }, { 0x1c2c, 0x1c33 },
    { 0x1c36, 0x1c37 }, { 0x1cd0, 0x1cd2 }, { 0x1cd4, 0x1ce0 },
    { 0x1ce2, 0x1ce8 }, { 0x1ced, 0x1ced }, { 0x1cf4, 0x1cf4 },
    { 0x1cf8, 0x1cf9 }, { 0x1dc0, 0x1dff }, { 0x200b, 0x200f },
    { 0x2028, 0x202e }, { 0x2060, 0x206f }, { 0x20d0, 0x20f0 },
    { 0x2cef, 0x2cf1 }, { 0x2d7f, 0x2d7f }, { 0x2de0, 0x2dff },
    { 0x302a, 0x302d }, { 0x3099, 0x309a }, { 0x3164, 0x3164 },
    { 0xa66f, 0xa672 }, { 0xa674, 0xa67d }, { 0xa69e, 0xa69f },
    { 0xa6f0, 0xa6f1 }, { 0xa802, 0xa802 }, { 0xa806, 0xa806 },
    { 0xa80b, 0xa80b }, { 0xa825, 0xa826 }, { 0xa82c, 0xa82c },
    { 0xa8c4, 0xa8c5 }, { 0xa8e0, 0xa8f1 }, { 0xa8ff, 0xa8ff },
    { 0xa926, 0xa92d }, { 0xa947, 0xa951 }, { 0xa980, 0xa982 },
    { 0xa9b3, 0xa9b3 }, { 0xa9b6, 0xa9b9 }, { 0xa9bc, 0xa9bd },
    { 0xa9e5, 0xa9e5 }, { 0xaa29, 0xaa2e }, { 0xaa31, 0xaa32 },
    { 0xaa35, 0xaa36 }, { 0xaa43, 0xaa43 }, { 0xaa4c, 0xaa4c },
    { 0xaa7c, 0xaa7c }, { 0xaab0, 0xaab0 }, { 0xaab2, 0xaab4 },
    { 0xaab7, 0xaab8 }, { 0xaabe, 0xaabf }, { 0xaac1, 0xaac1 },
    { 0xaaec, 0xaaed }, { 0xaaf6, 0xaaf6 }, { 0xabe5, 0xabe5 },
    { 0xabe8, 0xabe8 }, { 0xabed, 0xabed }, { 0xd7b0, 0xd7ff },
    { 0xfb1e, 0xfb1e }, { 0xfe00, 0xfe0f }, { 0xfe20, 0xfe2f },
    { 0xfeff, 0xfeff }, { 0xffa0, 0xffa0 }, { 0xfff0, 0xfffb },
    { 0x101fd, 0x101fd }, { 0x102e0, 0x102e0 }, { 0x10376, 0x1037a },
    { 0x10a01, 0x10a03 }, { 0x10a05, 0x10a06 }, { 0x10a0c, 0x10a0f },
    { 0x10a38, 0x10a3a }, { 0x10a3f, 0x10a3f }, { 0x10ae5, 0x10ae6 },
    { 0x10d24, 0x10d27 }, { 0x10d69, 0x10d6d }, { 0x10eab, 0x10eac },
    { 0x10efa, 0x10eff }, { 0x10f46, 0x10f50 }, { 0x10f82, 0x10f85 },
    { 0x11001, 0x11001 }, { 0x11038, 0x11046 }, { 0x11070, 0x11070 },
    { 0x11073, 0x11074 }, { 0x1107f, 0x11081 }, { 0x110b3, 0x110b6 },
    { 0x110b9, 0x110ba }, { 0x110c2, 0x110c2 }, { 0x11100, 0x11102 },
    { 0x11127, 0x1112b }, { 0x1112d, 0x11134 }, { 0x11173, 0x11173 },
    { 0x11180, 0x11181 }, { 0x111b6, 0x111be }, { 0x111c9, 0x111cc },
    { 0x111cf, 0x111cf }, { 0x1122f, 0x11231 }, { 0x11234, 0x11234 },
    { 0x11236, 0x11237 }, { 0x1123e, 0x1123e }, { 0x11241, 0x11241 },
    { 0x112df, 0x112df }, { 0x112e3, 0x112ea }, { 0x11300, 0x11301 },
    { 0x1133b, 0x1133c }, { 0x11340, 0x11340 }, { 0x11366, 0x1136c },
    { 0x11370, 0x11374 }, { 0x113bb, 0x113c0 }, { 0x113ce, 0x113ce },
    { 0x113d0, 0x113d0 }, { 0x113d2, 0x113d2 }, { 0x113e1, 0x113e2 },
    { 0x11438, 0x1143f }, { 0x11442, 0x11444 }, { 0x11446, 0x11446 },
    { 0x1145e, 0x1145e }, { 0x114b3, 0x114b8 }, { 0x114ba, 0x114ba },
    { 0x114bf, 0x114c0 }, { 0x114c2, 0x114c3 }, { 0x115b2, 0x115b5 },
    { 0x115bc, 0x115bd }, { 0x115bf, 0x115c0 }, { 0x115dc, 0x115dd },
    { 0x11633, 0x1163a }, { 0x1163d, 0x1163d }, { 0x1163f, 0x11640 },
    { 0x116ab, 0x116ab }, { 0x116ad, 0x116ad }, { 0x116b0, 0x116b5 },
    { 0x116b7, 0x116b7 }, { 0x1171d, 0x1171d }, { 0x1171f, 0x1171f },
    { 0x11722, 0x11725 }, { 0x11727, 0x1172b }, { 0x1182f, 0x11837 },
    { 0x11839, 0x1183a }, { 0x1193b, 0x1193c }, { 0x1193e, 0x1193e },
    { 0x11943, 0x11943 }, { 0x119d4, 0x119d7 }, { 0x119da, 0x119db },
    { 0x119e0, 0x119e0 }, { 0x11a01, 0x11a0a }, { 0x11a33, 0x11a38 },
    { 0x11a3b, 0x11a3e }, { 0x11a47, 0x11a47 }, { 0x11a51, 0x11a56 },
    { 0x11a59, 0x11a5b }, { 0x11a8a, 0x11a96 }, { 0x11a98, 0x11a99 },
    { 0x11b60, 0x11b60 }, { 0x11b62, 0x11b64 }, { 0x11b66, 0x11b66 },
    { 0x11c30, 0x11c36 }, { 0x11c38, 0x11c3d }, { 0x11c3f, 0x11c3f },
    { 0x11c92, 0x11ca7 }, { 0x11caa, 0x11cb0 }, { 0x11cb2, 0x11cb3 },
    { 0x11cb5, 0x11cb6 }, { 0x11d31, 0x11d36 }, { 0x11d3a, 0x11d3a },
    { 0x11d3c, 0x11d3d }, { 0x11d3f, 0x11d45 }, { 0x11d47, 0x11d47 },
    { 0x11d90, 0x11d91 }, { 0x11d95, 0x11d95 }, { 0x11d97, 0x11d97 },
    { 0x11ef3, 0x11ef4 }, { 0x11f00, 0x11f01 }, { 0x11f36, 0x11f3a },
    { 0x11f40, 0x11f40 }, { 0x11f42, 0x11f42 }, { 0x11f5a, 0x11f5a },
    { 0x13430, 0x13440 }, { 0x13447, 0x13455 }, { 0x1611e, 0x16129 },
    { 0x1612d, 0x1612f }, { 0x16af0, 0x16af4 }, { 0x16b30, 0x16b36 },
    { 0x16f4f, 0x16f4f }, { 0x16f8f, 0x16f92 }, { 0x16fe4, 0x16fe4 },
    { 0x1bc9d, 0x1bc9e }, { 0x1bca0, 0x1bca3 }, { 0x1cf00, 0x1cf2d },
    { 0x1cf30, 0x1cf46 }, { 0x1d167, 0x1d169 }, { 0x1d173, 0x1d182 },
    { 0x1d185, 0x1d18b }, { 0x1d1aa, 0x1d1ad }, { 0x1d242, 0x1d244 },
    { 0x1da00, 0x1da36 }, { 0x1da3b, 0x1da6c }, { 0x1da75, 0x1da75 },
    { 0x1da84, 0x1da84 }, { 0x1da9b, 0x1da9f }, { 0x1daa1, 0x1daaf },
    { 0x1e000, 0x1e006 }, { 0x1e008, 0x1e018 }, { 0x1e01b, 0x1e021 },
    { 0x1e023, 0x1e024 }, { 0x1e026, 0x1e02a }, { 0x1e08f, 0x1e08f },
    { 0x1e130, 0x1e136 }, { 0x1e2ae, 0x1e2ae }, { 0x1e2ec, 0x1e2ef },
    { 0x1e4ec, 0x1e4ef }, { 0x1e5ee, 0x1e5ef }, { 0x1e6e3, 0x1e6e3 },
    { 0x1e6e6, 0x1e6e6 }, { 0x1e6ee, 0x1e6ef }, { 0x1e6f5, 0x1e6f5 },
    { 0x1e8d0, 0x1e8d6 }, { 0x1e944, 0x1e94a }, { 0xe0000, 0xe0fff }
};

static bool in_intervals(uint32_t cp, const struct cell_interval *ranges, size_t count) {
    size_t lo = 0;
    while (lo < count) {
        size_t mid = lo + (count - lo) / 2;
        if (cp < ranges[mid].first) {
            count = mid;
        } else if (cp > ranges[mid].last) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

#define CELL_TEXT 0
#define CELL_TAB 1
#define CELL_CONTROL 2
#define CELL_INVALID 3

struct menu_cell {
    size_t width;
    int kind;
};

// Advance over a whole character or escape sequence. In entry names only
// colour and style escapes may pass through to the terminal.
static struct menu_cell next_cell(const char **text, size_t col) {
    const uint8_t *p = (const uint8_t *)*text;
    size_t i = 1;
    struct menu_cell cell = { 0, CELL_TEXT };

    if (*p == '\t') {
        size_t stop = (col / 8 + 1) * 8;
        if (stop >= terms[0]->cols) {
            stop = terms[0]->cols - 1;
        }
        cell.width = stop > col ? stop - col : 0;
        cell.kind = CELL_TAB;
    } else if (*p == '\e' && p[1] == ']') {
        i++;
        while (p[i] != '\0' && p[i] != '\a' && p[i] != '\e') {
            i++;
        }
        if (p[i] == '\a') {
            i++;
        } else if (p[i] == '\e' && p[i + 1] == '\\') {
            i += 2;
        }
        cell.kind = CELL_CONTROL;
    } else if (*p == '\e' && p[1] == '[') {
        i++;
        while (isdigit(p[i]) || p[i] == ';') {
            i++;
        }
        if (p[i] != 'm') {
            cell.kind = CELL_CONTROL;
            while (p[i] != '\0' && (p[i] < 0x40 || p[i] > 0x7e)) {
                i++;
            }
        }
        if (p[i] != '\0') {
            i++;
        }
    } else if (*p == '\e') {
        if (p[i] == '(' || p[i] == ')') {
            i++;
        }
        if (p[i] != '\0') {
            i++;
        }
        cell.kind = CELL_CONTROL;
    } else if (*p < 0x20 || *p == 0x7f) {
        cell.kind = CELL_CONTROL;
    } else if (*p < 0x80) {
        cell.width = 1;
    } else {
        size_t len = 2;
        if (*p >= 0xf0) {
            len = 4;
        } else if (*p >= 0xe0) {
            len = 3;
        }
        uint32_t cp = *p & (0xff >> (len + 1));
        while (*p >= 0xc2 && *p <= 0xf4 && i < len && (p[i] & 0xc0) == 0x80) {
            cp = (cp << 6) | (p[i++] & 0x3f);
        }
        size_t zero_count = sizeof(zero_cells) / sizeof(struct cell_interval);
        size_t wide_count = sizeof(wide_cells) / sizeof(struct cell_interval);
        if (*p < 0xc2 || *p > 0xf4 || i != len || (len == 3 && cp < 0x800)
         || (len == 4 && cp < 0x10000) || (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) {
            cell.kind = CELL_INVALID;
            cell.width = 1;
        } else if (cp >= 0xa0 && !in_intervals(cp, zero_cells, zero_count)) {
            cell.width = in_intervals(cp, wide_cells, wide_count) ? 2 : 1;
        }
    }
    *text += i;
    return cell;
}

struct line_cursor {
    size_t x;
    size_t saved;
    size_t dec_saved;
};

// Branding and comments can edit earlier cells. Keep the cursor separate from
// the furthest cell written, and let the terminal perform the edits.
static void move_cursor(struct line_cursor *cursor, const char *start, const char *end) {
    if (*start == '\b') {
        if (cursor->x != 0) {
            cursor->x--;
        }
        return;
    }
    if (*start == '\r') {
        cursor->x = 0;
        return;
    }
    if (*start != '\e') {
        return;
    }
    if (term_backend != FALLBACK && start[1] == '7') {
        cursor->dec_saved = cursor->x;
    } else if (term_backend != FALLBACK && start[1] == '8') {
        cursor->x = cursor->dec_saved;
    } else if (start[1] == '[') {
        size_t n = 0;
        size_t last = terms[0]->cols - 1;
        for (const char *p = start + 2; p < end - 1 && isdigit((unsigned char)*p); p++) {
            n = n * 10 + (*p - '0');
            if (n > last + 1) {
                n = last + 1;
                break;
            }
        }
        if (n == 0) {
            n = 1;
        }
        switch (end[-1]) {
            case 'a':
            case 'C': {
                cursor->x = cursor->x + n < last ? cursor->x + n : last;
                break;
            }
            case 'D': {
                cursor->x = cursor->x > n ? cursor->x - n : 0;
                break;
            }
            case 'G':
            case '`': {
                cursor->x = n - 1;
                break;
            }
            case 's': {
                cursor->saved = cursor->x;
                break;
            }
            case 'u': {
                cursor->x = cursor->saved;
                break;
            }
            case 'b': {
                cursor->x += n;
                break;
            }
        }
    }
}

// Measure and draw the same spans. Expand tabs only in names, where alignment
// padding must move the whole label without changing its width.
static size_t fit_text(const char *text, size_t col, size_t limit, bool label, bool draw) {
    struct line_cursor cursor = { .x = col };
    size_t edge = col;
    const char *start = text;
    while (*text != '\0') {
        const char *next = text;
        struct menu_cell cell = next_cell(&next, cursor.x);
        if (!label && cell.kind == CELL_CONTROL) {
            size_t before = cursor.x;
            move_cursor(&cursor, text, next);
            // After the last cell the backend may already be on the next row.
            if (draw && before == terms[0]->cols && cursor.x < before
             && (*text == '\b' || next[-1] == 'D')) {
                print_raw(start, (size_t)(text - start));
                size_t x, y;
                terms[0]->get_cursor_pos(terms[0], &x, &y);
                if (x == 0 && y != 0) {
                    y--;
                }
                set_cursor_pos_helper(cursor.x, y);
                start = next;
            }
        } else {
            cursor.x += cell.width;
        }
        if (cursor.x > limit) {
            break;
        }
        if (cursor.x > edge) {
            edge = cursor.x;
        }
        if (draw && (cell.kind == CELL_INVALID
                  || (label && (cell.kind == CELL_TAB || cell.kind == CELL_CONTROL)))) {
            print_raw(start, (size_t)(text - start));
            for (size_t i = 0; i < cell.width; i++) {
                print(cell.kind == CELL_TAB ? " " : "?");
            }
            start = next;
        }
        text = next;
    }
    if (draw) {
        print_raw(start, (size_t)(text - start));
    }
    return edge;
}

static size_t text_end(const char *text, size_t col, bool label) {
    return fit_text(text, col, SIZE_MAX, label, false);
}

// A later start cannot move a tab stop to the left. Find the last start that
// fits, including the case where several starts share the same stop.
static size_t last_start(const char *text, size_t high) {
    size_t low = 0;
    while (low < high) {
        size_t mid = low + (high - low + 1) / 2;
        if (text_end(text, mid, false) <= terms[0]->cols) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return low;
}

static void print_fitted(const char *text, size_t col, size_t width, size_t room, bool label) {
    bool dots = width > room && room > 3;
    if (dots && label && fit_text(text, col, col + room - 3, true, false) == col) {
        dots = false;
    }
    size_t limit = col + (dots ? room - 3 : room);
    size_t edge = fit_text(text, col, limit, label, true);
    if (width > room) {
        if (label) {
            // A wide character can leave a spare cell before the ellipsis.
            for (size_t i = edge; i < limit; i++) {
                print(" ");
            }
        } else {
            print("\e[%uG", (uint32_t)limit + 1);
        }
    }
    if (dots) {
        print("...");
    }
}

static void print_anchored(const char *text, const char *colour, size_t row) {
    size_t cols = terms[0]->cols;
    size_t limit = cols - 2;
    size_t width = text_end(text, 0, false);
    size_t x;
    if (width > limit) {
        x = anchored_x(limit);
    } else if (menu_anchor_h == MENU_PLACEMENT_END) {
        size_t right = last_start(text, cols - 1);
        x = offset_x(right, right);
    } else {
        // Preserve the default center for tabs, which move the cursor without
        // erasing the text they pass over.
        if (strchr(text, '\t') != NULL) {
            const char *p = text;
            width = 0;
            while (*p != '\0') {
                struct menu_cell cell = next_cell(&p, width);
                if (cell.kind != CELL_TAB) {
                    width += cell.width;
                }
            }
        }
        x = anchored_x(width < limit ? width : limit);
        if (text_end(text, x, false) > cols) {
            x = last_start(text, x);
        }
    }
    size_t room = cols - x;
    if (room > limit) {
        room = limit;
    }
    set_cursor_pos_helper(x, row);
    print("%s", colour);
    width = text_end(text, x, false) - x;
    print_fitted(text, x, width, room, false);
    print("\e[0m");
}

static bool parse_rgb_colour_value(const char *str, uint32_t *out) {
    const char *end;
    uint32_t v = strtoui(str, &end, 16);
    if (end == str) {
        return false;
    }
    *out = v & 0xffffff;
    return true;
}

static uint32_t brighten_rgb(uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 0xff;
    uint32_t g = (rgb >> 8) & 0xff;
    uint32_t b = rgb & 0xff;
    r = r + 0x55 > 0xff ? 0xff : r + 0x55;
    g = g + 0x55 > 0xff ? 0xff : g + 0x55;
    b = b + 0x55 > 0xff ? 0xff : b + 0x55;
    return (r << 16) | (g << 8) | b;
}

no_unwind bool booting_from_editor = false;
static no_unwind bool booting_from_blank = false;
static no_unwind char saved_orig_entry[EDITOR_MAX_BUFFER_SIZE];
static no_unwind char saved_title[256];

static size_t get_line_offset(size_t *displacement, size_t index, const char *buffer) {
    size_t offset = 0;
    size_t _index = index;
    for (size_t i = 0; buffer[i]; i++) {
        if (!_index--)
            break;
        if (buffer[i] == '\n')
            offset = i + 1;
    }
    if (displacement)
        *displacement = index - offset;
    return offset;
}

static size_t get_line_length(size_t index, const char *buffer) {
    size_t i;
    for (i = index; buffer[i] != '\n' && buffer[i] != 0; i++);
    return i - index;
}

static size_t get_next_line(size_t index, const char *buffer) {
    if (buffer[index] == 0)
        return index;
    size_t displacement;
    get_line_offset(&displacement, index, buffer);
    while (buffer[index] != '\n') {
        if (buffer[index] == 0)
            return index;
        index++;
    }
    index++;
    size_t next_line_length = get_line_length(index, buffer);
    if (displacement > next_line_length)
        displacement = next_line_length;
    return index + displacement;
}

static size_t get_prev_line(size_t index, const char *buffer) {
    size_t offset, displacement, prev_line_offset, prev_line_length;
    offset = get_line_offset(&displacement, index, buffer);
    if (offset) {
        prev_line_offset = get_line_offset(NULL, offset - 1, buffer);
        prev_line_length = get_line_length(prev_line_offset, buffer);
        if (displacement > prev_line_length)
            displacement = prev_line_length;
        return prev_line_offset + displacement;
    }
    return offset;
}

static const char *VALID_KEYS[] = {
    "COMMENT",
    "PROTOCOL",
    "CMDLINE",
    "PATH",
    "MODULE_PATH",
    "MODULE_STRING",
    "RESOLUTION",
    "TEXTMODE",
    "KASLR",
    "RANDOMISE_HHDM_BASE",
    "RANDOMIZE_HHDM_BASE",
    "PAGING_MODE",
    "MAX_PAGING_MODE",
    "MIN_PAGING_MODE",
    "DRIVE",
    "PARTITION",
    "MBR_ID",
    "GPT_GUID",
    "GPT_UUID",
    "DTB_PATH",
    "ENTRY",
    "IF_FW_TYPE",
    "IF_ARCH",
    "IF_LOADER_ARCH",
    NULL
};

static bool validation_enabled = true;

static int validate_line(const char *buffer) {
    if (!validation_enabled) return TOK_KEY;
    if (buffer[0] == '#')
        return TOK_COMMENT;
    // One past the 64 characters copied, so the terminator always has a home.
    char keybuf[65];
    size_t i;
    for (i = 0; buffer[i] && i < 64; i++) {
        if (buffer[i] == ':') goto found_equals;
        keybuf[i] = buffer[i];
    }
fail:
    keybuf[i] = 0;
    if (keybuf[0] == '\n' || (!keybuf[0] && buffer[0] != ':')) return TOK_KEY; // blank line is valid
    return TOK_BADKEY;
found_equals:
    keybuf[i] = 0;
    for (size_t j = 0; VALID_KEYS[j]; j++) {
        if (!strcasecmp(keybuf, VALID_KEYS[j])) {
            return TOK_KEY;
        }
    }
    goto fail;
}

static void putchar_tokencol(int type, char c) {
    switch (type) {
        case TOK_KEY:
            print("\e[36m%c\e[0m", c);
            break;
        case TOK_EQUALS:
            print("\e[32m%c\e[0m", c);
            break;
        default:
        case TOK_VALUE:
            print("\e[39m%c\e[0m", c);
            break;
        case TOK_BADKEY:
            print("\e[31m%c\e[0m", c);
            break;
        case TOK_COMMENT:
            print("\e[33m%c\e[0m", c);
            break;
    }
}

static bool editor_no_term_reset = false;

// Record which buffer offset every printed character cell holds,
// so that mouse clicks resolve to a cursor position easily.
static void editor_map_cell(size_t *cell_map, size_t index) {
    size_t x, y;
    terms[0]->get_cursor_pos(terms[0], &x, &y);
    if (x < terms[0]->cols && y < terms[0]->rows) {
        cell_map[y * terms[0]->cols + x] = index;
    }
}

// Scanning left makes clicks past the end of a line land on the line end.
static size_t editor_cell_to_offset(size_t *cell_map, size_t x, size_t y) {
    if (y >= terms[0]->rows) {
        return (size_t)-1;
    }
    if (x >= terms[0]->cols) {
        x = terms[0]->cols - 1;
    }
    for (size_t i = x + 1; i-- > 0; ) {
        size_t offset = cell_map[y * terms[0]->cols + i];
        if (offset != (size_t)-1) {
            return offset;
        }
    }
    return (size_t)-1;
}

char *config_entry_editor(const char *title, const char *orig_entry) {
    FOR_TERM(TERM->autoflush = false);

    FOR_TERM(TERM->cursor_enabled = true);

    print("\e[2J\e[H");

    if (booting_from_editor) {
        orig_entry = saved_orig_entry;
        title = saved_title;
    }

    size_t cursor_offset  = 0;
    size_t entry_size     = strlen(orig_entry);
    size_t _window_size   = terms[0]->rows - 7 + (menu_branding[0] == '\0' ? 2 : 0);
    size_t window_row     = 0;
    size_t line_size      = terms[0]->cols - 2;

    // Skip leading newlines
    while (*orig_entry == '\n') {
        orig_entry++;
        entry_size--;
    }

    if (entry_size >= EDITOR_MAX_BUFFER_SIZE) {
        panic(true, "Entry is too big to be edited.");
    }

    bool syntax_highlighting_enabled = true;
    char *syntax_highlighting_enabled_config = config_get_value(NULL, 0, "EDITOR_HIGHLIGHTING");
    if (syntax_highlighting_enabled_config != NULL
     && strcmp(syntax_highlighting_enabled_config, "no") == 0) {
        syntax_highlighting_enabled = false;
    }

    validation_enabled = true;
    char *validation_enabled_config = config_get_value(NULL, 0, "EDITOR_VALIDATION");
    if (validation_enabled_config != NULL
     && strcmp(validation_enabled_config, "no") == 0) {
        validation_enabled = false;
    }

    char *buffer = ext_mem_alloc(EDITOR_MAX_BUFFER_SIZE);
    memcpy(buffer, orig_entry, entry_size);
    buffer[entry_size] = 0;

    size_t cell_map_size = terms[0]->cols * terms[0]->rows * sizeof(size_t);
    size_t *cell_map = ext_mem_alloc(cell_map_size);

refresh:
    mouse_erase_pointer();
    memset(cell_map, 0xff, cell_map_size);
    print("\e[2J\e[H");
    FOR_TERM(TERM->cursor_enabled = false);
    {
        size_t help_row = 1;
        if (menu_branding[0] != '\0') {
            print_anchored(menu_branding, menu_branding_colour, 1);
            help_row = 3;
        }
        size_t help_col = terms[0]->cols > 39 ? (terms[0]->cols - 39) / 2 : 0;
        set_cursor_pos_helper(help_col, help_row);
        print("%sESC\e[0m Discard and Exit    %sF10/CTRL+X\e[0m Boot", interface_help_colour, interface_help_colour);
        set_cursor_pos_helper(0, help_row + 2);
    }

    print(SERIAL_CONSOLE ? "/" : "┌");
    for (size_t i = 0; i < terms[0]->cols - 2; i++) {
        switch (i) {
            case 1: case 2: case 3:
                if (window_row > 0) {
                    print(SERIAL_CONSOLE ? "^" : "↑");
                    break;
                }
                // FALLTHRU
            default: {
                size_t title_length = strlen(title);
                size_t max_title = terms[0]->cols - 4;
                size_t display_length = title_length;
                bool truncated = false;
                if (display_length > max_title && max_title > 3) {
                    display_length = max_title;
                    truncated = true;
                }
                if (i == (terms[0]->cols - display_length - 4) / 2) {
                    if (truncated) {
                        print(SERIAL_CONSOLE ? "|%S...|" : "┤%S...├", title, (size_t)(display_length - 3));
                    } else {
                        print(SERIAL_CONSOLE ? "|%s|" : "┤%s├", title);
                    }
                    i += (display_length + 2) - 1;
                } else {
                    print(SERIAL_CONSOLE ? "-" : "─");
                }
            }
        }
    }
    size_t tmpx, tmpy;

    terms[0]->get_cursor_pos(terms[0], &tmpx, &tmpy);
    print(SERIAL_CONSOLE ? "\\" : "┐");
    set_cursor_pos_helper(0, tmpy + 1);
    print(SERIAL_CONSOLE ? "|" : "│");

    // Always overwritten by the walk below; the compiler cannot prove it.
    size_t cursor_x, cursor_y;
    terms[0]->get_cursor_pos(terms[0], &cursor_x, &cursor_y);
    size_t window_end = window_row + _window_size;
    size_t screen_row = 0, line_offset = 0, cursor_row = 0;
    bool printed_cursor = false;
    bool printed_early = false;
    int token_type = validate_line(buffer);
    size_t tab_space_count = 0;
    for (size_t i = 0; ; i++) {
        // The window is placed from this row, so the cursor must be taken
        // where the character starts rather than part way through a tab.
        if (i == cursor_offset) {
            cursor_row = screen_row;
            if (screen_row >= window_row && screen_row < window_end) {
                terms[0]->get_cursor_pos(terms[0], &cursor_x, &cursor_y);
                printed_cursor = true;
            }
        }

        // tab
        if (buffer[i] == '\t') {
            tab_space_count = 8 - (line_offset % 8);
            goto tab_part;
        }

        // newline
        if (buffer[i] == '\n'
         && screen_row >= window_row
         && screen_row < window_end) {
            editor_map_cell(cell_map, i);
            size_t x, y;
            terms[0]->get_cursor_pos(terms[0], &x, &y);
            set_cursor_pos_helper(terms[0]->cols - 1, y);
            if (screen_row == window_end - 1) {
                terms[0]->get_cursor_pos(terms[0], &tmpx, &tmpy);
                print(SERIAL_CONSOLE ? "|" : "│");
                set_cursor_pos_helper(0, tmpy + 1);
                print(SERIAL_CONSOLE ? "\\" : "└");
            } else {
                terms[0]->get_cursor_pos(terms[0], &tmpx, &tmpy);
                print(SERIAL_CONSOLE ? "|" : "│");
                set_cursor_pos_helper(0, tmpy + 1);
                print(SERIAL_CONSOLE ? "|" : "│");
            }
            line_offset = 0;
            token_type = validate_line(buffer + i + 1);
            screen_row++;
            continue;
        }

        // switch to token type 1 if equals sign
        if (token_type == TOK_KEY && buffer[i] == ':') token_type = TOK_EQUALS;

tab_part:
        // The newline branches end the row; a newline must not wrap it as well.
        if (buffer[i] != 0 && buffer[i] != '\n'
         && line_offset % line_size == line_size - 1) {
            if (screen_row >= window_row && screen_row < window_end) {
                editor_map_cell(cell_map, i);
                if (syntax_highlighting_enabled) {
                    putchar_tokencol(token_type, tab_space_count ? ' ' : buffer[i]);
                } else {
                    print("%c", tab_space_count ? ' ' : buffer[i]);
                }
                size_t x, y;
                terms[0]->get_cursor_pos(terms[0], &x, &y);
                if (y >= terms[0]->rows - 2) {
                    print(SERIAL_CONSOLE ? ">" : "→");
                    set_cursor_pos_helper(0, y + 1);
                    print(SERIAL_CONSOLE ? "\\" : "└");
                } else {
                    print(SERIAL_CONSOLE ? ">" : "→");
                    set_cursor_pos_helper(0, y + 1);
                    print(SERIAL_CONSOLE ? "<" : "←");
                }
            } else if (screen_row + 1 == window_row) {
                // The window can begin partway through a line, so its first row
                // continues one rather than starting it.
                size_t x, y;
                terms[0]->get_cursor_pos(terms[0], &x, &y);
                set_cursor_pos_helper(0, y);
                print(SERIAL_CONSOLE ? "<" : "←");
            }
            if (tab_space_count != 0) {
                tab_space_count--;
            }
            printed_early = true;
            screen_row++;
        }

        if (buffer[i] == 0
         && screen_row >= window_row
         && screen_row < window_end) {
            editor_map_cell(cell_map, i);
        }

        if (buffer[i] == 0) {
            break;
        }

        if (buffer[i] == '\n') {
            line_offset = 0;
            token_type = validate_line(buffer + i + 1);
            screen_row++;
            continue;
        }

        if (!printed_early) {
            // syntax highlighting
            if (screen_row >= window_row && screen_row < window_end) {
                editor_map_cell(cell_map, i);
                if (syntax_highlighting_enabled) {
                    putchar_tokencol(token_type, tab_space_count ? ' ' : buffer[i]);
                } else {
                    print("%c", tab_space_count ? ' ' : buffer[i]);
                }
            }

            if (tab_space_count != 0) {
                tab_space_count--;
            }
        }

        printed_early = false;
        line_offset++;

        // switch to token type 2 after equals sign
        if (token_type == TOK_EQUALS) token_type = TOK_VALUE;

        if (tab_space_count != 0) {
            goto tab_part;
        }
    }

    // Anchoring the window to a screen row lets it begin partway through a
    // line; the second pass computes the same anchor, so this cannot repeat.
    if (!printed_cursor) {
        size_t anchor = cursor_row;
        if (cursor_row >= window_end) {
            anchor = cursor_row - _window_size + 1;
        }
        if (anchor != window_row) {
            window_row = anchor;
            goto refresh;
        }
    }

    if (screen_row - window_row < _window_size) {
        size_t x, y;
        for (size_t i = 0; i < (_window_size - (screen_row - window_row)) - 1; i++) {
            terms[0]->get_cursor_pos(terms[0], &x, &y);
            set_cursor_pos_helper(terms[0]->cols - 1, y);
            print(SERIAL_CONSOLE ? "|" : "│");
            set_cursor_pos_helper(0, y + 1);
            print(SERIAL_CONSOLE ? "|" : "│");
        }
        terms[0]->get_cursor_pos(terms[0], &x, &y);
        set_cursor_pos_helper(terms[0]->cols - 1, y);
        print(SERIAL_CONSOLE ? "|" : "│");
        set_cursor_pos_helper(0, y + 1);
        print(SERIAL_CONSOLE ? "\\" : "└");
    }

    {
        const char *overflow_msg = (strlen(buffer) >= EDITOR_MAX_BUFFER_SIZE - 1) ? "Buffer full" : NULL;
        size_t overflow_len = overflow_msg ? strlen(overflow_msg) : 0;

        for (size_t i = 0; i < terms[0]->cols - 2; i++) {
            switch (i) {
                case 1: case 2: case 3:
                    if (screen_row - window_row >= _window_size) {
                        print(SERIAL_CONSOLE ? "v" : "↓");
                        break;
                    }
                    // FALLTHRU
                default:
                    if (overflow_msg != NULL
                     && i == (terms[0]->cols - overflow_len - 4) / 2) {
                        print(SERIAL_CONSOLE ? "|" : "┤");
                        print("\e[31m%s\e[0m", overflow_msg);
                        print(SERIAL_CONSOLE ? "|" : "├");
                        i += (overflow_len + 2) - 1;
                    } else {
                        print(SERIAL_CONSOLE ? "-" : "─");
                    }
            }
        }
    }
    terms[0]->get_cursor_pos(terms[0], &tmpx, &tmpy);
    print(SERIAL_CONSOLE ? "/" : "┘");

    // Hack to redraw the cursor
    set_cursor_pos_helper(cursor_x, cursor_y);
    FOR_TERM(TERM->cursor_enabled = true);

    FOR_TERM(TERM->double_buffer_flush(TERM));
    mouse_render_pointer_overlay();

    int c;
    for (;;) {
        c = pit_sleep_ms_and_quit_on_input((uint64_t)65535 * 1000);
        if (c == GETCHAR_MOUSE) {
            struct mouse_state mouse;
            mouse_get_state(&mouse);
            if (mouse.wheel != 0) {
                for (int i = mouse.wheel; i < 0; i++) {
                    cursor_offset = get_prev_line(cursor_offset, buffer);
                }
                for (int i = mouse.wheel; i > 0; i--) {
                    cursor_offset = get_next_line(cursor_offset, buffer);
                }
                goto refresh;
            }
            if (mouse.click) {
                size_t offset = editor_cell_to_offset(cell_map, mouse.click_x, mouse.click_y);
                if (offset != (size_t)-1) {
                    cursor_offset = offset;
                    goto refresh;
                }
            }
            mouse_render_pointer_overlay();
            continue;
        }
        if (c != 0) {
            break;
        }
    }
    size_t buffer_len = strlen(buffer);
    switch (c) {
        case GETCHAR_CURSOR_DOWN:
            cursor_offset = get_next_line(cursor_offset, buffer);
            break;
        case GETCHAR_CURSOR_UP:
            cursor_offset = get_prev_line(cursor_offset, buffer);
            break;
        case GETCHAR_CURSOR_LEFT:
            if (cursor_offset) {
                cursor_offset--;
            }
            break;
        case GETCHAR_CURSOR_RIGHT:
            if (cursor_offset < buffer_len) {
                cursor_offset++;
            }
            break;
        case GETCHAR_HOME: {
            size_t displacement;
            get_line_offset(&displacement, cursor_offset, buffer);
            cursor_offset -= displacement;
            break;
        }
        case GETCHAR_END: {
            cursor_offset += get_line_length(cursor_offset, buffer);
            break;
        }
        case '\b':
            if (cursor_offset) {
                cursor_offset--;
        case GETCHAR_DELETE:
                for (size_t i = cursor_offset; i < buffer_len; i++) {
                    buffer[i] = buffer[i+1];
                    if (!buffer[i])
                        break;
                }
            }
            break;
        case GETCHAR_F10:
            memcpy(saved_orig_entry, buffer, buffer_len);
            saved_orig_entry[buffer_len] = 0;
            size_t title_len = strlen(title);
            if (title_len >= sizeof(saved_title)) {
                title_len = sizeof(saved_title) - 4;
                memcpy(saved_title, title, title_len);
                memcpy(saved_title + title_len, "...", 4);
            } else {
                memcpy(saved_title, title, title_len);
                saved_title[title_len] = 0;
            }
            pmm_free(cell_map, cell_map_size);
            mouse_erase_pointer();
            editor_no_term_reset ? editor_no_term_reset = false : reset_term();
            booting_from_editor = true;
            return buffer;
        case GETCHAR_ESCAPE:
            pmm_free(cell_map, cell_map_size);
            pmm_free(buffer, EDITOR_MAX_BUFFER_SIZE);
            mouse_erase_pointer();
            editor_no_term_reset ? editor_no_term_reset = false : reset_term();
            booting_from_editor = false;
            return NULL;
        default:
            if (buffer_len < EDITOR_MAX_BUFFER_SIZE - 1) {
                // Accept ASCII printables plus the Latin-1 range (0xa0-0xff)
                // the AZERTY layout emits for accented keys.
                if (isprint(c) || (c >= 0xa0 && c <= 0xff) || c == '\n' || c == '\t') {
                    for (size_t i = buffer_len; ; i--) {
                        buffer[i+1] = buffer[i];
                        if (i == cursor_offset)
                            break;
                    }
                    buffer[cursor_offset++] = c;
                }
            }
            break;
    }

    goto refresh;
}

// Matches one architecture name against a space separated list of them.
static bool arch_in_list(const char *list, const char *arch) {
    while (*list) {
        const char *end = list;
        while (*end && !isspace(*end)) {
            ++end;
        }
        if (list == end) {
            ++list;
            continue;
        }

        char buf[16];
        size_t len = end - list;

        // A name longer than the buffer matches no architecture, so it is
        // passed over rather than truncated into one that could.
        if (len < sizeof(buf)) {
            memcpy(buf, list, len);
            buf[len] = '\0';
            if (strcasecmp(buf, arch) == 0) {
                return true;
            }
        }

        list = end;
    }

    return false;
}

static inline bool should_skip_entry(struct menu_entry *entry) {
    if (entry->skipped_computed) {
        return entry->skipped;
    }
    if (entry->sub != NULL) {
        entry->skipped = false;
        entry->skipped_computed = true;
        return false;
    }
    char *cur_entry_protocol = config_get_value(entry->body, 0, "PROTOCOL");
    if (cur_entry_protocol) {
#if defined(UEFI)
        if (strcmp(cur_entry_protocol, "bios") == 0) {
#elif defined(BIOS)
        if (strcmp(cur_entry_protocol, "efi") == 0
         || strcmp(cur_entry_protocol, "efi_boot_entry") == 0) {
#endif
            entry->skipped = true;
            entry->skipped_computed = true;
            return true;
        }
    }
    char *cur_entry_if_fw_type = config_get_value(entry->body, 0, "IF_FW_TYPE");
    if (cur_entry_if_fw_type) {
        if (strcasecmp(cur_entry_if_fw_type, current_firmware()) != 0) {
            entry->skipped = true;
            entry->skipped_computed = true;
            return true;
        }
    }
    char *cur_entry_if_arch = config_get_value(entry->body, 0, "IF_ARCH");
    if (cur_entry_if_arch && !arch_in_list(cur_entry_if_arch, current_arch())) {
        entry->skipped = true;
        entry->skipped_computed = true;
        return true;
    }
    char *cur_entry_if_loader_arch = config_get_value(entry->body, 0, "IF_LOADER_ARCH");
    if (cur_entry_if_loader_arch && !arch_in_list(cur_entry_if_loader_arch, loader_arch())) {
        entry->skipped = true;
        entry->skipped_computed = true;
        return true;
    }
    entry->skipped = false;
    entry->skipped_computed = true;
    return false;
}

// Count visible (non-skipped) entries in a subtree, respecting expansion state.
static size_t count_visible_entries(struct menu_entry *entry) {
    size_t count = 0;
    while (entry != NULL) {
        if (should_skip_entry(entry)) {
            entry = entry->next;
            continue;
        }
        count++;
        if (entry->sub && entry->expanded) {
            count += count_visible_entries(entry->sub);
        }
        entry = entry->next;
    }
    return count;
}

#if defined(UEFI)
// Count same-named non-skipped siblings preceding this entry (for #N suffix).
static size_t get_sibling_dup_index(struct menu_entry *entry) {
    if (entry->dup_index_computed) {
        return entry->dup_index;
    }
    struct menu_entry *first = entry->parent != NULL ? entry->parent->sub : menu_tree;
    size_t index = 0;
    for (struct menu_entry *e = first; e != entry; e = e->next) {
        if (should_skip_entry(e)) {
            continue;
        }
        if (strcmp(e->name, entry->name) == 0) {
            index++;
        }
    }
    entry->dup_index = index;
    entry->dup_index_computed = true;
    return index;
}

// Write a name into buf, escaping \, / and # characters.
// Returns number of bytes written (not counting NUL terminator).
static size_t escape_name(const char *name, char *buf, size_t buf_size) {
    if (buf_size == 0) {
        return 0;
    }
    size_t j = 0;
    for (size_t i = 0; name[i] != '\0'; i++) {
        if (name[i] == '\\' || name[i] == '/' || name[i] == '#') {
            if (j + 2 < buf_size) {
                buf[j++] = '\\';
                buf[j++] = name[i];
            } else {
                break;
            }
        } else {
            if (j + 1 < buf_size) {
                buf[j++] = name[i];
            } else {
                break;
            }
        }
    }
    buf[j] = '\0';
    return j;
}

static void get_entry_path(struct menu_entry *entry, char *buf, size_t buf_size, size_t *pos) {
    if (entry == NULL || buf_size == 0) {
        return;
    }

    if (entry->parent != NULL) {
        get_entry_path(entry->parent, buf, buf_size, pos);
        if (*pos < buf_size - 1) {
            buf[(*pos)++] = '/';
        }
    }

    size_t remaining = *pos < buf_size ? buf_size - *pos : 0;
    *pos += escape_name(entry->name, buf + *pos, remaining);

    size_t dup_index = get_sibling_dup_index(entry);
    if (dup_index > 0 && *pos < buf_size - 1) {
        buf[(*pos)++] = '#';
        char digits[16];
        size_t ndigits = 0;
        size_t val = dup_index;
        do {
            digits[ndigits++] = '0' + (val % 10);
            val /= 10;
        } while (val > 0);
        for (size_t i = ndigits; i > 0 && *pos < buf_size - 1; i--) {
            buf[(*pos)++] = digits[i - 1];
        }
    }

    if (*pos < buf_size) {
        buf[*pos] = '\0';
    }
}

// systemd takes a boot loader entry identifier only as a filename within
// [a-zA-Z0-9+_.@-], so the canonical entry path is mapped onto that set:
// '/' becomes '.', any other byte outside it '-'. Where two entries map to
// one identifier, the later in menu order gains a "-N" suffix.
#define BLI_ID_MAX 256

static bool bli_id_char_ok(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')
        || (c >= 'A' && c <= 'Z') || c == '+' || c == '_' || c == '.'
        || c == '@' || c == '-';
}

static void bli_entry_base_id(struct menu_entry *entry, char *buf) {
    char path[MENU_PATH_MAX];
    size_t pos = 0;
    get_entry_path(entry, path, sizeof(path), &pos);

    const char *p = path;
    if (*p == '/') {
        p++;
    }

    // Room for the terminator and a duplicate suffix within the filename
    // length systemd accepts.
    size_t o = 0;
    for (; *p != '\0' && o < BLI_ID_MAX - 24; p++) {
        if (bli_id_char_ok(*p)) {
            buf[o++] = *p;
        } else if (*p == '/') {
            buf[o++] = '.';
        } else {
            buf[o++] = '-';
        }
    }
    buf[o] = '\0';

    // A filename may not be empty, `.`, or `..`.
    if (buf[0] == '\0' || strcmp(buf, ".") == 0 || strcmp(buf, "..") == 0) {
        buf[o++] = '-';
        buf[o] = '\0';
    }
}

static bool bli_id_dups_before(struct menu_entry *node, struct menu_entry *stop,
                               const char *base, size_t *dups) {
    for (; node != NULL; node = node->next) {
        if (should_skip_entry(node)) {
            continue;
        }
        if (node->sub != NULL) {
            if (bli_id_dups_before(node->sub, stop, base, dups)) {
                return true;
            }
            continue;
        }
        if (node == stop) {
            return true;
        }
        char other[BLI_ID_MAX];
        bli_entry_base_id(node, other);
        if (strcmp(other, base) == 0) {
            (*dups)++;
        }
    }
    return false;
}

static void bli_entry_id(struct menu_entry *entry, char *buf) {
    bli_entry_base_id(entry, buf);

    size_t dups = 0;
    bli_id_dups_before(menu_tree, entry, buf, &dups);
    if (dups == 0) {
        return;
    }

    size_t o = strlen(buf);
    buf[o++] = '-';
    char digits[20];
    size_t ndigits = 0;
    size_t val = dups + 1;
    do {
        digits[ndigits++] = '0' + (val % 10);
        val /= 10;
    } while (val > 0);
    for (size_t i = ndigits; i > 0; i--) {
        buf[o++] = digits[i - 1];
    }
    buf[o] = '\0';
}

static struct menu_entry *bli_id_to_entry(struct menu_entry *node, const char *id) {
    for (; node != NULL; node = node->next) {
        if (should_skip_entry(node)) {
            continue;
        }
        if (node->sub != NULL) {
            struct menu_entry *found = bli_id_to_entry(node->sub, id);
            if (found != NULL) {
                return found;
            }
            continue;
        }
        char buf[BLI_ID_MAX];
        bli_entry_id(node, buf);
        if (strcmp(buf, id) == 0) {
            return node;
        }
    }
    return NULL;
}

static bool bli_publish_entries_walk(struct menu_entry *node) {
    for (; node != NULL; node = node->next) {
        if (should_skip_entry(node)) {
            continue;
        }
        if (node->sub != NULL) {
            if (!bli_publish_entries_walk(node->sub)) {
                return false;
            }
            continue;
        }
        char buf[BLI_ID_MAX];
        bli_entry_id(node, buf);
        if (!bli_entries_add(buf)) {
            return false;
        }
    }
    return true;
}
#endif

// Parse one component from an escaped path string.
// Writes the unescaped name into name_buf and the duplicate index into *dup_index.
// Returns a pointer to the remainder of the path (past the separator).
static const char *parse_path_component(const char *path, char **name_out, size_t *dup_index) {
    *dup_index = 0;
    const char *p = path;

    // First pass: measure the component length
    size_t len = 0;
    const char *scan = path;
    while (*scan != '\0' && *scan != '/') {
        if (*scan == '\\' && scan[1] != '\0') {
            len++;
            scan += 2;
            continue;
        }
        if (*scan == '#') {
            const char *q = scan + 1;
            if (*q >= '0' && *q <= '9') {
                while (*q >= '0' && *q <= '9') {
                    q++;
                }
                if (*q == '\0' || *q == '/') {
                    break;
                }
            }
        }
        len++;
        scan++;
    }

    // Allocate and fill
    char *name_buf = ext_mem_alloc(len + 1);
    size_t j = 0;

    while (*p != '\0' && *p != '/') {
        if (*p == '\\' && p[1] != '\0') {
            name_buf[j++] = p[1];
            p += 2;
            continue;
        }
        if (*p == '#') {
            const char *q = p + 1;
            if (*q >= '0' && *q <= '9') {
                const char *start = q;
                while (*q >= '0' && *q <= '9') {
                    q++;
                }
                if (*q == '\0' || *q == '/') {
                    *dup_index = strtoui(start, NULL, 10);
                    p = q;
                    break;
                }
            }
        }
        name_buf[j++] = *p;
        p++;
    }

    name_buf[j] = '\0';
    *name_out = name_buf;

    if (*p == '/') {
        p++;
    }
    return p;
}

// Find an entry by its escaped path string. If expand_dirs is true, directories on the
// path to the target are expanded. Returns true if found, writing the entry and its
// visible index to *found_entry and *found_index.
static bool find_entry_by_path(const char *path, struct menu_entry *current_entry,
                                size_t base_index, struct menu_entry **found_entry,
                                size_t *found_index, bool expand_dirs) {
    char *comp_name;
    size_t dup_index = 0;
    const char *rest = parse_path_component(path, &comp_name, &dup_index);
    bool is_last = (*rest == '\0');

    size_t idx = base_index;
    size_t same_name_count = 0;
    bool ret = false;

    while (current_entry != NULL) {
        if (should_skip_entry(current_entry)) {
            current_entry = current_entry->next;
            continue;
        }

        bool name_matches = (strcmp(current_entry->name, comp_name) == 0);

        if (name_matches && same_name_count == dup_index) {
            if (is_last) {
                *found_entry = current_entry;
                if (found_index != NULL) {
                    *found_index = idx;
                }
                ret = true;
                break;
            } else if (current_entry->sub != NULL) {
                if (expand_dirs) {
                    current_entry->expanded = true;
                }
                ret = find_entry_by_path(rest, current_entry->sub,
                                         idx + 1, found_entry, found_index, expand_dirs);
                break;
            }
        }

        if (name_matches) {
            same_name_count++;
        }

        idx++;
        if (current_entry->sub && current_entry->expanded) {
            idx += count_visible_entries(current_entry->sub);
        }

        current_entry = current_entry->next;
    }

    pmm_free(comp_name, strlen(comp_name) + 1);
    return ret;
}

#if defined(UEFI)
// A LoaderEntries identifier names the entry; a path is also accepted, as
// an older LoaderEntryDefault in NVRAM can hold one.
static void find_entry_by_bli_id_or_path(const char *str,
                                         struct menu_entry **found_entry,
                                         size_t *found_index) {
    struct menu_entry *entry = bli_id_to_entry(menu_tree, str);
    if (entry != NULL) {
        char path[MENU_PATH_MAX];
        size_t pos = 0;
        get_entry_path(entry, path, sizeof(path), &pos);
        find_entry_by_path(path, menu_tree, 0, found_entry, found_index, true);
        if (*found_entry != NULL) {
            return;
        }
    }
    find_entry_by_path(str, menu_tree, 0, found_entry, found_index, true);
}
#endif

// Prints the tree decorations and the entry marker. Mirrored emits them after
// the name, with the corners and the arrow flipped, so that a right-aligned
// tree branches outwards to the right.
static void print_tree_branch(const struct menu_entry *entry, size_t level, bool mirrored) {
    const struct menu_entry *ancestor;

    if (mirrored) {
        const char *bar = SERIAL_CONSOLE ? "| " : "\u2502 ";
        if (entry->sub != NULL) {
            print(entry->expanded ? "[-]" : "[+]");
        } else if (level != 0) {
            print(SERIAL_CONSOLE ? "<--" : "\u25c4\u2500\u2500");
        } else {
            print("   ");
        }

        if (level != 0) {
            if (entry->next != NULL) {
                print(SERIAL_CONSOLE ? "| " : "\u2524 ");
            } else {
                print(SERIAL_CONSOLE ? "' " : "\u2518 ");
            }
            for (size_t i = 1; i < level; i++) {
                ancestor = entry;
                for (size_t j = 0; j < i; j++) {
                    ancestor = ancestor->parent;
                }
                print(ancestor->next != NULL ? bar : "  ");
            }
        }

        return;
    }

    if (level != 0) {
        const char *bar = SERIAL_CONSOLE ? " |" : " \u2502";
        for (size_t i = level - 1; i > 0; i--) {
            ancestor = entry;
            for (size_t j = 0; j < i; j++) {
                ancestor = ancestor->parent;
            }
            print(ancestor->next != NULL ? bar : "  ");
        }

        if (entry->next != NULL) {
            print(SERIAL_CONSOLE ? " |" : " \u251c");
        } else {
            print(SERIAL_CONSOLE ? " `" : " \u2514");
        }
    }

    if (entry->sub != NULL) {
        print(entry->expanded ? "[-]" : "[+]");
    } else if (level != 0) {
        print(SERIAL_CONSOLE ? "-->" : "\u2500\u2500\u25ba");
    } else {
        print("   ");
    }
}

struct tree_metrics {
    size_t prefix;
    size_t width;
    size_t height;
    bool tabs;
};

static size_t print_tree(
    size_t offset,
    size_t window,
    const char *shift,
    size_t level,
    size_t base_index,
    size_t selected_entry,
    struct menu_entry *current_entry,
    struct menu_entry **selected_menu_entry,
    struct tree_metrics *measure,
    size_t block_width
) {
    size_t max_entries = 0;

    bool no_print = shift == NULL || measure != NULL;
    size_t prefix = shift == NULL ? 0 : strlen(shift);
    bool mirrored = menu_align == MENU_PLACEMENT_END;

    for (;;) {
        size_t cur_len = 2 * level + 3;
        if (current_entry == NULL) {
            break;
        }
        if (should_skip_entry(current_entry)) {
            current_entry = current_entry->next;
            continue;
        }
        if (!no_print && base_index + max_entries < offset) {
            goto skip_line;
        }
        if (!no_print && base_index + max_entries >= offset + window) {
            goto skip_line;
        }
        if (!no_print) {
            size_t room = terms[0]->cols - prefix;
            // Trim the branch before losing the first character. Keep the full
            // branch when a single-cell name still fits.
            size_t depth = level;
            if (room >= 7 && cur_len + 4 > room
             && (cur_len + 3 > room || text_end(current_entry->name, 0, true) > 1)) {
                depth = (room - 7) / 2;
                cur_len = 2 * depth + 3;
            }
            size_t name_col = prefix + 1 + (mirrored ? 0 : cur_len);
            size_t width = text_end(current_entry->name, name_col, true) - name_col;
            size_t block = block_width < room ? block_width : room;
            size_t line_len = cur_len + 2 + width;
            size_t pad = 0;
            if (menu_align != MENU_PLACEMENT_START && block > line_len) {
                pad = block - line_len;
                if (menu_align == MENU_PLACEMENT_CENTER) {
                    pad /= 2;
                }
            }

            print("%s", shift);
            for (size_t i = 0; i < pad; i++) {
                print(" ");
            }
            if (!mirrored) {
                print_tree_branch(current_entry, depth, false);
            }
            if (base_index + max_entries == selected_entry) {
                print("\e[7m");
            }
            print(" ");
            print_fitted(current_entry->name, name_col, width, room - pad - cur_len - 2, true);
            print(" \e[0m");
            if (mirrored) {
                print_tree_branch(current_entry, depth, true);
            }

            // The firmware's console advances the cursor as it writes, so a
            // row that ends in the last column has already moved to the next
            // one, and a newline here would take a second row. Flanterm's
            // framebuffer terminal defers that move, and needs the newline.
            size_t x, y;
            terms[0]->get_cursor_pos(terms[0], &x, &y);
            if (x != 0) {
                print("\n");
            }
        }

        if (base_index + max_entries == selected_entry) {
            *selected_menu_entry = current_entry;
        }

        if (measure != NULL) {
            measure->height++;
            size_t col = measure->prefix + 1 + (mirrored ? 0 : cur_len);
            size_t width = cur_len + 2 + text_end(current_entry->name, col, true) - col;
            if (strchr(current_entry->name, '\t') != NULL) {
                measure->tabs = true;
            }
            if (width > measure->width) {
                measure->width = width;
            }
        }
skip_line:
        if (current_entry->sub && current_entry->expanded) {
            max_entries += print_tree(
                offset, window, shift, level + 1, base_index + max_entries + 1, selected_entry,
                current_entry->sub, selected_menu_entry, measure, block_width
            );
        }
        max_entries++;
        current_entry = current_entry->next;
    }
    return max_entries;
}

static size_t tree_width_at(size_t prefix) {
    struct tree_metrics tree = { .prefix = prefix };
    struct menu_entry *unused;
    print_tree(0, 0, NULL, 0, 0, 0, menu_tree, &unused, &tree, 0);
    return tree.width;
}

// Moving right cannot move a tab stop left. Find the last position that fits,
// then compare the two positions either side of the center.
static size_t tree_position(const struct tree_metrics *tree, size_t leading) {
    size_t cols = terms[0]->cols;
    if (tree->width > cols) {
        return 1;
    }
    if (!tree->tabs) {
        return anchored_text_x(tree->width, leading);
    }

    size_t low = 0;
    size_t high = cols - 1;
    while (low < high) {
        size_t mid = low + (high - low + 1) / 2;
        if (mid + tree_width_at(mid) <= cols) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    size_t right = low;
    if (menu_anchor_h != MENU_PLACEMENT_CENTER) {
        return offset_x(menu_anchor_h == MENU_PLACEMENT_END ? right : 0, right);
    }

    low = 0;
    while (low < high) {
        size_t mid = (low + high) / 2;
        if (2 * mid + leading + tree_width_at(mid) < cols) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (low != 0) {
        size_t here = 2 * low + leading + tree_width_at(low);
        size_t prev = 2 * (low - 1) + leading + tree_width_at(low - 1);
        if (here + prev >= 2 * cols) {
            low--;
        }
    }
    return offset_x(low, right);
}

no_unwind static struct memmap_entry *rewound_memmap = NULL;
no_unwind static size_t rewound_memmap_entries = 0;
static no_unwind uint8_t *rewound_data;
#if defined(BIOS)
static no_unwind uint8_t *rewound_s2_data;
static no_unwind uint8_t *rewound_bss;
#endif

extern symbol data_begin;
extern symbol data_end;
#if defined(BIOS)
extern symbol s2_data_begin;
extern symbol s2_data_end;
extern symbol bss_begin;
extern symbol bss_end;
#endif

static void menu_init_term(void) {
    keyboard_layout_init();

    // If there is GRAPHICS config key and the value is "yes", enable graphics
#if defined(BIOS)
    char *graphics = config_get_value(NULL, 0, "GRAPHICS");
#elif defined(UEFI)
    char *graphics = "yes";
#endif
    if (graphics == NULL || strcmp(graphics, "no") != 0) {
        size_t req_width = 0, req_height = 0, req_bpp = 0;

        char *menu_resolution = config_get_value(NULL, 0, "INTERFACE_RESOLUTION");
        if (menu_resolution != NULL)
            parse_resolution(&req_width, &req_height, &req_bpp, menu_resolution);

        if (!quiet && !gterm_init(NULL, NULL, NULL, req_width, req_height)) {
#if defined(BIOS)
            vga_textmode_init(true);
#elif defined(UEFI)
            serial = true;
            term_fallback();
#endif
        }
    } else {
#if defined(BIOS)
        if (!quiet) {
            vga_textmode_init(true);
        }
#endif
    }

    // Terminal too small for menu, fall back to text console. Checked here so
    // that a later re-init cannot re-establish a size the menu cannot draw.
    if (!quiet && (terms[0]->cols < 40 || terms[0]->rows < 16)) {
#if defined(BIOS)
        vga_textmode_init(true);
#elif defined(UEFI)
        serial = true;
        term_fallback();
#endif
    }
}

#if defined(UEFI)
static struct volume *uefi_shell_volume = NULL;

static char *append_string(char *p, const char *s) {
    while (*s != '\0') {
        *p++ = *s++;
    }
    *p = '\0';
    return p;
}

static const char *uefi_shell_filename(void) {
#if defined(__x86_64__)
    return "shellx64.efi";
#elif defined(__i386__)
    return "shellia32.efi";
#elif defined(__aarch64__)
    return "shellaa64.efi";
#elif defined(__riscv)
    return "shellriscv64.efi";
#elif defined(__loongarch64)
    return "shellloongarch64.efi";
#else
#error Unknown UEFI architecture
#endif
}

static bool uefi_shell_available(void) {
    // Only what the verified config describes may boot under enforcement.
    if (misc_firmware_secure_boot) {
        return false;
    }

    if (uefi_shell_volume == NULL || uefi_shell_volume->pxe) {
        return false;
    }

    bool old_cif = case_insensitive_fopen;
    case_insensitive_fopen = true;
    struct file_handle *f = fopen(uefi_shell_volume, uefi_shell_filename());
    case_insensitive_fopen = old_cif;

    if (f == NULL) {
        return false;
    }

    fclose(f);
    return true;
}

noreturn static void boot_uefi_shell(void) {
    char shell_entry[160];
    char *p = shell_entry;

    mouse_deinit();

    p = append_string(p, "PROTOCOL: efi\nPATH: ");
    p = append_string(p, uefi_shell_volume->is_optical ? "odd" : "hdd");
    *p++ = '(';
    p = append_uint_dec(p, uefi_shell_volume->index);
    *p++ = ':';
    p = append_uint_dec(p, uefi_shell_volume->partition);
    p = append_string(p, "):/");
    p = append_string(p, uefi_shell_filename());
    *p++ = '\n';
    *p = '\0';

    if (!quiet) {
        reset_term();
    }
    // Opened the way uefi_shell_available() found it. Should the boot fail,
    // the menu it falls back to rewinds the flag along with the rest of .bss.
    case_insensitive_fopen = true;
    boot(shell_entry);
}

bool reboot_to_fw_ui_supported(void) {
    uint64_t os_indications_supported;
    size_t size = sizeof(os_indications_supported);
    struct efi_guid global_variable = EFI_GLOBAL_VARIABLE;
    efi_status status = gRT->get_variable(L"OsIndicationsSupported", &global_variable, NULL, &size, &os_indications_supported);
    if (status == EFI_SUCCESS && size == sizeof(os_indications_supported)) {
        return (os_indications_supported & EFI_OS_INDICATIONS_BOOT_TO_FW_UI) != 0;
    }
    return false;
}

noreturn void reboot_to_fw_ui(void) {
    mouse_deinit();
    reset_term();
    print("Rebooting to the firmware setup...\n");

    uint64_t os_indications;
    size_t size = sizeof(os_indications);
    struct efi_guid global_variable = EFI_GLOBAL_VARIABLE;
    efi_status status = gRT->get_variable(L"OsIndications", &global_variable, NULL, &size, &os_indications);
    if (status != EFI_SUCCESS || size != sizeof(os_indications)) {
        if (status == EFI_NOT_FOUND) {
            os_indications = 0;
            goto not_found;
        }

        panic(true, "Failed to get OsIndications variable, status=%X", (uint64_t)status);
    }

not_found:;
    uint64_t new_os_indications = os_indications | EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
    status = gRT->set_variable(L"OsIndications", &global_variable,
        EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
        sizeof(new_os_indications), &new_os_indications);

    if (status != EFI_SUCCESS) {
        panic(true, "Failed to set OsIndications variable, status=%X", (uint64_t)status);
    }

    gRT->reset_system(EFI_RESET_WARM, EFI_SUCCESS, 0, NULL);
    panic(true, "Failed to reboot to firmware UI");
}
#endif

// Map a terminal row to the visible index of the menu entry printed on it.
static bool row_to_entry_index(size_t row, size_t tree_row_start, size_t window,
                               size_t tree_offset, size_t max_entries, size_t *index) {
    if (row < tree_row_start || row >= tree_row_start + window) {
        return false;
    }
    size_t idx = tree_offset + (row - tree_row_start);
    if (idx >= max_entries) {
        return false;
    }
    *index = idx;
    return true;
}

static void print_entry_comment(const struct menu_entry *entry, size_t row) {
    const char *comment = config_get_value(entry->body, 0, "COMMENT");
    if (comment == NULL) {
        return;
    }

    FOR_TERM(TERM->scroll_enabled = false);
    print_anchored(comment, "\e[36m", row);
    FOR_TERM(TERM->scroll_enabled = true);
}

noreturn void _menu(bool first_run) {
    size_t data_size = (uintptr_t)data_end - (uintptr_t)data_begin;
#if defined(BIOS)
    size_t s2_data_size = (uintptr_t)s2_data_end - (uintptr_t)s2_data_begin;
    size_t bss_size = (uintptr_t)bss_end - (uintptr_t)bss_begin;
#endif

#if defined(UEFI)
    uefi_shell_volume = boot_volume;
#endif

    // The compiler cannot see what the copies below touch.
    asm volatile ("" ::: "memory");

    if (rewound_memmap != NULL) {
        memcpy(data_begin, rewound_data, data_size);
#if defined(BIOS)
        memcpy(s2_data_begin, rewound_s2_data, s2_data_size);
        memcpy(bss_begin, rewound_bss, bss_size);
#endif
        memcpy(memmap, rewound_memmap, rewound_memmap_entries * sizeof(struct memmap_entry));
        memmap_entries = rewound_memmap_entries;
    } else {
        rewound_data = ext_mem_alloc(data_size);
#if defined(BIOS)
        rewound_s2_data = ext_mem_alloc(s2_data_size);
        rewound_bss = ext_mem_alloc(bss_size);
#endif
        /* addition due to allocation potentially adding new memory map entries */
        rewound_memmap = ext_mem_alloc_counted(memmap_entries + 16, sizeof(struct memmap_entry));
        memcpy(rewound_memmap, memmap, memmap_entries * sizeof(struct memmap_entry));
        rewound_memmap_entries = memmap_entries;
        memcpy(rewound_data, data_begin, data_size);
#if defined(BIOS)
        memcpy(rewound_s2_data, s2_data_begin, s2_data_size);
        memcpy(rewound_bss, bss_begin, bss_size);
#endif
    }

    asm volatile ("" ::: "memory");

    term_fallback();

    if (bad_config == false) {
        if (!init_config_smbios()) {

#if defined(UEFI)
            if (init_config_disk(boot_volume)) {
#endif
            volume_iterate_parts(boot_volume,
#if defined(UEFI)
                if (_PART == boot_volume) {
                    continue;
                }
#endif
                if (!init_config_disk(_PART)) {
                    boot_volume = _PART;
                    break;
                }
            );
#if defined(UEFI)
            }
#endif
        }
    }

#if defined(UEFI)
    if (misc_firmware_secure_boot) {
        if (!config_ready) {
            panic(false, "config: Configuration file not found in authenticated boot");
        }
        editor_enabled = false;
    }
#endif

#if defined(__riscv)
    init_riscv(NULL);
#endif

    char *quiet_str = config_get_value(NULL, 0, "QUIET");
    quiet = quiet_str != NULL && strcmp(quiet_str, "yes") == 0;

    char *firmware_logo_str = config_get_value(NULL, 0, "FIRMWARE_LOGO");
    firmware_logo = firmware_logo_str != NULL && strcmp(firmware_logo_str, "yes") == 0;

    char *verbose_str = config_get_value(NULL, 0, "VERBOSE");
    verbose = verbose_str != NULL && strcmp(verbose_str, "yes") == 0;

    char *terse_str = config_get_value(NULL, 0, "TERSE");
    terse = terse_str != NULL && strcmp(terse_str, "yes") == 0;

    char *serial_str = config_get_value(NULL, 0, "SERIAL");
    serial =
#if defined(UEFI)
        is_efi_serial_present() &&
#endif
        serial_str != NULL && strcmp(serial_str, "yes") == 0;

#if defined(UEFI)
    if (!serial) {
        char *graphics_str = config_get_value(NULL, 0, "GRAPHICS");
        if (graphics_str != NULL && strcmp(graphics_str, "no") == 0) {
            serial = true;
        }
    }
#endif

#if defined(BIOS)
    {
        // The driver also transmits for a COM_OUTPUT build, which never sets
        // serial, so the rate has to be read whatever selected the output.
        char *baudrate_s = config_get_value(NULL, 0, "SERIAL_BAUDRATE");
        if (baudrate_s == NULL) {
            serial_baudrate = 115200;
        } else {
            // A rate the clock does not divide exactly programs a different
            // one; 50 is the slowest standard rate and bounds the wait.
            uint64_t baudrate = strtoui(baudrate_s, NULL, 10);
            if (baudrate < 50 || baudrate > 115200 || 115200 % baudrate != 0) {
                baudrate = 115200;
            }
            serial_baudrate = baudrate;
        }
    }

    // serial also picks the terminal's row budget and the menu's glyphs, so the
    // port is settled here rather than lazily at whatever prints first.
    serial_initialise();
#endif

#if defined(UEFI)
    if (misc_firmware_secure_boot) {
        measured_boot = tpm_present();
        if (first_run) {
            tpm_warn_capabilities();
        }
    } else {
        char *setting = config_get_value(NULL, 0, "MEASURED_BOOT");
        measured_boot = tpm_present() && setting != NULL && strcmp(setting, "yes") == 0;
    }

    // Measure the on-disk config bytes now that measured_boot is final.
    size_t raw_size;
    const char *raw = config_get_raw(&raw_size);
    if (raw != NULL) {
        tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                    raw, raw_size, "limine_cfg", NULL);
    }
#endif

    char *editor_enabled_str = config_get_value(NULL, 0, "EDITOR_ENABLED");
    if (editor_enabled_str != NULL && !misc_firmware_secure_boot) {
        editor_enabled = strcmp(editor_enabled_str, "yes") == 0;
    }

    char *help_hidden_str = config_get_value(NULL, 0, "INTERFACE_HELP_HIDDEN");
    if (help_hidden_str != NULL) {
        help_hidden = strcmp(help_hidden_str, "yes") == 0;
    }

    char *anchor_str = config_get_value(NULL, 0, "INTERFACE_ANCHOR");
    if (anchor_str != NULL) {
        const char *p = anchor_str;

        // The horizontal and vertical parts may come in either order.
        while (*p != 0) {
            while (*p == '_' || *p == ',' || *p == ' ') {
                p++;
            }

            const char *token = p;

            while (*p != 0 && *p != '_' && *p != ',' && *p != ' ') {
                p++;
            }

            size_t token_len = (size_t)(p - token);

            if (token_len == 4 && strncasecmp(token, "left", token_len) == 0) {
                menu_anchor_h = MENU_PLACEMENT_START;
            } else if (token_len == 5 && strncasecmp(token, "right", token_len) == 0) {
                menu_anchor_h = MENU_PLACEMENT_END;
            } else if (token_len == 6 && strncasecmp(token, "center", token_len) == 0) {
                menu_anchor_h = MENU_PLACEMENT_CENTER;
            } else if (token_len == 3 && strncasecmp(token, "top", token_len) == 0) {
                menu_anchor_v = MENU_PLACEMENT_START;
            } else if (token_len == 6 && strncasecmp(token, "middle", token_len) == 0) {
                menu_anchor_v = MENU_PLACEMENT_CENTER;
            } else if (token_len == 6 && strncasecmp(token, "bottom", token_len) == 0) {
                menu_anchor_v = MENU_PLACEMENT_END;
            }
        }
    }

    char *offset_x_str = config_get_value(NULL, 0, "INTERFACE_OFFSET_X");
    if (offset_x_str != NULL) {
        menu_offset_x = parse_signed_dec(offset_x_str);
    }

    char *offset_y_str = config_get_value(NULL, 0, "INTERFACE_OFFSET_Y");
    if (offset_y_str != NULL) {
        menu_offset_y = parse_signed_dec(offset_y_str);
    }

    char *align_str = config_get_value(NULL, 0, "INTERFACE_ALIGN");
    if (align_str != NULL) {
        if (strcasecmp(align_str, "left") == 0) {
            menu_align = MENU_PLACEMENT_START;
        } else if (strcasecmp(align_str, "center") == 0) {
            menu_align = MENU_PLACEMENT_CENTER;
        } else if (strcasecmp(align_str, "right") == 0) {
            menu_align = MENU_PLACEMENT_END;
        }
    }

    uint32_t help_rgb = 0x00aa00;
    char *interface_help_colour_str = config_get_value(NULL, 0, "INTERFACE_HELP_COLOUR");
    if (interface_help_colour_str == NULL) {
        interface_help_colour_str = config_get_value(NULL, 0, "INTERFACE_HELP_COLOR");
    }
    if (interface_help_colour_str != NULL) {
        parse_rgb_colour_value(interface_help_colour_str, &help_rgb);
    }
    format_fg_rgb_escape(interface_help_colour, help_rgb);

    uint32_t help_bright_rgb = brighten_rgb(help_rgb);
    char *interface_help_colour_bright_str = config_get_value(NULL, 0, "INTERFACE_HELP_COLOUR_BRIGHT");
    if (interface_help_colour_bright_str == NULL) {
        interface_help_colour_bright_str = config_get_value(NULL, 0, "INTERFACE_HELP_COLOR_BRIGHT");
    }
    if (interface_help_colour_bright_str != NULL) {
        parse_rgb_colour_value(interface_help_colour_bright_str, &help_bright_rgb);
    }
    format_fg_rgb_escape(interface_help_colour_bright, help_bright_rgb);

#if defined(UEFI)
    bool custom_branding = false;
#endif
    {
        char *tmp = config_get_value(NULL, 0, "INTERFACE_BRANDING");
        if (tmp != NULL) {
            size_t len = strlen(tmp) + 1;
            menu_branding = ext_mem_alloc(len);
            memcpy(menu_branding, tmp, len);
#if defined(UEFI)
            custom_branding = true;
#endif
        }
    }
    if (menu_branding == NULL) {
#if defined(BIOS)
        {
            uint32_t eax, ebx, ecx, edx;
            if (!cpuid(0x80000001, 0, &eax, &ebx, &ecx, &edx) || !(edx & (1 << 29))) {
                menu_branding = strdup("Limine " LIMINE_VERSION " (ia-32, BIOS)");
            } else {
                menu_branding = strdup("Limine " LIMINE_VERSION " (x86-64, BIOS)");
            }
        }
#elif defined(UEFI)
#if defined(__i386__)
        {
            uint32_t eax, ebx, ecx, edx;
            if (!cpuid(0x80000001, 0, &eax, &ebx, &ecx, &edx) || !(edx & (1 << 29))) {
                menu_branding = strdup("Limine " LIMINE_VERSION " (ia-32, UEFI32)");
            } else {
                menu_branding = strdup("Limine " LIMINE_VERSION " (x86-64, UEFI32)");
            }
        }
#else
        menu_branding = strdup("Limine " LIMINE_VERSION " ("
#if defined(__x86_64__)
            "x86-64"
#elif defined(__riscv)
            "riscv64"
#elif defined(__aarch64__)
            "aarch64"
#elif defined(__loongarch64)
            "loongarch64"
#endif
            ", UEFI)");
#endif
#endif
    }

#if defined(UEFI)
    if (misc_firmware_secure_boot && !custom_branding) {
        const char *suffix = ", Secure Boot)";
        size_t suffix_len = strlen(suffix) + 1;
        size_t old_len = strlen(menu_branding);
        menu_branding = pmm_realloc(menu_branding, old_len + 1, old_len + suffix_len);
        memcpy(menu_branding + old_len - 1, suffix, suffix_len);
    }
#endif

    {
        char *tmp = config_get_value(NULL, 0, "INTERFACE_BRANDING_COLOUR");
        if (tmp == NULL)
            tmp = config_get_value(NULL, 0, "INTERFACE_BRANDING_COLOR");
        if (tmp != NULL) {
            uint32_t rgb;
            if (parse_rgb_colour_value(tmp, &rgb)) {
                format_fg_rgb_escape(menu_branding_colour, rgb);
            }
        }
    }

    bool skip_timeout = false;
    struct menu_entry *selected_menu_entry = NULL;

    size_t selected_entry = 0;

    bool has_entry = false;
    bool default_entry_unresolved = false;

#if defined(UEFI)
    bli_entries_reset();
    bli_publish_entries_walk(menu_tree);
    bli_entries_publish();

    {
        char path[MENU_PATH_MAX];
        if (bli_get_oneshot_entry(path, MENU_PATH_MAX)) {
            // Find the entry, expand directories, and get its index.
            struct menu_entry *found_entry = NULL;
            size_t found_index = 0;
            find_entry_by_bli_id_or_path(path, &found_entry, &found_index);
            if (found_entry != NULL) {
                selected_entry = found_index;
                has_entry = true;
            }
        }
    }
#endif

#if defined(UEFI)
    if (!has_entry) {
        char *remember_last = config_get_value(NULL, 0, "REMEMBER_LAST_ENTRY");
        if (remember_last != NULL && strcasecmp(remember_last, "yes") == 0) {
            char last_entry_path[MENU_PATH_MAX];
            size_t getvar_size = sizeof(last_entry_path);
            if (gRT->get_variable(L"LimineLastBootedEntry",
                                 &limine_efi_vendor_guid,
                                 NULL,
                                 &getvar_size,
                                 last_entry_path) == 0 && getvar_size > 0) {
                // Ensure NUL termination
                last_entry_path[getvar_size < sizeof(last_entry_path) ? getvar_size : sizeof(last_entry_path) - 1] = '\0';
                // Find the entry with this path, expand directories, and get its index.
                struct menu_entry *found_entry = NULL;
                size_t found_index = 0;
                find_entry_by_path(last_entry_path, menu_tree, 0, &found_entry, &found_index, true);
                if (found_entry != NULL) {
                    selected_entry = found_index;
                    has_entry = true;
                }
            }
        }
    }
#endif

    if (!has_entry) {
        char *default_entry = config_get_value(NULL, 0, "DEFAULT_ENTRY");
        if (default_entry != NULL) {
            // A present but unusable value still counts as set, so
            // LoaderEntryDefault cannot stand in for it.
            has_entry = true;
            bool is_index = true;
            for (const char *p = default_entry; *p != '\0'; p++) {
                if (*p < '0' || *p > '9') {
                    is_index = false;
                    break;
                }
            }
            if (is_index) {
                selected_entry = strtoui(default_entry, NULL, 10);
                // Indices are 1-based, so 0 names no entry.
                if (selected_entry == 0) {
                    default_entry_unresolved = true;
                } else {
                    selected_entry--;
                }
            } else {
                // Copy the path since find_entry_by_path calls
                // config_get_value internally (via should_skip_entry), which
                // reuses its buffer.
                char *default_entry_path = strdup(default_entry);
                struct menu_entry *found_entry = NULL;
                size_t found_index = 0;
                find_entry_by_path(default_entry_path, menu_tree, 0, &found_entry, &found_index, true);
                pmm_free(default_entry_path, strlen(default_entry_path) + 1);
                if (found_entry != NULL) {
                    selected_entry = found_index;
                } else {
                    // Index 0 is a valid entry, so an unresolved path is
                    // otherwise indistinguishable from one naming the first.
                    default_entry_unresolved = true;
                }
            }
        }
    }

#if defined(UEFI)
    if (!has_entry) {
        char path[MENU_PATH_MAX];
        if (bli_get_default_entry(path, MENU_PATH_MAX)) {
            // Find the entry, expand directories, and get its index.
            struct menu_entry *found_entry = NULL;
            size_t found_index = 0;
            find_entry_by_bli_id_or_path(path, &found_entry, &found_index);
            if (found_entry != NULL) {
                selected_entry = found_index;
                has_entry = true;
            }
        }
    }
#endif

    // Use print tree to load up selected_menu_entry and determine if the
    // default entry is valid.
    size_t max_entries = print_tree(
        0, 0, NULL, 0, 0, selected_entry, menu_tree, &selected_menu_entry, NULL, 0
    );
    if (selected_entry >= max_entries) {
        selected_entry = 0;
    }

    uint64_t timeout_ms = 5000;

    bool has_timeout = false;

#if defined(UEFI)
    has_timeout = bli_update_oneshot_timeout(&timeout_ms, &skip_timeout);
#endif

    if (!has_timeout) {
        char *timeout_config = config_get_value(NULL, 0, "TIMEOUT");
        if (timeout_config != NULL) {
            has_timeout = true;
            if (!strcmp(timeout_config, "no"))
                skip_timeout = true;
            else
                timeout_ms = parse_timeout_ms(timeout_config);
        }
    }

#if defined(UEFI)
    if (!has_timeout) {
        has_timeout = bli_update_timeout(&timeout_ms, &skip_timeout);
    }
#endif

    if (timeout_ms > TIMEOUT_MAX_MS)
        timeout_ms = TIMEOUT_MAX_MS;

#if defined(UEFI)
    bool reboot_to_firmware_supported = reboot_to_fw_ui_supported();
    bool uefi_shell_supported = uefi_shell_available();
#endif

    if (!first_run) {
        skip_timeout = true;
    }

    if (!skip_timeout) {
        if (default_entry_unresolved || max_entries == 0
         || selected_menu_entry == NULL) {
            quiet = false;
            print("Default entry is not valid, booting to menu.\n");
            skip_timeout = true;
        } else if (selected_menu_entry->sub != NULL) {
            // Selecting a directory is not an error; it just cannot be booted.
            skip_timeout = true;
        } else if (!timeout_ms) {
            goto autoboot;
        }
    }

    // Without autoboot, a hidden menu would pass for a hang.
    if (skip_timeout) {
        quiet = false;
    }

    menu_init_term();

    if (!quiet) {
        mouse_init();
    }

    size_t tree_offset = 0;
    size_t tree_row_start = 0;
    size_t header_offset = (menu_branding[0] != '\0') ? 2 : 0;
    bool has_secondary_help = editor_enabled;
#if defined(UEFI)
    has_secondary_help = has_secondary_help || reboot_to_firmware_supported || uefi_shell_supported;
#endif
    if (has_secondary_help) {
        header_offset += 2;
    }

refresh:
    mouse_erase_pointer();

    if (selected_entry >= tree_offset + terms[0]->rows - 8 - header_offset) {
        tree_offset = selected_entry - (terms[0]->rows - 9 - header_offset);
    }
    if (selected_entry < tree_offset) {
        tree_offset = selected_entry;
    }

    FOR_TERM(TERM->autoflush = false);

    FOR_TERM(TERM->cursor_enabled = false);

    print("\e[2J\e[H");
    if (menu_branding[0] != '\0') {
        print_anchored(menu_branding, menu_branding_colour, 1);
    }

    if (max_entries == 0) {
        const char *msg;
        if (config_ready) {
            msg = "[config file contains no valid entries]";
        } else {
            msg = "[config file not found]";
        }
        set_cursor_pos_helper(anchored_x(strlen(msg)), (terms[0]->rows - 1) / 2);
        print("%s\n", msg);
    }

    struct tree_metrics tree = { 0 };
    max_entries = print_tree(
        tree_offset, terms[0]->rows - 8 - header_offset, NULL, 0, 0, selected_entry, menu_tree,
        &selected_menu_entry, &tree, 0
    );

    if (max_entries != 0) {
        size_t leading = menu_align == MENU_PLACEMENT_START ? 3 : 0;
        size_t tree_prefix_len = tree_position(&tree, leading);
        char *tree_prefix = ext_mem_alloc(tree_prefix_len + 1);
        memset(tree_prefix, ' ', tree_prefix_len);

        if (tree.tabs && menu_align != MENU_PLACEMENT_START) {
            tree.width = tree_width_at(tree_prefix_len);
        }
        size_t max_tree_height = tree.height;
        if (max_tree_height > terms[0]->rows - 8 - header_offset) {
            max_tree_height = terms[0]->rows - 8 - header_offset;
        }

        size_t min_tree_start = 4 + header_offset;
        size_t max_tree_start = min_tree_start;

        // Leave the comment and countdown rows below the menu alone.
        if (terms[0]->rows > 3 + max_tree_height) {
            max_tree_start = terms[0]->rows - 3 - max_tree_height;
        }

        size_t tree_start;

        switch (menu_anchor_v) {
            case MENU_PLACEMENT_START: {
                tree_start = min_tree_start;
                break;
            }
            case MENU_PLACEMENT_END: {
                tree_start = max_tree_start;
                break;
            }
            default: {
                tree_start = (terms[0]->rows - max_tree_height) / 2;
                break;
            }
        }

        // Where the anchor actually puts the menu; the offset is measured from
        // that row, so that it cannot be swallowed by the clamp below.
        if (tree_start < min_tree_start) {
            tree_start = min_tree_start;
        }
        if (tree_start > max_tree_start) {
            tree_start = max_tree_start;
        }

        int64_t lo = (int64_t)min_tree_start;
        int64_t hi = (int64_t)max_tree_start;
        int64_t delta = menu_offset_y;

        // Bound the nudge before adding it to avoid signed overflow.
        if (delta > hi) {
            delta = hi;
        } else if (delta < -hi) {
            delta = -hi;
        }

        int64_t off = (int64_t)tree_start + delta;

        if (off < lo) {
            off = lo;
        }
        if (off > hi) {
            off = hi;
        }
        tree_start = (size_t)off;

        // Keep the down arrow off the last visible entry.
        if (max_entries > terms[0]->rows - 8 - header_offset
         && terms[0]->rows - 5 >= min_tree_start + max_tree_height - 1
         && tree_start + max_tree_height - 1 > terms[0]->rows - 5) {
            tree_start = terms[0]->rows - 4 - max_tree_height;
        }

        tree_row_start = tree_start;
        set_cursor_pos_helper(0, tree_start);

        max_entries = print_tree(
            tree_offset, terms[0]->rows - 8 - header_offset, tree_prefix, 0, 0, selected_entry,
            menu_tree, &selected_menu_entry, NULL, tree.width
        );

        pmm_free(tree_prefix, tree_prefix_len + 1);
    }

    {
        size_t x, y;
        terms[0]->get_cursor_pos(terms[0], &x, &y);

        if (max_entries != 0) {
            if (tree_offset > 0) {
                set_cursor_pos_helper(anchored_x(3), 3 + header_offset);
                print(SERIAL_CONSOLE ? "^^^" : "↑↑↑");
            }

            if (tree_offset + (terms[0]->rows - 8 - header_offset) < max_entries) {
                set_cursor_pos_helper(anchored_x(3), terms[0]->rows - 4);
                print(SERIAL_CONSOLE ? "vvv" : "↓↓↓");
            }
        }

        if (!help_hidden) {
            if (max_entries != 0) {
                size_t primary_row = 1 + header_offset - (has_secondary_help ? 2 : 0);
                if (selected_menu_entry->sub == NULL) {
                    if (editor_enabled) {
                        set_cursor_pos_helper(anchored_x(37), primary_row);
                        print("%sARROWS\e[0m Select    %sENTER\e[0m Boot    %sE\e[0m Edit",
                              interface_help_colour, interface_help_colour, interface_help_colour);
                    } else {
                        set_cursor_pos_helper(anchored_x(27), primary_row);
                        print("%sARROWS\e[0m Select    %sENTER\e[0m Boot",
                              interface_help_colour, interface_help_colour);
                    }
                } else {
                    const char *action = selected_menu_entry->expanded ? "Collapse" : "Expand";
                    size_t len = 23 + strlen(action);
                    set_cursor_pos_helper(anchored_x(len), primary_row);
                    print("%sARROWS\e[0m Select    %sENTER\e[0m %s",
                          interface_help_colour, interface_help_colour, action);
                }
            }
            if (has_secondary_help) {
                size_t secondary_row = 1 + header_offset;
#if defined(UEFI)
                print_secondary_help(secondary_row, reboot_to_firmware_supported, uefi_shell_supported, editor_enabled);
#else
                print_secondary_help(secondary_row, false, false, editor_enabled);
#endif
            }
        }
        set_cursor_pos_helper(x, y);
    }

    if (max_entries == 0 || selected_menu_entry->sub != NULL)
        skip_timeout = true;

    int c;

    if (skip_timeout == false) {
        print("\n\n");
        print_entry_comment(selected_menu_entry, terms[0]->rows - 3);
        while (timeout_ms != 0) {
            char timeout_buf[24];
            uint64_t sleep_ms = timeout_ms % 1000;
            size_t timeout_len = format_timeout_ms(timeout_buf, timeout_ms);
            size_t msg_len = 28 + timeout_len;
            mouse_erase_pointer();
            set_cursor_pos_helper(anchored_x(msg_len), terms[0]->rows - 2);
            FOR_TERM(TERM->scroll_enabled = false);
            print("\e[2K%sBooting automatically in %s%s%s...\e[0m",
                  interface_help_colour, interface_help_colour_bright, timeout_buf, interface_help_colour);
            FOR_TERM(TERM->scroll_enabled = true);
            FOR_TERM(TERM->double_buffer_flush(TERM));
            mouse_render_pointer();

            if (sleep_ms == 0) {
                sleep_ms = 1000;
            }

            if ((c = pit_sleep_ms_and_quit_on_input(sleep_ms))) {
                skip_timeout = true;
                mouse_erase_pointer();
                if (!quiet) {
                    // The console may already have advanced a row after
                    // writing the last cell of the countdown.
                    set_cursor_pos_helper(0, terms[0]->rows - 2);
                    print("\e[2K");
                    FOR_TERM(TERM->double_buffer_flush(TERM));
                }
                goto timeout_aborted;
            }
            timeout_ms -= sleep_ms;
        }
        goto autoboot;
    }

    if (max_entries != 0) {
        print_entry_comment(selected_menu_entry, terms[0]->rows - 2);
    }

    if (booting_from_editor) {
        if (booting_from_blank) {
            goto editor_blank;
        }
        goto editor;
    }

    FOR_TERM(TERM->double_buffer_flush(TERM));
    mouse_render_pointer();

    for (;;) {
        c = pit_sleep_ms_and_quit_on_input((uint64_t)65535 * 1000);
        if (c == 0) {
            continue;
        }
timeout_aborted:
        if (quiet) {
            quiet = false;
            menu_init_term();
            mouse_init();
            goto refresh;
        }
        if (max_entries == 0) {
            switch (c) {
                case 'b': case 'B': case 's': case 'S': case 'u': case 'U':
                    break;
                case GETCHAR_MOUSE: {
                    struct mouse_state mouse;
                    mouse_get_state(&mouse);
                    mouse_render_pointer();
                    continue;
                }
                default:
                    continue;

            }
        }
        switch (c) {
            case '1': case '2': case '3': case '4': case '5':
            case '6': case '7': case '8': case '9': {
                int ent = (c - '0') - 1;
                if (ent < (int)max_entries) {
                    selected_entry = ent;
                    print_tree(
                        0, 0, NULL, 0, 0, selected_entry, menu_tree, &selected_menu_entry, NULL, 0
                    );
                    goto autoboot;
                }
                goto refresh;
            }
            case GETCHAR_HOME:
                selected_entry = 0;
                goto refresh;
            case GETCHAR_END:
                selected_entry = max_entries - 1;
                goto refresh;
            case GETCHAR_CURSOR_UP:
            case 'k':
            case 'K':
                if (selected_entry == 0)
                    selected_entry = max_entries - 1;
                else
                    selected_entry--;
                goto refresh;
            case GETCHAR_CURSOR_DOWN:
            case 'j':
            case 'J':
                if (++selected_entry == max_entries)
                    selected_entry = 0;
                goto refresh;
            case GETCHAR_MOUSE: {
                struct mouse_state mouse;
                mouse_get_state(&mouse);

                size_t window = terms[0]->rows - 8 - header_offset;

                if (mouse.wheel != 0) {
                    if (mouse.wheel < 0) {
                        size_t steps = -mouse.wheel;
                        selected_entry = selected_entry > steps ? selected_entry - steps : 0;
                    } else {
                        selected_entry += mouse.wheel;
                        if (selected_entry >= max_entries) {
                            selected_entry = max_entries - 1;
                        }
                    }
                    goto refresh;
                }

                size_t target;

                if (mouse.click
                 && row_to_entry_index(mouse.click_y, tree_row_start, window,
                                       tree_offset, max_entries, &target)) {
                    selected_entry = target;
                    print_tree(
                        0, 0, NULL, 0, 0, selected_entry, menu_tree, &selected_menu_entry, NULL, 0
                    );
                    goto autoboot;
                }

                if (mouse.moved
                 && row_to_entry_index(mouse.y, tree_row_start, window,
                                       tree_offset, max_entries, &target)
                 && target != selected_entry) {
                    selected_entry = target;
                    goto refresh;
                }

                mouse_render_pointer();
                break;
            }
            case GETCHAR_CURSOR_LEFT:
            case 'h':
            case 'H': {
                if (max_entries == 0) {
                    break;
                }
                if (selected_menu_entry->sub != NULL && selected_menu_entry->expanded) {
                    selected_menu_entry->expanded = false;
                    goto refresh;
                }
                struct menu_entry *parent = selected_menu_entry->parent;
                if (parent == NULL) {
                    break;
                }
                // Back past the siblings before this entry and all they have
                // expanded, then one more row to the parent's.
                struct menu_entry *sibling = parent->sub;
                for (; sibling != selected_menu_entry; sibling = sibling->next) {
                    if (should_skip_entry(sibling)) {
                        continue;
                    }
                    selected_entry--;
                    if (sibling->sub != NULL && sibling->expanded) {
                        selected_entry -= count_visible_entries(sibling->sub);
                    }
                }
                selected_entry--;
                goto refresh;
            }
            case GETCHAR_CURSOR_RIGHT:
            case 'l':
            case 'L':
            case '\n':
            case ' ':
            autoboot:
                if (max_entries == 0) {
                    break;
                }
                if (selected_menu_entry->sub != NULL) {
                    selected_menu_entry->expanded = !selected_menu_entry->expanded;
                    goto refresh;
                }
                mouse_erase_pointer();
                if (!quiet) {
                    if (term_backend == FALLBACK) {
                        if (!gterm_init(NULL, NULL, NULL, 0, 0)) {
#if defined(BIOS)
                            vga_textmode_init(true);
#elif defined(UEFI)
                            serial = true;
                            term_fallback();
#endif
                        }
                    } else {
                        reset_term();
                    }
                }

#if defined(UEFI)
                // Save the entry's path so it can persist between boots.
                char entry_path[MENU_PATH_MAX];
                size_t pos = 0;
                get_entry_path(selected_menu_entry, entry_path, sizeof(entry_path), &pos);
                gRT->set_variable(L"LimineLastBootedEntry",
                                 &limine_efi_vendor_guid,
                                 EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                                 strlen(entry_path) + 1,
                                 entry_path);

                char entry_id[BLI_ID_MAX];
                bli_entry_id(selected_menu_entry, entry_id);
                bli_set_selected_entry(entry_id);
#endif

                boot(selected_menu_entry->body);
            case 'e':
            case 'E': {
                if (editor_enabled) {
                    editor:
                    if (max_entries == 0 || selected_menu_entry->sub != NULL) {
                        break;
                    }
                    editor_no_term_reset = true;
                    mouse_erase_pointer();
                    char *new_body = config_entry_editor(selected_menu_entry->name, selected_menu_entry->body);
                    // Drop half-delivered mouse input left over from the editor.
                    mouse_flush();
                    if (new_body == NULL)
                        goto refresh;
                    selected_menu_entry->body = new_body;
                    selected_menu_entry->skipped_computed = false;
                    selected_menu_entry->dup_index_computed = false;
                    goto autoboot;
                }
                break;
            }
#if defined(UEFI)
            case 's':
            case 'S': {
                if (reboot_to_firmware_supported) {
                    reboot_to_fw_ui();
                }
                break;
            }
            case 'u':
            case 'U': {
                if (uefi_shell_supported) {
                    boot_uefi_shell();
                }
                break;
            }
#endif
            case 'b':
            case 'B': {
                if (editor_enabled) {
                    editor_blank:
                    booting_from_blank = true;
                    mouse_erase_pointer();
                    char *new_entry = config_entry_editor("Blank Entry", "");
                    if (new_entry != NULL) {
                        config_ready = true;
                        boot(new_entry);
                    }
                    booting_from_blank = false;
                    mouse_flush();
                    goto refresh;
                }
                break;
            }
        }
    }
}

noreturn void boot(char *config) {
    // Kill the mouse so no packets pile up.
    mouse_deinit();

    char *cmdline;
    {
        char *tmp = config_get_value(config, 0, "CMDLINE");
        if (tmp == NULL) {
            tmp = "";
        }
        // Copied even if empty, as a literal may lie above 4GiB with Limine's
        // image, out of reach of the 32-bit pointers that some protocols take.
        size_t len = strlen(tmp) + 1;
        cmdline = ext_mem_alloc(len);
        memcpy(cmdline, tmp, len);
    }

    char *proto = config_get_value(config, 0, "PROTOCOL");
    if (proto == NULL) {
        panic(!misc_firmware_secure_boot, "Boot protocol not specified for this entry");
    }

#if defined(UEFI)
    if (misc_firmware_secure_boot) {
        bool native = strcmp(proto, "limine") == 0;
#if defined(__x86_64__) || defined(__i386__)
        native = native || strcmp(proto, "multiboot") == 0 || strcmp(proto, "multiboot1") == 0
              || strcmp(proto, "multiboot2") == 0;
#endif
        bool enrolled_native = config_authenticated && native;
        if (!enrolled_native && strcmp(proto, "linux") != 0 && strcmp(proto, "efi") != 0
         && strcmp(proto, "efi_boot_entry") != 0) {
            panic(false, "boot: Protocol is unavailable with firmware Secure Boot");
        }
    }
#endif

    if (!strcmp(proto, "limine")) {
#if defined(__riscv)
        init_riscv(config);
#endif
        limine_load(config, cmdline);
    } else if (!strcmp(proto, "linux")) {
#if defined(UEFI)
        if (misc_firmware_secure_boot && !config_authenticated
         && (config_get_value(config, 0, "DTB_PATH") != NULL
          || config_get_value(NULL, 0, "GLOBAL_DTB") != NULL)) {
            panic(false, "linux: External device trees are unavailable in authenticated boot");
        }
#endif
#if defined(__riscv)
        init_riscv(config);
#endif
        linux_load(config, cmdline);
    } else if (!strcmp(proto, "multiboot1") || !strcmp(proto, "multiboot")) {
#if defined(__x86_64__) || defined(__i386__)
        multiboot1_load(config, cmdline);
#else
        quiet = false;
        print("Multiboot 1 is not available on non-x86 architectures.\n\n");
#endif
    } else if (!strcmp(proto, "multiboot2")) {
#if defined(__x86_64__) || defined(__i386__)
        multiboot2_load(config, cmdline);
#else
        quiet = false;
        print("Multiboot 2 is not available on non-x86 architectures.\n\n");
#endif
#if defined(BIOS)
    } else if (strcmp(proto, "bios") == 0) {
#elif defined(UEFI)
    } else if (strcmp(proto, "efi") == 0) {
#endif
        chainload(config, cmdline);
    }
#if defined(UEFI)
    else if (!strcmp(proto, "efi_boot_entry")) {
        efi_boot_entry(config);
    }
#endif

    panic(true, "Unsupported protocol specified.");
}
