// An EFI application the checks chainload or boot directly. It runs the space
// separated commands in its load options, or in \efiprobe.cmd on its own
// volume when it has none, and reports in the "K key=value" format.

#include <stdalign.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <efi.h>

// mem.c's, which the compiler calls too.
void *memcpy(void *dest, const void *src, size_t n);
void *memset(void *s, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);

static struct efi_system_table *st;
static struct efi_boot_services *bs;
static struct efi_runtime_services *rt;
static efi_handle self;
static struct efi_loaded_image_protocol *loaded;
#if !defined(__x86_64__) && !defined(__i386__)
static struct efi_serial_io_protocol *serial;
#endif

static size_t slen(const char *s) {
    size_t n = 0;
    while (s[n] != 0) {
        n++;
    }
    return n;
}

static bool sprefix(const char *s, const char *p) {
    while (*p != 0) {
        if (*s++ != *p++) {
            return false;
        }
    }
    return true;
}

#if defined(__x86_64__)
// Set in the copy of the probe that is the SVSM
static bool svsm_serves;
static void svsm_putch(char c);
#endif

static void putch(char c) {
#if defined(__x86_64__)
    if (svsm_serves) {
        svsm_putch(c);
        return;
    }
#endif
#if defined(__x86_64__) || defined(__i386__)
    asm volatile ("outb %0, $0xe9" :: "a"(c));
#else
    // ConOut's terminal can drop what runs past its last column, so the
    // report goes to the serial port itself.
    if (serial != NULL) {
        char crlf[2] = { '\r', c };
        size_t size = c == '\n' ? 2 : 1;
        serial->write(serial, &size, c == '\n' ? crlf : crlf + 1);
        return;
    }
#endif
    uint16_t buf[3] = { (uint16_t)(uint8_t)c, 0, 0 };
    if (c == '\n') {
        buf[0] = '\r';
        buf[1] = '\n';
    }
    st->con_out->output_string(st->con_out, buf);
}

static void puts_(const char *s) {
    while (*s != 0) {
        putch(*s++);
    }
}

static void putnum(uint64_t v, unsigned base, int width) {
    char buf[24];
    int i = 0;
    do {
        buf[i++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v != 0);
    while (i < width) {
        buf[i++] = '0';
    }
    while (i > 0) {
        putch(buf[--i]);
    }
}

// %s, %u, %x (64-bit arguments), %w (UTF-16 string, escaped), %e (escaped
// char *).
static void out(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    for (; *fmt != 0; fmt++) {
        if (*fmt != '%') {
            putch(*fmt);
            continue;
        }
        fmt++;
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt++ - '0');
        }
        switch (*fmt) {
            case 's':
                puts_(va_arg(ap, const char *));
                break;
            case 'u':
                putnum(va_arg(ap, uint64_t), 10, width);
                break;
            case 'x':
                putnum(va_arg(ap, uint64_t), 16, width);
                break;
            case 'w': {
                const uint16_t *w = va_arg(ap, const uint16_t *);
                for (; w != NULL && *w != 0; w++) {
                    if (*w >= 0x20 && *w < 0x7f && *w != '\\') {
                        putch((char)*w);
                    } else {
                        puts_("\\u");
                        putnum(*w, 16, 4);
                    }
                }
                break;
            }
            case 'e': {
                const uint8_t *p = va_arg(ap, const uint8_t *);
                for (; *p != 0; p++) {
                    if (*p >= 0x20 && *p < 0x7f && *p != '\\') {
                        putch((char)*p);
                    } else {
                        puts_("\\x");
                        putnum(*p, 16, 2);
                    }
                }
                break;
            }
            default:
                putch('?');
                break;
        }
    }
    va_end(ap);
}

static void hexdump(const void *data, size_t len) {
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++) {
        putnum(p[i], 16, 2);
    }
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static uint64_t parse_hex(const char *s, const char **end) {
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    while (hexval(*s) >= 0) {
        v = v * 16 + hexval(*s++);
    }
    if (end != NULL) {
        *end = s;
    }
    return v;
}

static efi_status parse_status(const char *s, const char **end) {
    efi_status status = (efi_status)parse_hex(s, end);
    if (sizeof(efi_status) == 8 && (uint64_t)status >> 31 == 1) {
        // Written as a 32-bit error code: give it a 64-bit status's error bit.
        status = (efi_status)(((uint64_t)status & 0x7fffffff) | ((uint64_t)1 << 63));
    }
    return status;
}

static bool parse_guid(const char *s, struct efi_guid *g) {
    // xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
    if (slen(s) < 36) {
        return false;
    }
    const char *e;
    g->data1 = (uint32_t)parse_hex(s, &e);
    g->data2 = (uint16_t)parse_hex(s + 9, &e);
    g->data3 = (uint16_t)parse_hex(s + 14, &e);
    int idx[8] = { 19, 21, 24, 26, 28, 30, 32, 34 };
    for (int i = 0; i < 8; i++) {
        g->data4[i] = (uint8_t)(hexval(s[idx[i]]) * 16 + hexval(s[idx[i] + 1]));
    }
    return true;
}

static void put_guid(const struct efi_guid *g) {
    putnum(g->data1, 16, 8);
    putch('-');
    putnum(g->data2, 16, 4);
    putch('-');
    putnum(g->data3, 16, 4);
    putch('-');
    putnum(g->data4[0], 16, 2);
    putnum(g->data4[1], 16, 2);
    putch('-');
    for (int i = 2; i < 8; i++) {
        putnum(g->data4[i], 16, 2);
    }
}

static void *alloc(size_t size) {
    void *p = NULL;
    if (bs->allocate_pool(EFI_LOADER_DATA, size, &p) != EFI_SUCCESS) {
        return NULL;
    }
    return p;
}

static void to_utf16(uint16_t *dst, const char *src, size_t max) {
    size_t i = 0;
    for (; src[i] != 0 && i + 1 < max; i++) {
        dst[i] = (uint8_t)src[i];
    }
    dst[i] = 0;
}

static struct efi_device_path_to_text_protocol *dp_text(void) {
    static struct efi_device_path_to_text_protocol *p;
    if (p == NULL) {
        struct efi_guid g = EFI_DEVICE_PATH_TO_TEXT_PROTOCOL_GUID;
        bs->locate_protocol(&g, NULL, (void **)&p);
    }
    return p;
}

static void put_devpath(struct efi_device_path_protocol *dp) {
    if (dp == NULL) {
        puts_("(null)");
        return;
    }
    struct efi_device_path_to_text_protocol *t = dp_text();
    if (t == NULL) {
        puts_("(no text protocol)");
        return;
    }
    uint16_t *s = t->convert_device_path_to_text(dp, false, false);
    out("%w", s);
    if (s != NULL) {
        bs->free_pool(s);
    }
}

static size_t devpath_size(struct efi_device_path_protocol *dp) {
    size_t total = 0;
    for (;;) {
        size_t len = dp->length[0] | (dp->length[1] << 8);
        total += len;
        if (dp->type == EFI_END_DEVICE_PATH_TYPE && dp->sub_type == EFI_END_ENTIRE_DEVICE_PATH_SUBTYPE) {
            return total;
        }
        dp = (struct efi_device_path_protocol *)((uint8_t *)dp + len);
    }
}

// The device path of a file on this image's own volume.
static struct efi_device_path_protocol *file_devpath(const char *path) {
    struct efi_guid dpg = EFI_DEVICE_PATH_PROTOCOL_GUID;
    struct efi_device_path_protocol *dev = NULL;
    if (bs->handle_protocol(loaded->device_handle, &dpg, (void **)&dev) != EFI_SUCCESS) {
        return NULL;
    }
    size_t dev_size = devpath_size(dev) - 4;
    size_t plen = slen(path);
    size_t node = 4 + (plen + 1) * 2;
    uint8_t *buf = alloc(dev_size + node + 4);
    for (size_t i = 0; i < dev_size; i++) {
        buf[i] = ((uint8_t *)dev)[i];
    }
    struct efi_device_path_protocol *fp = (struct efi_device_path_protocol *)(buf + dev_size);
    fp->type = EFI_MEDIA_DEVICE_PATH;
    fp->sub_type = EFI_MEDIA_FILEPATH_DP;
    fp->length[0] = node & 0xff;
    fp->length[1] = node >> 8;
    uint16_t *name = (uint16_t *)(buf + dev_size + 4);
    to_utf16(name, path, plen + 1);
    struct efi_device_path_protocol *end = (void *)(buf + dev_size + node);
    end->type = EFI_END_DEVICE_PATH_TYPE;
    end->sub_type = EFI_END_ENTIRE_DEVICE_PATH_SUBTYPE;
    end->length[0] = 4;
    end->length[1] = 0;
    return (struct efi_device_path_protocol *)buf;
}

static void cmd_info(void) {
    out("K options_size=%u\n", (uint64_t)loaded->load_options_size);
    out("K options_is_null=%u\n", (uint64_t)(loaded->load_options == NULL));
    if (loaded->load_options != NULL) {
        uint16_t *o = loaded->load_options;
        out("K options=%w\n", o);
        // The last code unit the size covers, to see the terminator is counted.
        size_t units = loaded->load_options_size / 2;
        out("K options_last_unit=%x\n", (uint64_t)(units > 0 ? o[units - 1] : 0xffff));
    } else {
        out("K options=(null)\n");
    }
    out("K file_path=");
    put_devpath(loaded->file_path);
    out("\nK device_path=");
    struct efi_guid dpg = EFI_DEVICE_PATH_PROTOCOL_GUID;
    struct efi_device_path_protocol *dev = NULL;
    if (loaded->device_handle != NULL) {
        bs->handle_protocol(loaded->device_handle, &dpg, (void **)&dev);
    }
    put_devpath(dev);
    out("\nK loaded_image_device_path=");
    struct efi_guid lidpg = EFI_LOADED_IMAGE_DEVICE_PATH_PROTOCOL_GUID;
    struct efi_device_path_protocol *lidp = NULL;
    bs->handle_protocol(self, &lidpg, (void **)&lidp);
    put_devpath(lidp);
    out("\nK image_code_type=%u\n", (uint64_t)loaded->image_code_type);
    struct efi_guid lig = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    struct efi_loaded_image_protocol *parent = NULL;
    if (loaded->parent_handle != NULL
     && bs->handle_protocol(loaded->parent_handle, &lig, (void **)&parent) == EFI_SUCCESS) {
        out("K parent_file_path=");
        put_devpath(parent->file_path);
        out("\n");
    }
}

static uint32_t log_u32(const uint8_t *p) {
    uint32_t value;
    memcpy(&value, p, sizeof(uint32_t));
    return value;
}

static uint16_t log_u16(const uint8_t *p) {
    uint16_t value;
    memcpy(&value, p, sizeof(uint16_t));
    return value;
}

// GetEventLog gives the start, not the length, of the final record.
static size_t last_record_room(uintptr_t address) {
    size_t size = 0, key, stride;
    uint32_t version;
    efi_status status = bs->get_memory_map(&size, NULL, &key, &stride, &version);
    if (status != EFI_BUFFER_TOO_SMALL || size > SIZE_MAX - EFI_PAGE_SIZE) {
        return 0;
    }
    size_t capacity = size + EFI_PAGE_SIZE;
    void *map = alloc(capacity);
    if (map == NULL) {
        return 0;
    }
    size = capacity;
    status = bs->get_memory_map(&size, map, &key, &stride, &version);
    size_t room = 0;
    if (status == EFI_SUCCESS && size <= capacity && stride >= sizeof(struct efi_memory_descriptor)
     && size % stride == 0) {
        for (size_t off = 0; off < size; off += stride) {
            struct efi_memory_descriptor d;
            memcpy(&d, (uint8_t *)map + off, sizeof(struct efi_memory_descriptor));
            if (address < d.physical_start
             || d.type == EFI_MEMORY_MAPPED_IO
             || d.type == EFI_MEMORY_MAPPED_IO_PORT_SPACE
             || d.number_of_pages > (UINT64_MAX - d.physical_start) / EFI_PAGE_SIZE) {
                continue;
            }
            uint64_t end = d.physical_start + d.number_of_pages * EFI_PAGE_SIZE;
            if (address < end) {
                room = end - address < UINTPTR_MAX - address
                     ? end - address
                     : UINTPTR_MAX - address;
                break;
            }
        }
    }
    bs->free_pool(map);
    return room;
}

static void print_event_data(const uint8_t *p, size_t size) {
    for (size_t i = 0; i < size; i++) {
        uint8_t c = p[i];
        if (c >= 0x20 && c < 0x7f && c != '\\') {
            putch(c);
        } else {
            out("\\x%02x", (uint64_t)c);
        }
    }
}

static bool print_event_log(uintptr_t start, uintptr_t last) {
    if (start == 0 || last < start || last - start >= 0x400000) {
        return false;
    }
    size_t room = last_record_room(last);
    if (room == 0) {
        return false;
    }
    const uint8_t *p = (const uint8_t *)start;
    size_t avail = start == last ? room : last - start;
    if (avail < 32 || log_u32(p + 4) != 3) {
        return false;
    }
    uint32_t size = log_u32(p + 28);
    const uint8_t *spec = p + 32;
    if (size < 29 || size > avail - 32 || memcmp(spec, "Spec ID Event03", 16) != 0) {
        return false;
    }
    uint32_t algs = log_u32(spec + 24);
    if (algs == 0 || algs > 16 || algs * 4 > size - 29) {
        return false;
    }
    uint64_t n = 0;
    if (start != last) {
        p = spec + size;
        for (;;) {
            bool final = (uintptr_t)p == last;
            avail = final ? room : last - (uintptr_t)p;
            if (avail < 12) {
                return false;
            }
            uint32_t pcr = log_u32(p), type = log_u32(p + 4), count = log_u32(p + 8);
            if (count > algs) {
                return false;
            }
            p += 12;
            avail -= 12;
            const uint8_t *digest = NULL;
            for (size_t i = 0; i < count; i++) {
                if (avail < 2) {
                    return false;
                }
                uint16_t id = log_u16(p), len = 0;
                for (size_t a = 0; a < algs; a++) {
                    if (log_u16(spec + 28 + a * 4) == id) {
                        len = log_u16(spec + 30 + a * 4);
                        break;
                    }
                }
                if (len == 0 || len > avail - 2) {
                    return false;
                }
                if (id == 0x000b) {
                    if (len != 32 || digest != NULL) {
                        return false;
                    }
                    digest = p + 2;
                }
                p += 2 + len;
                avail -= 2 + len;
            }
            if (avail < 4 || log_u32(p) > avail - 4) {
                return false;
            }
            size = log_u32(p);
            p += 4;
            out("K tpm.event.%u=%u %08x ", n++, (uint64_t)pcr, (uint64_t)type);
            if (digest == NULL) {
                putch('-');
            } else {
                hexdump(digest, 32);
            }
            putch(' ');
            // ASCII EV_IPL descriptions omit their trailing NUL in the report.
            size_t shown = size;
            if (type == 0x0d && shown != 0 && p[shown - 1] == 0) {
                shown--;
            }
            print_event_data(p, shown);
            putch('\n');
            if (final) {
                break;
            }
            p += size;
        }
    }
    out("K tpm.event_count=%u\n", n);
    return true;
}

static bool print_pcrs(struct efi_tcg2_protocol *tcg) {
    // TPM 2.0 Library revision 01.59, part 3, section 22.4 (TPM2_PCR_Read).
    // The command and response use big-endian integers, unlike the event log.
    uint8_t command[] = {
        0x80, 0x01, 0, 0, 0, 20, 0, 0, 0x01, 0x7e,
        0, 0, 0, 1, 0, 0x0b, 3, 0xb0, 0x03, 0
    };
    static const uint8_t pcrs[] = { 4, 5, 7, 8, 9 };
    uint8_t response[28 + sizeof(pcrs) * 34] = { 0 };
    efi_status status = tcg->submit_command(
        tcg, sizeof(command), command, sizeof(response), response
    );
    if (status != EFI_SUCCESS
     || memcmp(response, command, 2) != 0
     || __builtin_bswap32(log_u32(response + 2)) != sizeof(response)
     || log_u32(response + 6) != 0
     || memcmp(response + 14, command + 10, 10) != 0
     || __builtin_bswap32(log_u32(response + 24)) != sizeof(pcrs)) {
        return false;
    }
    for (size_t i = 0; i < sizeof(pcrs); i++) {
        const uint8_t *v = response + 28 + 34 * i;
        if (v[0] != 0 || v[1] != 32) {
            return false;
        }
        out("K tpm.pcr.%u=", (uint64_t)pcrs[i]);
        hexdump(v + 2, 32);
        putch('\n');
    }
    return true;
}

static void cmd_readtpm(void) {
    struct efi_guid guid = EFI_TCG2_PROTOCOL_GUID;
    struct efi_tcg2_protocol *tcg = NULL;
    efi_status status = bs->locate_protocol(&guid, NULL, (void **)&tcg);
    if (status != EFI_SUCCESS || tcg == NULL || tcg->get_event_log == NULL
     || tcg->submit_command == NULL) {
        out("K tpm.error=no TCG2 interface\n");
        return;
    }
    efi_physical_address start = 0, last = 0;
    bool truncated = false;
    status = tcg->get_event_log(tcg, EFI_TCG2_EVENT_LOG_FORMAT_TCG_2, &start, &last, &truncated);
    out("K tpm.truncated=%u\n", (uint64_t)truncated);
    if (status != EFI_SUCCESS || start > UINTPTR_MAX || last > UINTPTR_MAX
     || !print_event_log(start, last) || !print_pcrs(tcg)) {
        out("K tpm.error=invalid log or PCR_Read response\n");
    }
}

static void cmd_gop(void) {
    struct efi_guid g = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    struct efi_graphics_output_protocol *gop = NULL;
    if (bs->locate_protocol(&g, NULL, (void **)&gop) != EFI_SUCCESS || gop == NULL) {
        out("K gop=none\n");
        return;
    }
    out("K gop.mode=%ux%u\n", (uint64_t)gop->mode->info->horizontal_resolution,
        (uint64_t)gop->mode->info->vertical_resolution);
}

// A graphics output protocol over reserved memory, with modes in the formats
// QEMU's display devices never offer, portrait ones, a 1280x800 one of padded
// rows, and an EDID that prefers 800x600.
struct fake_mode {
    uint32_t width, height, format, pitch;
    struct efi_pixel_bitmask masks;
};

static const struct fake_mode fake_modes[] = {
    { 640, 480, EFI_PIXEL_BIT_MASK, 640, { 0xf800, 0x07e0, 0x001f, 0 } },
    { 800, 600, EFI_PIXEL_RED_GREEN_BLUE_RESERVED_8_BIT_PER_COLOR, 800, { 0, 0, 0, 0 } },
    { 1024, 768, EFI_PIXEL_BIT_MASK, 1024, { 0, 0, 0, 0 } },
    { 1280, 1024, EFI_PIXEL_BLT_ONLY, 1280, { 0, 0, 0, 0 } },
    { 640, 480, EFI_PIXEL_BLUE_GREEN_RED_RESERVED_8_BIT_PER_COLOR, 600, { 0, 0, 0, 0 } },
    { 320, 200, EFI_PIXEL_BIT_MASK, 320, { 0x7c00, 0x03e0, 0x001f, 0x8000 } },
    { 800, 1280, EFI_PIXEL_BLUE_GREEN_RED_RESERVED_8_BIT_PER_COLOR, 800, { 0, 0, 0, 0 } },
    { 720, 1280, EFI_PIXEL_BLUE_GREEN_RED_RESERVED_8_BIT_PER_COLOR, 720, { 0, 0, 0, 0 } },
    { 1280, 800, EFI_PIXEL_BLUE_GREEN_RED_RESERVED_8_BIT_PER_COLOR, 1344, { 0, 0, 0, 0 } }
};
#define FAKE_MODES (sizeof(fake_modes) / sizeof(fake_modes[0]))

struct fake_gop {
    struct efi_graphics_output_protocol gop;
    struct efi_graphics_output_protocol_mode mode;
    struct efi_graphics_output_mode_information info;
    struct efi_edid_active_protocol edid;
    bool started;
    bool no_display;
    bool no_modes;
    bool mode1_unwritten;
};

// Bit 0: QueryMode() says EFI_NOT_STARTED until SetMode() is called. Bit 1:
// SetMode() refuses mode 1, the EDID's. Bit 2: the framebuffer lies in boot
// services data, half a page into its pages. Bit 3: a GPU with no display
// attached: no EDID, a current mode of 0x0 with no framebuffer, and a
// SetMode() that never returns. Bit 4: as bit 3, but with no modes at all, and
// a QueryMode() that returns EFI_SUCCESS without writing its outputs. Bit 5:
// once installed, QueryMode() returns EFI_SUCCESS for mode 1 without writing
// its outputs, and reports what they held. Bit 6: mode 1 is the current mode.
// Bit 7: the EDID is only the discovered one. Bit 8: there is an active one
// too, of size 0. Bit 9: the last has a device path, and the EDID in place of
// the first. Bit 10: the EDID's checksum is wrong. Bit 11: its header is. Bit
// 12: in the largest mode, the framebuffer of the first ends in the last 4KiB
// of a 2MiB page, and that of the others starts there. Bit 13: the size given
// for the EDID is one that no EDID has. Bit 14: it ends within the second
// block.
#define FAKEGOP_NOT_STARTED 1
#define FAKEGOP_MODE1_FAILS 2
#define FAKEGOP_BS_DATA 4
#define FAKEGOP_NO_DISPLAY 8
#define FAKEGOP_NO_MODES 16
#define FAKEGOP_MODE1_UNWRITTEN 32
#define FAKEGOP_MODE1_CURRENT 64
#define FAKEGOP_EDID_DISCOVERED 128
#define FAKEGOP_EDID_ACTIVE_EMPTY 256
#define FAKEGOP_DISPLAY_LAST 512
#define FAKEGOP_EDID_BAD_CHECKSUM 1024
#define FAKEGOP_EDID_BAD_HEADER 2048
#define FAKEGOP_SHARED_PAGE 4096
#define FAKEGOP_EDID_HUGE 8192
#define FAKEGOP_EDID_TORN 16384
static uint64_t fakegop_flags;
static efi_physical_address fake_fb;
static efi_physical_address first_fake_fb;
// The second block is an extension of the CEA 861 series.
static uint8_t fake_edid[256] = { [126] = 1, [128] = 2, [129] = 3, [130] = 4, [255] = 0xf7 };

static void fake_info(struct efi_graphics_output_mode_information *info, uint32_t n) {
    info->version = 0;
    info->horizontal_resolution = fake_modes[n].width;
    info->vertical_resolution = fake_modes[n].height;
    info->pixel_format = fake_modes[n].format;
    info->pixel_information = fake_modes[n].masks;
    info->pixels_per_scan_line = fake_modes[n].pitch;
}

static efi_status EFI_API fake_query_mode(struct efi_graphics_output_protocol *this, uint32_t n, size_t *size,
                                          struct efi_graphics_output_mode_information **info) {
    if (((struct fake_gop *)this)->no_modes) {
        out("K fakegop.query_without_modes=%u\n", (uint64_t)n);
        return EFI_SUCCESS;
    }
    if ((fakegop_flags & FAKEGOP_NOT_STARTED) != 0 && !((struct fake_gop *)this)->started) {
        return EFI_NOT_STARTED;
    }
    if (n >= FAKE_MODES) {
        return EFI_INVALID_PARAMETER;
    }
    if (((struct fake_gop *)this)->mode1_unwritten && n == 1) {
        out("K fakegop.unwritten=%x\n", (uint64_t)(uintptr_t)*info);
        return EFI_SUCCESS;
    }
    *info = alloc(sizeof(**info));
    fake_info(*info, n);
    if (((struct fake_gop *)this)->no_display && n == this->mode->mode) {
        (*info)->horizontal_resolution = 0;
        (*info)->vertical_resolution = 0;
    }
    *size = sizeof(**info);
    return EFI_SUCCESS;
}

static efi_status EFI_API fake_set_mode(struct efi_graphics_output_protocol *this, uint32_t n) {
    struct fake_gop *f = (struct fake_gop *)this;
    if (f->no_display) {
        for (;;) {
        }
    }
    if (n >= FAKE_MODES) {
        return EFI_UNSUPPORTED;
    }
    if ((fakegop_flags & FAKEGOP_MODE1_FAILS) != 0 && n == 1) {
        return EFI_DEVICE_ERROR;
    }
    f->started = true;
    f->mode.mode = n;
    fake_info(&f->info, n);
    f->mode.frame_buffer_size = (size_t)fake_modes[n].pitch * fake_modes[n].height * 4;
    return EFI_SUCCESS;
}

static efi_status EFI_API fake_blt(struct efi_graphics_output_protocol *this, struct efi_graphics_output_blt_pixel *buf,
                                   uint32_t op, size_t sx, size_t sy,
                                   size_t dx, size_t dy, size_t w, size_t h, size_t delta) {
    (void)this; (void)buf; (void)op; (void)sx; (void)sy; (void)dx; (void)dy; (void)w; (void)h; (void)delta;
    return EFI_UNSUPPORTED;
}

