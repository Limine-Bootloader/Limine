#include <stddef.h>
#include <stdbool.h>
#include <lib/smbios.h>
#include <lib/config.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/getchar.h>
#include <mm/pmm.h>
#include <fs/file.h>
#include <lib/print.h>
#include <pxe/tftp.h>
#include <crypt/hash.h>
#include <lib/tpm.h>
#include <lib/utf.h>
#include <sys/cpu.h>

#define CONFIG_B2SUM_SIGNATURE "++CONFIG_B2SUM_SIGNATURE++"
#define CONFIG_B2SUM_EMPTY \
    "0000000000000000000000000000000000000000000000000000000000000000" \
    "0000000000000000000000000000000000000000000000000000000000000000" \
    "0000000000000000000000000000000000000000000000000000000000000000" \
    "0000000000000000000000000000000000000000000000000000000000000000"

const char *config_b2sum = CONFIG_B2SUM_SIGNATURE CONFIG_B2SUM_EMPTY;

#define SEPARATOR '\n'

bool config_ready = false;
bool config_authenticated = false;
no_unwind bool bad_config = false;

static char *config_addr;

#if defined(UEFI)
// Snapshot of the on-disk config bytes, kept across the in-place mutations
// in init_config so the menu can measure them once measured_boot is known.
static char *config_raw_addr;
static size_t config_raw_size;

const char *config_get_raw(size_t *size_out) {
    *size_out = config_raw_size;
    return config_raw_addr;
}
#endif

#if defined(UEFI)

#define EFI_APP_PATH_LEN 128
static char efi_app_path[EFI_APP_PATH_LEN] = { 0 };

static bool init_efi_app_path(size_t *len_out) {
    efi_status status;
    struct efi_loaded_image_protocol *loaded_image;
    struct efi_device_path_protocol *path;
    uint16_t path_units[EFI_APP_PATH_LEN];
    size_t len = 0, dir_len = 0;

    struct efi_guid loaded_image_protocol_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;

    status = gBS->handle_protocol(efi_image_handle, &loaded_image_protocol_guid,
                                 (void **)&loaded_image);
    if (status != 0) {
        return false;
    }

    // NULL for an image loaded from a buffer without a device path.
    path = loaded_image->file_path;
    if (path == NULL) {
        return false;
    }

    while (!(path->type == EFI_END_DEVICE_PATH_TYPE && path->sub_type == EFI_END_ENTIRE_DEVICE_PATH_SUBTYPE)) {
        if (path->type == EFI_MEDIA_DEVICE_PATH && path->sub_type == EFI_MEDIA_FILEPATH_DP) {
            goto found;
        }

        uint16_t node_length = efi_device_path_node_length(path);
        if (node_length < 4) {
            return false;
        }
        path = (void *)path + node_length;
    }

    return false;

found:
    // A file path may span several consecutive EFI_MEDIA_FILEPATH_DP nodes;
    // walk them all, bounding each scan by the node length, and keep the
    // directory.
    while (path->type == EFI_MEDIA_DEVICE_PATH && path->sub_type == EFI_MEDIA_FILEPATH_DP) {
        uint16_t node_length = efi_device_path_node_length(path);
        if (node_length < 4) {
            return false;
        }

        // Nodes may start at any byte boundary (UEFI 2.11 section 10.3.1).
        uint8_t *node_path = (uint8_t *)path + 4;
        size_t node_chars = (node_length - 4) / 2;

        // A node boundary separates path components (UEFI 2.11 section
        // 10.3.5.4).
        bool separator = len != 0;

        for (size_t i = 0; i < node_chars; i++) {
            uint16_t c = node_path[i * 2] | (node_path[i * 2 + 1] << 8);
            if (c == 0) {
                break;
            }
            if (c == L'\\' || c == L'/') {
                separator = true;
                continue;
            }
            if (len + separator >= EFI_APP_PATH_LEN - 1) {
                // A directory cut short would be another directory, so only
                // the file name may be.
                if (separator) {
                    return false;
                }
                continue;
            }
            if (separator) {
                path_units[len++] = L'/';
                dir_len = len;
                separator = false;
            }
            path_units[len++] = c;
        }

        path = (void *)path + node_length;
    }

    if (dir_len == 0) {
        efi_app_path[0] = '/';
        efi_app_path[1] = 0;
        dir_len = 1;
    } else if (!utf16_to_utf8(efi_app_path, EFI_APP_PATH_LEN, path_units, dir_len, &dir_len)) {
        return false;
    }

    if (len_out != NULL) {
        *len_out = dir_len;
    }

    return true;
}
#endif

