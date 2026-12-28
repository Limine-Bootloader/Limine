#ifndef LIB__CONFIG_H
#define LIB__CONFIG_H

#include <stddef.h>
#include <stdbool.h>
#include <lib/part.h>

extern bool config_ready;
extern bool config_authenticated;
extern bool bad_config;

struct menu_entry {
    char *name;
    struct menu_entry *parent;
    struct menu_entry *sub;
    bool expanded;
    char *body;
    struct menu_entry *next;
    bool skipped_computed;
    bool skipped;
    bool dup_index_computed;
    size_t dup_index;
#if defined(UEFI)
    const char *bli_id;
    size_t bli_last_suffix;
#endif
};

struct conf_tuple {
    char *value1;
    char *value2;
};

extern struct menu_entry *menu_tree;

int init_config_disk(struct volume *part);
bool init_config_smbios(void);
int init_config(size_t config_size);
// Whether a checksum for the config is enrolled in the executable.
bool config_checksum_enrolled(void);

#if defined(UEFI)
const char *config_get_raw(size_t *size_out);
#endif

char *config_get_value(const char *config, size_t index, const char *key);
struct conf_tuple config_get_tuple(const char *config, size_t index,
                                   const char *key1, const char *key2);

#endif