// fakegop:N[:F] installs N such protocols, all over the same memory, each on
// a handle of its own, the first carrying the EDID; F holds FAKEGOP_ flags.
static void cmd_fakegop(char *arg) {
    const char *end;
    uint64_t count = parse_hex(arg, &end);
    fakegop_flags = *end == ':' ? parse_hex(end + 1, NULL) : 0;
    if (fake_fb == 0) {
        size_t pages = (1280 * 1024 * 4 + 4095) / 4096;
        if ((fakegop_flags & FAKEGOP_BS_DATA) != 0) {
            bs->allocate_pages(
                EFI_ALLOCATE_ANY_PAGES, EFI_BOOT_SERVICES_DATA, pages + 1, &fake_fb
            );
            fake_fb += 2048;
        } else if ((fakegop_flags & FAKEGOP_SHARED_PAGE) != 0) {
            size_t largest = 1344 * 800 * 4;
            pages = (2 * largest + 0x200000) / 4096 + 2;
            bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_RESERVED_MEMORY_TYPE, pages, &fake_fb);
            uint64_t edge = (fake_fb + 4096 + largest + 0x1fffff) & ~(uint64_t)0x1fffff;
            first_fake_fb = edge - 3072 - largest;
            fake_fb = edge - 2048;
        } else {
            bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_RESERVED_MEMORY_TYPE, pages, &fake_fb);
        }
        static const uint8_t timing[18] = { 0x64, 0x19, 0x20, 0x00, 0x30, 0x58, 0x00, 0x20 };
        static const uint8_t header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
        for (size_t i = 0; i < 8; i++) {
            fake_edid[i] = header[i];
        }
        if ((fakegop_flags & FAKEGOP_EDID_BAD_HEADER) != 0) {
            fake_edid[7] = 1;
        }
        fake_edid[18] = 1;
        fake_edid[19] = 3;
        for (size_t i = 0; i < 18; i++) {
            fake_edid[54 + i] = timing[i];
        }
        uint8_t sum = 0;
        for (size_t i = 0; i < 127; i++) {
            sum += fake_edid[i];
        }
        fake_edid[127] = (uint8_t)-sum;
        if ((fakegop_flags & FAKEGOP_EDID_BAD_CHECKSUM) != 0) {
            fake_edid[127]++;
        }
    }
    struct efi_guid gg = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    struct efi_guid eg = EFI_EDID_ACTIVE_PROTOCOL_GUID;
    struct efi_guid dg = EFI_EDID_DISCOVERED_PROTOCOL_GUID;
    static struct efi_edid_active_protocol empty_edid;
    for (uint64_t i = 0; i < count; i++) {
        struct fake_gop *f = alloc(sizeof(*f));
        f->no_display = false;
        f->no_modes = false;
        f->mode1_unwritten = false;
        f->gop.query_mode = fake_query_mode;
        f->gop.set_mode = fake_set_mode;
        f->gop.blt = fake_blt;
        f->gop.mode = &f->mode;
        f->mode.max_mode = FAKE_MODES;
        f->mode.info = &f->info;
        f->mode.size_of_info = sizeof(f->info);
        f->mode.frame_buffer_base = i == 0 && first_fake_fb != 0 ? first_fake_fb : fake_fb;
        fake_set_mode(&f->gop, (fakegop_flags & FAKEGOP_MODE1_CURRENT) != 0 ? 1 : 0);
        f->started = (fakegop_flags & FAKEGOP_NOT_STARTED) == 0;
        if ((fakegop_flags & FAKEGOP_NO_MODES) != 0) {
            f->mode.max_mode = 0;
            f->no_modes = true;
        }
        if ((fakegop_flags & (FAKEGOP_NO_DISPLAY | FAKEGOP_NO_MODES)) != 0) {
            f->info.horizontal_resolution = 0;
            f->info.vertical_resolution = 0;
            f->mode.frame_buffer_base = 0;
            f->mode.frame_buffer_size = 0;
            f->no_display = true;
        }
        f->edid.size_of_edid = sizeof(fake_edid);
        if ((fakegop_flags & FAKEGOP_EDID_HUGE) != 0) {
            f->edid.size_of_edid = 0x80000000;
        } else if ((fakegop_flags & FAKEGOP_EDID_TORN) != 0) {
            f->edid.size_of_edid = 200;
        }
        f->edid.edid = fake_edid;
        efi_handle h = NULL;
        efi_status s = bs->install_protocol_interface(&h, &gg, EFI_NATIVE_INTERFACE, &f->gop);
        bool display_last = (fakegop_flags & FAKEGOP_DISPLAY_LAST) != 0;
        if (s == EFI_SUCCESS && display_last && i == count - 1) {
            static struct {
                struct efi_device_path_protocol node;
                struct efi_guid guid;
                struct efi_device_path_protocol end;
            } __attribute__((packed)) path = {
                { EFI_HARDWARE_DEVICE_PATH, EFI_HW_VENDOR_DP, { 20, 0 } },
                { 0x6c696d69, 0x6e65, 0x4750, { 0x80, 0, 0, 0, 0, 0, 0, 1 } },
                { EFI_END_DEVICE_PATH_TYPE, EFI_END_ENTIRE_DEVICE_PATH_SUBTYPE, { 4, 0 } }
            };
            struct efi_guid pg = EFI_DEVICE_PATH_PROTOCOL_GUID;
            s = bs->install_protocol_interface(&h, &pg, EFI_NATIVE_INTERFACE, &path);
        }
        if (s == EFI_SUCCESS && i == (display_last ? count - 1 : 0)
         && (fakegop_flags & (FAKEGOP_NO_DISPLAY | FAKEGOP_NO_MODES)) == 0) {
            struct efi_guid *guid = (fakegop_flags & FAKEGOP_EDID_DISCOVERED) != 0 ? &dg : &eg;
            s = bs->install_protocol_interface(&h, guid, EFI_NATIVE_INTERFACE, &f->edid);
            if (s == EFI_SUCCESS && (fakegop_flags & FAKEGOP_EDID_ACTIVE_EMPTY) != 0) {
                s = bs->install_protocol_interface(&h, &eg, EFI_NATIVE_INTERFACE, &empty_edid);
            }
        }
        // The firmware queries the modes on installation, and would take
        // unwritten outputs as written.
        f->mode1_unwritten = (fakegop_flags & FAKEGOP_MODE1_UNWRITTEN) != 0;
        out("K fakegop.%u=%x\n", i, (uint64_t)s);
    }
    out("K fakegop.fb=%x\n", (uint64_t)fake_fb);
}

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void cmd_time(void) {
    struct efi_time t;
    if (rt->get_time(&t, NULL) != EFI_SUCCESS) {
        out("K time=error\n");
        return;
    }
    int64_t days = days_from_civil(t.year, t.month, t.day);
    uint64_t since_epoch = (uint64_t)(days * 86400 + t.hour * 3600 + t.minute * 60 + t.second);
    out("K time=%u-%2u-%2u %2u:%2u:%2u\n", (uint64_t)t.year, (uint64_t)t.month, (uint64_t)t.day,
        (uint64_t)t.hour, (uint64_t)t.minute, (uint64_t)t.second);
    out("K time.unix=%u\n", since_epoch);
    out("K time.timezone=%x\n", (uint64_t)(uint16_t)t.time_zone);
}

// The firmware's memory map, and where this image's stack is.
static void cmd_memmap(void) {
    uint64_t sp;
    sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    out("K memmap.frame=%x\n", sp);
    size_t size = 0, key, desc_size;
    uint32_t desc_ver;
    bs->get_memory_map(&size, NULL, &key, &desc_size, &desc_ver);
    size += 8 * desc_size;
    uint8_t *buf = NULL;
    if (bs->allocate_pool(EFI_LOADER_DATA, size, (void **)&buf) != EFI_SUCCESS) {
        out("K memmap.error=alloc\n");
        return;
    }
    if (bs->get_memory_map(&size, (struct efi_memory_descriptor *)buf, &key, &desc_size, &desc_ver) != EFI_SUCCESS) {
        out("K memmap.error=get\n");
        bs->free_pool(buf);
        return;
    }
    for (size_t off = 0; off + desc_size <= size; off += desc_size) {
        struct efi_memory_descriptor *d = (struct efi_memory_descriptor *)(buf + off);
        out("K memmap=%x %x %x %x\n", (uint64_t)d->type, (uint64_t)d->physical_start,
            (uint64_t)d->number_of_pages, (uint64_t)d->attribute);
    }
    bs->free_pool(buf);
}

// Block devices, in the order LocateHandle gives them.
static void cmd_blockio(void) {
    struct efi_guid bio = EFI_BLOCK_IO_PROTOCOL_GUID;
    struct efi_guid dpg = EFI_DEVICE_PATH_PROTOCOL_GUID;
    size_t size = 0;
    bs->locate_handle(EFI_BY_PROTOCOL, &bio, NULL, &size, NULL);
    efi_handle *handles = NULL;
    if (size == 0 || bs->allocate_pool(EFI_LOADER_DATA, size, (void **)&handles) != EFI_SUCCESS
     || bs->locate_handle(EFI_BY_PROTOCOL, &bio, NULL, &size, handles) != EFI_SUCCESS) {
        out("K blockio.error=1\n");
        return;
    }
    for (size_t i = 0; i < size / sizeof(efi_handle); i++) {
        struct efi_block_io_protocol *b = NULL;
        struct efi_device_path_protocol *dp = NULL;
        bs->handle_protocol(handles[i], &bio, (void **)&b);
        bs->handle_protocol(handles[i], &dpg, (void **)&dp);
        out("K blockio=%u %u %u %x ", (uint64_t)b->media->logical_partition, (uint64_t)b->media->read_only,
            (uint64_t)b->media->block_size, (uint64_t)b->media->last_block);
        put_devpath(dp);
        out("\n");
    }
    bs->free_pool(handles);
}

static void cmd_tables(void) {
    for (size_t i = 0; i < st->number_of_table_entries; i++) {
        out("K table.%u=", (uint64_t)i);
        put_guid(&st->configuration_table[i].vendor_guid);
        out("\n");
    }
}

// name@guid
static bool split_var(char *arg, uint16_t *name, size_t max, struct efi_guid *guid, char **rest) {
    char *at = arg;
    while (*at != 0 && *at != '@') {
        at++;
    }
    if (*at != '@') {
        return false;
    }
    *at = 0;
    to_utf16(name, arg, max);
    if (!parse_guid(at + 1, guid)) {
        return false;
    }
    *rest = at + 37;
    if (**rest == '@') {
        (*rest)++;
    }
    return true;
}

static void dump_var(const uint16_t *name, struct efi_guid *guid) {
    static uint8_t buf[8192];
    size_t size = sizeof(buf);
    uint32_t attrs = 0;
    efi_status s = rt->get_variable((uint16_t *)name, guid, &attrs, &size, buf);
    out("K var.%w=", name);
    if (s != EFI_SUCCESS) {
        out("missing\n");
        return;
    }
    out("attrs %x size %u hex ", (uint64_t)attrs, (uint64_t)size);
    hexdump(buf, size);
    out("\n");
}

static void cmd_var(char *arg) {
    uint16_t name[128];
    struct efi_guid guid;
    char *rest;
    if (!split_var(arg, name, 128, &guid, &rest)) {
        out("K error=bad var argument\n");
        return;
    }
    dump_var(name, &guid);
}

// Every variable of one vendor.
static void cmd_vendor_vars(char *arg) {
    struct efi_guid want;
    if (!parse_guid(arg, &want)) {
        out("K error=bad guid\n");
        return;
    }
    static uint16_t name[512];
    name[0] = 0;
    struct efi_guid guid;
    for (;;) {
        size_t size = sizeof(name);
        if (rt->get_next_variable_name(&size, name, &guid) != EFI_SUCCESS) {
            break;
        }
        bool match = true;
        for (size_t i = 0; i < sizeof(struct efi_guid); i++) {
            if (((uint8_t *)&guid)[i] != ((uint8_t *)&want)[i]) {
                match = false;
            }
        }
        if (match) {
            dump_var(name, &guid);
        }
    }
}

// name@guid@attrs@hexbytes, or name@guid@attrs@"string" (UTF-16, terminated).
static void cmd_setvar(char *arg) {
    uint16_t name[128];
    struct efi_guid guid;
    char *rest;
    if (!split_var(arg, name, 128, &guid, &rest)) {
        out("K error=bad setvar argument\n");
        return;
    }
    const char *e;
    uint32_t attrs = (uint32_t)parse_hex(rest, &e);
    if (*e == '@') {
        e++;
    }
    static uint8_t data[4096];
    size_t n = 0;
    if (*e == '"') {
        e++;
        while (*e != 0 && *e != '"' && n + 4 < sizeof(data)) {
            // '_' stands for a space, which the command syntax cannot carry.
            char c = *e == '_' ? ' ' : *e;
            data[n++] = (uint8_t)c;
            data[n++] = 0;
            e++;
        }
        data[n++] = 0;
        data[n++] = 0;
    } else {
        while (hexval(e[0]) >= 0 && hexval(e[1]) >= 0 && n < sizeof(data)) {
            data[n++] = (uint8_t)(hexval(e[0]) * 16 + hexval(e[1]));
            e += 2;
        }
    }
    efi_status s = rt->set_variable(name, &guid, attrs, n, n ? data : NULL);
    out("K setvar.%w=%x\n", name, (uint64_t)s);
}

// XXXX@Description@\path: a Boot#### option for a file on this volume,
// appended to BootOrder.
static void cmd_addboot(char *arg) {
    const char *e;
    uint16_t num = (uint16_t)parse_hex(arg, &e);
    if (*e != '@') {
        out("K error=bad addboot\n");
        return;
    }
    char *desc = (char *)e + 1;
    char *path = desc;
    while (*path != 0 && *path != '@') {
        path++;
    }
    if (*path != '@') {
        out("K error=bad addboot\n");
        return;
    }
    *path++ = 0;
    for (char *p = desc; *p != 0; p++) {
        if (*p == '_') {
            *p = ' ';
        }
    }
    struct efi_device_path_protocol *dp = file_devpath(path);
    if (dp == NULL) {
        out("K error=no device path\n");
        return;
    }
    size_t dpsize = devpath_size(dp);
    size_t dlen = slen(desc);
    size_t total = 4 + 2 + (dlen + 1) * 2 + dpsize;
    uint8_t *opt = alloc(total);
    uint32_t attrs = EFI_LOAD_OPTION_ACTIVE;
    for (int i = 0; i < 4; i++) {
        opt[i] = (attrs >> (8 * i)) & 0xff;
    }
    opt[4] = dpsize & 0xff;
    opt[5] = dpsize >> 8;
    to_utf16((uint16_t *)(opt + 6), desc, dlen + 1);
    for (size_t i = 0; i < dpsize; i++) {
        opt[6 + (dlen + 1) * 2 + i] = ((uint8_t *)dp)[i];
    }
    struct efi_guid gv = EFI_GLOBAL_VARIABLE;
    uint16_t name[9] = { 'B', 'o', 'o', 't', 0, 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        name[4 + i] = "0123456789ABCDEF"[(num >> (12 - 4 * i)) & 0xf];
    }
    uint32_t nv = EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS
                | EFI_VARIABLE_RUNTIME_ACCESS;
    efi_status s = rt->set_variable(name, &gv, nv, total, opt);
    out("K addboot=%x\n", (uint64_t)s);
    static uint16_t order[256];
    size_t size = sizeof(order) - 2;
    if (rt->get_variable(L"BootOrder", &gv, NULL, &size, order) != EFI_SUCCESS) {
        size = 0;
    }
    order[size / 2] = num;
    s = rt->set_variable(L"BootOrder", &gv, nv, size + 2, order);
    out("K bootorder=%x\n", (uint64_t)s);
}

// \path[@options]: load and start an image from this volume, and report how
// it came back.
static uint64_t fnv1a(const uint8_t *p, uint64_t len) {
    uint64_t h = 0xcbf29ce484222325;
    for (uint64_t i = 0; i < len; i++) {
        h = (h ^ p[i]) * 0x100000001b3;
    }
    return h;
}

// A TCG2 protocol over no TPM that claims one, reporting each call. Flags: 2
// has HashLogExtendEvent() fail, 4 GetEventLog(); 8 has HashLogExtendEvent()
// report the event log full, and GetEventLog() a truncated log; 10 SHA-1 only,
// 20 no TCG2 log, 40 short capability, 80 no device, 100 failed query, 200
// SHA-384 only, 400 short present-device capability, 800 old protocol, 1000
// unknown bit 0x20 only, 2000 old structure version, 4000 active bank absent
// from supported bitmap, 8000 TCG 1.2 log available.
static uint32_t faketcg2_flags;
static void *fake_tpm_event;

static efi_status EFI_API faketcg2_capability(struct efi_tcg2_protocol *this, struct efi_tcg2_boot_service_capability *cap) {
    (void)this;
    if ((faketcg2_flags & 0x100) != 0) {
        return EFI_DEVICE_ERROR;
    }
    cap->size = sizeof(struct efi_tcg2_boot_service_capability);
    if ((faketcg2_flags & 0x40) != 0) {
        cap->size = 1;
    } else if ((faketcg2_flags & 0x400) != 0) {
        cap->size = offsetof(struct efi_tcg2_boot_service_capability, active_pcr_banks);
    }
    cap->structure_version = (struct efi_tcg2_version){ 1, (faketcg2_flags & 0x2000) == 0 };
    cap->protocol_version = (struct efi_tcg2_version){ 1, (faketcg2_flags & 0x800) == 0 };
    cap->hash_algorithm_bitmap = EFI_TCG2_BOOT_HASH_ALG_SHA256;
    if ((faketcg2_flags & 0x10) != 0) {
        cap->hash_algorithm_bitmap = EFI_TCG2_BOOT_HASH_ALG_SHA1;
    } else if ((faketcg2_flags & 0x200) != 0) {
        cap->hash_algorithm_bitmap = EFI_TCG2_BOOT_HASH_ALG_SHA384;
    } else if ((faketcg2_flags & 0x1000) != 0) {
        cap->hash_algorithm_bitmap = 0x20;
    }
    cap->supported_event_logs = (faketcg2_flags & 0x20) == 0 ? EFI_TCG2_EVENT_LOG_FORMAT_TCG_2 : 0;
    if ((faketcg2_flags & 0x8000) != 0) {
        cap->supported_event_logs |= EFI_TCG2_EVENT_LOG_FORMAT_TCG_1_2;
    }
    cap->tpm_present_flag = (faketcg2_flags & 0x80) == 0;
    cap->number_of_pcr_banks = 1;
    cap->active_pcr_banks = cap->hash_algorithm_bitmap;
    if ((faketcg2_flags & 0x4000) != 0) {
        cap->hash_algorithm_bitmap = EFI_TCG2_BOOT_HASH_ALG_SHA1;
        cap->active_pcr_banks = EFI_TCG2_BOOT_HASH_ALG_SHA256;
    }
    return EFI_SUCCESS;
}

static efi_status EFI_API faketcg2_event_log(struct efi_tcg2_protocol *this, efi_tcg2_event_log_format format,
                                             efi_physical_address *location, efi_physical_address *last,
                                             bool *truncated) {
    (void)this;
    out("K tcg2.event_log=%x\n", (uint64_t)format);
    if (faketcg2_flags & 4) {
        return EFI_DEVICE_ERROR;
    }
    *location = 0;
    *last = 0;
    *truncated = (faketcg2_flags & 8) != 0;
    return EFI_SUCCESS;
}

static efi_status EFI_API faketcg2_extend(struct efi_tcg2_protocol *this, uint64_t flags, efi_physical_address data,
                                          uint64_t len, struct efi_tcg2_event *event) {
    (void)this;
    fake_tpm_event = event;
    out("K tcg2.extend=%u %x %x %x %u %e\n", (uint64_t)event->header.pcr_index, (uint64_t)event->header.event_type,
        (uint64_t)flags, fnv1a((const uint8_t *)(uintptr_t)data, len), (uint64_t)len, (const char *)event->event);
    return (faketcg2_flags & 2) ? EFI_DEVICE_ERROR : (faketcg2_flags & 8) ? EFI_VOLUME_FULL : EFI_SUCCESS;
}

static struct efi_tcg2_protocol faketcg2 = { faketcg2_capability, faketcg2_event_log, faketcg2_extend, NULL, NULL, NULL,
                                      NULL };
static bool faketcg2_pending;

// Installed by chain: once the image is loaded, for firmware that measures the
// images it loads not to measure that one through it.
static void cmd_faketcg2(char *arg) {
    faketcg2_flags = (uint32_t)parse_hex(arg, NULL);
    faketcg2_pending = true;
}

static void install_faketcg2(void) {
    struct efi_guid g = EFI_TCG2_PROTOCOL_GUID;
    efi_handle h = NULL;
    out("K faketcg2=%x\n", (uint64_t)bs->install_protocol_interface(&h, &g, EFI_NATIVE_INTERFACE, &faketcg2));
}

// A CC measurement protocol over no hardware, reporting each call, that maps
// PCRs to MRs as Intel TDX does. Flags: 1 has MapPcrToMrIndex() fail, 2
// HashLogExtendEvent(), 4 GetEventLog(); 8 has HashLogExtendEvent() report the
// event log full, and GetEventLog() a truncated log; 10 no SHA-2, 20 no TCG
// 2.0 log, 100 failed query, 200 keeps an event log and a final events table,
// only the latter getting events with 8, 800 old protocol.
static uint32_t fakecc_flags;

#define FAKECC_KEEPS_LOG 0x200

// For the log, and for the final events table
#define FAKECC_LOG_PAGES ((size_t)4)

// A record of the log, up to the event's data (TCG EFI Protocol Specification
// Level 00 Revision 00.13, section 5.2). The digest stays 0.
struct fakecc_record {
    uint32_t mr_index;
    uint32_t event_type;
    uint32_t digest_count;
    uint16_t algorithm;
    uint8_t digest[48];
    uint32_t event_size;
} __attribute__((packed));

static uint8_t *fakecc_log, *fakecc_log_last, *fakecc_log_end;
// It has every event but the log's header, as where the log was asked for
// early on (UEFI 2.11 section 38.3).
static struct efi_cc_final_events_table *fakecc_final;
static uint8_t *fakecc_final_end;
static efi_exit_boot_services fakecc_real_exit_boot_services;

static uint8_t *fakecc_write_record(
    uint8_t *to,
    uint32_t mr_index,
    uint32_t event_type,
    const void *data,
    size_t size
) {
    struct fakecc_record record = {
        .mr_index = mr_index, .event_type = event_type, .digest_count = 1, .algorithm = 0x000c,
        .event_size = size
    };
    memcpy(to, &record, sizeof(struct fakecc_record));
    memcpy(to + sizeof(struct fakecc_record), data, size);
    return to + sizeof(struct fakecc_record) + size;
}

// Firmware ends boot services with an event that is too late for the log.
EFI_API static efi_status fakecc_exit_boot_services(efi_handle image, size_t key) {
    static const char action[] = "boot services are left";
    efi_status status = fakecc_real_exit_boot_services(image, key);
    if (status == EFI_SUCCESS) {
        fakecc_final_end = fakecc_write_record(
            fakecc_final_end, 2, 0x80000007, action, sizeof(action) - 1
        );
        fakecc_final->number_of_events++;
    }
    return status;
}

static bool fakecc_start_log(void) {
    // This EV_NO_ACTION gives the digest's size (TCG EFI Protocol
    // Specification Level 00 Revision 00.13, section 5.3).
    static const uint8_t header[65] = {
        [4] = 3, [28] = 33, [32] = 'S', 'p', 'e', 'c', ' ', 'I', 'D', ' ', 'E', 'v', 'e', 'n', 't',
        '0', '3', [53] = 2, [55] = 2, [56] = 1, [60] = 0x0c, [62] = 48
    };
    struct efi_guid guid = EFI_CC_FINAL_EVENTS_TABLE_GUID;
    efi_physical_address memory = UINT32_MAX;
    efi_status status = bs->allocate_pages(
        EFI_ALLOCATE_MAX_ADDRESS, EFI_ACPI_MEMORY_NVS, 2 * FAKECC_LOG_PAGES, &memory
    );
    if (status != EFI_SUCCESS) {
        return false;
    }
    memset((void *)(uintptr_t)memory, 0, 2 * FAKECC_LOG_PAGES * 4096);
    fakecc_log = fakecc_log_last = (uint8_t *)(uintptr_t)memory;
    memcpy(fakecc_log, header, sizeof(header));
    fakecc_log_end = fakecc_log + sizeof(header);
    fakecc_final = (void *)(fakecc_log + FAKECC_LOG_PAGES * 4096);
    fakecc_final->version = 1;
    fakecc_final_end = (uint8_t *)(fakecc_final + 1);

    fakecc_real_exit_boot_services = bs->exit_boot_services;
    bs->exit_boot_services = fakecc_exit_boot_services;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    return bs->install_configuration_table(&guid, fakecc_final) == EFI_SUCCESS;
}

EFI_API static efi_status fakecc_capability(
    struct efi_cc_measurement_protocol *this,
    struct efi_cc_boot_service_capability *cap
) {
    (void)this;
    if ((fakecc_flags & 0x100) != 0) {
        return EFI_DEVICE_ERROR;
    }
    cap->structure_version = (struct efi_cc_version){ 1, 0 };
    cap->protocol_version = (struct efi_cc_version){ (fakecc_flags & 0x800) == 0, 0 };
    cap->hash_algorithm_bitmap = (fakecc_flags & 0x10) == 0 ? EFI_CC_BOOT_HASH_ALG_SHA384 : 0;
    cap->supported_event_logs = (fakecc_flags & 0x20) == 0 ? EFI_CC_EVENT_LOG_FORMAT_TCG_2 : 0;
    cap->cc_type = (struct efi_cc_type){ EFI_CC_TYPE_INTEL_TDX, 0 };
    return EFI_SUCCESS;
}

EFI_API static efi_status fakecc_event_log(
    struct efi_cc_measurement_protocol *this,
    efi_cc_event_log_format format,
    efi_physical_address *location,
    efi_physical_address *last,
    bool *truncated
) {
    (void)this;
    out("K cc.event_log=%x\n", (uint64_t)format);
    if ((fakecc_flags & 4) != 0) {
        return EFI_DEVICE_ERROR;
    }
    *location = (uintptr_t)fakecc_log;
    *last = (uintptr_t)fakecc_log_last;
    *truncated = (fakecc_flags & 8) != 0;
    return EFI_SUCCESS;
}

EFI_API static efi_status fakecc_extend(
    struct efi_cc_measurement_protocol *this,
    uint64_t flags,
    efi_physical_address data,
    uint64_t len,
    struct efi_cc_event *event
) {
    (void)this;
    uint64_t hash = fnv1a((const uint8_t *)(uintptr_t)data, len);
    out(
        "K cc.extend=%u %x %x %x %u %e\n",
        (uint64_t)event->header.mr_index, (uint64_t)event->header.event_type, flags, hash, len,
        (const char *)event->event
    );
    if ((fakecc_flags & 2) != 0) {
        return EFI_DEVICE_ERROR;
    }
    efi_status status = (fakecc_flags & 8) != 0 ? EFI_VOLUME_FULL : EFI_SUCCESS;
    if (fakecc_log == NULL) {
        return status;
    }

    uint32_t mr_index = event->header.mr_index;
    uint32_t event_type = event->header.event_type;
    size_t size = event->size - offsetof(struct efi_cc_event, event);
    // The last page is left for the records' headers.
    uint8_t *final_top = (uint8_t *)fakecc_final + (FAKECC_LOG_PAGES - 1) * 4096;
    if (size > (size_t)(final_top - fakecc_final_end)) {
        return EFI_VOLUME_FULL;
    }
    if (status == EFI_SUCCESS) {
        fakecc_log_last = fakecc_log_end;
        fakecc_log_end = fakecc_write_record(
            fakecc_log_end, mr_index, event_type, event->event, size
        );
    }
    fakecc_final_end = fakecc_write_record(
        fakecc_final_end, mr_index, event_type, event->event, size
    );
    fakecc_final->number_of_events++;
    return status;
}

EFI_API static efi_status fakecc_map(
    struct efi_cc_measurement_protocol *this,
    efi_tcg_pcrindex pcr,
    efi_cc_mr_index *mr
) {
    (void)this;
    out("K cc.map=%u\n", (uint64_t)pcr);
    if ((fakecc_flags & 1) != 0 || pcr > 15) {
        return EFI_INVALID_PARAMETER;
    }
    if (pcr == 0) {
        *mr = 0;
    } else if (pcr == 1 || pcr == 7) {
        *mr = 1;
    } else {
        *mr = pcr <= 6 ? 2 : 3;
    }
    return EFI_SUCCESS;
}