int init_config_disk(struct volume *part) {
#if defined(UEFI)
    bool use_default_efi_search_path = false;

    size_t len;
    if (!init_efi_app_path(&len)) {
        use_default_efi_search_path = true;
    } else {
        if (len > sizeof(efi_app_path) - sizeof("limine.conf")) {
            use_default_efi_search_path = true;
        } else {
            strcpy(efi_app_path + len, "limine.conf");
        }
    }
#endif

    struct file_handle *f;

    bool old_cif = case_insensitive_fopen;
    case_insensitive_fopen = true;
    if (
     false
#if defined(UEFI)
     || (f = fopen(part, use_default_efi_search_path ? "/EFI/BOOT/limine.conf" : efi_app_path)) != NULL
#endif
     || (f = fopen(part, "/boot/limine/limine.conf")) != NULL
     || (f = fopen(part, "/boot/limine.conf")) != NULL
     || (f = fopen(part, "/limine/limine.conf")) != NULL
     || (f = fopen(part, "/limine.conf")) != NULL
    ) {
        goto opened;
    }

    case_insensitive_fopen = old_cif;
    return -1;

opened:
    case_insensitive_fopen = old_cif;

    if (f->size > SIZE_MAX - 2) {
        panic(false, "Config file too large");
    }
    size_t config_size = f->size + 2;
    config_addr = ext_mem_alloc(config_size);

    if (fread(f, config_addr, 0, f->size) != f->size) {
        fclose(f);
        panic(false, "config: Short read of configuration file");
    }
    fclose(f);

    return init_config(config_size);
}

bool init_config_smbios(void) {
    struct smbios_walk walk;
    if (!smbios_walk_start(&walk)) {
        return false;
    }

    struct smbios_struct_header *hdr;
    size_t struct_size;
    while ((hdr = smbios_walk_next(&walk, &struct_size)) != NULL) {
        if (hdr->type == 11 && hdr->length >= sizeof(struct smbios_struct_header)) {
            const char *string_data = (void *)((uintptr_t) hdr + hdr->length);
            size_t string_area_size = struct_size - hdr->length;

            size_t prefix_len = sizeof("limine:config:") - 1;
            if (string_area_size > prefix_len && !strncmp(string_data, "limine:config:", prefix_len)) {
                size_t total_len = strnlen(string_data, string_area_size);
                if (total_len > prefix_len) {
                    size_t config_size = total_len - prefix_len + 2;
                    config_addr = ext_mem_alloc(config_size);
                    memcpy(config_addr, &string_data[prefix_len], config_size - 1);
                    config_addr[config_size - 1] = '\0';
                    return !init_config(config_size);
                }
            }
        }
    }

    return false;
}

#define MAX_MENU_NESTING 64

static struct menu_entry *create_menu_tree(void) {
    struct menu_entry *root = NULL;
    struct menu_entry *last_at_depth[MAX_MENU_NESTING + 2] = {0};

    char *p = config_addr;
    if (p == NULL) {
        return NULL;
    }

    while (*p != '\0') {
        if (*p == '/' && (p == config_addr || *(p - 1) == '\n')) {
            break;
        }
        p++;
    }

    if (*p == '\0') {
        return NULL;
    }

    // One allocation for all the entries, as each of its own takes a page.
    size_t entry_count = 1;
    for (char *q = p + 1; *q != '\0'; q++) {
        if (*q == '/' && *(q - 1) == '\n') {
            entry_count++;
        }
    }
    struct menu_entry *entries = ext_mem_alloc_counted(entry_count, sizeof(struct menu_entry));
    size_t entries_used = 0;

