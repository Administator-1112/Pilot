/* Pilot Module SDK — Header-Only Safe Sony sidb + mpr::Delete Media DB Helper
 *
 * Uses active target definitions from `pilot_target_select.h` with instruction
 * fingerprint validation and crash-proof NULL guards on Sony's sidb::set #0.
 */
#ifndef PILOT_MEDIA_DB_H
#define PILOT_MEDIA_DB_H

#include "pilot_target_select.h"

#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

typedef int (*PilotSidbGetRootSetFn)(uint32_t media_id, uint32_t root_type,
                                     uint8_t b1, uint8_t b2, void *out_set);

typedef struct {
    uint32_t set_enum; /* +0x00: 0 -> Sony's pre-constructed sidb::set #0 */
    uint32_t index;    /* +0x04 */
} PilotMprDelAddIn;

typedef struct {
    uint32_t media_id;        /* +0x00 */
    uint8_t  pad4;            /* +0x04 */
    uint8_t  use_delete_list; /* +0x05: 1 -> use global delete list */
    uint8_t  pad6[2];
} PilotMprDelIn;

typedef struct {
    int32_t  status;
    uint32_t pad[3];
} PilotMprDelOut;

typedef void (*PilotAppFwVoidFn)(void);
typedef void (*PilotMprDelAddFn)(const PilotMprDelAddIn *);
typedef void (*PilotMprDeleteFn)(const PilotMprDelIn *, PilotMprDelOut *);

typedef struct {
    int                   ready;
    int                   delete_ok;
    PilotSidbGetRootSetFn get_root_set;
    const uint8_t        *msid_tbl;
    const uint8_t        *sb_loaded;
    uint8_t              *sony_set0;
    PilotAppFwVoidFn      del_list_new;
    PilotMprDelAddFn      del_list_add;
    PilotAppFwVoidFn      del_list_free;
    PilotMprDeleteFn      mpr_delete;
} PilotMediaDb;

static inline uint32_t pilot_media_db_safe_set_size(const uint8_t *set)
{
    if (!set) return 0u;
    if (set[16]) {
        uint32_t n = 0;
        memcpy(&n, set + 24, 4);
        return n;
    }
    const uint8_t *inner = NULL;
    memcpy(&inner, set + 8, 8);
    if (!inner) return 0u; /* NULL guard prevents Sony sidb::set::size SIGSEGV */
    uint32_t n = 0;
    memcpy(&n, inner + 12, 4);
    return n;
}

static inline int pilot_media_db_find_active_media(const PilotMediaDb *db,
                                                   uint32_t *out_media_id,
                                                   char *out_drive)
{
    if (!db || !db->msid_tbl) return -1;
    /* mpr::msidconv has 4 slots x 0x80 bytes: +0x00 = drive letter ('A'), +0x7c = media_id */
    for (int i = 0; i < 4; ++i) {
        const uint8_t *slot = db->msid_tbl + (size_t)i * 0x80u;
        char drv = (char)slot[0];
        uint32_t mid = 0xffffffffu;
        memcpy(&mid, slot + 0x7cu, 4);
        if (drv >= 'A' && drv <= 'Z' && mid != 0xffffffffu) {
            if (out_media_id) *out_media_id = mid;
            if (out_drive)    *out_drive = drv;
            return 0;
        }
    }
    return -2;
}

static inline int pilot_media_db_init(PilotMediaDb *db, uint64_t appfw_base)
{
    if (!db || !appfw_base) return -1;
    memset(db, 0, sizeof(*db));

    db->get_root_set = (PilotSidbGetRootSetFn)dlsym(
        RTLD_DEFAULT, "_ZN4sidb10GetRootSetEjNS_13ROOT_SET_TYPEEbbPNS_3setE");
    db->msid_tbl  = (const uint8_t *)dlsym(RTLD_DEFAULT, "_ZN4sidb10g_msidconvE");
    db->sb_loaded = (const uint8_t *)dlsym(RTLD_DEFAULT, "_ZN3mpr13sb_sidbLoadedE");
    db->sony_set0 = (uint8_t *)(uintptr_t)(appfw_base + PILOT_MEDIA_APPFW_SIDB_SET0_BSS);
    db->ready     = (db->get_root_set != NULL && db->msid_tbl != NULL);

    if (db->ready &&
        *(const volatile uint32_t *)(uintptr_t)(appfw_base + PILOT_MEDIA_APPFW_MPR_DELETE) ==
            PILOT_MEDIA_APPFW_INSN_MPR_DELETE) {
        db->del_list_new  = (PilotAppFwVoidFn)(uintptr_t)(appfw_base + PILOT_MEDIA_APPFW_MPR_DEL_LIST_NEW);
        db->del_list_add  = (PilotMprDelAddFn)(uintptr_t)(appfw_base + PILOT_MEDIA_APPFW_MPR_DEL_LIST_ADD);
        db->del_list_free = (PilotAppFwVoidFn)(uintptr_t)(appfw_base + PILOT_MEDIA_APPFW_MPR_DEL_LIST_FREE);
        db->mpr_delete    = (PilotMprDeleteFn)(uintptr_t)(appfw_base + PILOT_MEDIA_APPFW_MPR_DELETE);
        db->delete_ok     = 1;
    }
    return db->ready ? 0 : -2;
}

static inline int pilot_media_db_query_still_count(const PilotMediaDb *db,
                                                   uint32_t *io_media_id,
                                                   uint32_t *io_root_type,
                                                   uint32_t *out_count)
{
    if (!db || !db->ready || !io_media_id || !io_root_type || !out_count)
        return -1;
    if (db->sb_loaded && !(*db->sb_loaded))
        return -4;

    uint32_t mid = 0xffffffffu;
    if (pilot_media_db_find_active_media(db, &mid, NULL) != 0)
        return -5;
    *io_media_id = mid;

    static const uint32_t kTypes[2] = {6u, 5u}; /* 6=Still, 5=All */
    for (int i = 0; i < 2; ++i) {
        uint32_t t = (*io_root_type != 0u) ? *io_root_type : kTypes[i];
        int rc = db->get_root_set(mid, t, 0u, 0u, db->sony_set0);
        if (rc == 0) {
            *io_root_type = t;
            *out_count = pilot_media_db_safe_set_size(db->sony_set0);
            return 0;
        }
        if (*io_root_type != 0u) break;
    }
    return -2;
}

/* Delete `count` consecutive items starting at `first_index` in Sony's set #0 */
static inline int pilot_media_db_delete_range(const PilotMediaDb *db,
                                              uint32_t media_id,
                                              uint32_t first_index,
                                              uint32_t count,
                                              int32_t *out_status)
{
    if (!db || !db->delete_ok || count == 0u) return -1;
    db->del_list_new();
    for (uint32_t i = 0; i < count; ++i) {
        PilotMprDelAddIn add = {0u, first_index + i};
        db->del_list_add(&add);
    }
    PilotMprDelIn din = {media_id, 0u, 1u, {0}};
    PilotMprDelOut dout = {0};
    db->mpr_delete(&din, &dout);
    db->del_list_free();
    if (out_status) *out_status = dout.status;
    return 0;
}

#endif /* PILOT_MEDIA_DB_H */