static struct efi_cc_measurement_protocol fakecc = {
    fakecc_capability, fakecc_event_log, fakecc_extend, fakecc_map
};
static bool fakecc_pending;

// Installed by chain, as the TCG2 protocol is.
static void cmd_fakecc(char *arg) {
    fakecc_flags = (uint32_t)parse_hex(arg, NULL);
    fakecc_pending = true;
}

static void install_fakecc(void) {
    if ((fakecc_flags & FAKECC_KEEPS_LOG) != 0 && !fakecc_start_log()) {
        out("K error=no event log\n");
        return;
    }
    struct efi_guid g = EFI_CC_MEASUREMENT_PROTOCOL_GUID;
    efi_handle h = NULL;
    efi_status s = bs->install_protocol_interface(&h, &g, EFI_NATIVE_INTERFACE, &fakecc);
    out("K fakecc=%x\n", (uint64_t)s);
}

static bool nolow = false;
static struct { efi_physical_address base; size_t pages; } low_held[256];
static size_t low_held_count = 0;

// Take all free memory below 4GiB, so that LoadImage() has to go above it.
static void hold_low_memory(void) {
    static uint8_t map[0x20000];
    size_t size = sizeof(map), key, desc_size;
    uint32_t desc_ver;
    if (bs->get_memory_map(&size, (struct efi_memory_descriptor *)map, &key, &desc_size, &desc_ver)
     != EFI_SUCCESS) {
        return;
    }
    for (size_t off = 0; off + desc_size <= size && low_held_count < 256; off += desc_size) {
        struct efi_memory_descriptor *d = (struct efi_memory_descriptor *)(map + off);
        if (d->type != EFI_CONVENTIONAL_MEMORY || d->physical_start >= 0x100000000) {
            continue;
        }
        efi_physical_address base = d->physical_start;
        size_t pages = (size_t)d->number_of_pages;
        efi_status s = bs->allocate_pages(EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, pages, &base);
        if (s == EFI_SUCCESS) {
            low_held[low_held_count].base = base;
            low_held[low_held_count].pages = pages;
            low_held_count++;
        }
    }
}

// Give it back, with 'Z's where a pointer into the image cut to 32 bits leads.
static void release_low_memory(efi_handle image) {
    struct efi_guid lig = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    struct efi_loaded_image_protocol *li = NULL;
    bs->handle_protocol(image, &lig, (void **)&li);
    uint64_t cut = (uint32_t)(uintptr_t)li->image_base;
    out("K chain.image_base=%x\n", (uint64_t)(uintptr_t)li->image_base);
    for (size_t i = 0; i < low_held_count; i++) {
        uint64_t top = low_held[i].base + (uint64_t)low_held[i].pages * 4096;
        if (cut >= low_held[i].base && cut + li->image_size <= top) {
            bs->set_mem((void *)(uintptr_t)cut, (size_t)li->image_size, 'Z');
            out("K chain.cut_marked=1\n");
        }
        bs->free_pages(low_held[i].base, low_held[i].pages);
    }
}

static unsigned int fake_sb_case = 0xff;
static efi_get_variable real_get_variable;

static bool same_wide(const uint16_t *a, const uint16_t *b) {
    while (*a == *b && *a != 0) {
        a++;
        b++;
    }
    return *a == *b;
}

EFI_API static efi_status fake_sb_get_variable(
    uint16_t *name,
    struct efi_guid *guid,
    uint32_t *attributes,
    size_t *size,
    void *data
) {
    struct efi_guid global_variable = EFI_GLOBAL_VARIABLE;
    bool sb = name != NULL && same_wide(name, L"SecureBoot");
    bool sm = name != NULL && same_wide(name, L"SetupMode");
    bool am = fake_sb_case >= 23 && name != NULL && same_wide(name, L"AuditMode");
    bool dm = fake_sb_case >= 23 && name != NULL && same_wide(name, L"DeployedMode");
    if ((!sb && !sm && !am && !dm) || guid == NULL
     || memcmp(guid, &global_variable, sizeof(struct efi_guid)) != 0) {
        return real_get_variable(name, guid, attributes, size, data);
    }
    if (fake_sb_case >= 23) {
        if ((sm && fake_sb_case == 36) || (sb && fake_sb_case == 37)) {
            return EFI_DEVICE_ERROR;
        }
        if ((sm && fake_sb_case == 34) || (sb && fake_sb_case == 38)) {
            return EFI_NOT_FOUND;
        }
        if ((am && fake_sb_case == 27) || (dm && fake_sb_case == 33)) {
            return EFI_DEVICE_ERROR;
        }
        if (attributes != NULL) {
            uint32_t attrs = EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS;
            if (am && fake_sb_case == 26) {
                attrs = EFI_VARIABLE_BOOTSERVICE_ACCESS;
            } else if (sb && (fake_sb_case == 39 || fake_sb_case == 40)) {
                attrs = 0;
            }
            *attributes = attrs;
        }
        *size = 1;
        uint8_t value = 0;
        if (sb) {
            bool disabled = (fake_sb_case >= 29 && fake_sb_case <= 32) || fake_sb_case == 34
                         || fake_sb_case == 35 || fake_sb_case == 39;
            value = !disabled;
        } else if (sm) {
            if (fake_sb_case == 29 || fake_sb_case == 30 || fake_sb_case == 32
             || fake_sb_case == 37 || fake_sb_case == 38) {
                value = 1;
            }
        } else if (am) {
            if (fake_sb_case == 23 || fake_sb_case == 30 || fake_sb_case == 31
             || fake_sb_case == 32 || fake_sb_case == 34) {
                value = 1;
            } else if (fake_sb_case == 24) {
                value = 2;
            }
        } else if (dm) {
            if (fake_sb_case == 25) {
                value = 2;
            } else if (fake_sb_case == 28 || fake_sb_case == 29 || fake_sb_case == 30
                    || fake_sb_case == 35) {
                value = 1;
            }
        }
        if (data != NULL) {
            *(uint8_t *)data = value;
        }
        return EFI_SUCCESS;
    }
    if (fake_sb_case == 0 || (sb && fake_sb_case == 1)
     || (sm && (fake_sb_case == 2 || fake_sb_case == 18 || fake_sb_case == 22))) {
        return EFI_NOT_FOUND;
    }
    if ((sb && fake_sb_case == 3) || (sm && fake_sb_case == 4)) {
        return EFI_DEVICE_ERROR;
    }
    if (attributes != NULL) {
        uint32_t attrs = EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS;
        if ((sb && fake_sb_case == 15) || (sm && fake_sb_case == 17)) {
            attrs |= EFI_VARIABLE_NON_VOLATILE;
        } else if ((sm && fake_sb_case == 16) || (sb && fake_sb_case == 20)) {
            attrs = EFI_VARIABLE_BOOTSERVICE_ACCESS;
        } else if ((sb && fake_sb_case == 19) || (sm && fake_sb_case == 21)) {
            attrs = EFI_VARIABLE_RUNTIME_ACCESS;
        }
        *attributes = attrs;
    }
    if ((sb && fake_sb_case == 13) || (sm && fake_sb_case == 14)) {
        *size = 2;
        return EFI_BUFFER_TOO_SMALL;
    }
    if ((sb && fake_sb_case == 5) || (sm && fake_sb_case == 6)) {
        *size = sb ? 0 : 2;
        return EFI_SUCCESS;
    }
    *size = 1;
    uint8_t value = 0;
    if (sb && (fake_sb_case == 7 || fake_sb_case == 22)) {
        value = 2;
    } else if (sb && (fake_sb_case == 9 || fake_sb_case == 12 || fake_sb_case == 15
                   || fake_sb_case == 16 || fake_sb_case == 18)) {
        value = 1;
    } else if (sm && (fake_sb_case == 8 || fake_sb_case == 9 || fake_sb_case == 11
                   || fake_sb_case == 17)) {
        value = fake_sb_case == 8 ? 2 : 1;
    }
    if (data != NULL) {
        *(uint8_t *)data = value;
    }
    return EFI_SUCCESS;
}

static efi_free_pool real_image_free_pool;
static void *fake_full_pool;
static uint32_t fake_image_mode;
static efi_image_load real_fake_load_image;
static efi_image_start real_start_image;
static efi_image_unload real_unload_image;
static efi_handle_protocol real_image_handle_protocol;
static efi_handle fake_image_handle;
static struct efi_loaded_image_protocol *fake_loaded_image;
static struct efi_device_path_protocol *fake_image_path;
static efi_handle fake_image_device;
static efi_handle fake_alternate_device;
static uint32_t fake_locate_fail;
static efi_locate_protocol real_locate_protocol;

EFI_API static efi_status fake_image_free_pool(void *ptr) {
    if (fake_image_mode == 5 && ptr != NULL && ptr == fake_tpm_event) {
        fake_tpm_event = NULL;
        return EFI_INVALID_PARAMETER;
    }
    if (ptr != NULL && ptr == fake_full_pool) {
        out("K fakeimage.full_free=1\n");
    }
    return real_image_free_pool(ptr);
}

EFI_API static efi_status fake_locate_protocol(
    struct efi_guid *guid,
    void *registration,
    void **iface
) {
    struct efi_guid tcg2_guid = EFI_TCG2_PROTOCOL_GUID;
    if ((fake_locate_fail & 1) != 0
     && memcmp(guid, &tcg2_guid, sizeof(struct efi_guid)) == 0) {
        return EFI_DEVICE_ERROR;
    }
    return real_locate_protocol(guid, registration, iface);
}

EFI_API static efi_status fake_unload_image(efi_handle handle) {
    if (fake_image_mode == 6 && handle == fake_image_handle) {
        out("K fakeimage.unload=1\n");
    }
    if (handle == fake_image_handle && (fake_image_mode == 3 || fake_image_mode == 4)) {
        return EFI_ACCESS_DENIED;
    }
    return real_unload_image(handle);
}

EFI_API static efi_status fake_image_protocol(
    efi_handle handle,
    struct efi_guid *guid,
    void **iface
) {
    struct efi_guid image = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    if (fake_image_mode == 4 && handle == fake_image_handle
     && memcmp(guid, &image, sizeof(struct efi_guid)) == 0) {
        return EFI_DEVICE_ERROR;
    }
    return real_image_handle_protocol(handle, guid, iface);
}

EFI_API static efi_status fake_load_image(
    bool policy,
    efi_handle parent,
    struct efi_device_path_protocol *path,
    void *buffer,
    size_t size,
    efi_handle *handle
) {
    if (buffer != NULL && fake_image_mode != 5) {
        fake_full_pool = path;
    }
    efi_status status = real_fake_load_image(policy, parent, path, buffer, size, handle);
    if (fake_image_mode == 6) {
        if (status == EFI_SUCCESS && buffer != NULL) {
            fake_image_handle = *handle;
            out("K fakeimage.load=%x\n", fnv1a(buffer, size));
        }
        return status;
    }
    if (fake_image_mode == 5) {
        return status;
    }
    if (status == EFI_SUCCESS && buffer != NULL
     && (fake_image_mode == 3 || fake_image_mode == 4)) {
        fake_image_handle = *handle;
        return fake_image_mode == 3 ? EFI_SECURITY_VIOLATION : EFI_SUCCESS;
    }
    if (status == EFI_SUCCESS && buffer != NULL) {
        struct efi_guid guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
        status = bs->handle_protocol(*handle, &guid, (void **)&fake_loaded_image);
        if (status != EFI_SUCCESS || fake_loaded_image == NULL) {
            return status;
        }
        fake_image_handle = *handle;
        fake_image_path = fake_loaded_image->file_path;
        fake_image_device = fake_image_mode == 1 ? loaded->device_handle : fake_alternate_device;
        fake_loaded_image->device_handle = fake_image_mode == 1 ? NULL : fake_image_device;
        out(
            "K fakeimage.inject=%u %u\n",
            (uint64_t)fake_image_mode, (uint64_t)(fake_image_path != NULL)
        );
    }
    return status;
}

EFI_API static efi_status fake_start_image(efi_handle handle, size_t *size, uint16_t **data) {
    if (fake_image_mode == 6 && handle == fake_image_handle) {
        out("K fakeimage.start=1\n");
    } else if (fake_image_mode != 5 && handle == fake_image_handle) {
        out(
            "K fakeimage.device=%u\n",
            (uint64_t)(fake_loaded_image->device_handle == fake_image_device)
        );
        out("K fakeimage.path=%u\n", (uint64_t)(fake_loaded_image->file_path == fake_image_path));
    }
    return real_start_image(handle, size, data);
}

#if defined(__x86_64__)
static bool unmaps_free, maps_executable;
static void start_unmapping(efi_handle image);
static bool tells_tables;
static void start_telling_tables(void);
#endif

static bool orphan_image;

static void cmd_chain(char *arg) {
    char *opts = arg;
    while (*opts != 0 && *opts != '@') {
        opts++;
    }
    bool have_opts = *opts == '@';
    if (have_opts) {
        *opts++ = 0;
    }
    struct efi_device_path_protocol *dp = file_devpath(arg);
    efi_handle h = NULL;
    if (nolow) {
        hold_low_memory();
    }
    efi_status s = bs->load_image(false, self, dp, NULL, 0, &h);
    out("K chain.load=%x\n", (uint64_t)s);
    if (s != EFI_SUCCESS) {
        return;
    }
    if (nolow) {
        release_low_memory(h);
    }
    if (orphan_image) {
        struct efi_guid guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
        struct efi_loaded_image_protocol *child = NULL;
        if (bs->handle_protocol(h, &guid, (void **)&child) != EFI_SUCCESS || child == NULL) {
            return;
        }
        child->device_handle = self;
        child->parent_handle = NULL;
    }
    if (fake_image_mode == 2) {
        struct efi_guid fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
        struct efi_guid dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
        void *fs = NULL;
        void *device_path = NULL;
        efi_status fs_status = bs->handle_protocol(loaded->device_handle, &fs_guid, &fs);
        efi_status dp_status = bs->handle_protocol(loaded->device_handle, &dp_guid, &device_path);
        if (fs_status == EFI_SUCCESS && dp_status == EFI_SUCCESS) {
            fs_status = bs->install_protocol_interface(
                &fake_alternate_device, &fs_guid, EFI_NATIVE_INTERFACE, fs
            );
            if (fs_status == EFI_SUCCESS) {
                dp_status = bs->install_protocol_interface(
                    &fake_alternate_device, &dp_guid, EFI_NATIVE_INTERFACE, device_path
                );
            }
        }
        bool ready = fs_status == EFI_SUCCESS && dp_status == EFI_SUCCESS
                  && fake_alternate_device != NULL;
        out("K fakeimage.fixture=%u\n", (uint64_t)ready);
    }
    if (fake_image_mode != 0) {
        real_unload_image = bs->unload_image;
        real_image_handle_protocol = bs->handle_protocol;
        bs->unload_image = fake_unload_image;
        bs->handle_protocol = fake_image_protocol;
        real_fake_load_image = bs->load_image;
        real_start_image = bs->start_image;
        real_image_free_pool = bs->free_pool;
        bs->free_pool = fake_image_free_pool;
        bs->load_image = fake_load_image;
        bs->start_image = fake_start_image;
        bs->hdr.crc32 = 0;
        uint32_t crc = 0;
        bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
        bs->hdr.crc32 = crc;
    }
    if (fake_locate_fail != 0) {
        real_locate_protocol = bs->locate_protocol;
        bs->locate_protocol = fake_locate_protocol;
        bs->hdr.crc32 = 0;
        uint32_t crc = 0;
        bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
        bs->hdr.crc32 = crc;
    }
    if (fake_sb_case != 0xff) {
        real_get_variable = rt->get_variable;
        rt->get_variable = fake_sb_get_variable;
        rt->hdr.crc32 = 0;
        uint32_t crc = 0;
        bs->calculate_crc32(rt, rt->hdr.header_size, &crc);
        rt->hdr.crc32 = crc;
    }
    if (faketcg2_pending) {
        install_faketcg2();
    }
    if (fakecc_pending) {
        install_fakecc();
    }
#if defined(__x86_64__)
    if (unmaps_free) {
        start_unmapping(h);
    }
    if (tells_tables) {
        start_telling_tables();
    }
#endif
    if (have_opts) {
        struct efi_guid lig = EFI_LOADED_IMAGE_PROTOCOL_GUID;
        struct efi_loaded_image_protocol *li = NULL;
        bs->handle_protocol(h, &lig, (void **)&li);
        size_t n = slen(opts);
        uint16_t *w = alloc((n + 1) * 2);
        for (size_t i = 0; i < n; i++) {
            w[i] = opts[i] == '_' ? ' ' : (uint8_t)opts[i];
        }
        w[n] = 0;
        li->load_options = w;
        li->load_options_size = (n + 1) * 2;
    }
    size_t exit_size = 0;
    uint16_t *exit_data = NULL;
    out("B CHAIN-RETURN-PENDING\n");
    s = bs->start_image(h, &exit_size, &exit_data);
    out("\nK chain.status=%x\n", (uint64_t)s);
    out("K chain.exit_data_size=%u\n", (uint64_t)exit_size);
    out("K chain.exit_data=%w\n", exit_size > 0 ? exit_data : (uint16_t *)L"");
}

static efi_status cmd_exit(char *arg) {
    const char *e;
    efi_status status = parse_status(arg, &e);
    if (*e == '@') {
        e++;
        size_t n = slen(e);
        uint16_t *data;
        bs->allocate_pool(EFI_BOOT_SERVICES_DATA, (n + 1) * 2, (void **)&data);
        for (size_t i = 0; i < n; i++) {
            data[i] = e[i] == '_' ? ' ' : (uint8_t)e[i];
        }
        data[n] = 0;
        out("E DONE\n");
        bs->exit(self, status, (n + 1) * 2, data);
    }
    out("E DONE\n");
    return status;
}

// A file from the root of this image's volume, in pool memory of the given
// type; NULL if it cannot be read.
static void *read_file(const uint16_t *name, uint32_t type, size_t *size) {
    struct efi_guid sfsg = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    struct efi_simple_file_system_protocol *sfs = NULL;
    struct efi_file_protocol *root = NULL, *f = NULL;
    if (loaded->device_handle == NULL
     || bs->handle_protocol(loaded->device_handle, &sfsg, (void **)&sfs) != EFI_SUCCESS
     || sfs->open_volume(sfs, &root) != EFI_SUCCESS) {
        return NULL;
    }
    if (root->open(root, &f, (uint16_t *)name, EFI_FILE_MODE_READ, 0) != EFI_SUCCESS) {
        root->close(root);
        return NULL;
    }
    void *buf = NULL;
    // All ones seeks to the end (UEFI 2.11 section 13.5.11).
    uint64_t end = 0;
    if (f->set_position(f, UINT64_MAX) == EFI_SUCCESS && f->get_position(f, &end) == EFI_SUCCESS
     && f->set_position(f, 0) == EFI_SUCCESS
     && bs->allocate_pool(type, (size_t)end, &buf) == EFI_SUCCESS) {
        *size = (size_t)end;
        if (f->read(f, size, buf) != EFI_SUCCESS) {
            bs->free_pool(buf);
            buf = NULL;
        }
    }
    f->close(f);
    root->close(root);
    return buf;
}

// pointers:N reports, for N seconds, each state the simple pointers give.
static void cmd_pointers(char *arg) {
    uint64_t seconds = parse_hex(arg, NULL);
    struct efi_guid g = EFI_SIMPLE_POINTER_PROTOCOL_GUID;
    size_t count = 0;
    efi_handle *handles = NULL;
    if (bs->locate_handle_buffer(EFI_BY_PROTOCOL, &g, NULL, &count, &handles) != EFI_SUCCESS) {
        count = 0;
    }
    out("K pointers.count=%u\n", (uint64_t)count);
    struct efi_simple_pointer_protocol *p[8];
    size_t n = 0;
    for (size_t i = 0; i < count && n < 8; i++) {
        if (bs->handle_protocol(handles[i], &g, (void **)&p[n]) == EFI_SUCCESS) {
            out("K pointers.%u.resolution=%u %u %u\n", (uint64_t)n, p[n]->mode->resolution_x,
                p[n]->mode->resolution_y, p[n]->mode->resolution_z);
            p[n]->reset(p[n], false);
            n++;
        }
    }
    out("B POINTERS-READY\n");
    for (uint64_t ms = 0; ms < seconds * 1000; ms += 10) {
        for (size_t i = 0; i < n; i++) {
            struct efi_simple_pointer_state state;
            if (p[i]->get_state(p[i], &state) == EFI_SUCCESS) {
                out(
                    "K pointer.%u=%x %x %x %u %u\n",
                    (uint64_t)i,
                    (uint64_t)(int64_t)state.relative_movement_x,
                    (uint64_t)(int64_t)state.relative_movement_y,
                    (uint64_t)(int64_t)state.relative_movement_z,
                    (uint64_t)state.left_button,
                    (uint64_t)state.right_button
                );
            }
        }
        bs->stall(10000);
    }
}

// uninstall:GUID takes the protocol off every handle it is on.
static void cmd_uninstall(char *arg) {
    struct efi_guid g;
    if (!parse_guid(arg, &g)) {
        out("K error=bad guid %e\n", arg);
        return;
    }
    size_t count = 0;
    efi_handle *handles = NULL;
    if (bs->locate_handle_buffer(EFI_BY_PROTOCOL, &g, NULL, &count, &handles) != EFI_SUCCESS) {
        out("K uninstall.count=0\n");
        return;
    }
    for (size_t i = 0; i < count; i++) {
        void *iface = NULL;
        bs->handle_protocol(handles[i], &g, &iface);
        efi_status s = bs->uninstall_protocol_interface(handles[i], &g, iface);
        out("K uninstall.%u=%x\n", (uint64_t)i, (uint64_t)s);
    }
    out("K uninstall.count=%u\n", (uint64_t)count);
    bs->free_pool(handles);
}

// dtb:NAME installs the device tree in that file, at the root of this image's
// volume, as the firmware's device tree configuration table.
static void cmd_dtb(char *arg) {
    uint16_t name[256];
    to_utf16(name, arg, 256);
    size_t size = 0;
    void *blob = read_file(name, EFI_ACPI_RECLAIM_MEMORY, &size);
    if (blob == NULL) {
        out("K dtb=unreadable\n");
        return;
    }
    struct efi_guid g = { 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } };
    out("K dtb=%x\n", (uint64_t)bs->install_configuration_table(&g, blob));
}

// A disk whose Block I/O claims a transfer length granularity of 512 blocks
// yet fails reads over a limit with EFI_OUT_OF_RESOURCES, as some firmware
// does. It reports each read it fails.
static uint8_t *fakedisk_data;
static uint64_t fakedisk_limit;
static struct efi_block_io_media fakedisk_media;

static efi_status EFI_API fakedisk_reset(struct efi_block_io_protocol *this, bool extended) {
    (void)this;
    (void)extended;
    return EFI_SUCCESS;
}

static efi_status EFI_API fakedisk_read(
    struct efi_block_io_protocol *this, uint32_t media_id, efi_lba lba, size_t size, void *buf
) {
    (void)this;
    if (media_id != fakedisk_media.media_id) {
        return EFI_MEDIA_CHANGED;
    }
    if (size % fakedisk_media.block_size != 0) {
        return EFI_BAD_BUFFER_SIZE;
    }
    if (buf == NULL || ((uintptr_t)buf & (fakedisk_media.io_align - 1)) != 0
     || lba > fakedisk_media.last_block
     || size / fakedisk_media.block_size > fakedisk_media.last_block + 1 - lba) {
        return EFI_INVALID_PARAMETER;
    }
    if (size > fakedisk_limit) {
        out("K fakedisk.refused=%x\n", (uint64_t)size);
        return EFI_OUT_OF_RESOURCES;
    }
    memcpy(buf, fakedisk_data + lba * fakedisk_media.block_size, size);
    return EFI_SUCCESS;
}

static efi_status EFI_API fakedisk_write(
    struct efi_block_io_protocol *this, uint32_t media_id, efi_lba lba, size_t size, void *buf
) {
    (void)this;
    (void)media_id;
    (void)lba;
    (void)size;
    (void)buf;
    return EFI_WRITE_PROTECTED;
}

static efi_status EFI_API fakedisk_flush(struct efi_block_io_protocol *this) {
    (void)this;
    return EFI_SUCCESS;
}

static struct efi_block_io_protocol fakedisk = {
    EFI_BLOCK_IO_PROTOCOL_REVISION3, &fakedisk_media, fakedisk_reset, fakedisk_read,
    fakedisk_write, fakedisk_flush
};

// fakedisk:LIMIT:NAME installs it over the image in file NAME, at the root of
// this image's volume, failing reads over LIMIT bytes.
static void cmd_fakedisk(char *arg) {
    const char *end;
    fakedisk_limit = parse_hex(arg, &end);
    uint16_t name[256];
    to_utf16(name, *end == ':' ? end + 1 : "", 256);
    size_t size = 0;
    fakedisk_data = read_file(name, EFI_LOADER_DATA, &size);
    if (fakedisk_data == NULL || size < 512) {
        out("K fakedisk=unreadable\n");
        return;
    }
    fakedisk_media.media_present = true;
    fakedisk_media.read_only = true;
    fakedisk_media.block_size = 512;
    fakedisk_media.io_align = 4;
    fakedisk_media.last_block = size / 512 - 1;
    fakedisk_media.logical_blocks_per_physical_block = 1;
    fakedisk_media.optimal_transfer_length_granularity = 512;
    struct efi_guid g = EFI_BLOCK_IO_PROTOCOL_GUID;
    efi_handle h = NULL;
    efi_status s = bs->install_protocol_interface(&h, &g, EFI_NATIVE_INTERFACE, &fakedisk);
    out("K fakedisk=%x\n", (uint64_t)s);
}

#if defined(__x86_64__) || defined(__i386__)
static const uint8_t *acpi_table(const char *sig) {
    struct efi_guid acpi20 = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } };
    const uint8_t *rsdp = NULL;
    for (size_t i = 0; i < st->number_of_table_entries; i++) {
        if (memcmp(&st->configuration_table[i].vendor_guid, &acpi20, sizeof(acpi20)) == 0) {
            rsdp = st->configuration_table[i].vendor_table;
        }
    }
    if (rsdp == NULL) {
        return NULL;
    }
    uint64_t xsdt;
    memcpy(&xsdt, rsdp + 24, 8);
    uint32_t len;
    memcpy(&len, (const uint8_t *)(uintptr_t)xsdt + 4, 4);
    for (uint32_t off = 36; off + 8 <= len; off += 8) {
        uint64_t p;
        memcpy(&p, (const uint8_t *)(uintptr_t)xsdt + off, 8);
        if (memcmp((const void *)(uintptr_t)p, sig, 4) == 0) {
            return (const uint8_t *)(uintptr_t)p;
        }
    }
    return NULL;
}