    if (p > config_addr) {
        *(p - 1) = '\0';
    }

    while (*p != '\0') {
        size_t depth = 0;
        while (*p == '/') {
            depth++;
            p++;
        }

        if (depth > MAX_MENU_NESTING) {
            bad_config = true;
            panic(true, "config: Menu nesting too deep (max %u)", MAX_MENU_NESTING);
        }

        if (depth > 1 && last_at_depth[depth - 1] == NULL) {
            bad_config = true;
            panic(true, "config: Malformed config file. Parentless child.");
        }

        bool default_expanded = (*p == '+');
        if (default_expanded) {
            p++;
        }

        while (*p == ' ' || *p == '\t') {
            p++;
        }

        char *name = p;
        while (*p != '\n' && *p != '\0') {
            p++;
        }
        if (*p == '\n') {
            *p = '\0';
            p++;
        }

        char *body = "";
        if (*p != '/') {
            body = p;
            while (*p != '\0') {
                if (*p == '/' && *(p - 1) == '\n') {
                    break;
                }
                p++;
            }

            if (p > body && *(p - 1) == '\n') {
                *(p - 1) = '\0';
            }
        }

        struct menu_entry *entry = &entries[entries_used++];
        entry->name = name;
        entry->body = body;
        entry->parent = last_at_depth[depth - 1];
        entry->expanded = default_expanded;

        if (entry->parent != NULL) {
            if (entry->parent->sub == NULL) {
                entry->parent->sub = entry;
            }
        }

        if (last_at_depth[depth] != NULL && last_at_depth[depth]->parent == entry->parent) {
            last_at_depth[depth]->next = entry;
        } else if (depth == 1 && root == NULL) {
            root = entry;
        }

        last_at_depth[depth] = entry;
        for (size_t d = depth + 1; d <= MAX_MENU_NESTING; d++) {
            last_at_depth[d] = NULL;
        }
    }

    return root;
}

struct menu_entry *menu_tree = NULL;

struct expansion {
    const char *reference;
    const char *value;
};

// Returns the size of the config with its built-in expansions made, and stores
// the result in out unless out is NULL.
static size_t expand_builtins(char *out) {
    struct expansion expansions[] = {
        { "${ARCH}", current_arch() },
        { "${FW_TYPE}", current_firmware() },
        { "${LOADER_ARCH}", loader_arch() }
    };
    size_t size = 0;

    for (const char *p = config_addr; *p != '\0'; ) {
        const char *text = p;
        size_t text_len = 1;
        size_t source_len = 1;

        for (size_t i = 0; *p == '$' && i < SIZEOF_ARRAY(expansions); i++) {
            size_t reference_len = strlen(expansions[i].reference);
            if (strncmp(p, expansions[i].reference, reference_len) == 0) {
                text = expansions[i].value;
                text_len = strlen(text);
                source_len = reference_len;
                break;
            }
        }

        if (out != NULL) {
            memcpy(out + size, text, text_len);
        }
        size += text_len;
        p += source_len;
    }

    if (out != NULL) {
        out[size] = '\0';
    }
    return size + 1;
}

static const char *enrolled_checksum(void) {
    return config_b2sum + sizeof(CONFIG_B2SUM_SIGNATURE) - 1;
}

bool config_checksum_enrolled(void) {
    return !hash_enrolled_empty(enrolled_checksum());
}

