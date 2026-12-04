#ifndef PILOT_SDK_H
#define PILOT_SDK_H

#include "pilot_config.h"
#include "pilot_cpmem_alloc.h"
#include <stdio.h>

enum { PILOT_CONFIG_TEXT_CAPACITY = 256 };

typedef struct {
    const char *key;
    size_t offset;
    int fallback;
    int min;
    int max;
} PilotConfigInt;

#define PILOT_CONFIG_INT(type, member, fallback, min, max) \
    { #member, offsetof(type, member), (fallback), (min), (max) }

typedef struct {
    const PilotConfigInt *fields;
    size_t count;
    size_t object_size;
    size_t text_capacity; /* including NUL; used for both load and save */
} PilotConfigSchema;

#define PILOT_CONFIG_SCHEMA(type, fields, capacity) \
    { (fields), sizeof(fields) / sizeof((fields)[0]), sizeof(type), (capacity) }

typedef struct PilotConfigService PilotConfigService;
struct PilotConfigService {
    const PilotApi *api;
    PilotStatus (*load)(const PilotConfigService *, const char *, void *, const PilotConfigSchema *);
    PilotStatus (*save)(const PilotConfigService *, const char *, const void *, const PilotConfigSchema *);
};

typedef struct {
    const PilotConfigService *config;
    const PilotCpMemService *cpmem;
    PilotConfigService config_storage;
    PilotCpMemService cpmem_storage;
    PilotCpCaveService cave_storage;
} PilotSdk;

static inline int pilot_config_schema_valid(const PilotConfigSchema *schema) {
    if (!schema || !schema->fields || !schema->count || schema->object_size < sizeof(int) ||
        schema->text_capacity < 2 || schema->text_capacity > PILOT_CONFIG_TEXT_CAPACITY)
        return 0;
    for (size_t i = 0; i < schema->count; ++i) {
        const PilotConfigInt *field = &schema->fields[i];
        if (!field->key || !*field->key || strpbrk(field->key, "=\r\n") ||
            field->offset > schema->object_size - sizeof(int) ||
            field->fallback < field->min || field->fallback > field->max)
            return 0;
    }
    return 1;
}

/* Apply defaults for missing/invalid keys, even on read failure.
 * The return value still distinguishes an unread file from a readable one. */
static inline PilotStatus pilot_sdk_config_load(const PilotConfigService *self, const char *name,
                                                 void *out, const PilotConfigSchema *schema) {
    char text[PILOT_CONFIG_TEXT_CAPACITY];
    if (!self || !name || !out || !pilot_config_schema_valid(schema))
        return PILOT_STATUS_INVALID_ARGUMENT;
    PilotStatus rc = pm_config_read(self->api, name, text, schema->text_capacity);
    for (size_t i = 0; i < schema->count; ++i) {
        const PilotConfigInt *f = &schema->fields[i];
        int value = rc == PILOT_STATUS_OK
            ? pm_config_int(text, f->key, f->fallback, f->min, f->max) : f->fallback;
        memcpy((char *)out + f->offset, &value, sizeof(value));
    }
    return rc;
}

/* Serialize completely before writing; this does not change PilotFileApi's
 * existing write semantics or preserve keys outside the schema. */
static inline PilotStatus pilot_sdk_config_save(const PilotConfigService *self, const char *name,
                                                 const void *values, const PilotConfigSchema *schema) {
    char text[PILOT_CONFIG_TEXT_CAPACITY];
    size_t used = 0;
    if (!self || !name || !values || !pilot_config_schema_valid(schema))
        return PILOT_STATUS_INVALID_ARGUMENT;
    for (size_t i = 0; i < schema->count; ++i) {
        const PilotConfigInt *f = &schema->fields[i];
        int value;
        memcpy(&value, (const char *)values + f->offset, sizeof(value));
        if (value < f->min || value > f->max) return PILOT_STATUS_RANGE;
        size_t remaining = schema->text_capacity - used;
        int n = snprintf(text + used, remaining, "%s=%d\n", f->key, value);
        if (n < 0 || (size_t)n >= remaining) return PILOT_STATUS_RANGE;
        used += (size_t)n;
    }
    return pm_config_write(self->api, name, text, used + 1);
}

/* Bind once to module-owned storage before publishing it to callbacks.
 * The returned view borrows storage and api; do not copy bound storage. */
static inline const PilotSdk *pilot_sdk_bind_cp(PilotSdk *storage, const PilotApi *api,
                                                const PilotCpTargetConfig *target) {
    storage->config_storage = (PilotConfigService){api, pilot_sdk_config_load, pilot_sdk_config_save};
    storage->config = &storage->config_storage;
    pilot_cpmem_service_bind(&storage->cpmem_storage, &storage->cave_storage, api, target);
    storage->cpmem = &storage->cpmem_storage;
    return storage;
}

static inline const PilotSdk *pilot_sdk_bind(PilotSdk *storage, const PilotApi *api) {
    return pilot_sdk_bind_cp(storage, api, NULL);
}
#endif