static uint32_t vtd_command(volatile uint8_t *regs, uint32_t bit) {
    // Intel VT-d 5.20 section 11.4.4.1: the one-shot bits of the status are
    // not written back, and the command is done when its status bit says so.
    uint32_t status = *(volatile uint32_t *)(regs + 0x1c) & 0x96ffffff;
    *(volatile uint32_t *)(regs + 0x18) = status | bit;
    while ((*(volatile uint32_t *)(regs + 0x1c) & bit) == 0) {
    }
    return *(volatile uint32_t *)(regs + 0x1c);
}

// DMA remapping on in each VT-d unit, every device passed through, as
// firmware with DMA protection leaves it: every bus's root entry names one
// context table, whose every entry is a pass-through one (Intel VT-d 5.20
// sections 9.1 and 9.3). Queued invalidation goes on too where the unit has
// it, on a queue of 256 empty entries (Intel VT-d 5.20 section 6.5.2).
// Interrupt remapping does not: with it on, QEMU's firmware stops getting its
// interrupts.
static void cmd_vtdon(void) {
    const uint8_t *dmar = acpi_table("DMAR");
    efi_physical_address tables = 0xffffffff;
    if (dmar == NULL || bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, EFI_RESERVED_MEMORY_TYPE, 3, &tables) != EFI_SUCCESS) {
        out("K vtd=unavailable\n");
        return;
    }
    memset((void *)(uintptr_t)tables, 0, 3 * 4096);
    volatile uint64_t *root = (volatile uint64_t *)(uintptr_t)tables, *ctx = root + 512;
    uint32_t len;
    memcpy(&len, dmar + 4, 4);
    for (uint32_t off = 48; off + 16 <= len;) {
        uint16_t type, size;
        uint64_t base;
        memcpy(&type, dmar + off, 2);
        memcpy(&size, dmar + off + 2, 2);
        memcpy(&base, dmar + off + 8, 8);
        if (size < 4) {
            break;
        }
        off += size;
        if (type != 0) {
            continue;
        }
        volatile uint8_t *regs = (volatile uint8_t *)(uintptr_t)base;
        uint64_t cap = *(volatile uint64_t *)(regs + 0x08), ecap = *(volatile uint64_t *)(regs + 0x10);
        // The largest address width the unit supports, as pass-through wants.
        uint64_t aw = (cap >> 11) & 1 ? 3 : (cap >> 10) & 1 ? 2 : 1;
        for (int i = 0; i < 256; i++) {
            root[2 * i] = (tables + 4096) | 1;
            root[2 * i + 1] = 0;
            ctx[2 * i] = (2 << 2) | 1;
            ctx[2 * i + 1] = aw | (1 << 8);
        }
        *(volatile uint64_t *)(regs + 0x20) = tables;
        vtd_command(regs, 1u << 30);
        // Global context-cache and IOTLB invalidation.
        *(volatile uint64_t *)(regs + 0x28) = (1ull << 63) | (1ull << 61);
        while (*(volatile uint64_t *)(regs + 0x28) >> 63) {
        }
        volatile uint64_t *iotlb = (volatile uint64_t *)(regs + ((ecap >> 8) & 0x3ff) * 16 + 8);
        *iotlb = (1ull << 63) | (1ull << 60);
        while (*iotlb >> 63) {
        }
        uint32_t status = vtd_command(regs, 1u << 31);
        if (ecap & (1 << 1)) {
            *(volatile uint64_t *)(regs + 0x88) = 0;
            *(volatile uint64_t *)(regs + 0x90) = tables + 2 * 4096;
            status = vtd_command(regs, 1u << 26);
        }
        out("K vtd=%x\n", (uint64_t)status);
    }
}

// AMD-Vi on in each IOMMU, with its command buffer and event log, every
// device passed through by a device table of no valid entries (AMD IOMMU
// 3.11 sections 2.2.2 and 3.4).
static void cmd_amdvion(void) {
    const uint8_t *ivrs = acpi_table("IVRS");
    // The device table for all 65536 device IDs, then the buffer and the log.
    efi_physical_address tables = 0xffffffff;
    if (ivrs == NULL || bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, EFI_RESERVED_MEMORY_TYPE, 514, &tables) != EFI_SUCCESS) {
        out("K amdvi=unavailable\n");
        return;
    }
    memset((void *)(uintptr_t)tables, 0, 514 * 4096);
    uint32_t len;
    memcpy(&len, ivrs + 4, 4);
    for (uint32_t off = 48; off + 16 <= len;) {
        uint8_t type = ivrs[off];
        uint16_t size;
        uint64_t base;
        memcpy(&size, ivrs + off + 2, 2);
        memcpy(&base, ivrs + off + 8, 8);
        if (size < 4) {
            break;
        }
        off += size;
        if (type != 0x10 && type != 0x11 && type != 0x40) {
            continue;
        }
        volatile uint8_t *regs = (volatile uint8_t *)(uintptr_t)base;
        *(volatile uint64_t *)(regs + 0x00) = tables | 0x1ff;
        // 256 entries each, the least there is.
        *(volatile uint64_t *)(regs + 0x08) = (tables + 512 * 4096) | (8ull << 56);
        *(volatile uint64_t *)(regs + 0x10) = (tables + 513 * 4096) | (8ull << 56);
        // IommuEn, EventLogEn, CmdBufEn.
        *(volatile uint64_t *)(regs + 0x18) |= (1 << 0) | (1 << 2) | (1 << 12);
        out("K amdvi=%x %x\n", *(volatile uint64_t *)(regs + 0x18), *(volatile uint64_t *)(regs + 0x2020));
    }
}

static void cmd_msr(char *arg) {
    uint32_t msr = (uint32_t)parse_hex(arg, NULL);
    uint32_t lo, hi;
    asm volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    out("K msr.%x=%x\n", (uint64_t)msr, ((uint64_t)hi << 32) | lo);
}

// An MSR's value (hex) set: wrmsr:MSR:VALUE.
static void cmd_wrmsr(char *arg) {
    const char *end;
    uint32_t msr = (uint32_t)parse_hex(arg, &end);
    uint64_t value = parse_hex(end + 1, NULL);
    asm volatile (
        "wrmsr"
        :
        : [msr] "c"(msr), [low] "a"((uint32_t)value), [high] "d"((uint32_t)(value >> 32))
        : "memory"
    );
}

static void acpi_checksum(uint8_t *table) {
    uint32_t len;
    memcpy(&len, table + 4, 4);
    uint8_t sum = 0;
    table[9] = 0;
    for (uint32_t i = 0; i < len; i++) {
        sum += table[i];
    }
    table[9] = (uint8_t)-sum;
}

// The MPS INTI flags (hex) of every local APIC and local x2APIC NMI structure
// of the MADT set to these: madtnmi:FLAGS. ACPI 6.6 sections 5.2.12.7 and
// 5.2.12.13.
static void cmd_madtnmi(char *arg) {
    uint16_t flags = (uint16_t)parse_hex(arg, NULL);
    uint8_t *madt = (uint8_t *)acpi_table("APIC");
    if (madt == NULL) {
        out("K madtnmi=unavailable\n");
        return;
    }
    uint32_t len;
    memcpy(&len, madt + 4, 4);
    uint64_t count = 0;
    for (uint32_t off = 44; off + 2 <= len && madt[off + 1] >= 2; off += madt[off + 1]) {
        if (madt[off] == 4 && madt[off + 1] >= 6) {
            memcpy(madt + off + 3, &flags, 2);
            count++;
        } else if (madt[off] == 0xa && madt[off + 1] >= 12) {
            memcpy(madt + off + 2, &flags, 2);
            count++;
        }
    }
    acpi_checksum(madt);
    out("K madtnmi=%u\n", count);
}

// The first remapping unit of the DMAR, or of the IVRS, moved to memory that
// reads as a unit left on which never acts on being told to stop: VT-d with
// translation, interrupt remapping and queued invalidation on, its queue a
// page of its own (Intel VT-d 5.20 sections 11.4.4.2 and 11.4.7), or AMD-Vi
// with its command buffer and event log running (AMD IOMMU 3.11 sections
// 3.4.1 and 3.4.16): fakeiommu:vtd or fakeiommu:amdvi.
static void cmd_fakeiommu(char *arg) {
    bool vtd = sprefix(arg, "vtd");
    uint8_t *table = (uint8_t *)acpi_table(vtd ? "DMAR" : "IVRS");
    efi_physical_address regs = 0xffffffff;
    efi_status status = EFI_NOT_FOUND;
    if (table != NULL) {
        status = bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, EFI_RESERVED_MEMORY_TYPE, 4, &regs);
    }
    if (status != EFI_SUCCESS) {
        out("K fakeiommu=unavailable\n");
        return;
    }
    uint8_t *r = (uint8_t *)(uintptr_t)regs;
    memset(r, 0, 4 * 4096);
    if (vtd) {
        uint32_t gsts = (uint32_t)1 << 31 | (uint32_t)1 << 26 | (uint32_t)1 << 25;
        uint64_t iqa = regs + 3 * 4096;
        memcpy(r + 0x1c, &gsts, 4);
        memcpy(r + 0x90, &iqa, 8);
    } else {
        uint64_t control = (1 << 0) | (1 << 2) | (1 << 12);
        uint64_t unit_status = (1 << 3) | (1 << 4);
        memcpy(r + 0x18, &control, 8);
        memcpy(r + 0x2020, &unit_status, 8);
    }
    // The base address field of the unit's structure, the first of the table.
    memcpy(table + 48 + 8, &regs, 8);
    acpi_checksum(table);
    out("K fakeiommu=%x\n", (uint64_t)regs);
}

// iommuat:ADDRESS moves the DMAR's first remapping unit to an address (hex).
static void cmd_iommuat(const char *arg) {
    uint64_t base = parse_hex(arg, NULL);
    uint8_t *table = (uint8_t *)acpi_table("DMAR");
    if (table != NULL) {
        memcpy(table + 48 + 8, &base, 8);
        acpi_checksum(table);
    }
    out("K iommuat=%x\n", (uint64_t)(table != NULL ? EFI_SUCCESS : EFI_NOT_FOUND));
}

// The first remapping unit of the DMAR, or of the IVRS, moved to the
// configuration space of the last bus the MCFG covers, its base that of bus 0
// (PCI Firmware 3.3 section 4.1.2): with nothing on that bus, every read there
// gives all ones. deadiommu:vtd or deadiommu:amdvi.
static void cmd_deadiommu(char *arg) {
    uint8_t *table = (uint8_t *)acpi_table(sprefix(arg, "vtd") ? "DMAR" : "IVRS");
    const uint8_t *mcfg = acpi_table("MCFG");
    if (table == NULL || mcfg == NULL) {
        out("K deadiommu=unavailable\n");
        return;
    }
    uint64_t base;
    memcpy(&base, mcfg + 44, 8);
    base += (uint64_t)mcfg[55] << 20;
    memcpy(table + 48 + 8, &base, 8);
    acpi_checksum(table);
    out("K deadiommu=%x\n", base);
}
#endif

#if !defined(__x86_64__) && !defined(__i386__)
// SetVirtualAddressMap() replaced by code that returns EFI_UNSUPPORTED, in
// runtime services memory so that it outlives boot services.
static void cmd_svamfail(void) {
#if defined(__aarch64__)
    static const uint32_t code[] = { 0xd2800060, 0xf2f00000, 0xd65f03c0 };
#elif defined(__riscv)
    static const uint32_t code[] = { 0xfff00513, 0x03f51513, 0x00350513, 0x00008067 };
#elif defined(__loongarch64)
    static const uint32_t code[] = { 0x03200004, 0x03800c84, 0x4c000020 };
#endif
    efi_physical_address page = 0;
    efi_status s = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_RUNTIME_SERVICES_CODE, 1, &page);
    if (s != EFI_SUCCESS) {
        out("K svamfail=%x\n", (uint64_t)s);
        return;
    }
    uint32_t *dst = (uint32_t *)(uintptr_t)page;
    for (size_t i = 0; i < sizeof(code) / sizeof(code[0]); i++) {
        dst[i] = code[i];
    }
#if defined(__aarch64__)
    asm volatile ("dc cvau, %0\n\tdsb ish\n\tic ivau, %0\n\tdsb ish\n\tisb" :: "r"(dst) : "memory");
#elif defined(__riscv)
    asm volatile ("fence.i" ::: "memory");
#elif defined(__loongarch64)
    asm volatile ("ibar 0" ::: "memory");
#endif
    rt->set_virtual_address_map = (efi_set_virtual_address_map)(uintptr_t)dst;
    rt->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(rt, rt->hdr.header_size, &crc);
    rt->hdr.crc32 = crc;
    out("K svamfail=0\n");
}
#endif

static efi_status EFI_API failing_watchdog(size_t timeout, uint64_t code, size_t size,
                                           uint16_t *data) {
    (void)timeout;
    (void)code;
    (void)size;
    (void)data;
    return EFI_DEVICE_ERROR;
}

// SetWatchdogTimer() replaced by one that always fails; the probe stays
// loaded while the image it chains to runs.
static void cmd_wdfail(void) {
    bs->set_watchdog_timer = failing_watchdog;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K wdfail=0\n");
}

static efi_set_timer real_set_timer;

// Refuse just the menu's 937 ms wait, leaving firmware timers alone.
EFI_API static efi_status failing_input_timer(efi_event event, uint32_t type, uint64_t ticks) {
    if (type == EFI_TIMER_RELATIVE && ticks == 9370000) {
        out("K settimerfail=1\n");
        return EFI_DEVICE_ERROR;
    }
    return real_set_timer(event, type, ticks);
}

#if defined(__x86_64__)
static void update_checksum(void) {
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
}

static size_t paging_levels(void) {
    uint64_t cr4;
    asm volatile ("movq %%cr4, %[cr4]" : [cr4] "=r"(cr4) :: "memory");
    return (cr4 & (1 << 12)) != 0 ? 5 : 4;
}

#define FBMAP_SIZE ((uint64_t)8 << 20)
#define PTE_ACCESSED_DIRTY ((uint64_t)3 << 5)

// Reports what maps [start, end), as "K MAP.TAG=LEVEL ADDRESS ENTRY COUNT" for
// COUNT pages in a row whose entries differ in the address alone. Entries of 0
// are left out.
static void put_entries(
    const char *map,
    const char *tag,
    uintptr_t table,
    uint64_t level,
    uint64_t table_address,
    uint64_t start,
    uint64_t end
) {
    // This leaves out the marks of private and shared memory, which are above
    // all of the memory here.
    const uint64_t *entries = (const uint64_t *)(table & 0xfffffff000);
    uint64_t step = (uint64_t)1 << (12 + 9 * (level - 1));

    for (size_t i = 0; i < 512; i++) {
        uint64_t address = table_address + i * step;
        if (address + step <= start || address >= end) {
            continue;
        }

        uint64_t entry = entries[i] & ~PTE_ACCESSED_DIRTY;
        if (entry == 0) {
            continue;
        }
        bool is_leaf = level == 1 || (level <= 3 && (entry & (1 << 7)) != 0);
        uint64_t count = 1;
        while (is_leaf && i + 1 < 512 && address + count * step < end
            && (entries[i + 1] & ~PTE_ACCESSED_DIRTY) == entry + count * step) {
            count++;
            i++;
        }
        out("K %s.%s=%u %x %x %u\n", map, tag, level, address, entry, count);

        if ((entry & (1 << 0)) != 0 && !is_leaf) {
            put_entries(map, tag, entry, level - 1, address, start, end);
        }
    }
}

static void put_fbmap(const char *tag) {
    struct efi_guid guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    struct efi_graphics_output_protocol *gop = NULL;
    if (bs->locate_protocol(&guid, NULL, (void **)&gop) != EFI_SUCCESS) {
        out("K error=no framebuffer\n");
        return;
    }

    uint64_t base = gop->mode->frame_buffer_base;
    uint64_t rows = gop->mode->info->vertical_resolution;
    out("K fbmap.%s.fb=%x %x\n", tag, base, rows * gop->mode->info->pixels_per_scan_line * 4);

    uint32_t low, high;
    asm volatile ("rdmsr" : [low] "=a"(low), [high] "=d"(high) : [msr] "c"(0x277) : "memory");
    out("K fbmap.%s.pat=%x\n", tag, (uint64_t)high << 32 | low);

    uint64_t cr3;
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(cr3) :: "memory");
    out("K fbmap.%s.cr3=%x\n", tag, cr3);
    put_entries("fbmap", tag, cr3, paging_levels(), 0, base, base + FBMAP_SIZE);
}

static void (*tell_in_menu)(const char *tag);

// A menu with a timeout of 0.937 waits that long, which tells its timer from
// the firmware's.
EFI_API static efi_status telling_input_timer(efi_event event, uint32_t type, uint64_t ticks) {
    static bool done = false;
    if (type == EFI_TIMER_RELATIVE && ticks == 9370000 && !done) {
        done = true;
        tell_in_menu("menu");
    }
    return real_set_timer(event, type, ticks);
}

// fbmap:TAG reports how the framebuffer is mapped, and fbmap:menu how it is in
// the menu of the Limine started next.
static void cmd_fbmap(const char *arg) {
    if (!sprefix(arg, "menu")) {
        put_fbmap(arg);
        return;
    }

    tell_in_menu = put_fbmap;
    real_set_timer = bs->set_timer;
    bs->set_timer = telling_input_timer;
    update_checksum();
}

void efiprobe_enable_la57(uintptr_t top_level, uint64_t code_segment);

// la57 turns 5-level paging on, which the firmware does not, by a new
// top-level table that leads to the firmware's.
static void cmd_la57(void) {
    efi_physical_address page = UINT32_MAX;
    efi_status status = bs->allocate_pages(
        EFI_ALLOCATE_MAX_ADDRESS, EFI_BOOT_SERVICES_DATA, 1, &page
    );
    if (status != EFI_SUCCESS) {
        out("K error=no memory for a page table\n");
        return;
    }

    uint64_t cr3;
    uint16_t cs;
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(cr3) :: "memory");
    asm volatile ("movw %%cs, %[cs]" : [cs] "=r"(cs) :: "memory");
    uint64_t *table = (uint64_t *)page;
    memset(table, 0, 0x1000);
    // The entry takes the marks of the firmware's first one.
    uintptr_t firmware_table = cr3 & 0xfffffff000;
    table[0] = (*(const uint64_t *)firmware_table & ~(uint64_t)0xfffffff000) | firmware_table;

    asm volatile ("cli" ::: "memory");
    efiprobe_enable_la57(page, cs);
    asm volatile ("sti" ::: "memory");

    out("K la57=%u\n", (uint64_t)(paging_levels() == 5));
}

#define VECTOR_DB 1
#define VECTOR_VC 29
#define VECTOR_VE 20
#define OPCODE_CPUID 0xa20f
#define OPCODE_RDMSR 0x320f
#define RFLAGS_TF ((uintptr_t)1 << 8)

struct idtr {
    uint16_t limit;
    uintptr_t base;
} __attribute__((packed));

struct idt_gate {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
};

// What efiprobe_entry.S leaves on the stack.
struct saved_registers {
    uint64_t r11, r10, r9, r8, rdi, rsi, rbx, rdx, rcx, rax;
};

// An answer to cpuid in the host's place
struct host_leaf {
    uint32_t leaf, eax, ebx, edx;
};

static struct host_leaf host_leaves[8];
static size_t host_leaf_count = 0;
static bool host_was_asked;
// What rdmsr gives for host_msr in the host's place
static bool host_answers_msr;
static uint32_t host_msr;
static uint64_t host_value;
// The firmware's own handlers, once they are replaced
__attribute__((visibility("hidden"))) uintptr_t efiprobe_firmware_db;
__attribute__((visibility("hidden"))) uintptr_t efiprobe_firmware_vc;
__attribute__((visibility("hidden"))) uintptr_t efiprobe_firmware_ve;
__attribute__((visibility("hidden"))) void efiprobe_db_entry(void);
__attribute__((visibility("hidden"))) void efiprobe_vc_entry(void);
__attribute__((visibility("hidden"))) void efiprobe_ve_entry(void);
bool efiprobe_answer_db(struct saved_registers *registers, uintptr_t *rip);
bool efiprobe_answer_vc(struct saved_registers *registers, uintptr_t *rip);
bool efiprobe_answer_ve(struct saved_registers *registers, uintptr_t *rip);
static uint8_t skip_8259_write(const struct saved_registers *registers, uintptr_t *rip);
static void tell_of_port(uint8_t port);
static bool step_to_ghcb(const struct saved_registers *registers, uintptr_t *rip);
static bool lend_ghcb(uintptr_t *rip);

// Answers the instruction that raised an exception in the host's place, or
// returns false.
bool efiprobe_answer_vc(struct saved_registers *registers, uintptr_t *rip) {
    if (step_to_ghcb(registers, rip) || lend_ghcb(rip)) {
        return true;
    }
    uint8_t port = skip_8259_write(registers, rip);
    if (port != 0) {
        tell_of_port(port);
        return true;
    }

    const uint8_t *code = (const uint8_t *)*rip;
    int opcode = code[0] | code[1] << 8;
    size_t leaf = 0;
    while (leaf < host_leaf_count && host_leaves[leaf].leaf != (uint32_t)registers->rax) {
        leaf++;
    }

    if (opcode == OPCODE_CPUID && leaf < host_leaf_count) {
        registers->rax = host_leaves[leaf].eax;
        registers->rbx = host_leaves[leaf].ebx;
        registers->rcx = 0;
        registers->rdx = host_leaves[leaf].edx;
        host_was_asked = host_was_asked || leaf == host_leaf_count - 1;
    } else if (opcode == OPCODE_RDMSR && host_answers_msr
            && (uint32_t)registers->rcx == host_msr) {
        registers->rax = (uint32_t)host_value;
        registers->rdx = host_value >> 32;
    } else {
        return false;
    }

    *rip += 2;
    return true;
}

// The processor stops before each instruction until the last leaf is answered.
bool efiprobe_answer_db(struct saved_registers *registers, uintptr_t *rip) {
    if (efiprobe_answer_vc(registers, rip) && host_was_asked) {
        // RFLAGS lies past RIP and CS.
        rip[2] &= ~RFLAGS_TF;
    }
    return true;
}

// The next #VE is a #DF unless this one's information is taken (Intel TDX
// Module Base Specification 348549-009, 11.14.3), by TDG.VP.VEINFO.GET.
bool efiprobe_answer_ve(struct saved_registers *registers, uintptr_t *rip) {
    uint8_t port = skip_8259_write(registers, rip);
    if (port == 0 && !efiprobe_answer_vc(registers, rip)) {
        return false;
    }

    uint64_t leaf = 3;
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf)
        :
        : "rcx", "rdx", "r8", "r9", "r10", "r11", "memory"
    );
    if (port != 0) {
        tell_of_port(port);
    }
    return true;
}

static void replace_handler(uint8_t vector, void (*entry)(void), uintptr_t *firmware) {
    if (*firmware != 0) {
        return;
    }

    struct idtr idtr;
    asm volatile ("sidtq %[idtr]" : [idtr] "=m"(idtr) :: "memory");
    struct idt_gate *gate = (struct idt_gate *)idtr.base + vector;
    uintptr_t address = (uintptr_t)entry;
    *firmware = (uintptr_t)gate->offset_high << 32 | (uintptr_t)gate->offset_middle << 16
              | gate->offset_low;
    gate->offset_low = (uint16_t)address;
    gate->offset_middle = (uint16_t)(address >> 16);
    gate->offset_high = (uint32_t)(address >> 32);
}

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    asm volatile ("rdmsr" : [low] "=a"(low), [high] "=d"(high) : [msr] "c"(msr) : "memory");
    return (uint64_t)high << 32 | low;
}

static uint32_t refused_table_guid;
static efi_install_configuration_table real_install_table;

EFI_API static efi_status refusing_install_table(struct efi_guid *guid, void *table) {
    if (log_u32((const uint8_t *)guid) == refused_table_guid) {
        return EFI_OUT_OF_RESOURCES;
    }
    return real_install_table(guid, table);
}

// refusetable:GUID has the firmware take no configuration table whose GUID
// starts so (hex).
static void cmd_refusetable(const char *arg) {
    refused_table_guid = (uint32_t)parse_hex(arg, NULL);
    real_install_table = bs->install_configuration_table;
    bs->install_configuration_table = refusing_install_table;
    update_checksum();
}

static efi_get_memory_map host_real_get_memory_map;

EFI_API static efi_status host_get_memory_map(
    size_t *size,
    struct efi_memory_descriptor *map,
    size_t *key,
    size_t *descriptor_size,
    uint32_t *descriptor_version
) {
    efi_status status = host_real_get_memory_map(
        size, map, key, descriptor_size, descriptor_version
    );
    if (status == EFI_SUCCESS && !host_was_asked) {
        asm volatile (
            "pushfq\n\t"
            "orq %[trap], (%%rsp)\n\t"
            "popfq"
            :
            : [trap] "r"(RFLAGS_TF)
            : "cc", "memory"
        );
    }
    return status;
}

// hostcpuid:LEAF:EAX:EBX[:EDX] has cpuid answer a leaf so (all hex), as a
// lying host would. Of several, the last has to be the one that Limine asks
// for last.
static void cmd_hostcpuid(const char *arg) {
    if (host_leaf_count == sizeof(host_leaves) / sizeof(struct host_leaf)) {
        out("K error=too many leaves\n");
        return;
    }

    const char *end;
    struct host_leaf *answer = &host_leaves[host_leaf_count++];
    answer->leaf = (uint32_t)parse_hex(arg, &end);
    answer->eax = (uint32_t)parse_hex(end + 1, &end);
    answer->ebx = (uint32_t)parse_hex(end + 1, &end);
    answer->edx = *end == ':' ? (uint32_t)parse_hex(end + 1, NULL) : 0;
    if (host_leaf_count > 1) {
        return;
    }
    if ((read_msr(0xc0010131) & (1 << 1)) != 0) {
        replace_handler(VECTOR_VC, efiprobe_vc_entry, &efiprobe_firmware_vc);
        return;
    }

    // Without SEV-ES, cpuid raises no exception, so Limine is stepped through
    // from the GetMemoryMap() on that comes before it looks for a guest.
    replace_handler(VECTOR_DB, efiprobe_db_entry, &efiprobe_firmware_db);
    host_real_get_memory_map = bs->get_memory_map;
    bs->get_memory_map = host_get_memory_map;
    update_checksum();
}

static efi_exit_boot_services replace_exit_boot_services(efi_exit_boot_services replacement) {
    efi_exit_boot_services replaced = bs->exit_boot_services;
    bs->exit_boot_services = replacement;
    update_checksum();
    return replaced;
}

// Stands in for puts_() once boot services are gone.
static void puts_late(const char *s) {
    for (; *s != 0; s++) {
        asm volatile ("outb %[c], $0xe9" :: [c] "a"(*s) : "memory");
    }
}

static efi_exit_boot_services host_real_exit_boot_services;

