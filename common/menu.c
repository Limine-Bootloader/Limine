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
#   include <efi.h>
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
#include <sys/cc.h>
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
            } else if (*str != '0') {
                milliseconds++;
                break;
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

    set_cursor_pos_helper((terms[0]->cols > len) ? (terms[0]->cols - len) / 2 : 0, row);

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

// The cells s takes on the terminal: none for an escape sequence or a control
// character, and one per character however many bytes UTF-8 gives it. *keep
// gets the length of the leading part that takes the most cells up to max,
// ending right after its last character.
static size_t display_width(const char *s, size_t max, size_t *keep) {
    const uint8_t *p = (const uint8_t *)s;
    size_t width = 0;
    size_t i = 0;

    *keep = 0;
    while (p[i] != '\0') {
        uint8_t c = p[i++];

        if (c == '\e') {
            if (p[i] == '[') {
                // A CSI sequence ends at its final byte.
                i++;
                while (p[i] != '\0' && (p[i] < 0x40 || p[i] > 0x7e)) {
                    i++;
                }
            } else if (p[i] == '(' || p[i] == ')') {
                // The byte after these names a character set.
                i++;
            }
            if (p[i] != '\0') {
                i++;
            }
            continue;
        }

        if (c < 0x20 || c == 0x7f || (c & 0xc0) == 0x80) {
            continue;
        }

        while ((p[i] & 0xc0) == 0x80) {
            i++;
        }
        width++;
        if (width <= max) {
            *keep = i;
        }
    }

    return width;
}

static void print_branding(void) {
    size_t x, y;
    terms[0]->get_cursor_pos(terms[0], &x, &y);
    size_t max_width = terms[0]->cols - 2;
    size_t keep;
    size_t width = display_width(menu_branding, max_width > 3 ? max_width - 3 : 0, &keep);
    if (width <= max_width) {
        set_cursor_pos_helper((terms[0]->cols - width) / 2, y);
        print("%s%s\e[0m", menu_branding_colour, menu_branding);
    } else {
        set_cursor_pos_helper(1, y);
        print("%s%S...\e[0m", menu_branding_colour, menu_branding, keep);
    }
}

#if defined(UEFI)
static void extend_branding(const char *item) {
    size_t old_len = strlen(menu_branding);
    size_t item_len = strlen(item);
    menu_branding = pmm_realloc(menu_branding, old_len + 1, old_len + item_len + 3);
    memcpy(menu_branding + old_len - 1, ", ", 2);
    memcpy(menu_branding + old_len + 1, item, item_len);
    memcpy(menu_branding + old_len + 1 + item_len, ")", 2);
}
#endif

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
no_unwind static char saved_entry_path[MENU_PATH_MAX];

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
        size_t x, y;
        print("\n");
        if (menu_branding[0] != '\0') {
            print_branding();
            print("\n\n");
        }
        terms[0]->get_cursor_pos(terms[0], &x, &y);
        set_cursor_pos_helper((terms[0]->cols > 39) ? (terms[0]->cols - 39) / 2 : 0, y);
        print("%sESC\e[0m Discard and Exit    %sF10/CTRL+X\e[0m Boot", interface_help_colour, interface_help_colour);
        print("\n\n");
    }

    // Leave room on both sides for the arrows so the title stays centred.
    size_t max_title = terms[0]->cols - 4 - (window_row > 0 ? 8 : 0);
    size_t keep;
    size_t width = display_width(title, max_title - 3, &keep);
    size_t shown = width > max_title ? max_title : width;
    print(SERIAL_CONSOLE ? "/" : "┌");
    for (size_t i = 0; i < terms[0]->cols - 2; i++) {
        if (window_row > 0 && i >= 1 && i <= 3) {
            print(SERIAL_CONSOLE ? "^" : "\u2191");
        } else if (i == (terms[0]->cols - shown - 4) / 2) {
            if (width > max_title) {
                print(SERIAL_CONSOLE ? "|%S...\e[0m|" : "\u2524%S...\e[0m\u251c", title, keep);
            } else {
                print(SERIAL_CONSOLE ? "|%s\e[0m|" : "\u2524%s\e[0m\u251c", title);
            }
            i += shown + 1;
        } else {
            print(SERIAL_CONSOLE ? "-" : "\u2500");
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

// Count visible rows up to a sibling, or to the end of the list.
static size_t count_visible_entries(struct menu_entry *entry, struct menu_entry *stop) {
    size_t count = 0;
    while (entry != stop) {
        if (should_skip_entry(entry)) {
            entry = entry->next;
            continue;
        }
        count++;
        if (entry->sub && entry->expanded) {
            count += count_visible_entries(entry->sub, NULL);
        }
        entry = entry->next;
    }
    return count;
}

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

// A truncated path still supplies the prefix for a BLI identifier. Return
// buf_size in that case so the prefix is never saved as an entry's path.
static size_t get_entry_path(struct menu_entry *entry, char *buf, size_t buf_size) {
    size_t pos = 0;
    if (entry->parent != NULL) {
        pos = get_entry_path(entry->parent, buf, buf_size);
        if (pos >= buf_size - 1) {
            return buf_size;
        }
        buf[pos++] = '/';
    }

    for (const char *p = entry->name; *p != '\0'; p++) {
        bool escape = *p == '\\' || *p == '/' || *p == '#';
        if (buf_size - pos <= (escape ? 2 : 1)) {
            goto truncated;
        }
        if (escape) {
            buf[pos++] = '\\';
        }
        buf[pos++] = *p;
    }

    size_t dup_index = get_sibling_dup_index(entry);
    if (dup_index != 0) {
        char suffix[22] = "#";
        size_t len = append_uint_dec(suffix + 1, dup_index) - suffix;
        if (len >= buf_size - pos) {
            goto truncated;
        }
        memcpy(buf + pos, suffix, len);
        pos += len;
    }
    buf[pos] = '\0';
    return pos;

truncated:
    buf[pos] = '\0';
    return buf_size;
}

#if defined(UEFI)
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
    get_entry_path(entry, path, sizeof(path));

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

static struct menu_entry *bli_id_to_entry(struct menu_entry *node, const char *id) {
    for (; node != NULL; node = node->next) {
        if (node->sub != NULL) {
            struct menu_entry *found = bli_id_to_entry(node->sub, id);
            if (found != NULL) {
                return found;
            }
        } else if (node->bli_id != NULL && strcmp(node->bli_id, id) == 0) {
            return node;
        }
    }
    return NULL;
}

static void bli_assign_id(struct menu_entry *entry) {
    char id[BLI_ID_MAX];
    bli_entry_base_id(entry, id);

    // A literal name may already own the next numbered identifier.
    struct menu_entry *owner = bli_id_to_entry(menu_tree, id);
    if (owner != NULL) {
        char *suffix = id + strlen(id);
        *suffix++ = '-';
        do {
            append_uint_dec(suffix, ++owner->bli_last_suffix);
        } while (bli_id_to_entry(menu_tree, id) != NULL);
    }

    // Pack the identifiers together, as each allocation takes a page.
    static char *pool = NULL;
    static size_t left = 0;
    size_t len = strlen(id) + 1;
    if (len > left) {
        left = 4096;
        pool = ext_mem_alloc(left);
    }
    memcpy(pool, id, len);
    entry->bli_id = pool;
    entry->bli_last_suffix = 1;
    pool += len;
    left -= len;
}

// Assign identifiers beyond LoaderEntries only on demand.
static bool bli_assign_ids(struct menu_entry *node, bool publish) {
    for (; node != NULL; node = node->next) {
        if (should_skip_entry(node)) {
            continue;
        }
        if (node->sub != NULL) {
            if (!bli_assign_ids(node->sub, publish)) {
                return false;
            }
            continue;
        }
        if (node->bli_id == NULL) {
            bli_assign_id(node);
        }
        if (publish && !bli_entries_add(node->bli_id)) {
            return false;
        }
    }
    return true;
}
#endif

// Parse one component from an escaped path string.
// Writes the unescaped name into name_buf and the duplicate index into *dup_index.
// Returns a pointer to the remainder of the path (past the separator).
static const char *parse_path_component(const char *path, char **name_out, uint64_t *dup_index) {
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
    uint64_t dup_index = 0;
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
                ret = find_entry_by_path(rest, current_entry->sub,
                                         idx + 1, found_entry, found_index, expand_dirs);
                if (ret && expand_dirs) {
                    current_entry->expanded = true;
                }
                break;
            }
        }

        if (name_matches) {
            same_name_count++;
        }

        idx++;
        if (current_entry->sub && current_entry->expanded) {
            idx += count_visible_entries(current_entry->sub, NULL);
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
    if (entry == NULL) {
        bli_assign_ids(menu_tree, false);
        entry = bli_id_to_entry(menu_tree, str);
    }
    if (entry == NULL) {
        find_entry_by_path(str, menu_tree, 0, found_entry, found_index, true);
        return;
    }

    *found_entry = entry;
    *found_index = 0;
    while (entry->parent != NULL) {
        entry->parent->expanded = true;
        *found_index += count_visible_entries(entry->parent->sub, entry) + 1;
        entry = entry->parent;
    }
    *found_index += count_visible_entries(menu_tree, entry);
}
#endif

static size_t print_tree(size_t offset, size_t window, const char *shift, size_t level, size_t base_index, size_t selected_entry,
                      struct menu_entry *current_entry,
                      struct menu_entry **selected_menu_entry,
                      size_t *max_len, size_t *max_height) {
    size_t max_entries = 0;

    bool no_print = false;
    size_t dummy_max_len = 0;
    if (max_len == NULL) {
        max_len = &dummy_max_len;
    }
    size_t dummy_max_height = 0;
    if (max_height == NULL) {
        max_height = &dummy_max_height;
    }
    if (!level) {
        *max_len = 0;
        *max_height = 0;
    }
    if (shift == NULL) {
        no_print = true;
    }

    for (;;) {
        size_t cur_len = 0;
        if (current_entry == NULL)
            break;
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
        if (!no_print) print("%s", shift);
        if (level) {
            for (size_t i = level - 1; i > 0; i--) {
                struct menu_entry *actual_parent = current_entry;
                for (size_t j = 0; j < i; j++)
                    actual_parent = actual_parent->parent;
                if (actual_parent->next != NULL) {
                    if (!no_print) print(SERIAL_CONSOLE ? " |" : " │");
                } else {
                    if (!no_print) print("  ");
                }
                cur_len += 2;
            }
            if (current_entry->next == NULL) {
                if (!no_print) print(SERIAL_CONSOLE ? " `" : " └");
            } else {
                if (!no_print) print(SERIAL_CONSOLE ? " |" : " ├");
            }
            cur_len += 2;
        }
        if (current_entry->sub) {
            if (!no_print) print(current_entry->expanded ? "[-]" : "[+]");
        } else if (level) {
            if (!no_print) print(SERIAL_CONSOLE ? "-->" : "──►");
        } else {
            if (!no_print) print("   ");
        }
        cur_len += 3;
        if (base_index + max_entries == selected_entry) {
            *selected_menu_entry = current_entry;
            if (!no_print) print("\e[7m");
        }
        {
            size_t max_name = 0;
            if (!no_print) {
                size_t used = strlen(shift) + cur_len + 2;
                max_name = terms[0]->cols > used ? terms[0]->cols - used : 0;
            }
            size_t keep;
            size_t limit = max_name > 3 ? max_name - 3 : 0;
            size_t name_len = display_width(current_entry->name, limit, &keep);
            if (!no_print) {
                if (name_len > max_name && max_name > 3) {
                    print(" %S...\e[0m\n", current_entry->name, keep);
                } else {
                    print(" %s \e[0m\n", current_entry->name);
                }
            }
            (*max_height)++;
            cur_len += 1 + name_len + 1;
        }
skip_line:
        if (current_entry->sub && current_entry->expanded) {
            max_entries += print_tree(offset, window, shift, level + 1, base_index + max_entries + 1,
                                      selected_entry,
                                      current_entry->sub,
                                      selected_menu_entry,
                                      max_len, max_height);
        }
        max_entries++;
        current_entry = current_entry->next;
        if (cur_len > *max_len) {
            *max_len = cur_len;
        }
    }
    return max_entries;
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

    size_t max_width = terms[0]->cols - 2;
    size_t keep;
    size_t width = display_width(comment, max_width > 3 ? max_width - 3 : 0, &keep);
    FOR_TERM(TERM->scroll_enabled = false);
    if (width <= max_width) {
        set_cursor_pos_helper((terms[0]->cols - width) / 2, row);
        print("\e[36m%s\e[0m", comment);
    } else {
        set_cursor_pos_helper(1, row);
        print("\e[36m%S...\e[0m", comment, keep);
    }
    FOR_TERM(TERM->scroll_enabled = true);
}

#define BOOT_KEYBIND_MAX 64
#define BOOT_KEYBIND_SCAN_LIMIT 256

// Mirrors the case labels in the switch below (digits, e, s, u, b) so a
// BOOT_KEYBIND can never shadow a built-in action.
static inline bool is_reserved_firmware_key(int k) {
    return (k >= '1' && k <= '9') || k == 'e' || k == 's' || k == 'u' || k == 'b';
}

// Deliberately distinct from digit-key select / DEFAULT_ENTRY's numeric
// mode, which both go through print_tree() and are relative to what's
// currently expanded on screen. A BOOT_KEYBIND is meant for fast, unattended
// booting into a specific entry - its whole point breaks if the target
// silently shifts depending on menu UI state the user isn't even looking
// at. This walks the full tree unconditionally, ignoring ->expanded.
static struct menu_entry *find_entry_by_absolute_index(struct menu_entry *node, size_t *pos) {
    for (; node != NULL; node = node->next) {
        if (should_skip_entry(node)) {
            continue;
        }
        if (*pos == 1) {
            return node;
        }
        (*pos)--;
        if (node->sub != NULL) {
            struct menu_entry *found = find_entry_by_absolute_index(node->sub, pos);
            if (found != NULL) {
                return found;
            }
        }
    }
    return NULL;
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
            const char *end;
            uint64_t baudrate = strtoui(baudrate_s, &end, 10);
            if (*end != '\0' || baudrate < 50 || baudrate > 115200 || 115200 % baudrate != 0) {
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
    if (!custom_branding) {
#if defined(__x86_64__) || defined(__aarch64__)
        const char *guest = cc_guest_name();
        if (guest != NULL) {
            extend_branding(guest);
        }
#endif
        if (misc_firmware_secure_boot) {
            extend_branding("Secure Boot");
        }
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

    struct {
        int key;
        size_t config_idx; // which BOOT_KEYBIND directive (by config_get_value
                            // index), so the target is re-parsed fresh on a
                            // match instead of every binding pre-resolving
                            // and storing a path up front.
    } boot_keybinds[BOOT_KEYBIND_MAX];
    size_t boot_keybind_count = 0;

    for (size_t ki = 0; ki < BOOT_KEYBIND_SCAN_LIMIT && boot_keybind_count < BOOT_KEYBIND_MAX; ki++) {
        char *val = config_get_value(NULL, ki, "boot_keybind");
        if (val == NULL) {
            break;
        }

        char val_copy[64];
        size_t vlen = strlen(val);
        if (vlen >= sizeof(val_copy)) {
            continue;
        }
        memcpy(val_copy, val, vlen + 1);

        char *p = val_copy;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0') continue;
        char *q = p + strlen(p) - 1;
        while (q > p && isspace((unsigned char)*q)) *q-- = '\0';

        // Format: "<key> <1-based index or path>", e.g. "h 4" or "h /Linux".
        // The target itself isn't parsed here; see the match site below.
        char *space = strchr(p, ' ');
        if (space == NULL) continue;
        *space = '\0';
        char *target = space + 1;
        while (*target && isspace((unsigned char)*target)) target++;
        if (*target == '\0') continue;

        if (strlen(p) != 1) continue;
        int norm_key = tolower((unsigned char)p[0]);
        if (is_reserved_firmware_key(norm_key)) {
            continue;
        }

        // First BOOT_KEYBIND for a key wins; later duplicates are ignored.
        bool dup = false;
        for (size_t j = 0; j < boot_keybind_count; j++) {
            if (boot_keybinds[j].key == norm_key) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        boot_keybinds[boot_keybind_count].key = norm_key;
        boot_keybinds[boot_keybind_count].config_idx = ki;
        boot_keybind_count++;
    }

    bool skip_timeout = false;
    struct menu_entry *selected_menu_entry = NULL;

    size_t selected_entry = 0;

    bool has_entry = false;
    bool default_entry_unresolved = false;

#if defined(UEFI)
    bli_entries_reset();
    bli_assign_ids(menu_tree, true);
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

    // The menu was rebuilt. Reopen the edited entry, expanding its parents, or
    // keep the edits in the blank editor if the entry is gone.
    if (booting_from_editor && !booting_from_blank) {
        struct menu_entry *found = NULL;
        size_t index;
        find_entry_by_path(saved_entry_path, menu_tree, 0, &found, &index, true);
        if (found != NULL && found->sub == NULL) {
            selected_entry = index;
            has_entry = true;
        } else {
            booting_from_blank = true;
        }
    }

#if defined(UEFI)
    if (!has_entry) {
        char *remember_last = config_get_value(NULL, 0, "REMEMBER_LAST_ENTRY");
        if (remember_last != NULL && strcasecmp(remember_last, "yes") == 0) {
            char last_entry_path[MENU_PATH_MAX + 1];
            size_t getvar_size = MENU_PATH_MAX;
            efi_status status = gRT->get_variable(
                L"LimineLastBootedEntry", &limine_efi_vendor_guid, NULL, &getvar_size,
                last_entry_path
            );
            if (status == EFI_SUCCESS && getvar_size > 0) {
                last_entry_path[getvar_size] = '\0';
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
                uint64_t entry_number = strtoui(default_entry, NULL, 10);
                // Indices are 1-based, so 0 names no entry.
                if (entry_number == 0 || entry_number > SIZE_MAX) {
                    default_entry_unresolved = true;
                } else {
                    selected_entry = entry_number - 1;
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
    size_t max_entries = print_tree(0, 0, NULL, 0, 0, selected_entry, menu_tree, &selected_menu_entry, NULL, NULL);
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
    print("\n");
    if (menu_branding[0] != '\0') {
        print_branding();
        print("\n\n\n\n");
    }

    if (max_entries == 0) {
        const char *msg;
        if (config_ready) {
            msg = "[config file contains no valid entries]";
        } else {
            msg = "[config file not found]";
        }
        set_cursor_pos_helper((terms[0]->cols - strlen(msg)) / 2, (terms[0]->rows - 1) / 2);
        print("%s\n", msg);
    }

    size_t max_tree_len, max_tree_height;
    max_entries = print_tree(tree_offset, terms[0]->rows - 8 - header_offset, NULL, 0, 0, selected_entry, menu_tree,
                             &selected_menu_entry, &max_tree_len, &max_tree_height);

    if (max_entries != 0) {
        size_t tree_prefix_len = (terms[0]->cols > max_tree_len + 3) ? (terms[0]->cols - max_tree_len - 3) / 2 : 1;
        char *tree_prefix = ext_mem_alloc(tree_prefix_len + 1);
        memset(tree_prefix, ' ', tree_prefix_len);

        if (max_tree_height > terms[0]->rows - 8 - header_offset) {
            max_tree_height = terms[0]->rows - 8 - header_offset;
        }

        size_t tree_start = (terms[0]->rows - max_tree_height) / 2;
        if (tree_start < 4 + header_offset) {
            tree_start = 4 + header_offset;
        }
        tree_row_start = tree_start;
        set_cursor_pos_helper(0, tree_start);

        max_entries = print_tree(tree_offset, terms[0]->rows - 8 - header_offset, tree_prefix, 0, 0, selected_entry, menu_tree,
                                 &selected_menu_entry, NULL, NULL);

        pmm_free(tree_prefix, tree_prefix_len + 1);
    }

    {
        size_t x, y;
        terms[0]->get_cursor_pos(terms[0], &x, &y);

        if (max_entries != 0) {
            if (tree_offset > 0) {
                set_cursor_pos_helper((terms[0]->cols - 3) / 2, 3 + header_offset);
                print(SERIAL_CONSOLE ? "^^^" : "↑↑↑");
            }

            if (tree_offset + (terms[0]->rows - 8 - header_offset) < max_entries) {
                set_cursor_pos_helper((terms[0]->cols - 3) / 2, terms[0]->rows - 4);
                print(SERIAL_CONSOLE ? "vvv" : "↓↓↓");
            }
        }

        if (!help_hidden) {
            if (max_entries != 0) {
                size_t primary_row = 1 + header_offset - (has_secondary_help ? 2 : 0);
                if (selected_menu_entry->sub == NULL) {
                    if (editor_enabled) {
                        set_cursor_pos_helper((terms[0]->cols - 37) / 2, primary_row);
                        print("%sARROWS\e[0m Select    %sENTER\e[0m Boot    %sE\e[0m Edit",
                              interface_help_colour, interface_help_colour, interface_help_colour);
                    } else {
                        set_cursor_pos_helper((terms[0]->cols - 27) / 2, primary_row);
                        print("%sARROWS\e[0m Select    %sENTER\e[0m Boot",
                              interface_help_colour, interface_help_colour);
                    }
                } else {
                    const char *action = selected_menu_entry->expanded ? "Collapse" : "Expand";
                    size_t len = 23 + strlen(action);
                    set_cursor_pos_helper((terms[0]->cols - len) / 2, primary_row);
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
            set_cursor_pos_helper((terms[0]->cols - msg_len) / 2, terms[0]->rows - 2);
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

        for (size_t ki = 0; ki < boot_keybind_count; ki++) {
            if (tolower((unsigned char)c) != boot_keybinds[ki].key) {
                continue;
            }

            // Re-fetch and re-parse only the matched binding's target,
            // instead of every binding pre-resolving and storing a target
            // up front. A keypress is a human-timescale event, so the
            // extra parse work here costs nothing.
            char *val = config_get_value(NULL, boot_keybinds[ki].config_idx, "boot_keybind");
            if (val == NULL) {
                continue;
            }
            char val_copy[64];
            size_t vlen = strlen(val);
            if (vlen >= sizeof(val_copy)) {
                continue;
            }
            memcpy(val_copy, val, vlen + 1);
            char *p = val_copy;
            while (*p && isspace((unsigned char)*p)) p++;
            char *q = p + strlen(p) - 1;
            while (q > p && isspace((unsigned char)*q)) *q-- = '\0';
            char *space = strchr(p, ' ');
            if (space == NULL) continue;
            *space = '\0';
            char *bkey_target = space + 1;
            while (*bkey_target && isspace((unsigned char)*bkey_target)) bkey_target++;
            if (*bkey_target == '\0') continue;

            // Same is-it-all-digits test DEFAULT_ENTRY uses to tell an
            // index apart from a path.
            bool is_index = true;
            for (const char *t = bkey_target; *t != '\0'; t++) {
                if (*t < '0' || *t > '9') {
                    is_index = false;
                    break;
                }
            }

            struct menu_entry *target = NULL;

            if (is_index) {
                // strtoui saturates to UINT64_MAX on overflow; no errno here.
                const char *endptr = NULL;
                uint64_t parsed = strtoui(bkey_target, &endptr, 10);
                if (endptr == bkey_target || *endptr != '\0' || parsed == 0
                 || parsed == UINT64_MAX || parsed > SIZE_MAX) {
                    continue;
                }
                // Unlike digit-key select and DEFAULT_ENTRY's numeric mode,
                // this counts every entry in the whole config regardless of
                // what's currently expanded on screen - see
                // find_entry_by_absolute_index's comment for why.
                size_t pos = (size_t)parsed;
                struct menu_entry *found = find_entry_by_absolute_index(menu_tree, &pos);
                if (found != NULL) {
                    target = found;
                }
            } else {
                // Unlike an index, a path is resolved with expand_dirs so it
                // finds its target regardless of current expansion state -
                // it doesn't drift if the menu's expanded/collapsed state
                // changes, the way a plain index does.
                size_t found_index = 0;
                find_entry_by_path(bkey_target, menu_tree, 0, &target, &found_index, true);
            }

            if (target == NULL || target->sub != NULL) {
                continue; // try other bindings instead of aborting
            }
            selected_menu_entry = target;
            goto autoboot;
        }
        switch (c) {
            case '1': case '2': case '3': case '4': case '5':
            case '6': case '7': case '8': case '9': {
                int ent = (c - '0') - 1;
                if (ent < (int)max_entries) {
                    selected_entry = ent;
                    print_tree(0, 0, NULL, 0, 0, selected_entry, menu_tree,
                               &selected_menu_entry, NULL, NULL);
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
                    print_tree(0, 0, NULL, 0, 0, selected_entry, menu_tree,
                               &selected_menu_entry, NULL, NULL);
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
                selected_entry -= count_visible_entries(parent->sub, selected_menu_entry) + 1;
                goto refresh;
            }
            case GETCHAR_CURSOR_RIGHT:
            case 'l':
            case 'L':
            case '\n':
            case ' ': {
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
                char entry_path[MENU_PATH_MAX];
                size_t len = get_entry_path(selected_menu_entry, entry_path, sizeof(entry_path));
                uint32_t attrs = EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS
                               | EFI_VARIABLE_RUNTIME_ACCESS;
                efi_status status = EFI_BUFFER_TOO_SMALL;
                if (len < sizeof(entry_path)) {
                    status = gRT->set_variable(
                        L"LimineLastBootedEntry", &limine_efi_vendor_guid, attrs, len + 1,
                        entry_path
                    );
                }
                if (status != EFI_SUCCESS) {
                    // A prior choice would override the configured default.
                    gRT->set_variable(
                        L"LimineLastBootedEntry", &limine_efi_vendor_guid, attrs, 0, NULL
                    );
                }

                if (selected_menu_entry->bli_id == NULL) {
                    bli_assign_ids(menu_tree, false);
                }
                if (selected_menu_entry->bli_id != NULL) {
                    bli_set_selected_entry(selected_menu_entry->bli_id);
                }
#endif

                boot(selected_menu_entry->body);
            }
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
                    if (new_body == NULL) {
                        goto refresh;
                    }
                    size_t len = get_entry_path(
                        selected_menu_entry, saved_entry_path, sizeof(saved_entry_path)
                    );
                    booting_from_blank = len >= sizeof(saved_entry_path);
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