int init_config(size_t config_size) {
    if (config_checksum_enrolled()) {
        editor_enabled = false;

        struct hash_reference ref;
        uint8_t out_buf[HASH_MAX_BYTES];

        if (!hash_reference_from_enrolled(&ref, enrolled_checksum())) {
            panic(false, "!!! INVALID CHARACTER IN CONFIG CHECKSUM !!!");
        }

        hash_buffer(ref.type, out_buf, ref.digest_size, config_addr, config_size - 2);

        if (memcmp(ref.digest, out_buf, ref.digest_size) != 0) {
            panic(false, "!!! CHECKSUM MISMATCH FOR CONFIG FILE !!!");
        }
        config_authenticated = true;
    }

#if defined(UEFI)
    // Snapshot the raw bytes; the menu measures them once measured_boot
    // is final.
    config_raw_size = config_size - 2;
    config_raw_addr = ext_mem_alloc(config_raw_size);
    memcpy(config_raw_addr, config_addr, config_raw_size);
#endif

    // add trailing newline if not present
    config_addr[config_size - 2] = '\n';
    config_addr[config_size - 1] = '\0';

    size_t write = 0;
    bool at_line_start = true;
    for (size_t read = 0; read < config_size - 1; read++) {
        char c = config_addr[read];

        if (c == '\r') {
            continue;
        }

        if (at_line_start && (c == ' ' || c == '\t')) {
            continue;
        }

        if (c == '\n') {
            while (write > 0 && (config_addr[write - 1] == ' ' || config_addr[write - 1] == '\t')) {
                write--;
            }
            at_line_start = true;
        } else {
            at_line_start = false;
        }

        config_addr[write++] = c;
    }

    while (write > 0 && (config_addr[write - 1] == ' ' || config_addr[write - 1] == '\t')) {
        write--;
    }
    config_addr[write] = '\0';

    if (memchr(config_addr, '$', write) != NULL) {
        char *expanded = ext_mem_alloc(expand_builtins(NULL));
        expand_builtins(expanded);
        pmm_free(config_addr, config_size);
        config_addr = expanded;
    }

    config_ready = true;

    menu_tree = create_menu_tree();

    return 0;
}

static const char *lastkey;

struct value_buf {
    char *data;
    size_t size;
};

static char *value_buf_set(struct value_buf *buf, const char *value, size_t len) {
    if (len >= buf->size) {
        buf->data = pmm_realloc(buf->data, buf->size, len + 1);
        buf->size = len + 1;
    }
    memcpy(buf->data, value, len);
    buf->data[len] = '\0';
    return buf->data;
}

struct conf_tuple config_get_tuple(const char *config, size_t index,
                                   const char *key1, const char *key2) {
    // Each call reuses the buffers for return values. Callers must copy the
    // result if they need persistence across calls.
    static struct value_buf value1_buf, value2_buf;

    struct conf_tuple conf_tuple;

    char *tmp = config_get_value(config, index, key1);
    if (tmp == NULL) {
        return (struct conf_tuple){0};
    }
    conf_tuple.value1 = value_buf_set(&value1_buf, tmp, strlen(tmp));

    const char *lk1 = lastkey;

    tmp = config_get_value(lk1, 0, key2);
    if (tmp != NULL) {
        conf_tuple.value2 = value_buf_set(&value2_buf, tmp, strlen(tmp));
    } else {
        conf_tuple.value2 = NULL;
    }

    const char *lk2 = lastkey;

    const char *next_value1 = config_get_value(config, index + 1, key1);

    const char *lk3 = lastkey;

    if (conf_tuple.value2 != NULL && next_value1 != NULL) {
        if ((uintptr_t)lk2 > (uintptr_t)lk3) {
            conf_tuple.value2 = NULL;
        }
    }

    return conf_tuple;
}

char *config_get_value(const char *config, size_t index, const char *key) {
    // Each call reuses the buffer for return values. Callers must copy the
    // result if they need persistence across calls.
    static struct value_buf buf;

    if (!key || !config_ready)
        return NULL;

    if (config == NULL)
        config = config_addr;

    // config_ready does not imply a config file was loaded: the blank entry
    // editor sets it with config_addr still unset.
    if (config == NULL)
        return NULL;

    size_t key_len = strlen(key);

    for (size_t i = 0; config[i]; i++) {
        if (!strncasecmp(&config[i], key, key_len) && config[i + key_len] == ':') {
            if (i && config[i - 1] != SEPARATOR)
                continue;
            if (index--)
                continue;
            i += key_len + 1;
            while (config[i] == ' ' || config[i] == '\t') {
                i++;
            }
            size_t value_len;
            for (value_len = 0;
                 config[i + value_len] != SEPARATOR && config[i + value_len];
                 value_len++);
            lastkey = config + i;
            return value_buf_set(&buf, config + i, value_len);
        }
    }

    return NULL;
}