EFI_API static efi_status host_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = host_real_exit_boot_services(image, key);
    if (status != EFI_SUCCESS) {
        return status;
    }

    host_answers_msr = true;
    puts_late(read_msr(host_msr) == host_value ? "K hostmsr=1\n" : "K hostmsr=0\n");
    return EFI_SUCCESS;
}

// hostmsr:MSR:VALUE has rdmsr give a value for an MSR (both hex) after boot
// services, as a lying host would, and reports whether it does.
static void cmd_hostmsr(const char *arg) {
    const char *end;
    host_msr = (uint32_t)parse_hex(arg, &end);
    host_value = parse_hex(end + 1, NULL);
    replace_handler(VECTOR_VC, efiprobe_vc_entry, &efiprobe_firmware_vc);
    replace_handler(VECTOR_VE, efiprobe_ve_entry, &efiprobe_firmware_ve);

    host_real_exit_boot_services = replace_exit_boot_services(host_exit_boot_services);
}

static bool skips_8259_writes;

// Returns the port, or 0 where the instruction is another.
static uint8_t skip_8259_write(const struct saved_registers *registers, uintptr_t *rip) {
    const uint8_t *code = (const uint8_t *)*rip;
    bool has_immediate = code[0] == 0xe6;
    if (!skips_8259_writes || (!has_immediate && code[0] != 0xee)) {
        return 0;
    }

    uint16_t port = has_immediate ? code[1] : (uint16_t)registers->rdx;
    if (port != 0x20 && port != 0x21 && port != 0xa0 && port != 0xa1) {
        return 0;
    }
    *rip += has_immediate ? 2 : 1;
    return (uint8_t)port;
}

static void tell_of_port(uint8_t port) {
    char line[] = "\n"
                  "K hostport=00\n";
    line[sizeof(line) - 4] = "0123456789abcdef"[port >> 4];
    line[sizeof(line) - 3] = "0123456789abcdef"[port & 15];
    puts_late(line);
}

static efi_exit_boot_services ports_real_exit_boot_services;

EFI_API static efi_status ports_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = ports_real_exit_boot_services(image, key);
    if (status == EFI_SUCCESS) {
        skips_8259_writes = true;
        puts_late("K hostports=0\n");
    }
    return status;
}

// Reports each write to a port of the 8259s after boot services, as
// "K hostport=PORT", and skips it, in guests where it raises an exception:
// hostports.
static void cmd_hostports(void) {
    replace_handler(VECTOR_VC, efiprobe_vc_entry, &efiprobe_firmware_vc);
    replace_handler(VECTOR_VE, efiprobe_ve_entry, &efiprobe_firmware_ve);
    ports_real_exit_boot_services = replace_exit_boot_services(ports_exit_boot_services);
}

// Unmaps the 2MiB around an address, or maps one large page of private memory
// there, of that size or of 1GiB. Returns whether smaller pages were there.
static bool unmap_around(uintptr_t address, uint64_t large_page_size) {
    uint64_t cr0, cr3, cr4;
    asm volatile ("movq %%cr0, %[cr0]" : [cr0] "=r"(cr0) :: "memory");
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(cr3) :: "memory");
    asm volatile ("movq %%cr4, %[cr4]" : [cr4] "=r"(cr4) :: "memory");
    uint64_t entry = cr3;
    uint64_t *slot = NULL;
    // The first entry of the top-level table has the marks of private memory.
    uint64_t flags = *(const uint64_t *)(uintptr_t)(cr3 & 0xfffffff000) & ~(uint64_t)0xfffffff000;
    size_t last_level = large_page_size == (uint64_t)1 << 30 ? 3 : 2;
    for (size_t level = (cr4 & (1 << 12)) != 0 ? 5 : 4; level >= last_level; level--) {
        slot = (uint64_t *)(uintptr_t)(entry & 0xfffffff000);
        slot += address >> (level * 9 + 3) & 511;
        entry = *slot;
        if ((entry & 1) == 0 || (level < 4 && level > last_level && (entry & (1 << 7)) != 0)) {
            return false;
        }
    }

    // The page tables may be write-protected.
    asm volatile ("movq %[cr0], %%cr0" :: [cr0] "r"(cr0 & ~((uint64_t)1 << 16)) : "memory");
    *slot = 0;
    if (large_page_size != 0) {
        *slot = (address & ~(large_page_size - 1)) | 1 << 7 | flags;
    }
    asm volatile ("movq %[cr0], %%cr0" :: [cr0] "r"(cr0) : "memory");
    asm volatile ("movq %[cr3], %%cr3" :: [cr3] "r"(cr3) : "memory");
    return true;
}

static efi_exit_boot_services unmapping_real_exit_boot_services;
static uintptr_t unmapped_address;
static uint64_t unmapped_large_page_size;

EFI_API static efi_status unmapping_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = unmapping_real_exit_boot_services(image, key);
    if (status != EFI_SUCCESS) {
        return status;
    }

    // The firmware's interrupt handlers may need what goes.
    asm volatile ("cli" ::: "memory");
    bool done = unmap_around(unmapped_address, unmapped_large_page_size);
    puts_late(done ? "K ebsunmap=1\n" : "K ebsunmap=0\n");
    return EFI_SUCCESS;
}

// ebsunmap:ADDRESS[:large|:huge] has ExitBootServices() unmap the 2MiB around
// an address (hex), or map one private page of 2MiB or 1GiB there, and report
// whether it did.
static void cmd_ebsunmap(const char *arg) {
    const char *end;
    unmapped_address = parse_hex(arg, &end);
    if (sprefix(end, ":large")) {
        unmapped_large_page_size = (uint64_t)1 << 21;
    } else if (sprefix(end, ":huge")) {
        unmapped_large_page_size = (uint64_t)1 << 30;
    }
    unmapping_real_exit_boot_services = replace_exit_boot_services(unmapping_exit_boot_services);
}
#endif

static efi_exit_boot_services real_exit_boot_services;
static uint64_t ebs_failures, ebs_fragment_pages;

static efi_status EFI_API failing_exit_boot_services(efi_handle image, size_t key) {
    if (ebs_failures == 0) {
        return real_exit_boot_services(image, key);
    }
    ebs_failures--;
    for (; ebs_fragment_pages > 0; ebs_fragment_pages--) {
        efi_physical_address page = 0;
        bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, ebs_fragment_pages % 2 ? EFI_LOADER_DATA : EFI_BOOT_SERVICES_DATA,
                          1, &page);
    }
    return EFI_INVALID_PARAMETER;
}

// ExitBootServices() failing n (hex) times as for a stale map key, the first
// time after allocating p (hex) single pages of alternating types, which grow
// the map: ebsfail:n[:p].
static void cmd_ebsfail(char *arg) {
    const char *end;
    ebs_failures = parse_hex(arg, &end);
    ebs_fragment_pages = *end == ':' ? parse_hex(end + 1, NULL) : 0;
    real_exit_boot_services = bs->exit_boot_services;
    bs->exit_boot_services = failing_exit_boot_services;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K ebsfail=0\n");
}

#if defined(__x86_64__)
// Maps a page where the firmware's 4-level page tables have nothing, with the
// marks of private memory.
static void map_far_page(uintptr_t address, uint64_t physical) {
    uint64_t cr0, cr3;
    asm volatile ("movq %%cr0, %[cr0]" : [cr0] "=r"(cr0) :: "memory");
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(cr3) :: "memory");
    uint64_t *table = (uint64_t *)(uintptr_t)(cr3 & 0xfffffff000);
    uint64_t flags = table[0] & ~(uint64_t)0xfffffff000;

    asm volatile ("movq %[cr0], %%cr0" :: [cr0] "r"(cr0 & ~((uint64_t)1 << 16)) : "memory");
    for (size_t shift = 39; shift > 12; shift -= 9) {
        uint64_t *next = alloc(2 * 4096);
        next = (uint64_t *)(((uintptr_t)next + 4095) & ~(uintptr_t)4095);
        memset(next, 0, 4096);
        table[address >> shift & 511] = (uintptr_t)next | flags;
        table = next;
    }
    table[address >> 12 & 511] = physical | flags;
    asm volatile ("movq %[cr0], %%cr0" :: [cr0] "r"(cr0) : "memory");
}

// farfacs:PAGE maps the FACS at a page (hex) where the firmware's page tables
// have nothing, and has the FADT's 64-bit field name it (ACPI 6.6, Table 5.9).
static void cmd_farfacs(const char *arg) {
    uint64_t page = parse_hex(arg, NULL);
    uint8_t *fadt = (uint8_t *)acpi_table("FACP");
    uint32_t facs;
    memcpy(&facs, fadt + 36, 4);
    if (facs == 0) {
        memcpy(&facs, fadt + 132, 4);
    }

    map_far_page(page, facs & 0xfffff000);
    page |= facs & 0xfff;
    memcpy(fadt + 132, &page, 8);
    acpi_checksum(fadt);
    out("K farfacs=%x\n", page);
}

static efi_exit_boot_services iommu_real_exit_boot_services;
static uintptr_t iommu_registers;
// Two empty pages for the IOMMU to read
static efi_physical_address iommu_pages = UINT32_MAX;
static bool iommu_is_vtd, iommu_is_unmapped;

// The firmware maps the IOMMUs as private memory in TDs, so the host is asked
// by TDG.VP.VMCALL<#VE.RequestMMIO> (Intel GHCI 348552-007, 3.7), with the
// SHARED bit, 47, in the address.
static uint32_t iommu_access(size_t offset, uint64_t is_write, uint32_t value) {
    uintptr_t address = iommu_registers + offset;
    uint32_t eax = 0x21, ebx, ecx = 0, edx;
    asm volatile (
        "cpuid"
        : [eax] "+a"(eax), [ebx] "=b"(ebx), [ecx] "+c"(ecx), [edx] "=d"(edx)
        :
        : "memory"
    );
    // These are "Inte" and "lTDX".
    if (ebx != 0x65746e49 || edx != 0x5844546c) {
        volatile uint32_t *reg = (volatile uint32_t *)address;
        if (is_write != 0) {
            *reg = value;
            return value;
        }
        return *reg;
    }

    uint64_t leaf = 0;
    uint64_t shared_address = (uint64_t)1 << 47 | address;
    register uint64_t r10 asm ("r10") = 0;
    register uint64_t r11 asm ("r11") = 48;
    register uint64_t r12 asm ("r12") = 4;
    register uint64_t r13 asm ("r13") = is_write;
    register uint64_t r14 asm ("r14") = shared_address;
    register uint64_t r15 asm ("r15") = value;
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [r10] "+r"(r10), [r11] "+r"(r11), [r12] "+r"(r12), [r13] "+r"(r13),
          [r14] "+r"(r14), [r15] "+r"(r15)
        : [shared] "c"(0xfc00)
        : "memory"
    );
    return (uint32_t)r11;
}

static bool iommu_turn_on(void) {
    uint32_t pages = (uint32_t)iommu_pages;

    if (!iommu_is_vtd) {
        // The command buffer and the event log, of 256 entries each, go on too
        // (AMD IOMMU 3.11 section 3.4.1).
        uint32_t control = 1 << 0 | 1 << 2 | 1 << 12;
        iommu_access(0x08, 1, pages);
        iommu_access(0x0c, 1, 8 << 24);
        iommu_access(0x10, 1, pages + 4096);
        iommu_access(0x14, 1, 8 << 24);
        iommu_access(0x18, 1, control);
        return (iommu_access(0x18, 0, 0) & control) == control;
    }

    // SRTP, QIE, SIRTP, IRE, and TE (Intel VT-d 5.20 section 11.4.4.1)
    static const uint8_t commands[] = { 30, 26, 24, 25, 31 };
    bool is_on = true;
    iommu_access(0x90, 1, pages);
    for (size_t i = 0; i < sizeof(commands); i++) {
        uint32_t bit = (uint32_t)1 << commands[i];
        iommu_access(0x18, 1, (iommu_access(0x1c, 0, 0) & 0x96ffffff) | bit);
        is_on = is_on && (iommu_access(0x1c, 0, 0) & bit) != 0;
    }
    return is_on;
}

EFI_API static efi_status iommu_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = iommu_real_exit_boot_services(image, key);
    if (status != EFI_SUCCESS) {
        return status;
    }

    bool done = iommu_turn_on() && (!iommu_is_unmapped || unmap_around(iommu_registers, 0));
    puts_late(done ? "K ebsiommu=1\n" : "K ebsiommu=0\n");
    return EFI_SUCCESS;
}

// ebsiommu[:unmapped] has ExitBootServices() leave the first IOMMU on, with
// empty tables, and with ":unmapped", nothing mapped around it and the I/O
// APIC.
static void cmd_ebsiommu(const char *arg) {
    const uint8_t *table = acpi_table("DMAR");
    iommu_is_vtd = table != NULL;
    if (table == NULL) {
        table = acpi_table("IVRS");
    }
    efi_status status = EFI_NOT_FOUND;
    if (table != NULL) {
        status = bs->allocate_pages(
            EFI_ALLOCATE_MAX_ADDRESS, EFI_RESERVED_MEMORY_TYPE, 2, &iommu_pages
        );
    }
    if (status != EFI_SUCCESS) {
        out("K error=no IOMMU, or no memory\n");
        return;
    }
    memset((void *)(uintptr_t)iommu_pages, 0, 2 * 4096);
    // This is the first unit's base address.
    memcpy(&iommu_registers, table + 48 + 8, 8);
    iommu_is_unmapped = sprefix(arg, ":unmapped");

    iommu_real_exit_boot_services = replace_exit_boot_services(iommu_exit_boot_services);
}

EFI_API static efi_status ignored_exit_boot_services(efi_handle image, size_t key) {
    (void)image;
    (void)key;
    return EFI_SUCCESS;
}

// Keeps ExitBootServices() from the firmware, which may accept its unaccepted
// memory there, or leave that to its caller: ebsignore.
static void cmd_ebsignore(void) {
    (void)replace_exit_boot_services(ignored_exit_boot_services);
}

static efi_exit_boot_services pending_real_exit_boot_services;
static uint8_t pending_vector;

EFI_API static efi_status pending_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = pending_real_exit_boot_services(image, key);
    if (status != EFI_SUCCESS) {
        return status;
    }

    uint64_t apic_base = read_msr(0x1b);
    bool x2apic = (apic_base & (1 << 10)) != 0;
    volatile uint32_t *xapic = (volatile uint32_t *)(uintptr_t)(apic_base & 0xfffff000);
    // This is a fixed self-IPI (Intel SDM 325462-093 Vol. 3A, 13.6.1).
    uint32_t command = 1 << 18 | 1 << 14 | pending_vector;
    uint32_t request = 0x200 + pending_vector / 32 * 0x10;

    asm volatile ("cli" ::: "memory");
    if (x2apic) {
        asm volatile ("wrmsr" :: [msr] "c"(0x830), [low] "a"(command), [high] "d"(0) : "memory");
    } else {
        xapic[0x300 / 4] = command;
    }
    bool pending = false;
    for (size_t i = 0; i < 1000000 && !pending; i++) {
        uint32_t requests = x2apic ? (uint32_t)read_msr(0x800 + request / 16) : xapic[request / 4];
        pending = (requests >> pending_vector % 32 & 1) != 0;
    }

    puts_late(pending ? "K ebspending=1\n" : "K ebspending=0\n");
    return EFI_SUCCESS;
}

// ebspending:VECTOR has ExitBootServices() leave an interrupt pending in the
// local APIC, and report whether it is.
static void cmd_ebspending(const char *arg) {
    pending_vector = (uint8_t)parse_hex(arg, NULL);
    pending_real_exit_boot_services = replace_exit_boot_services(pending_exit_boot_services);
}

static void write_msr(uint32_t msr, uint64_t value) {
    asm volatile (
        "wrmsr"
        :
        : [msr] "c"(msr), [low] "a"((uint32_t)value), [high] "d"((uint32_t)(value >> 32))
        : "memory"
    );
}

// The page that the GHCB MSR names where Limine reads it, the mark that goes
// into its address, and the firmware's GHCB
static uintptr_t ghcb_lie;
static uint64_t ghcb_lie_mark;
static uintptr_t ghcb_address;
// How many more instructions Limine runs before the page is checked
static size_t ghcb_steps_left;

// A host that intercepts #DB gives the guest #VC instead. Returns whether the
// exception was one.
static bool step_to_ghcb(const struct saved_registers *registers, uintptr_t *rip) {
    // The error code lies before RIP: VMEXIT_EXCP1 (AMD APM 24593 rev. 3.46,
    // appendix C).
    if (ghcb_lie == 0 || rip[-1] != 0x41) {
        return false;
    }

    const uint8_t *code = (const uint8_t *)*rip;
    if (ghcb_steps_left == 0) {
        if ((code[0] | code[1] << 8) == OPCODE_RDMSR && (uint32_t)registers->rcx == 0xc0010130) {
            ghcb_address = (uintptr_t)read_msr(0xc0010130);
            write_msr(0xc0010130, ghcb_lie | ghcb_lie_mark);
            ghcb_steps_left = 1000;
        }
        return true;
    }

    // The firmware's #VC handler needs its GHCB back.
    write_msr(0xc0010130, ghcb_address);
    if (--ghcb_steps_left > 0) {
        return true;
    }
    // RFLAGS lies past RIP and CS.
    rip[2] &= ~RFLAGS_TF;
    const volatile uint8_t *page = (const volatile uint8_t *)ghcb_lie;
    bool unchanged = true;
    for (size_t i = 0; i < 4096; i++) {
        unchanged = unchanged && page[i] == 0xff;
    }
    ghcb_lie = 0;
    puts_late(unchanged ? "K hostghcb=1\n" : "K hostghcb=0\n");
    return true;
}

static efi_exit_boot_services ghcb_real_exit_boot_services;

EFI_API static efi_status ghcb_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = ghcb_real_exit_boot_services(image, key);
    if (status == EFI_SUCCESS) {
        asm volatile (
            "pushfq\n\t"
            "orq %[trap], (%%rsp)\n\t"
            "popfq"
            :
            : [trap] "r"(RFLAGS_TF)
            : "cc", "memory"
        );
    }
    return status;
}

// hostghcb[:MARK] has the GHCB MSR name a page of private memory where Limine
// first reads it after boot services, as a lying host would, and reports
// whether Limine leaves the page alone. MARK (hex) is a bit of page table
// entries that goes into the address.
static void cmd_hostghcb(const char *arg) {
    ghcb_lie_mark = *arg == ':' ? parse_hex(arg + 1, NULL) : 0;
    ghcb_lie = ((uintptr_t)alloc(2 * 4096) + 4095) & ~(uintptr_t)4095;
    memset((void *)ghcb_lie, 0xff, 4096);
    replace_handler(VECTOR_VC, efiprobe_vc_entry, &efiprobe_firmware_vc);
    ghcb_real_exit_boot_services = replace_exit_boot_services(ghcb_exit_boot_services);
}

static uint64_t ghcb_msr_request(uint64_t request) {
    write_msr(0xc0010130, request);
    asm volatile (".byte 0xf3, 0x0f, 0x01, 0xd9" ::: "memory");
    return read_msr(0xc0010130);
}

static uint32_t pvalidate(uint64_t page, uint64_t is_2mib, uint64_t validate, bool *unchanged) {
    uint64_t result = page;
    asm volatile (
        ".byte 0xf2, 0x0f, 0x01, 0xff\n\t"
        "setcb %[unchanged]"
        : [result] "+a"(result), [unchanged] "=qm"(*unchanged)
        : [is_2mib] "c"(is_2mib), [validate] "d"(validate)
        : "cc", "memory"
    );
    return (uint32_t)result;
}

// The GHCB that Limine finds after boot services, with the bit of shared
// memory in its address, and the firmware's, 0 before that
static uint64_t limine_ghcb;
static uint64_t firmware_ghcb;

// Returns whether the host takes it (AMD GHCB 56421 rev. 2.04, 2.3.2).
static bool use_ghcb(uint64_t address) {
    bool taken = ghcb_msr_request(address | 0x012) == (address | 0x013);
    write_msr(0xc0010130, address);
    return taken;
}

// Lends the firmware's #VC handler its own GHCB until the next instruction is
// done, and returns whether the exception tells of that.
static bool lend_ghcb(uintptr_t *rip) {
    if (firmware_ghcb == 0) {
        return false;
    }

    // The error code lies before RIP, and RFLAGS past RIP and CS.
    bool is_done = rip[-1] == 0x41;
    use_ghcb(is_done ? limine_ghcb : firmware_ghcb);
    rip[2] = is_done ? rip[2] & ~RFLAGS_TF : rip[2] | RFLAGS_TF;
    return is_done;
}

static efi_exit_boot_services lending_real_exit_boot_services;

EFI_API static efi_status lending_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = lending_real_exit_boot_services(image, key);
    if (status != EFI_SUCCESS) {
        return status;
    }

    asm volatile ("cli" ::: "memory");
    uint64_t page = limine_ghcb & 0xffffffff;
    bool unchanged;
    firmware_ghcb = read_msr(0xc0010130);
    pvalidate(page, 0, 0, &unchanged);
    ghcb_msr_request((uint64_t)2 << 52 | page | 0x014);
    bool taken = use_ghcb(limine_ghcb);
    puts_late(taken ? "K ebsghcb=1\n" : "K ebsghcb=0\n");
    return EFI_SUCCESS;
}

// Has ExitBootServices() leave another GHCB than the firmware's in an SEV-SNP
// guest with vTOM, mapped at its address with the bit of shared memory alone,
// and report whether the host takes it: ebsghcb.
static void cmd_ebsghcb(void) {
    uint64_t shared_bit = read_msr(0xc0010135);
    efi_physical_address page = UINT32_MAX;
    if (bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, EFI_RESERVED_MEMORY_TYPE, 1, &page)
     != EFI_SUCCESS) {
        out("K error=no memory\n");
        return;
    }
    map_far_page(page | shared_bit, page | shared_bit);
    limine_ghcb = page | shared_bit;
    replace_handler(VECTOR_VC, efiprobe_vc_entry, &efiprobe_firmware_vc);
    lending_real_exit_boot_services = replace_exit_boot_services(lending_exit_boot_services);
}

// snpaccept:ADDRESS accepts a page in an SEV-SNP guest that the host assigns
// when asked by the GHCB MSR (AMD GHCB 56421 rev. 2.04, 2.3.1 and 4.1.6).
static void cmd_snpaccept(const char *arg) {
    uint64_t page = parse_hex(arg, NULL);

    // The firmware's #VC handler expects its GHCB in the MSR.
    asm volatile ("cli" ::: "memory");
    uint64_t ghcb = read_msr(0xc0010130);
    uint64_t response = ghcb_msr_request((uint64_t)1 << 52 | page | 0x014);
    write_msr(0xc0010130, ghcb);
    asm volatile ("sti" ::: "memory");
    if (response != 0x015) {
        out("K snpaccept=refused %x\n", response);
        return;
    }

    bool unchanged;
    out("K snpaccept=%x\n", (uint64_t)pvalidate(page, 0, 1, &unchanged));
}

struct vmsa_segment {
    uint16_t selector;
    uint16_t attributes;
    uint32_t limit;
    uint64_t base;
};

// AMD APM 24593 rev. 3.46, Table B-4
struct vmsa {
    struct vmsa_segment es, cs, ss, ds, fs, gs, gdtr, ldtr, idtr, tr;
    uint8_t reserved_0[0x2a];
    uint8_t vmpl;
    uint8_t reserved_1[5];
    uint64_t efer;
    uint8_t reserved_2[0x70];
    uint64_t cr4, cr3, cr0, dr7, dr6, rflags, rip;
    uint8_t reserved_3[0x58];
    uint64_t rsp;
    uint8_t reserved_4[0x18];
    uint64_t rax;
    uint8_t reserved_5[0x68];
    uint64_t pat;
    uint8_t reserved_6[0x98];
    uint64_t rcx;
    uint8_t reserved_7[0xa0];
    uint64_t sev_features;
    uint8_t reserved_8[0x30];
    uint64_t xcr0;
    uint8_t reserved_9[0x18];
    uint32_t mxcsr;
    uint16_t x87_ftw, x87_fsw, x87_fcw;
};

_Static_assert(offsetof(struct vmsa, rax) == 0x1f8, "The VMSA has RAX at 0x1f8.");
_Static_assert(offsetof(struct vmsa, sev_features) == 0x3b0, "The VMSA has these at 0x3b0.");
_Static_assert(offsetof(struct vmsa, x87_fcw) == 0x410, "The VMSA has the FCW at 0x410.");

// A copy of the probe comes last.
struct svsm_memory {
    // These map the first 512GiB twice, as private and as shared memory.
    uint64_t top_level[512];
    uint64_t gibibytes[2][512];
    alignas(4096) struct vmsa vmsa;
    alignas(4096) uint8_t ghcb[4096];
    uint8_t stack[8192];
    uint8_t probe[];
};

#define SHARED_ALIAS ((uintptr_t)1 << 39)
#define C_BIT ((uint64_t)1 << 51)
#define EFER_SVME ((uint64_t)1 << 12)
// RDX of rmpadjust (AMD APM 24594 rev. 3.39, RMPADJUST)
#define GUEST_VMPL ((uint64_t)2)
#define RMP_ALLOW_ALL ((uint64_t)0xf << 8)
#define RMP_VMSA ((uint64_t)1 << 16)

// VMPL 2 sets this reserved byte of the calling area after boot services (AMD
// SVSM 58019 rev. 1.01, Table 2).
#define SVSM_AWKWARD ((size_t)7)

static struct svsm_memory *svsm_memory;
static size_t svsm_memory_size;
// Goes back to the host once it is accepted
static uintptr_t svsm_lost_page;
// Whether the secrets page does not tell of the SVSM
static bool svsm_is_hidden;
static volatile uint8_t *volatile svsm_calling_area;

// Returns in the VMSA given, and calls target on the stack and page tables
// given.
void efiprobe_split(struct vmsa *vmsa, uintptr_t stack, uintptr_t top_level, uintptr_t target);

static uint32_t rmpadjust(uint64_t page, uint64_t is_2mib, uint64_t attributes) {
    uint64_t result = page;
    asm volatile (
        ".byte 0xf3, 0x0f, 0x01, 0xfe"
        : [result] "+a"(result)
        : [is_2mib] "c"(is_2mib), [attributes] "d"(attributes)
        : "cc", "memory"
    );
    return (uint32_t)result;
}

// Exits by the GHCB of VMPL 0 (AMD GHCB 56421 rev. 2.04, Table 3).
static void svsm_exit(uint64_t code, uint64_t info_1, uint64_t info_2, uint64_t rax) {
    uintptr_t page = (uintptr_t)svsm_memory->ghcb;
    volatile uint64_t *ghcb = (volatile uint64_t *)(SHARED_ALIAS + page);
    ghcb[0x1f8 / 8] = rax;
    ghcb[0x390 / 8] = code;
    ghcb[0x398 / 8] = info_1;
    ghcb[0x3a0 / 8] = info_2;
    ghcb[0x3f0 / 8] = (uint64_t)1 << 0x1f8 / 8;
    ghcb[0x3f8 / 8] = (uint64_t)7 << (0x390 / 8 - 64);
    // This is version 2 of the protocol.
    ghcb[0xff8 / 8] = (uint64_t)2 << 16;
    ghcb_msr_request(page);
}

static void svsm_putch(char c) {
    svsm_exit(0x7b, 0xe9 << 16 | 1 << 4, 0, (uint8_t)c);
}

// Answers SVSM_CORE_PVALIDATE (AMD SVSM 58019 rev. 1.01, 6.3), for 8 entries
// at a time after boot services.
static uint32_t svsm_answer_pvalidate(uintptr_t list) {
    uint16_t count = *(uint16_t *)list;
    volatile uint16_t *next = (uint16_t *)list + 1;
    uint64_t *entries = (uint64_t *)list + 1;
    if (count == 0 || *next >= count || list % 4096 + 8 + count * 8 > 4096) {
        return 0x80000005;
    }

    for (size_t done = 0; *next < count; done++) {
        uintptr_t page = entries[*next] & ~(uintptr_t)0xfff;
        uint64_t is_2mib = entries[*next] & 3;
        uint64_t validate = entries[*next] >> 2 & 1;
        uintptr_t memory = (uintptr_t)svsm_memory;
        if (done == 8 && svsm_calling_area[SVSM_AWKWARD] != 0) {
            return 0x80000000;
        }
        if (page >= memory && page < memory + svsm_memory_size) {
            return 0x80000003;
        }

        if (validate == 0) {
            rmpadjust(page, is_2mib, GUEST_VMPL);
        }
        bool unchanged;
        uint32_t result = pvalidate(page, is_2mib, validate, &unchanged);
        if (result != 0) {
            return 0x80001000 + result;
        }
        if (unchanged && (entries[*next] & (1 << 3)) == 0) {
            return 0x80001010;
        }
        if (validate != 0) {
            memset((void *)page, 0, is_2mib != 0 ? 0x200000 : 4096);
            rmpadjust(page, is_2mib, GUEST_VMPL | RMP_ALLOW_ALL);
            if (svsm_lost_page - page < (is_2mib != 0 ? 0x200000 : 4096)) {
                ghcb_msr_request((uint64_t)2 << 52 | svsm_lost_page | 0x014);
            }
        }
        (*next)++;
    }
    return 0;
}

// Only SVSM_CORE_PVALIDATE is answered (AMD SVSM 58019 rev. 1.01, chapter 6),
// and after boot services at the third try, as the host need not run the SVSM
// when asked to, and the SVSM may be busy. The firmware may give up there
// instead.
static void svsm_serve(void) {
    struct vmsa *vmsa = &svsm_memory->vmsa;

    for (size_t turn = 0; ; turn++) {
        ghcb_msr_request(GUEST_VMPL << 32 | 0x016);
        size_t try = svsm_calling_area[SVSM_AWKWARD] != 0 ? turn % 3 : 2;
        if (try == 0 || *svsm_calling_area == 0) {
            continue;
        }
        if (try == 1) {
            vmsa->rax = 0x80000007;
        } else {
            vmsa->rax = vmsa->rax == 1 ? svsm_answer_pvalidate(vmsa->rcx) : 0x80000002;
        }
        *svsm_calling_area = 0;
    }
}

// From here on, the host runs the VMSA in VMPL 2, by SNP AP Creation (AMD GHCB
// 56421 rev. 2.04, 4.1.9).
static void svsm_start(void) {
    struct vmsa *vmsa = &svsm_memory->vmsa;
    svsm_serves = true;
    ghcb_msr_request((uintptr_t)svsm_memory->ghcb | 0x012);
    svsm_exit(0x80000013, GUEST_VMPL << 16 | 1, (uintptr_t)vmsa, vmsa->sev_features);
    svsm_serve();
}

static bool is_private(uintptr_t address) {
    uint64_t entry;
    asm volatile ("movq %%cr3, %[entry]" : [entry] "=r"(entry) :: "memory");
    for (size_t level = 4; level > 0; level--) {
        const uint64_t *table = (const uint64_t *)(uintptr_t)(entry & 0xfffffff000);
        entry = table[address >> (level * 9 + 3) & 511];
        if ((entry & 1) == 0 || (level != 4 && (entry & (1 << 7)) != 0)) {
            break;
        }
    }
    return (entry & 1) != 0 && (entry & C_BIT) != 0;
}

// Gives VMPL 2 all of the accepted memory.
static void svsm_open_memory(void) {
    static uint8_t map[0x20000];
    size_t size = sizeof(map), key, desc_size;
    uint32_t desc_ver;
    bs->get_memory_map(&size, (struct efi_memory_descriptor *)map, &key, &desc_size, &desc_ver);
    for (size_t offset = 0; offset + desc_size <= size; offset += desc_size) {
        const struct efi_memory_descriptor *entry = (const void *)(map + offset);
        // What cannot be write-back is no memory.
        if (entry->type == EFI_UNACCEPTED_MEMORY_TYPE || (entry->attribute & EFI_MEMORY_WB) == 0) {
            continue;
        }
        for (size_t i = 0; i < entry->number_of_pages; i++) {
            uintptr_t page = entry->physical_start + i * 4096;
            if (is_private(page)) {
                rmpadjust(page, 0, GUEST_VMPL | RMP_ALLOW_ALL);
            }
        }
    }
}

static efi_exit_boot_services svsm_real_exit_boot_services;

EFI_API static efi_status svsm_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = svsm_real_exit_boot_services(image, key);
    if (status == EFI_SUCCESS) {
        svsm_calling_area[SVSM_AWKWARD] = 1;
    }
    return status;
}

static struct vmsa_segment read_segment(uint16_t selector) {
    struct idtr gdtr;
    asm volatile ("sgdtq %[gdtr]" : [gdtr] "=m"(gdtr) :: "memory");
    uint64_t descriptor = *(const uint64_t *)(gdtr.base + (selector & ~7));
    return (struct vmsa_segment){
        .selector = selector,
        .attributes = (descriptor >> 40 & 0xff) | (descriptor >> 44 & 0xf00),
        .limit = UINT32_MAX
    };
}

// The type of the stand-in's memory in the firmware's own memory map
#define SVSM_MEMORY_TYPE 0x80000001

static efi_allocate_pages svsm_real_allocate_pages;

// The stand-in's memory is free by the memory map, but the firmware goes on
// holding it.
EFI_API static efi_status svsm_allocate_pages(
    uint32_t type,
    uint32_t memory_type,
    size_t pages,
    efi_physical_address *memory
) {
    efi_physical_address base = *memory, top = base + pages * 4096;
    efi_physical_address held_base = (uintptr_t)svsm_memory;
    efi_physical_address held_top = held_base + svsm_memory_size;
    if (type != EFI_ALLOCATE_ADDRESS || top <= held_base || base >= held_top) {
        return svsm_real_allocate_pages(type, memory_type, pages, memory);
    }

    efi_status status = EFI_SUCCESS;
    if (base < held_base) {
        size_t below = (held_base - base) / 4096;
        status = svsm_real_allocate_pages(type, memory_type, below, &base);
    }
    if (status == EFI_SUCCESS && top > held_top) {
        size_t above = (top - held_top) / 4096;
        status = svsm_real_allocate_pages(type, memory_type, above, &held_top);
    }
    return status;
}

static void cmd_retype(const char *arg);

// Has the rest of the probe, the firmware, and Limine run in VMPL 2 of an
// SEV-SNP guest, under a minimal stand-in for an SVSM: svsm.
static void cmd_svsm(void) {
    static struct efi_guid blob_guid = {
        0x067b1f5f, 0xcf26, 0x44c5, { 0x85, 0x54, 0x93, 0xd7, 0x77, 0x91, 0x2d, 0x42 }
    };

    // Unless the stand-in is hidden, its memory is free by the memory map, so
    // that only the secrets page tells otherwise. It is below the 64MiB that
    // Limine leaves to the firmware.
    size_t pages = (sizeof(struct svsm_memory) + loaded->image_size + 4095) / 4096;
    uint32_t type = svsm_is_hidden ? EFI_RESERVED_MEMORY_TYPE : SVSM_MEMORY_TYPE;
    efi_physical_address memory = 0xfffffff, area = UINT32_MAX;
    uint8_t *secrets = NULL;
    for (size_t i = 0; i < st->number_of_table_entries; i++) {
        if (memcmp(&st->configuration_table[i].vendor_guid, &blob_guid, 16) == 0) {
            uint64_t *blob = st->configuration_table[i].vendor_table;
            secrets = (uint8_t *)(uintptr_t)blob[1];
            // This is the page's size, which ends it before the SVSM's fields.
            if (svsm_is_hidden) {
                blob[2] = 0x140;
            }
        }
    }
    if (secrets == NULL
     || bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, type, pages, &memory) != EFI_SUCCESS
     || bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, EFI_RESERVED_MEMORY_TYPE, 1, &area)
         != EFI_SUCCESS) {
        out("K error=no secrets page, or no memory\n");
        return;
    }
    svsm_memory = (struct svsm_memory *)memory;
    svsm_memory_size = pages * 4096;
    svsm_calling_area = (volatile uint8_t *)area;
    memset(svsm_memory, 0, svsm_memory_size);
    memset((void *)area, 0, 4096);
    uint64_t fields[] = { memory, svsm_memory_size, area, GUEST_VMPL << 32 | 1 };
    memcpy(secrets + 0x140, fields, sizeof(fields));

    for (size_t i = 0; i < 2; i++) {
        svsm_memory->top_level[i] = (uintptr_t)svsm_memory->gibibytes[i] | C_BIT | 3;
        for (size_t j = 0; j < 512; j++) {
            svsm_memory->gibibytes[i][j] = (uint64_t)j << 30 | (i == 0 ? C_BIT : 0) | 0x83;
        }
    }

    svsm_open_memory();
    // No boot service may follow, as any can turn interrupts on again.
    asm volatile ("cli" ::: "memory");
    uint64_t ghcb = read_msr(0xc0010130);
    struct vmsa *vmsa = &svsm_memory->vmsa;
    struct idtr gdtr, idtr;
    uint16_t cs, ss;
    asm volatile ("sgdtq %[gdtr]" : [gdtr] "=m"(gdtr) :: "memory");
    asm volatile ("sidtq %[idtr]" : [idtr] "=m"(idtr) :: "memory");
    asm volatile ("movw %%cs, %[cs]" : [cs] "=r"(cs) :: "memory");
    asm volatile ("movw %%ss, %[ss]" : [ss] "=r"(ss) :: "memory");
    vmsa->cs = read_segment(cs);
    vmsa->ds = vmsa->es = vmsa->fs = vmsa->gs = vmsa->ss = read_segment(ss);
    vmsa->gdtr = (struct vmsa_segment){ .limit = gdtr.limit, .base = gdtr.base };
    vmsa->idtr = (struct vmsa_segment){ .limit = idtr.limit, .base = idtr.base };
    vmsa->tr = (struct vmsa_segment){ .attributes = 0x8b, .limit = 0xffff };
    vmsa->vmpl = GUEST_VMPL;
    vmsa->efer = read_msr(0xc0000080) | EFER_SVME;
    asm volatile ("movq %%cr0, %[cr0]" : [cr0] "=r"(vmsa->cr0) :: "memory");
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(vmsa->cr3) :: "memory");
    asm volatile ("movq %%cr4, %[cr4]" : [cr4] "=r"(vmsa->cr4) :: "memory");
    vmsa->dr6 = 0xffff0ff0;
    vmsa->dr7 = 0x400;
    vmsa->rflags = 2;
    vmsa->pat = read_msr(0x277);
    vmsa->sev_features = read_msr(0xc0010131) >> 2;
    vmsa->xcr0 = 1;
    vmsa->mxcsr = 0x1f80;
    vmsa->x87_ftw = 0xffff;
    vmsa->x87_fcw = 0x37f;

    for (size_t i = 0; i < pages; i++) {
        rmpadjust(memory + i * 4096, 0, GUEST_VMPL);
    }
    rmpadjust((uintptr_t)vmsa, 0, GUEST_VMPL | RMP_VMSA);
    bool unchanged;
    pvalidate((uintptr_t)svsm_memory->ghcb, 0, 0, &unchanged);
    ghcb_msr_request((uint64_t)2 << 52 | (uintptr_t)svsm_memory->ghcb | 0x014);
    memcpy(svsm_memory->probe, loaded->image_base, loaded->image_size);
    uintptr_t target = (uintptr_t)svsm_start - (uintptr_t)loaded->image_base;
    efiprobe_split(
        vmsa, (uintptr_t)svsm_memory->stack + sizeof(svsm_memory->stack), memory | C_BIT,
        (uintptr_t)svsm_memory->probe + target
    );

    // Each VMPL registers a GHCB of its own (AMD GHCB 56421 rev. 2.04, 2.3.2).
    ghcb_msr_request(ghcb | 0x012);
    write_msr(0xc0010130, ghcb);
    asm volatile ("sti" ::: "memory");

    if (!svsm_is_hidden) {
        // From SVSM_MEMORY_TYPE to EFI_CONVENTIONAL_MEMORY
        cmd_retype("80000001:7");
        svsm_real_allocate_pages = bs->allocate_pages;
        bs->allocate_pages = svsm_allocate_pages;
    }
    svsm_real_exit_boot_services = replace_exit_boot_services(svsm_exit_boot_services);
    out("K svsm=%x %x %x\n", memory, (uint64_t)svsm_memory_size, area);
}

// Hides the stand-in from those who look for it by the configuration table, as
// Limine does, but not from the firmware, which could not go on: svsmhidden.
static void cmd_svsmhidden(void) {
    svsm_is_hidden = true;
}

// svsmloses:ADDRESS has the stand-in give a page that it accepts back to the
// host, which stops a guest that uses it.
static void cmd_svsmloses(const char *arg) {
    svsm_lost_page = parse_hex(arg, NULL);
}

// tdaccept:ADDRESS accepts a page in a TD, as "K tdaccept=STATUS" (Intel TDX
// Module ABI Specification 348551-009, 5.6.3).
static void cmd_tdaccept(const char *arg) {
    uint64_t status = 6;
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [status] "+a"(status)
        : [page] "c"(parse_hex(arg, NULL))
        : "cc", "memory"
    );
    out("K tdaccept=%x\n", status);
}
#endif

#if defined(__x86_64__)
#define VECTOR_PF 14
#define PTE_P ((uint64_t)1 << 0)
#define PTE_PS ((uint64_t)1 << 7)
#define PTE_NX ((uint64_t)1 << 63)
#define PTE_ADDRESS (((uint64_t)1 << 40) - 0x1000)
#define FORGET ((uint64_t)1 << 9)
#define SIZE_2MIB ((uint64_t)1 << 21)
#define RFLAGS_IF ((uint64_t)1 << 9)

// An identity map below 4GiB, as the firmware's page tables need not map
// themselves: a table for each of the 3 upper levels, the first for 5-level
// paging alone, and one for each GiB
#define OWN_TABLES 7
static uint64_t *own_tables;
// To split large pages into
#define SPLIT_TABLES 512
static uint64_t *split_tables;
static size_t split_tables_used;
static bool interrupts_were_on;
// Where Limine is
static uintptr_t unmap_image, unmap_image_top;
// The firmware's own handler, once it is replaced
__attribute__((visibility("hidden"))) uintptr_t efiprobe_firmware_pf;
__attribute__((visibility("hidden"))) void efiprobe_pf_entry(void);
bool efiprobe_answer_pf(struct saved_registers *registers, uintptr_t *rip);

static uint64_t *table_of(uint64_t entry) {
    // The marks of private and shared memory are above all of the memory here.
    return (uint64_t *)(uintptr_t)(entry & PTE_ADDRESS);
}

static bool maps_page(uint64_t entry, size_t level) {
    return level == 1 || (level < 4 && (entry & PTE_PS) != 0);
}

static bool split_entry(uint64_t *slot, size_t level, uint64_t table_flags) {
    if (split_tables_used == SPLIT_TABLES) {
        puts_late(
            "\n"
            "K error=no page tables left\n"
        );
        return false;
    }

    uint64_t *table = &split_tables[split_tables_used++ * 512];
    uint64_t entry = *slot;
    // In entries for 4KiB, the bit for large pages is the PAT's.
    if (level == 2) {
        entry = (entry & ~PTE_PS & ~((uint64_t)1 << 12)) | (entry >> 12 & 1) << 7;
    }
    for (size_t i = 0; i < 512; i++) {
        table[i] = entry + (i << (level * 9 - 6));
    }
    *slot = (uintptr_t)table | table_flags;
    return true;
}

// Maps [base, top) in the firmware's page tables with PTE_P, and PTE_NX where
// it is not executable, or unmaps it without them, but for what they never
// mapped. FORGET clears the entries. Returns whether that changed what is
// mapped. Runs on own_tables.
static bool set_mapped(uint64_t firmware_cr3, uint64_t base, uint64_t top, uint64_t flags) {
    uint64_t *top_level = table_of(firmware_cr3);
    uint64_t table_flags = top_level[0] & ~PTE_ADDRESS;
    bool changed = false;

    while (base < top) {
        size_t level = paging_levels();
        uint64_t size = (uint64_t)1 << (level * 9 + 3);
        uint64_t *slot = &top_level[base / size % 512];
        for (;;) {
            bool fits = base % size == 0 && top - base >= size;
            if (fits && flags == FORGET) {
                *slot = 0;
                break;
            }
            if (maps_page(*slot, level) && (fits || !split_entry(slot, level, table_flags))) {
                changed = changed || ((*slot ^ flags) & PTE_P) != 0;
                *slot = (*slot & ~(PTE_P | PTE_NX)) | flags;
                break;
            }
            if ((*slot & PTE_P) == 0) {
                break;
            }
            level--;
            size >>= 9;
            slot = &table_of(*slot)[base / size % 512];
        }
        base = (base / size + 1) * size;
    }

    return changed;
}

// Interrupts go off, as the firmware's handlers need what own_tables do not
// map. #HV comes nevertheless, so start_unmapping() refuses guests that may
// get it. Returns the CR3 to go back to.
static uint64_t enter_own_tables(void) {
    uint64_t *top_level = paging_levels() == 5 ? own_tables : own_tables + 512;
    uint64_t rflags, cr3;
    asm volatile (
        "pushfq\n\t"
        "popq %[rflags]\n\t"
        "cli\n\t"
        "movq %%cr3, %[cr3]\n\t"
        "movq %[own], %%cr3"
        : [rflags] "=&r"(rflags), [cr3] "=&r"(cr3)
        : [own] "r"(top_level)
        : "memory"
    );
    interrupts_were_on = (rflags & RFLAGS_IF) != 0;
    return cr3;
}

static void leave_own_tables(uint64_t cr3) {
    asm volatile ("movq %[cr3], %%cr3" :: [cr3] "r"(cr3) : "memory");
    if (interrupts_were_on) {
        asm volatile ("sti" ::: "memory");
    }
}

static bool change_mapping(uint64_t base, uint64_t top, uint64_t flags) {
    uint64_t cr3 = enter_own_tables();
    top = (top + 0xfff) & ~(uint64_t)0xfff;
    bool changed = set_mapped(cr3, base & ~(uint64_t)0xfff, top, flags);
    leave_own_tables(cr3);
    return changed;
}

// Maps the page after all, as the firmware needs some by itself, and reports
// it where the access is Limine's.
bool efiprobe_answer_pf(struct saved_registers *registers, uintptr_t *rip) {
    (void)registers;
    uintptr_t address;
    asm volatile ("movq %%cr2, %[address]" : [address] "=r"(address) :: "memory");
    bool is_limine = *rip >= unmap_image && *rip < unmap_image_top;
    // One report for 2MiB is enough.
    uintptr_t size = is_limine ? SIZE_2MIB : 0x1000;
    uintptr_t base = address & ~(size - 1);
    // This is also how the firmware gets to the images that it loads.
    if (!change_mapping(base, base + size, is_limine ? PTE_P | PTE_NX : PTE_P)) {
        return false;
    }

    if (is_limine) {
        char line[] = "\n"
                      "K unmapped.touched=0000000000000000\n";
        for (size_t i = 0; i < 16; i++) {
            line[sizeof(line) - 3 - i] = "0123456789abcdef"[address >> i * 4 & 15];
        }
        puts_late(line);
    }
    return true;
}

static efi_allocate_pages unmap_real_allocate_pages;
static efi_allocate_pool unmap_real_allocate_pool;
static efi_free_pages unmap_real_free_pages;

static void map_allocated(uintptr_t base, size_t size) {
    change_mapping(base, base + size, maps_executable ? PTE_P : PTE_P | PTE_NX);
}

EFI_API static efi_status mapping_allocate_pages(
    uint32_t type,
    uint32_t memory_type,
    size_t pages,
    efi_physical_address *memory
) {
    efi_status status = unmap_real_allocate_pages(type, memory_type, pages, memory);
    if (status == EFI_SUCCESS) {
        map_allocated(*memory, pages * 0x1000);
    }
    return status;
}

EFI_API static efi_status mapping_allocate_pool(uint32_t type, size_t size, void **buffer) {
    efi_status status = unmap_real_allocate_pool(type, size, buffer);
    if (status == EFI_SUCCESS) {
        map_allocated((uintptr_t)*buffer, size);
    }
    return status;
}

EFI_API static efi_status unmapping_free_pages(efi_physical_address memory, size_t pages) {
    efi_status status = unmap_real_free_pages(memory, pages);
    if (status == EFI_SUCCESS) {
        change_mapping(memory, memory + pages * 0x1000, 0);
    }
    return status;
}

static bool unmaps_tables;
static efi_exit_boot_services unmap_real_exit_boot_services;

// Runs on own_tables.
static void unmap_tables_below(uint64_t firmware_cr3, const uint64_t *table, size_t level) {
    for (size_t i = 0; i < 512; i++) {
        if ((table[i] & PTE_P) != 0 && !maps_page(table[i], level)) {
            const uint64_t *next = table_of(table[i]);
            unmap_tables_below(firmware_cr3, next, level - 1);
            set_mapped(firmware_cr3, (uintptr_t)next, (uintptr_t)next + 0x1000, 0);
        }
    }
}

// The firmware may have had more of them mapped by itself since the last time.
static void unmap_tables(void) {
    uint64_t firmware_cr3 = enter_own_tables();
    uintptr_t split_tables_top = (uintptr_t)split_tables + SPLIT_TABLES * 0x1000;
    set_mapped(firmware_cr3, (uintptr_t)split_tables, split_tables_top, 0);
    unmap_tables_below(firmware_cr3, table_of(firmware_cr3), paging_levels());
    leave_own_tables(firmware_cr3);
}

EFI_API static efi_status unmapped_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = unmap_real_exit_boot_services(image, key);
    if (status == EFI_SUCCESS) {
        unmap_tables();
    }
    return status;
}

// Restricted Injection gives a guest #HV for its interrupts, even while they
// are off (AMD APM 24593 rev. 3.46, 15.36.16 and Table 15-32).
static bool has_restricted_injection(void) {
    uint32_t eax = 0x80000000;
    uint32_t ebx, ecx, edx;
    asm volatile (
        "cpuid"
        : [eax] "+a"(eax), [ebx] "=b"(ebx), [ecx] "=c"(ecx), [edx] "=d"(edx)
        :
        : "memory"
    );
    if (eax < 0x8000001f) {
        return false;
    }

    eax = 0x8000001f;
    asm volatile (
        "cpuid"
        : [eax] "+a"(eax), [ebx] "=b"(ebx), [ecx] "=c"(ecx), [edx] "=d"(edx)
        :
        : "memory"
    );
    if ((eax & (1 << 1)) == 0) {
        return false;
    }

    asm volatile ("rdmsr" : [low] "=a"(eax), [high] "=d"(edx) : [msr] "c"(0xc0010131) : "memory");
    return (eax & (1 << 5)) != 0;
}

static bool make_own_tables(void) {
    efi_physical_address pages = UINT32_MAX;
    if (own_tables != NULL) {
        return true;
    }
    efi_status status = bs->allocate_pages(
        EFI_ALLOCATE_MAX_ADDRESS, EFI_BOOT_SERVICES_DATA, OWN_TABLES + SPLIT_TABLES, &pages
    );
    if (status != EFI_SUCCESS) {
        out("K error=no memory for page tables\n");
        return false;
    }

    uint64_t cr3;
    asm volatile ("movq %%cr3, %[cr3]" : [cr3] "=r"(cr3) :: "memory");
    // This has the marks of private memory.
    uint64_t flags = table_of(cr3)[0] & ~PTE_ADDRESS;
    own_tables = (uint64_t *)pages;
    split_tables = own_tables + OWN_TABLES * 512;
    memset(own_tables, 0, 0x3000);
    own_tables[0] = (uintptr_t)&own_tables[512] | flags;
    own_tables[512] = (uintptr_t)&own_tables[2 * 512] | flags;
    for (size_t i = 0; i < 4 * 512; i++) {
        own_tables[2 * 512 + i / 512] = (uintptr_t)&own_tables[(3 + i / 512) * 512] | flags;
        own_tables[3 * 512 + i] = i * SIZE_2MIB | PTE_PS | flags;
    }
    return true;
}

// unmap:BASE:TOP has the firmware's page tables have no entry for [BASE, TOP)
// (hex), as if they had never mapped it.
static void cmd_unmap(const char *arg) {
    if (!make_own_tables()) {
        return;
    }

    const char *end;
    uint64_t base = parse_hex(arg, &end);
    change_mapping(base, parse_hex(end + 1, NULL), FORGET);
    out("K unmap=0\n");
}

// Has the firmware's page tables not map the framebuffer of fakegop:.
static void cmd_unmapgop(void) {
    if (make_own_tables()) {
        change_mapping(fake_fb, fake_fb + 1280 * 1024 * 4, FORGET);
        out("K unmapgop=0\n");
    }
}

static efi_exit_boot_services ghcbnx_real_exit_boot_services;

EFI_API static efi_status ghcbnx_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = ghcbnx_real_exit_boot_services(image, key);
    if (status == EFI_SUCCESS) {
        uint64_t ghcb = read_msr(0xc0010130);
        change_mapping(ghcb, ghcb + 0x1000, PTE_P | PTE_NX);
    }
    return status;
}

// Has the firmware's GHCB be mapped as not executable after boot services, in
// SEV-ES and SEV-SNP guests: ghcbnx.
static void cmd_ghcbnx(void) {
    if (make_own_tables()) {
        out("K ghcbnx=%x\n", read_msr(0xc0010130));
        ghcbnx_real_exit_boot_services = replace_exit_boot_services(ghcbnx_exit_boot_services);
    }
}

// Reports the firmware's page tables, which reading them by their own map
// could change.
static void put_tables(const char *tag) {
    if (make_own_tables()) {
        uint64_t cr3 = enter_own_tables();
        size_t levels = paging_levels();
        put_entries("pagetables", tag, cr3, levels, 0, 0, (uint64_t)1 << (levels * 9 + 11));
        leave_own_tables(cr3);
    }
}

// Reports the page tables that are in free memory. Runs on own_tables.
static void find_free_tables(
    const uint64_t *table,
    size_t level,
    const uint8_t *map,
    size_t size,
    size_t stride
) {
    for (size_t i = 0; i < 512; i++) {
        if ((table[i] & PTE_P) == 0 || maps_page(table[i], level)) {
            continue;
        }
        const uint64_t *next = table_of(table[i]);
        for (size_t offset = 0; offset < size; offset += stride) {
            const struct efi_memory_descriptor *entry = (const void *)&map[offset];
            if (entry->type == EFI_CONVENTIONAL_MEMORY && (uintptr_t)next >= entry->physical_start
             && (uintptr_t)next < entry->physical_start + entry->number_of_pages * 0x1000) {
                out("K pagetables.free=%x\n", (uint64_t)(uintptr_t)next);
            }
        }
        find_free_tables(next, level - 1, map, size, stride);
    }
}

// Also allocates a page of the firmware's above 4GiB, which is to stay mapped
// where the firmware maps what is allocated.
static void put_tables_in_menu(const char *tag) {
    put_tables(tag);
    efi_physical_address page = 0x140000000;
    efi_status status = bs->allocate_pages(EFI_ALLOCATE_ADDRESS, EFI_BOOT_SERVICES_DATA, 1, &page);
    out("K pagetables.page=%x\n", status == EFI_SUCCESS ? page : 0);
}

static efi_image_load tables_real_load_image;

EFI_API static efi_status telling_load_image(
    bool boot_policy,
    efi_handle parent,
    struct efi_device_path_protocol *path,
    void *source,
    size_t size,
    efi_handle *image
) {
    put_tables("after");

    static uint8_t map[0x20000];
    size_t map_size = sizeof(map), key, stride;
    uint32_t version;
    efi_status status = bs->get_memory_map(
        &map_size, (struct efi_memory_descriptor *)map, &key, &stride, &version
    );
    uint64_t cr3 = enter_own_tables();
    find_free_tables(table_of(cr3), paging_levels(), map, map_size, stride);
    leave_own_tables(cr3);
    out("K pagetables.checked=%x\n", (uint64_t)status);
    return tables_real_load_image(boot_policy, parent, path, source, size, image);
}

// Reports the page tables before the image that is started next, in its menu,
// and when it loads another image.
static void start_telling_tables(void) {
    put_tables("before");
    tell_in_menu = put_tables_in_menu;
    real_set_timer = bs->set_timer;
    bs->set_timer = telling_input_timer;
    tables_real_load_image = bs->load_image;
    bs->load_image = telling_load_image;
    update_checksum();
}

// Unmaps free memory, and maps what is allocated as not executable, for the
// image that is started next.
static void start_unmapping(efi_handle image) {
    if (has_restricted_injection()) {
        out("K error=no unmapping with Restricted Injection\n");
        return;
    }

    struct efi_guid guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    struct efi_loaded_image_protocol *child = NULL;
    if (!make_own_tables()
     || bs->handle_protocol(image, &guid, (void **)&child) != EFI_SUCCESS) {
        return;
    }
    unmap_image = (uintptr_t)child->image_base;
    unmap_image_top = unmap_image + (uintptr_t)child->image_size;

    replace_handler(VECTOR_PF, efiprobe_pf_entry, &efiprobe_firmware_pf);
    unmap_real_allocate_pages = bs->allocate_pages;
    bs->allocate_pages = mapping_allocate_pages;
    unmap_real_allocate_pool = bs->allocate_pool;
    bs->allocate_pool = mapping_allocate_pool;
    unmap_real_free_pages = bs->free_pages;
    bs->free_pages = unmapping_free_pages;
    update_checksum();

    static uint8_t map[0x20000];
    size_t size = sizeof(map), key, descriptor_size;
    uint32_t version;
    efi_status status = bs->get_memory_map(
        &size, (struct efi_memory_descriptor *)map, &key, &descriptor_size, &version
    );
    for (size_t i = 0; status == EFI_SUCCESS && i < size; i += descriptor_size) {
        const struct efi_memory_descriptor *entry = (const void *)&map[i];
        if (entry->type == EFI_CONVENTIONAL_MEMORY) {
            uint64_t top = entry->physical_start + entry->number_of_pages * 0x1000;
            change_mapping(entry->physical_start, top, 0);
        }
    }
    out("K unmapfree=%x\n", (uint64_t)status);

    if (unmaps_tables) {
        unmap_real_exit_boot_services = replace_exit_boot_services(unmapped_exit_boot_services);
        unmap_tables();
        out("K unmaptables=0\n");
    }
}
#endif

static efi_image_load real_load_image;
static efi_status loadimagefail_status;

static const char *devpath_kind(struct efi_device_path_protocol *dp) {
    if (dp == NULL) {
        return "none";
    }
    if (dp->type == EFI_HARDWARE_DEVICE_PATH && dp->sub_type == EFI_HW_MEMMAP_DP) {
        return "memmap";
    }
    while (!efi_is_device_path_end_type(dp) && efi_device_path_node_length(dp) >= 4) {
        if (dp->type == EFI_MEDIA_DEVICE_PATH && dp->sub_type == EFI_MEDIA_FILEPATH_DP) {
            return "file";
        }
        dp = efi_next_device_path_node(dp);
    }
    return "other";
}

static efi_status EFI_API failing_load_image(
    bool boot_policy,
    efi_handle parent,
    struct efi_device_path_protocol *dp,
    void *source,
    size_t source_size,
    efi_handle *image
) {
    const char *kind = devpath_kind(dp);
    efi_status s = loadimagefail_status;
    if (!sprefix(kind, "memmap")) {
        s = real_load_image(boot_policy, parent, dp, source, source_size, image);
    }
    // On a line of its own, after whatever the caller printed.
    out("\nK loadimage=%s:%x\n", kind, (uint64_t)s);
    return s;
}

// LoadImage() refusing a memory-mapped device path with a status (hex), as
// the ThinkPad T430's firmware does with EFI_INVALID_PARAMETER; each call is
// reported as loadimage=KIND:STATUS, KIND being memmap, file, other, or none:
// loadimagefail:STATUS.
static void cmd_loadimagefail(char *arg) {
    loadimagefail_status = parse_status(arg, NULL);
    real_load_image = bs->load_image;
    bs->load_image = failing_load_image;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K loadimagefail=0\n");
}

static efi_free_pages real_free_pages;

static efi_status EFI_API logging_free_pages(efi_physical_address memory, size_t pages) {
    efi_status s = real_free_pages(memory, pages);
    out("\nK freepages=%x:%x:%x\n", (uint64_t)memory, (uint64_t)pages, (uint64_t)s);
    return s;
}

// FreePages() reporting each call as freepages=BASE:PAGES:STATUS: freelog.
static void cmd_freelog(void) {
    real_free_pages = bs->free_pages;
    bs->free_pages = logging_free_pages;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K freelog=0\n");
}

static efi_text_reset real_conout_reset;

EFI_API static efi_status logging_conout_reset(
    struct efi_simple_text_output_protocol *this,
    bool extended
) {
    out(
        "\n"
        "K conout_reset=%u\n",
        (uint64_t)extended
    );
    return real_conout_reset(this, extended);
}

// ConOut's Reset() reporting each call as conout_reset=EXTENDED: resetlog.
static void cmd_resetlog(void) {
    real_conout_reset = st->con_out->reset;
    st->con_out->reset = logging_conout_reset;
    out("K resetlog=0\n");
}

EFI_API static efi_status strict_free_pages(efi_physical_address memory, size_t pages) {
    static uint8_t map[0x20000];
    size_t size = sizeof(map), key, desc_size;
    uint32_t desc_ver;
    efi_status s = bs->get_memory_map(
        &size, (struct efi_memory_descriptor *)map, &key, &desc_size, &desc_ver
    );
    if (s != EFI_SUCCESS) {
        return s;
    }
    uint64_t top = memory + (uint64_t)pages * 4096;
    for (size_t off = 0; off + desc_size <= size; off += desc_size) {
        struct efi_memory_descriptor *d = (struct efi_memory_descriptor *)(map + off);
        uint64_t end = d->physical_start + d->number_of_pages * 4096;
        if (d->type == EFI_CONVENTIONAL_MEMORY && d->physical_start < top && end > memory) {
            out(
                "\n"
                "K freerefused=%x:%x\n",
                (uint64_t)memory, (uint64_t)pages
            );
            return EFI_NOT_FOUND;
        }
    }
    return real_free_pages(memory, pages);
}

// FreePages() refusing pages that are free already, which edk2 lets pass where
// it has no mapping for them: freestrict.
static void cmd_freestrict(void) {
    real_free_pages = bs->free_pages;
    bs->free_pages = strict_free_pages;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K freestrict=0\n");
}

static efi_allocate_pages real_allocate_pages;
static uint64_t takeovers;

// edk2 allocates ACPI memory by 64KiB on AArch64.
#define TAKEOVER_ALIGN 0x10000

static efi_status EFI_API taking_allocate_pages(
    uint32_t type,
    uint32_t memory_type,
    size_t pages,
    efi_physical_address *memory
) {
    if (takeovers > 0 && type == EFI_ALLOCATE_ADDRESS) {
        uint64_t base = (*memory + TAKEOVER_ALIGN - 1) & ~(uint64_t)(TAKEOVER_ALIGN - 1);
        uint64_t top = (*memory + (uint64_t)pages * 4096) & ~(uint64_t)(TAKEOVER_ALIGN - 1);
        if (top > base) {
            efi_physical_address held = base;
            size_t held_pages = (size_t)((top - base) / 4096);
            efi_status s = real_allocate_pages(
                EFI_ALLOCATE_ADDRESS, EFI_ACPI_RECLAIM_MEMORY, held_pages, &held
            );
            if (s == EFI_SUCCESS) {
                takeovers--;
                out("\nK taken=%x:%x\n", base, (uint64_t)held_pages);
            }
        }
    }
    return real_allocate_pages(type, memory_type, pages, memory);
}

// AllocatePages() allocating, for the first n (hex) requests for an address
// whose range holds 64KiB-aligned pages, those pages as ACPI reclaim memory
// before passing the request on, as firmware allocating them since its memory
// map was read would; each is reported as taken=BASE:PAGES: takeover:n.
static void cmd_takeover(char *arg) {
    takeovers = parse_hex(arg, NULL);
    real_allocate_pages = bs->allocate_pages;
    bs->allocate_pages = taking_allocate_pages;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K takeover=0\n");
}

static efi_exit_boot_services late_real_exit_boot_services;
static bool late_allocated;

static efi_status EFI_API late_exit_boot_services(efi_handle image, size_t key) {
    if (late_allocated) {
        return late_real_exit_boot_services(image, key);
    }
    late_allocated = true;

    size_t size = 0;
    size_t map_key;
    size_t desc_size;
    uint32_t desc_ver;
    bs->get_memory_map(&size, NULL, &map_key, &desc_size, &desc_ver);
    size += 4096;
    uint8_t *map = alloc(size);
    if (map == NULL) {
        return late_real_exit_boot_services(image, key);
    }
    efi_status s = bs->get_memory_map(
        &size, (struct efi_memory_descriptor *)map, &map_key, &desc_size, &desc_ver
    );

    uint64_t lowest = UINT64_MAX;
    for (size_t off = 0; s == EFI_SUCCESS && off + desc_size <= size; off += desc_size) {
        struct efi_memory_descriptor *d = (void *)(map + off);
        uint64_t base = (d->physical_start + TAKEOVER_ALIGN - 1) & ~(uint64_t)(TAKEOVER_ALIGN - 1);
        uint64_t top = d->physical_start + d->number_of_pages * 4096;
        if (d->type == EFI_CONVENTIONAL_MEMORY && base < lowest && base + TAKEOVER_ALIGN <= top) {
            lowest = base;
        }
    }

    if (lowest != UINT64_MAX) {
        // Past takeover:n, if that is in place too.
        efi_allocate_pages allocate = bs->allocate_pages;
        if (real_allocate_pages != NULL) {
            allocate = real_allocate_pages;
        }
        efi_physical_address held = lowest;
        s = allocate(EFI_ALLOCATE_ADDRESS, EFI_ACPI_RECLAIM_MEMORY, TAKEOVER_ALIGN / 4096, &held);
        if (s == EFI_SUCCESS) {
            out("\nK late=%x:%x\n", lowest, (uint64_t)(TAKEOVER_ALIGN / 4096));
        }
    }

    // The allocation makes the map key stale, so the caller asks again.
    return late_real_exit_boot_services(image, key);
}

// ExitBootServices() first allocating 64KiB of ACPI reclaim memory in the
// lowest conventional memory, as firmware may at any time, reported as
// late=BASE:PAGES: lateacpi.
static void cmd_lateacpi(void) {
    late_real_exit_boot_services = bs->exit_boot_services;
    bs->exit_boot_services = late_exit_boot_services;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K lateacpi=0\n");
}

EFI_API static efi_status bad_conin_reset(
    struct efi_simple_text_input_protocol *proto,
    bool extended_verification
) {
    (void)proto;
    (void)extended_verification;
    return EFI_SUCCESS;
}

EFI_API static efi_status bad_conin_read_not_ready(
    struct efi_simple_text_input_protocol *proto,
    struct efi_input_key *key
) {
    (void)proto;
    (void)key;
    return EFI_NOT_READY;
}

EFI_API static efi_status bad_conin_reset_ex(
    struct efi_simple_text_input_ex_protocol *proto,
    bool extended_verification
) {
    (void)proto;
    (void)extended_verification;
    return EFI_SUCCESS;
}

EFI_API static efi_status bad_conin_read_ex_not_ready(
    struct efi_simple_text_input_ex_protocol *proto,
    struct efi_key_data *key_data
) {
    (void)proto;
    (void)key_data;
    return EFI_NOT_READY;
}

EFI_API static efi_status bad_conin_set_state(
    struct efi_simple_text_input_ex_protocol *proto,
    efi_key_toggle_state *toggle_state
) {
    (void)proto;
    (void)toggle_state;
    return EFI_UNSUPPORTED;
}

EFI_API static efi_status bad_conin_reg_notify(
    struct efi_simple_text_input_ex_protocol *proto,
    struct efi_key_data *key_data,
    efi_key_notify_function fn,
    void **notify_handle
) {
    (void)proto;
    (void)key_data;
    (void)fn;
    (void)notify_handle;
    return EFI_UNSUPPORTED;
}

EFI_API static efi_status bad_conin_unreg_notify(
    struct efi_simple_text_input_ex_protocol *proto,
    void *notify_handle
) {
    (void)proto;
    (void)notify_handle;
    return EFI_UNSUPPORTED;
}

EFI_API static void bad_conin_sticky_notify(efi_event event, void *context) {
    (void)context;
    bs->signal_event(event);
}

static struct efi_simple_text_input_protocol bad_conin_sproto = {
    .reset = bad_conin_reset,
    .read_key_stroke = bad_conin_read_not_ready
};

static struct efi_simple_text_input_ex_protocol bad_conin_exproto = {
    .reset = bad_conin_reset_ex,
    .read_key_stroke_ex = bad_conin_read_ex_not_ready,
    .set_state = bad_conin_set_state,
    .register_key_notify = bad_conin_reg_notify,
    .unregister_key_notify = bad_conin_unreg_notify
};

static efi_status replace_input(struct efi_guid *guid, void *replacement) {
    efi_handle h = st->console_in_handle;
    void *iface;
    efi_status s = bs->handle_protocol(h, guid, &iface);
    if (s != EFI_SUCCESS) {
        return s;
    }
    s = bs->reinstall_protocol_interface(h, guid, iface, replacement);
    if (s != EFI_SUCCESS) {
        return s;
    }
    s = bs->handle_protocol(h, guid, &iface);
    if (s != EFI_SUCCESS) {
        return s;
    }
    return iface == replacement ? EFI_SUCCESS : EFI_PROTOCOL_ERROR;
}

static const char *extra_input_mode;

EFI_API static efi_status extra_read_ex(
    struct efi_simple_text_input_ex_protocol *proto,
    struct efi_key_data *data
) {
    (void)proto;
    static bool read_once;
    *data = (struct efi_key_data){ 0 };
    if (!read_once) {
        read_once = true;
        out("K badconin.read=1\n");
        if (sprefix(extra_input_mode, "f3")) {
            data->key.scan_code = EFI_SCAN_F3;
            return EFI_SUCCESS;
        }
    }
    if (sprefix(extra_input_mode, "empty")) {
        return EFI_SUCCESS;
    }
    return sprefix(extra_input_mode, "unsupported") ? EFI_UNSUPPORTED : EFI_NOT_READY;
}

EFI_API static efi_status read_second_entry(
    struct efi_simple_text_input_protocol *proto,
    struct efi_input_key *key
) {
    *key = (struct efi_input_key){ .unicode_char = '2' };
    proto->read_key_stroke = bad_conin_read_not_ready;
    return EFI_SUCCESS;
}

EFI_API static void unused_notify(efi_event event, void *context) {
    (void)event;
    (void)context;
}

// Mode "late" has a device whose event fires until 4 reads found no key, and
// once more 2 seconds later, with a key.
#define LATE_KEY_TICKS 40
static struct efi_simple_text_input_protocol late_input;
static volatile size_t late_empty_reads, late_ticks;

EFI_API static efi_status late_read(
    struct efi_simple_text_input_protocol *proto,
    struct efi_input_key *key
) {
    if (late_ticks >= LATE_KEY_TICKS) {
        return read_second_entry(proto, key);
    }
    late_empty_reads++;
    return EFI_NOT_READY;
}

EFI_API static void late_tick(efi_event event, void *context) {
    (void)event;
    (void)context;
    if (late_empty_reads < 4 || ++late_ticks == LATE_KEY_TICKS) {
        bs->signal_event(late_input.wait_for_key);
    }
}

static efi_status install_late_input(void) {
    struct efi_guid sg = EFI_SIMPLE_TEXT_INPUT_PROTOCOL_GUID;
    late_input = bad_conin_sproto;
    late_input.read_key_stroke = late_read;
    efi_status s = bs->create_event(0, 0, NULL, NULL, &late_input.wait_for_key);
    if (s != EFI_SUCCESS) {
        return s;
    }
    efi_event timer;
    s = bs->create_event(
        EFI_EVT_TIMER | EFI_EVT_NOTIFY_SIGNAL, EFI_TPL_CALLBACK, late_tick, NULL, &timer
    );
    if (s != EFI_SUCCESS) {
        return s;
    }
    // In units of 100ns.
    s = bs->set_timer(timer, EFI_TIMER_PERIODIC, 500000);
    if (s != EFI_SUCCESS) {
        return s;
    }
    efi_handle h = NULL;
    return bs->install_protocol_interface(&h, &sg, EFI_NATIVE_INTERFACE, &late_input);
}

// Mode "esc" has a device with two keys queued, Esc and 2.
EFI_API static efi_status esc_read(
    struct efi_simple_text_input_protocol *proto,
    struct efi_input_key *key
) {
    *key = (struct efi_input_key){ .scan_code = EFI_SCAN_ESC };
    proto->read_key_stroke = read_second_entry;
    return bs->signal_event(proto->wait_for_key);
}

static efi_status install_esc_input(void) {
    struct efi_guid sg = EFI_SIMPLE_TEXT_INPUT_PROTOCOL_GUID;
    static struct efi_simple_text_input_protocol input;
    input = bad_conin_sproto;
    input.read_key_stroke = esc_read;
    efi_status s = bs->create_event(0, 0, NULL, NULL, &input.wait_for_key);
    if (s == EFI_SUCCESS) {
        s = bs->signal_event(input.wait_for_key);
    }
    if (s != EFI_SUCCESS) {
        return s;
    }
    efi_handle h = NULL;
    return bs->install_protocol_interface(&h, &sg, EFI_NATIVE_INTERFACE, &input);
}

// badconin:MODE can replace the console and add an independent device in the
// same boot. The probe stays resident while Limine runs.
static efi_status cmd_badconin(const char *mode) {
    struct efi_guid sg = EFI_SIMPLE_TEXT_INPUT_PROTOCOL_GUID;
    struct efi_guid exg = EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID;
    efi_status s;
    if (sprefix(mode, "dead")) {
        s = bs->create_event(0, 0, NULL, NULL, &bad_conin_sproto.wait_for_key);
        if (s != EFI_SUCCESS) {
            return s;
        }
        bad_conin_exproto.wait_for_key_ex = bad_conin_sproto.wait_for_key;
        s = replace_input(&sg, &bad_conin_sproto);
        if (s != EFI_SUCCESS) {
            return s;
        }
        s = replace_input(&exg, &bad_conin_exproto);
        if (s != EFI_SUCCESS) {
            return s;
        }
        st->con_in = &bad_conin_sproto;
        st->hdr.crc32 = 0;
        uint32_t crc;
        s = bs->calculate_crc32(st, st->hdr.header_size, &crc);
        if (s == EFI_SUCCESS) {
            st->hdr.crc32 = crc;
        }
        return s;
    }
    if (sprefix(mode, "null") || sprefix(mode, "shared")) {
        if (st->con_in == NULL || st->con_in->wait_for_key == NULL) {
            return EFI_NOT_FOUND;
        }
        efi_event event = sprefix(mode, "null") ? NULL : st->con_in->wait_for_key;
        bad_conin_exproto.wait_for_key_ex = event;
        return replace_input(&exg, &bad_conin_exproto);
    }
    if (sprefix(mode, "late")) {
        return install_late_input();
    }
    if (sprefix(mode, "esc")) {
        return install_esc_input();
    }

    static struct efi_simple_text_input_protocol simple;
    static struct efi_simple_text_input_ex_protocol ex;
    simple = bad_conin_sproto;
    ex = bad_conin_exproto;
    extra_input_mode = mode;
    ex.read_key_stroke_ex = extra_read_ex;
    bool once = sprefix(mode, "once") || sprefix(mode, "unsupported");
    bool split = sprefix(mode, "split");
    bool invalid = sprefix(mode, "invalid");
    bool silent = sprefix(mode, "silent");
    if (once || split || invalid || silent) {
        simple.read_key_stroke = read_second_entry;
    } else if (!sprefix(mode, "sticky") && !sprefix(mode, "empty") && !sprefix(mode, "f3")) {
        return EFI_INVALID_PARAMETER;
    }
    if (once) {
        s = bs->create_event(0, 0, NULL, NULL, &simple.wait_for_key);
        if (s == EFI_SUCCESS) {
            s = bs->signal_event(simple.wait_for_key);
        }
    } else {
        s = bs->create_event(
            EFI_EVT_NOTIFY_WAIT, EFI_TPL_CALLBACK, bad_conin_sticky_notify, NULL,
            &simple.wait_for_key
        );
    }
    if (s != EFI_SUCCESS) {
        return s;
    }
    ex.wait_for_key_ex = simple.wait_for_key;
    if (silent) {
        s = bs->create_event(0, 0, NULL, NULL, &ex.wait_for_key_ex);
    } else if (invalid) {
        s = bs->create_event(
            EFI_EVT_NOTIFY_SIGNAL, EFI_TPL_CALLBACK, unused_notify, NULL, &ex.wait_for_key_ex
        );
    }
    if (s != EFI_SUCCESS) {
        return s;
    }
    efi_handle h = NULL;
    s = bs->install_protocol_interface(&h, &exg, EFI_NATIVE_INTERFACE, &ex);
    if (s != EFI_SUCCESS) {
        return s;
    }
    if (split) {
        h = NULL;
    }
    return bs->install_protocol_interface(&h, &sg, EFI_NATIVE_INTERFACE, &simple);
}

#if defined(__aarch64__)
// Where a CPU waits at EL2 for its release address, the pen's first 8 bytes,
// to be written. SCTLR_EL1.M, which resets to an UNKNOWN value on a PE with
// EL2 (Arm ARM, DDI 0487M.d, D24.2.174), is set, with nothing for the MMU to
// walk.
asm (
    ".pushsection .text\n\t"
    ".globl efiprobe_spin_pen\n\t"
    ".globl efiprobe_spin_pen_end\n\t"
    ".balign 8\n\t"
    "efiprobe_spin_pen:\n\t"
    ".quad 0\n\t"
    "mrs x0, currentel\n\t"
    "cmp x0, #(1 << 2)\n\t"
    "b.eq .Lspin_pen_wait\n\t"
    "msr ttbr0_el1, xzr\n\t"
    "msr ttbr1_el1, xzr\n\t"
    "msr tcr_el1, xzr\n\t"
    "mov x0, #0x0801\n\t"
    "movk x0, #0x30d0, lsl #16\n\t"
    "msr sctlr_el1, x0\n\t"
    "isb\n\t"
    ".Lspin_pen_wait:\n\t"
    "wfe\n\t"
    "adr x1, efiprobe_spin_pen\n\t"
    "ldr x0, [x1]\n\t"
    "cbz x0, .Lspin_pen_wait\n\t"
    "br x0\n\t"
    "efiprobe_spin_pen_end:\n\t"
    ".popsection"
);
extern const uint8_t efiprobe_spin_pen[], efiprobe_spin_pen_end[];

// spinpen:ADDRESS[:TYPE] starts the second CPU over PSCI, by SMC, or HVC at
// EL1, in a pen there, as firmware does that has the OS release its CPUs
// through a spin table. Its memory is of that type (hex), or reserved.
static efi_status cmd_spinpen(const char *arg) {
    const char *end;
    efi_physical_address pen = parse_hex(arg, &end);
    uint32_t type = *end == ':' ? (uint32_t)parse_hex(end + 1, NULL) : EFI_RESERVED_MEMORY_TYPE;
    efi_status s = bs->allocate_pages(EFI_ALLOCATE_ADDRESS, type, 1, &pen);
    if (s != EFI_SUCCESS) {
        return s;
    }
    size_t size = (size_t)(efiprobe_spin_pen_end - efiprobe_spin_pen);
    memcpy((void *)(uintptr_t)pen, efiprobe_spin_pen, size);
    // The CPU starts with its caches off.
    for (uintptr_t line = pen; line < pen + 4096; line += 16) {
        asm volatile ("dc cvac, %[line]" :: [line] "r"(line) : "memory");
    }
    asm volatile (
        "dsb sy\n\t"
        "ic iallu\n\t"
        "dsb sy\n\t"
        "isb"
        :
        :
        : "memory"
    );
    uint64_t entry = pen + 8;
    // CPU_ON (Arm PSCI, DEN0022F.b, 5.1.4).
    register uint64_t x0 asm ("x0") = 0xc4000003;
    register uint64_t x1 asm ("x1") = 1;
    register uint64_t x2 asm ("x2") = entry;
    register uint64_t x3 asm ("x3") = 0;
    asm volatile (
        "mrs x4, currentel\n\t"
        "cmp x4, #(1 << 2)\n\t"
        "b.eq 1f\n\t"
        "smc #0\n\t"
        "b 2f\n\t"
        "1:\n\t"
        "hvc #0\n\t"
        "2:"
        : [x0] "+r"(x0), [x1] "+r"(x1), [x2] "+r"(x2), [x3] "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
          "x17", "cc", "memory"
    );
    return x0 == 0 ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}
#endif

// An OS loader's own memory type, UEFI 2.11 section 7.2.1, which no firmware
// allocation shares.
#define MEMATTR_TYPE 0x80000000
#define MEMATTR_PAGES 64

static efi_get_memory_map real_get_memory_map;
static uint64_t memattr_attribute;
static uint32_t memattr_reported_type = EFI_CONVENTIONAL_MEMORY;

static efi_status EFI_API memattr_get_memory_map(
    size_t *size, struct efi_memory_descriptor *map, size_t *key, size_t *desc_size,
    uint32_t *desc_version
) {
    efi_status s = real_get_memory_map(size, map, key, desc_size, desc_version);
    if (s != EFI_SUCCESS) {
        return s;
    }
    for (size_t off = 0; off + *desc_size <= *size; off += *desc_size) {
        struct efi_memory_descriptor *d = (struct efi_memory_descriptor *)((uint8_t *)map + off);
        if (d->type == MEMATTR_TYPE) {
            d->type = memattr_reported_type;
            d->attribute = memattr_attribute;
        }
    }
    return s;
}

// Pages the probe holds that GetMemoryMap() reports as conventional memory
// with these attributes, or as of another type at an address (all hex):
// memattr:ATTRIBUTES[:TYPE:ADDRESS].
static void cmd_memattr(char *arg) {
    const char *end;
    memattr_attribute = parse_hex(arg, &end);
    efi_physical_address base = 0xffffffff;
    uint32_t where = EFI_ALLOCATE_MAX_ADDRESS;
    if (*end == ':') {
        memattr_reported_type = (uint32_t)parse_hex(end + 1, &end);
        base = parse_hex(end + 1, NULL);
        where = EFI_ALLOCATE_ADDRESS;
    }
    efi_status s = bs->allocate_pages(where, (uint32_t)MEMATTR_TYPE, MEMATTR_PAGES, &base);
    if (s != EFI_SUCCESS) {
        out("K memattr=%x\n", (uint64_t)s);
        return;
    }
    real_get_memory_map = bs->get_memory_map;
    bs->get_memory_map = memattr_get_memory_map;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K memattr=%x %x\n", (uint64_t)base, (uint64_t)MEMATTR_PAGES * 4096);
}

static uint32_t retyped_from, retyped_to;

EFI_API static efi_status retyped_get_memory_map(
    size_t *size,
    struct efi_memory_descriptor *map,
    size_t *key,
    size_t *desc_size,
    uint32_t *desc_version
) {
    efi_status status = real_get_memory_map(size, map, key, desc_size, desc_version);
    if (status != EFI_SUCCESS) {
        return status;
    }
    for (size_t offset = 0; offset < *size; offset += *desc_size) {
        struct efi_memory_descriptor *entry = (void *)((uint8_t *)map + offset);
        if (entry->type == retyped_from && (entry->attribute & EFI_MEMORY_WB) != 0) {
            entry->type = retyped_to;
            entry->number_of_pages = retyped_to == UINT32_MAX ? 0 : entry->number_of_pages;
        }
    }
    return EFI_SUCCESS;
}

// retype:FROM:TO has the memory map give memory of one type as another (both
// hex), or leave it out for ffffffff.
static void cmd_retype(const char *arg) {
    const char *end;
    retyped_from = (uint32_t)parse_hex(arg, &end);
    retyped_to = (uint32_t)parse_hex(end + 1, NULL);
    real_get_memory_map = bs->get_memory_map;
    bs->get_memory_map = retyped_get_memory_map;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
}

#if defined(__x86_64__)
#define ADDED_ENTRIES 32
static struct efi_memory_descriptor added_entries[ADDED_ENTRIES];
static size_t added_entry_count;
static efi_get_memory_map unextended_get_memory_map;

EFI_API static efi_status extended_get_memory_map(
    size_t *size,
    struct efi_memory_descriptor *map,
    size_t *key,
    size_t *desc_size,
    uint32_t *desc_version
) {
    size_t room = *size;
    efi_status status = unextended_get_memory_map(size, map, key, desc_size, desc_version);
    if (status != EFI_SUCCESS && status != EFI_BUFFER_TOO_SMALL) {
        return status;
    }

    size_t old_size = *size;
    *size += 2 * added_entry_count * *desc_size;
    if (status != EFI_SUCCESS || *size > room) {
        return EFI_BUFFER_TOO_SMALL;
    }
    *size = old_size;
    for (size_t i = 0; i < added_entry_count; i++) {
        const struct efi_memory_descriptor *added = &added_entries[i];
        uint64_t top = added->physical_start + added->number_of_pages * 4096;
        struct efi_memory_descriptor *entry = NULL;
        for (size_t offset = 0; offset < *size; offset += *desc_size) {
            entry = (void *)((uint8_t *)map + offset);
            if (added->physical_start > entry->physical_start
             && top < entry->physical_start + entry->number_of_pages * 4096) {
                break;
            }
            entry = NULL;
        }
        if (entry != NULL) {
            struct efi_memory_descriptor *rest = (void *)((uint8_t *)map + *size);
            memcpy(rest, entry, *desc_size);
            entry->number_of_pages = (added->physical_start - entry->physical_start) / 4096;
            rest->physical_start = top;
            rest->number_of_pages -= entry->number_of_pages + added->number_of_pages;
            *size += *desc_size;
        }
        struct efi_memory_descriptor *last = (void *)((uint8_t *)map + *size);
        memset(last, 0, *desc_size);
        memcpy(last, added, sizeof(struct efi_memory_descriptor));
        *size += *desc_size;
    }
    return EFI_SUCCESS;
}

// mapentry:TYPE:BASE:PAGES[:ATTRIBUTES] (all hex) adds memory to the memory
// map, uncacheable unless told otherwise, and splits the entry that it is in.
static void cmd_mapentry(const char *arg) {
    if (added_entry_count == ADDED_ENTRIES) {
        out("K error=too many entries\n");
        return;
    }

    const char *end;
    struct efi_memory_descriptor *entry = &added_entries[added_entry_count++];
    entry->type = (uint32_t)parse_hex(arg, &end);
    entry->physical_start = parse_hex(end + 1, &end);
    entry->number_of_pages = parse_hex(end + 1, &end);
    entry->attribute = *end == ':' ? parse_hex(end + 1, NULL) : EFI_MEMORY_UC;
    if (added_entry_count == 1) {
        unextended_get_memory_map = bs->get_memory_map;
        bs->get_memory_map = extended_get_memory_map;
        update_checksum();
    }
}
#endif

// n (hex) single pages, of types that stay apart once boot services are gone
// and so leave a memory map of as many entries: fragment:n.
static void cmd_fragment(char *arg) {
    uint64_t pages = parse_hex(arg, NULL);
    efi_status s = EFI_SUCCESS;
    for (uint64_t i = 0; i < pages && s == EFI_SUCCESS; i++) {
        uint32_t type = i % 2 == 0 ? EFI_LOADER_DATA : EFI_ACPI_RECLAIM_MEMORY;
        efi_physical_address page = 0;
        s = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, type, 1, &page);
    }
    out("K fragment=%x\n", (uint64_t)s);
}

// A Linux random seed table of n (hex) bytes, as an earlier stage would
// leave one.
static void cmd_seedtable(char *arg) {
    uint32_t n = (uint32_t)parse_hex(arg, NULL);
    uint8_t *table = NULL;
    efi_status s = bs->allocate_pool(EFI_ACPI_RECLAIM_MEMORY, 4 + n, (void **)&table);
    if (s != EFI_SUCCESS) {
        out("K seedtable=%x\n", (uint64_t)s);
        return;
    }
    for (int i = 0; i < 4; i++) {
        table[i] = (uint8_t)(n >> (8 * i));
    }
    for (uint32_t i = 0; i < n; i++) {
        table[4 + i] = (uint8_t)(0xa5 ^ i);
    }
    struct efi_guid g = { 0x1ce1e5bc, 0x7ceb, 0x42f2, { 0x81, 0xe5, 0x8a, 0xad, 0xf1, 0x80, 0xf5, 0x7b } };
    out("K seedtable=%x\n", (uint64_t)bs->install_configuration_table(&g, table));
}

// An SMBIOS 3.0 entry point in place of the firmware's, giving a structure
// table at ADDR of SIZE bytes (both hex, as ADDR:SIZE).
static void cmd_smbios3(char *arg) {
    const char *rest;
    uint64_t addr = parse_hex(arg, &rest);
    uint32_t size = *rest == ':' ? (uint32_t)parse_hex(rest + 1, NULL) : 0;
    uint8_t *ep = NULL;
    efi_status s = bs->allocate_pool(EFI_RUNTIME_SERVICES_DATA, 24, (void **)&ep);
    if (s != EFI_SUCCESS) {
        out("K smbios3=%x\n", (uint64_t)s);
        return;
    }
    // DSP0134 3.9.0 section 5.2.2: the anchor, the checksum, the length,
    // version 3.0, entry point revision 1, then the table's size and address.
    memset(ep, 0, 24);
    memcpy(ep, "_SM3_", 5);
    ep[6] = 24;
    ep[7] = 3;
    ep[10] = 1;
    for (int i = 0; i < 4; i++) {
        ep[12 + i] = (uint8_t)(size >> (8 * i));
    }
    for (int i = 0; i < 8; i++) {
        ep[16 + i] = (uint8_t)(addr >> (8 * i));
    }
    uint8_t sum = 0;
    for (int i = 0; i < 24; i++) {
        sum += ep[i];
    }
    ep[5] = (uint8_t)-sum;
    struct efi_guid g = EFI_SMBIOS3_TABLE_GUID;
    out("K smbios3=%x\n", (uint64_t)bs->install_configuration_table(&g, ep));
}

#if defined(__aarch64__)
// Leave Limine the firmware's identity map, but with E2H clear and the root
// above 4 GiB, as on U-Boot. Let EDK II finish in its own regime.
static efi_exit_boot_services nonvhe_real_exit_boot_services;
static efi_physical_address high_root = (uint64_t)1 << 32;

EFI_API static efi_status nonvhe_exit_boot_services(efi_handle image, size_t key) {
    efi_status status = nonvhe_real_exit_boot_services(image, key);
    if (status != EFI_SUCCESS) {
        return status;
    }

    uint64_t ttbr, tcr, sctlr, hcr;
    asm volatile ("mrs %[ttbr], ttbr0_el2" : [ttbr] "=r"(ttbr) :: "memory");
    asm volatile ("mrs %[tcr], tcr_el2" : [tcr] "=r"(tcr) :: "memory");
    asm volatile ("mrs %[sctlr], sctlr_el2" : [sctlr] "=r"(sctlr) :: "memory");
    asm volatile ("mrs %[hcr], hcr_el2" : [hcr] "=r"(hcr) :: "memory");
    // EDK II uses a page-aligned 4 KiB root on the Cortex-A76.
    memcpy((void *)high_root, (void *)(uintptr_t)(ttbr & 0x0000fffffffff000), 4096);

    // Keep TTBR0's size and attributes, set PS to 40 bits and both RES1 bits.
    tcr = (tcr & 0xffff) | 0x80820000;
    hcr &= ~(((uint64_t)1 << 34) | (1 << 27));
    asm volatile (
        "msr daifset, #15\n\t"
        "dsb sy\n\t"
        "msr sctlr_el2, %[off]\n\t"
        "isb\n\t"
        "msr hcr_el2, %[hcr]\n\t"
        "isb\n\t"
        "msr ttbr0_el2, %[root]\n\t"
        "msr tcr_el2, %[tcr]\n\t"
        "isb\n\t"
        "tlbi alle2\n\t"
        "dsb nsh\n\t"
        "isb\n\t"
        "msr sctlr_el2, %[on]\n\t"
        "isb"
        :
        : [off] "r"(sctlr & ~(uint64_t)1), [on] "r"(sctlr), [hcr] "r"(hcr), [root] "r"(high_root),
          [tcr] "r"(tcr)
        : "memory"
    );
    return EFI_SUCCESS;
}

static void cmd_nonvhe(void) {
    efi_status status = bs->allocate_pages(EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, 1, &high_root);
    if (status != EFI_SUCCESS) {
        return;
    }
    nonvhe_real_exit_boot_services = bs->exit_boot_services;
    bs->exit_boot_services = nonvhe_exit_boot_services;
    bs->hdr.crc32 = 0;
    uint32_t crc = 0;
    bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
    bs->hdr.crc32 = crc;
    out("K nonvhe.root=%x\n", (uint64_t)high_root);
}
#endif

// SMBIOS 3.0 Type 11 carries the config as a single OEM string. The probe
// command encodes spaces as underscores and newlines as semicolons.
static void cmd_smbioscfg(char *arg) {
    static const char prefix[] = "limine:config:";
    size_t plen = sizeof(prefix) - 1;
    size_t alen = slen(arg);
    size_t table_size = 5 + plen + alen + 2 + 6;
    uint8_t *table = NULL;
    uint8_t *ep = NULL;
    if (bs->allocate_pool(EFI_RUNTIME_SERVICES_DATA, table_size, (void **)&table) != EFI_SUCCESS
     || bs->allocate_pool(EFI_RUNTIME_SERVICES_DATA, 24, (void **)&ep) != EFI_SUCCESS) {
        out("K smbioscfg=alloc_error\n");
        return;
    }
    memset(table, 0, table_size);
    table[0] = 11;
    table[1] = 5;
    table[2] = 1;
    table[4] = 1;
    memcpy(table + 5, prefix, plen);
    for (size_t i = 0; i < alen; i++) {
        switch (arg[i]) {
            case '_': {
                table[5 + plen + i] = ' ';
                break;
            }
            case ';': {
                table[5 + plen + i] = '\n';
                break;
            }
            default: {
                table[5 + plen + i] = (uint8_t)arg[i];
                break;
            }
        }
    }
    uint8_t *end = table + 5 + plen + alen + 2;
    end[0] = 127;
    end[1] = 4;
    end[2] = 2;
    memset(ep, 0, 24);
    memcpy(ep, "_SM3_", 5);
    ep[6] = 24;
    ep[7] = 3;
    ep[10] = 1;
    uint64_t addr = (uint64_t)(uintptr_t)table;
    for (size_t i = 0; i < 4; i++) {
        ep[12 + i] = (uint8_t)(table_size >> (8 * i));
    }
    for (size_t i = 0; i < 8; i++) {
        ep[16 + i] = (uint8_t)(addr >> (8 * i));
    }
    uint8_t sum = 0;
    for (size_t i = 0; i < 24; i++) {
        sum += ep[i];
    }
    ep[5] = (uint8_t)-sum;
    struct efi_guid g = EFI_SMBIOS3_TABLE_GUID;
    out("K smbioscfg=%x\n", (uint64_t)bs->install_configuration_table(&g, ep));
}

#if defined(__riscv)
// Translation off, as some RISC-V firmware runs: the firmware's identity map
// leaves every address the same without it.
static void cmd_satpoff(void) {
    asm volatile ("csrw satp, zero\n\tsfence.vma" ::: "memory");
    out("K satpoff=0\n");
}
#endif

static char cmdbuf[4096];

static size_t read_cmd_file(void) {
    struct efi_guid sfsg = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    struct efi_simple_file_system_protocol *sfs = NULL;
    if (loaded->device_handle == NULL
     || bs->handle_protocol(loaded->device_handle, &sfsg, (void **)&sfs) != EFI_SUCCESS) {
        return 0;
    }
    struct efi_file_protocol *root = NULL, *f = NULL;
    if (sfs->open_volume(sfs, &root) != EFI_SUCCESS) {
        return 0;
    }
    if (root->open(root, &f, L"efiprobe.cmd", EFI_FILE_MODE_READ, 0) != EFI_SUCCESS) {
        return 0;
    }
    size_t size = sizeof(cmdbuf) - 1;
    f->read(f, &size, cmdbuf);
    f->close(f);
    root->close(root);
    cmdbuf[size] = 0;
    return size;
}

efi_status efi_main(efi_handle image, struct efi_system_table *system_table) {
    st = system_table;
    bs = st->boot_services;
    rt = st->runtime_services;
    self = image;
    struct efi_guid lig = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    bs->handle_protocol(image, &lig, (void **)&loaded);
#if !defined(__x86_64__) && !defined(__i386__)
    struct efi_guid sg = EFI_SERIAL_IO_PROTOCOL_GUID;
    if (bs->locate_protocol(&sg, NULL, (void **)&serial) != EFI_SUCCESS) {
        serial = NULL;
    }
#endif

    size_t n = 0;
    if (loaded->load_options != NULL && loaded->load_options_size >= 2) {
        uint16_t *o = loaded->load_options;
        for (size_t i = 0; i < loaded->load_options_size / 2 && o[i] != 0 && n + 1 < sizeof(cmdbuf); i++) {
            cmdbuf[n++] = o[i] < 0x80 ? (char)o[i] : '?';
        }
        cmdbuf[n] = 0;
    }
    if (n == 0) {
        n = read_cmd_file();
    }

    out("\nB EFIPROBE\n");
    char *p = cmdbuf;
    while (*p != 0) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
            p++;
        }
        if (*p == 0) {
            break;
        }
        char *tok = p;
        while (*p != 0 && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') {
            p++;
        }
        if (*p != 0) {
            *p++ = 0;
        }
        if (sprefix(tok, "name:")) {
            out("K name=%e\n", tok + 5);
        } else if (sprefix(tok, "info")) {
            cmd_info();
        } else if (sprefix(tok, "fakegop:")) {
            cmd_fakegop(tok + 8);
        } else if (sprefix(tok, "gop")) {
            cmd_gop();
        } else if (sprefix(tok, "time")) {
            cmd_time();
        } else if (sprefix(tok, "tables")) {
            cmd_tables();
        } else if (sprefix(tok, "memmap")) {
            cmd_memmap();
        } else if (sprefix(tok, "blockio")) {
            cmd_blockio();
        } else if (sprefix(tok, "var:")) {
            cmd_var(tok + 4);
        } else if (sprefix(tok, "vendor:")) {
            cmd_vendor_vars(tok + 7);
        } else if (sprefix(tok, "setvar:")) {
            cmd_setvar(tok + 7);
        } else if (sprefix(tok, "addboot:")) {
            cmd_addboot(tok + 8);
        } else if (sprefix(tok, "pointers:")) {
            cmd_pointers(tok + 9);
        } else if (sprefix(tok, "uninstall:")) {
            cmd_uninstall(tok + 10);
        } else if (sprefix(tok, "dtb:")) {
            cmd_dtb(tok + 4);
        } else if (sprefix(tok, "seedtable:")) {
            cmd_seedtable(tok + 10);
        } else if (sprefix(tok, "memattr:")) {
            cmd_memattr(tok + 8);
        } else if (sprefix(tok, "retype:")) {
            cmd_retype(tok + 7);
        } else if (sprefix(tok, "fragment:")) {
            cmd_fragment(tok + 9);
        } else if (sprefix(tok, "smbios3:")) {
            cmd_smbios3(tok + 8);
        } else if (sprefix(tok, "wdfail")) {
            cmd_wdfail();
        } else if (sprefix(tok, "settimerfail")) {
            real_set_timer = bs->set_timer;
            bs->set_timer = failing_input_timer;
            bs->hdr.crc32 = 0;
            uint32_t crc;
            efi_status status = bs->calculate_crc32(bs, bs->hdr.header_size, &crc);
            if (status != EFI_SUCCESS) {
                return status;
            }
            bs->hdr.crc32 = crc;
        } else if (sprefix(tok, "ebsfail:")) {
            cmd_ebsfail(tok + 8);
        } else if (sprefix(tok, "loadimagefail:")) {
            cmd_loadimagefail(tok + 14);
        } else if (sprefix(tok, "freelog")) {
            cmd_freelog();
        } else if (sprefix(tok, "resetlog")) {
            cmd_resetlog();
        } else if (sprefix(tok, "nolow")) {
            // The next chain: loads its image above 4GiB.
            nolow = true;
        } else if (sprefix(tok, "freestrict")) {
            cmd_freestrict();
#if defined(__x86_64__)
        } else if (sprefix(tok, "unmapfree")) {
            // The image that chain: starts finds no free memory mapped,
            // reported as "K unmapped.touched=ADDRESS" where it touches it,
            // and what it allocates is not executable, but for unmapfree:x.
            unmaps_free = true;
            maps_executable = tok[9] == ':';
        } else if (sprefix(tok, "unmaptables")) {
            // The page tables are unmapped too, but for the top-level one.
            unmaps_free = true;
            unmaps_tables = true;
#endif
        } else if (sprefix(tok, "takeover:")) {
            cmd_takeover(tok + 9);
        } else if (sprefix(tok, "lateacpi")) {
            cmd_lateacpi();
        } else if (sprefix(tok, "faketcg2:")) {
            cmd_faketcg2(tok + 9);
        } else if (sprefix(tok, "fakecc:")) {
            cmd_fakecc(tok + 7);
        } else if (sprefix(tok, "fakedisk:")) {
            cmd_fakedisk(tok + 9);
#if defined(__aarch64__)
        } else if (sprefix(tok, "nonvhe")) {
            cmd_nonvhe();
#endif
        } else if (sprefix(tok, "fakesb:")) {
            fake_sb_case = (unsigned int)parse_hex(tok + 7, NULL);
        } else if (sprefix(tok, "fakeimage:")) {
            fake_image_mode = (uint32_t)parse_hex(tok + 10, NULL);
        } else if (sprefix(tok, "locfail:")) {
            fake_locate_fail = (uint32_t)parse_hex(tok + 8, NULL);
        } else if (sprefix(tok, "orphan")) {
            orphan_image = true;
        } else if (sprefix(tok, "smbioscfg:")) {
            cmd_smbioscfg(tok + 10);
        } else if (sprefix(tok, "readtpm")) {
            cmd_readtpm();
#if defined(__riscv)
        } else if (sprefix(tok, "satpoff")) {
            cmd_satpoff();
#endif
#if defined(__aarch64__)
        } else if (sprefix(tok, "spinpen:")) {
            out("K spinpen=%x\n", (uint64_t)cmd_spinpen(tok + 8));
#endif
#if defined(__x86_64__)
        } else if (sprefix(tok, "mapentry:")) {
            cmd_mapentry(tok + 9);
        } else if (sprefix(tok, "ghcbnx")) {
            cmd_ghcbnx();
        } else if (sprefix(tok, "unmap:")) {
            cmd_unmap(tok + 6);
        } else if (sprefix(tok, "unmapgop")) {
            cmd_unmapgop();
        } else if (sprefix(tok, "pagetables")) {
            // The page tables are reported for the image that chain: starts,
            // as "K pagetables.TAG=", with a TAG of before, menu, or after.
            tells_tables = true;
        } else if (sprefix(tok, "fbmap:")) {
            cmd_fbmap(tok + 6);
        } else if (sprefix(tok, "la57")) {
            cmd_la57();
        } else if (sprefix(tok, "refusetable:")) {
            cmd_refusetable(tok + 12);
        } else if (sprefix(tok, "hostcpuid:")) {
            cmd_hostcpuid(tok + 10);
        } else if (sprefix(tok, "hostports")) {
            cmd_hostports();
        } else if (sprefix(tok, "hostmsr:")) {
            cmd_hostmsr(tok + 8);
        } else if (sprefix(tok, "hostghcb")) {
            cmd_hostghcb(tok + 8);
        } else if (sprefix(tok, "ebsunmap:")) {
            cmd_ebsunmap(tok + 9);
        } else if (sprefix(tok, "ebsghcb")) {
            cmd_ebsghcb();
        } else if (sprefix(tok, "ebsignore")) {
            cmd_ebsignore();
        } else if (sprefix(tok, "farfacs:")) {
            cmd_farfacs(tok + 8);
        } else if (sprefix(tok, "ebsiommu")) {
            cmd_ebsiommu(tok + 8);
        } else if (sprefix(tok, "ebspending:")) {
            cmd_ebspending(tok + 11);
        } else if (sprefix(tok, "snpaccept:")) {
            cmd_snpaccept(tok + 10);
        } else if (sprefix(tok, "svsmloses:")) {
            cmd_svsmloses(tok + 10);
        } else if (sprefix(tok, "svsmhidden")) {
            cmd_svsmhidden();
        } else if (sprefix(tok, "svsm")) {
            cmd_svsm();
        } else if (sprefix(tok, "tdaccept:")) {
            cmd_tdaccept(tok + 9);
#endif
#if defined(__x86_64__) || defined(__i386__)
        } else if (sprefix(tok, "msr:")) {
            cmd_msr(tok + 4);
        } else if (sprefix(tok, "wrmsr:")) {
            cmd_wrmsr(tok + 6);
        } else if (sprefix(tok, "vtdon")) {
            cmd_vtdon();
        } else if (sprefix(tok, "amdvion")) {
            cmd_amdvion();
        } else if (sprefix(tok, "madtnmi:")) {
            cmd_madtnmi(tok + 8);
        } else if (sprefix(tok, "fakeiommu:")) {
            cmd_fakeiommu(tok + 10);
        } else if (sprefix(tok, "iommuat:")) {
            cmd_iommuat(tok + 8);
        } else if (sprefix(tok, "deadiommu:")) {
            cmd_deadiommu(tok + 10);
#else
        } else if (sprefix(tok, "svamfail")) {
            cmd_svamfail();
#endif
        } else if (sprefix(tok, "chain:")) {
            cmd_chain(tok + 6);
        } else if (sprefix(tok, "stall:")) {
            bs->stall((size_t)parse_hex(tok + 6, NULL) * 1000);
        } else if (sprefix(tok, "exit:")) {
            return cmd_exit(tok + 5);
        } else if (sprefix(tok, "badconin:")) {
            efi_status status = cmd_badconin(tok + 9);
            out("K badconin.%s=%x\n", tok + 9, (uint64_t)status);
        } else if (sprefix(tok, "reset:")) {
            out("E DONE\n");
            uint32_t t = EFI_RESET_WARM;
            if (sprefix(tok + 6, "cold")) {
                t = EFI_RESET_COLD;
            } else if (sprefix(tok + 6, "shutdown")) {
                t = EFI_RESET_SHUTDOWN;
            }
            rt->reset_system(t, EFI_SUCCESS, 0, NULL);
        } else if (sprefix(tok, "hang")) {
            out("E DONE\n");
            for (;;) {
                bs->stall(1000000);
            }
        } else {
            out("K error=unknown command %e\n", tok);
        }
    }
    out("E DONE\n");
    return EFI_SUCCESS;
}
