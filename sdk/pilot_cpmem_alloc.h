/* Pilot Module SDK — Cross-DSO Thread-Safe CP Memory Cave Allocator
 *
 * Header-only, camera-agnostic CP code & state cave manager.
 * Works directly on top of existing PilotApi->cp_mem (UIPC v4 + /dev/pcidma)
 * without modifying pilot.so or reflashing cpapp-b.bin.
 *
 * Concurrency model:
 *   1) Cross-DSO / multi-thread serialization via flock(LOCK_EX) on
 *      PILOT_CPMEM_LOCK_PATH (flock binds to each open() file description, so
 *      threads across different dlopen'd .so modules serialize cleanly; the
 *      lock file is never unlinked while in use).
 *   2) Intra-DSO pthread_mutex_t guard.
 *   3) CP-side atomic Compare-And-Swap via api->cp_mem->patch(expected -> new)
 *      under pilot.so's global g_cp_mem_lock.
 */
#ifndef PILOT_SDK_CPMEM_ALLOC_H
#define PILOT_SDK_CPMEM_ALLOC_H

#include "pilot.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifndef PILOT_CPMEM_CUSTOM_LOCK_SHIM
#include <pthread.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifndef PILOT_CPMEM_SLEEP_MS
#ifdef _WIN32
#define PILOT_CPMEM_SLEEP_MS(ms) Sleep((DWORD)(ms))
#else
#include <poll.h>
static inline void pilot_cpmem_sleep_ms(uint32_t ms)
{
    (void)poll(NULL, 0, (int)ms);
}
#define PILOT_CPMEM_SLEEP_MS(ms) pilot_cpmem_sleep_ms(ms)
#endif
#endif

#ifndef PILOT_CPMEM_LOCK_PATH
#define PILOT_CPMEM_LOCK_PATH "/tmp_wbshd/pilot/cp_alloc.lock"
#endif

#define PILOT_CPMEM_ALLOC_MAGIC 0x4350414Cu /* 'CPAL' */
#define PILOT_CPMEM_HDR_BYTES   16u
#define PILOT_CPMEM_ALIGN       16u

enum {
    PILOT_CPMEM_STATE_FREE   = 0u,
    PILOT_CPMEM_STATE_IN_USE = 1u
};

typedef struct {
    uint32_t start_va;
    uint32_t end_va;
    uint32_t requires_rodata_unlock;
    const char *name;
} PilotCpCaveRange;

typedef struct {
    const char *target_id;
    const char *model;
    const char *firmware;
    uint32_t cp_base_va;
    uint32_t uipc_hook_site_va;
    uint32_t uipc_handler_va;
    uint32_t uipc_status_slot_va;
    uint32_t uipc_scratch_va;
    uint32_t uipc_scratch_size;
    uint32_t trigger_site_va;
    uint8_t trigger_orig_bytes[4];
    uint8_t trigger_patch_bytes[4];
    uint32_t rodata_unlock_enabled;
    uint32_t rodata_stub_va;
    uint32_t rodata_stub_len;
    const uint8_t *rodata_stub_bytes;
    uint32_t rodata_l1_start_va;
    uint32_t rodata_l1_count;
    uint32_t rodata_clear_mask;
    const PilotCpCaveRange *code_caves;
    uint32_t code_cave_count;
    const PilotCpCaveRange *state_caves;
    uint32_t state_cave_count;
    uint32_t heap_l1_base_va;
    uint32_t heap_l1_index;
    uint32_t heap_l1_expected;
    uint32_t alias_l1_index;
    uint32_t heap_arena_default_bytes;
    const uint8_t *heap_arena_stub_bytes;
    uint32_t heap_arena_stub_len;
    const uint8_t *icache_flush_stub_bytes;
    uint32_t icache_flush_stub_len;
} PilotCpTargetConfig;

typedef struct {
    uint32_t magic;
    uint32_t total_size; /* Header (16B) + aligned payload */
    uint32_t tag;        /* Caller-chosen non-zero identifier */
    uint32_t state;      /* PILOT_CPMEM_STATE_* */
} PilotCpAllocHdr;

static pthread_mutex_t g_pilot_cpmem_local_mutex = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t pilot_cpmem_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void pilot_cpmem_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void pilot_cpmem_encode_hdr(uint8_t out[16], const PilotCpAllocHdr *h)
{
    pilot_cpmem_wr_le32(out + 0u, h->magic);
    pilot_cpmem_wr_le32(out + 4u, h->total_size);
    pilot_cpmem_wr_le32(out + 8u, h->tag);
    pilot_cpmem_wr_le32(out + 12u, h->state);
}

static inline void pilot_cpmem_decode_hdr(const uint8_t in[16], PilotCpAllocHdr *h)
{
    h->magic = pilot_cpmem_rd_le32(in + 0u);
    h->total_size = pilot_cpmem_rd_le32(in + 4u);
    h->tag = pilot_cpmem_rd_le32(in + 8u);
    h->state = pilot_cpmem_rd_le32(in + 12u);
}

static inline uint32_t pilot_cpmem_align_up(uint32_t v, uint32_t align)
{
    return (v + (align - 1u)) & ~(align - 1u);
}

static inline int pilot_cpmem_lock_acquire(int *fd_out)
{
    int fd;

    if (!fd_out)
        return -1;
    *fd_out = -1;
    if (pthread_mutex_lock(&g_pilot_cpmem_local_mutex) != 0)
        return -1;

    fd = open(PILOT_CPMEM_LOCK_PATH, O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        pthread_mutex_unlock(&g_pilot_cpmem_local_mutex);
        return -1;
    }
    while (flock(fd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        close(fd);
        pthread_mutex_unlock(&g_pilot_cpmem_local_mutex);
        return -1;
    }
    *fd_out = fd;
    return 0;
}

static inline void pilot_cpmem_lock_release(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        (void)close(fd);
    }
    (void)pthread_mutex_unlock(&g_pilot_cpmem_local_mutex);
}

static inline PilotStatus pilot_cpmem_write_blob(const PilotApi *api,
                                                 uint32_t dst_va,
                                                 const void *data,
                                                 size_t len)
{
    const uint8_t *src = (const uint8_t *)data;
    size_t pos = 0u;

    if (!api || !api->cp_mem || !api->cp_mem->patch || !data || len == 0u)
        return PILOT_STATUS_INVALID_ARGUMENT;

    while (pos < len) {
        size_t chunk = len - pos;
        PilotStatus rc;

        if (chunk > PILOT_CP_MEM_TRANSFER_MAX)
            chunk = PILOT_CP_MEM_TRANSFER_MAX;
        rc = api->cp_mem->patch((uint64_t)dst_va + (uint64_t)pos,
                                NULL, src + pos, chunk);
        if (rc != PILOT_STATUS_OK)
            return rc;
        pos += chunk;
    }
    return PILOT_STATUS_OK;
}

static inline PilotStatus pilot_cpmem_ensure_rodata_exec_locked(
    const PilotApi *api,
    const PilotCpTargetConfig *cfg)
{
    uint8_t l1_buf[64];
    uint8_t zeros[128];
    uint32_t count;
    int all_unlocked = 1;
    PilotStatus rc;

    if (!cfg->rodata_unlock_enabled || cfg->rodata_l1_count == 0u)
        return PILOT_STATUS_OK;
    count = cfg->rodata_l1_count;
    if (count > 16u || !cfg->rodata_stub_bytes || cfg->rodata_stub_len == 0u ||
        cfg->rodata_stub_len > sizeof(zeros) ||
        cfg->rodata_stub_len > cfg->uipc_scratch_size)
        return PILOT_STATUS_INVALID_ARGUMENT;

    rc = api->cp_mem->read((uint64_t)cfg->rodata_l1_start_va, l1_buf, (size_t)count * 4u);
    if (rc != PILOT_STATUS_OK)
        return rc;

    for (uint32_t i = 0u; i < count; ++i) {
        if ((pilot_cpmem_rd_le32(l1_buf + i * 4u) & cfg->rodata_clear_mask) != 0u) {
            all_unlocked = 0;
            break;
        }
    }
    if (all_unlocked)
        return PILOT_STATUS_OK;

    memset(zeros, 0, cfg->rodata_stub_len);
    rc = api->cp_mem->patch((uint64_t)cfg->rodata_stub_va,
                            zeros, cfg->rodata_stub_bytes, cfg->rodata_stub_len);
    if (rc != PILOT_STATUS_OK)
        return rc;

    /* Installing the 4B hook at trigger_site_va executes the stub immediately
     * when UIPC v4's cp_receiver_hook branches to orig_free_msg. */
    rc = api->cp_mem->patch((uint64_t)cfg->trigger_site_va,
                            cfg->trigger_orig_bytes, cfg->trigger_patch_bytes, 4u);
    if (rc != PILOT_STATUS_OK) {
        (void)api->cp_mem->patch((uint64_t)cfg->rodata_stub_va,
                                 cfg->rodata_stub_bytes, zeros, cfg->rodata_stub_len);
        return rc;
    }

    (void)api->cp_mem->patch((uint64_t)cfg->trigger_site_va,
                             cfg->trigger_patch_bytes, cfg->trigger_orig_bytes, 4u);
    (void)api->cp_mem->patch((uint64_t)cfg->rodata_stub_va,
                             cfg->rodata_stub_bytes, zeros, cfg->rodata_stub_len);

    rc = api->cp_mem->read((uint64_t)cfg->rodata_l1_start_va, l1_buf, (size_t)count * 4u);
    if (rc != PILOT_STATUS_OK)
        return rc;

    for (uint32_t i = 0u; i < count; ++i) {
        if ((pilot_cpmem_rd_le32(l1_buf + i * 4u) & cfg->rodata_clear_mask) != 0u)
            return PILOT_STATUS_IO;
    }
    return PILOT_STATUS_OK;
}

static inline PilotStatus pilot_cpmem_alloc_from_pool_locked(
    const PilotApi *api,
    const PilotCpTargetConfig *cfg,
    const PilotCpCaveRange *caves,
    uint32_t cave_count,
    uint32_t tag,
    uint32_t payload_size,
    uint32_t *out_va)
{
    uint32_t need_payload = pilot_cpmem_align_up(payload_size, PILOT_CPMEM_ALIGN);
    uint32_t need_total = PILOT_CPMEM_HDR_BYTES + need_payload;
    uint32_t first_free_va = 0u;
    uint32_t first_free_total = 0u;
    uint8_t first_free_raw[16];
    int first_free_is_reuse = 0;
    uint32_t first_free_needs_ro = 0u;

    if (!caves || cave_count == 0u || tag == 0u || payload_size == 0u || !out_va)
        return PILOT_STATUS_INVALID_ARGUMENT;
    *out_va = 0u;

    /* Pass 1: Look for an existing active allocation with the same tag (idempotency),
     * while noting the first suitable FREE or uninitialized tail slot. */
    for (uint32_t ci = 0u; ci < cave_count; ++ci) {
        uint32_t cursor = pilot_cpmem_align_up(caves[ci].start_va, PILOT_CPMEM_ALIGN);
        uint32_t end_va = caves[ci].end_va;

        while (cursor <= end_va && (end_va - cursor) >= PILOT_CPMEM_HDR_BYTES) {
            uint8_t raw[16];
            PilotCpAllocHdr hdr;
            PilotStatus rc = api->cp_mem->read((uint64_t)cursor, raw, sizeof(raw));
            if (rc != PILOT_STATUS_OK)
                return rc;
            pilot_cpmem_decode_hdr(raw, &hdr);

            if (hdr.magic != PILOT_CPMEM_ALLOC_MAGIC) {
                if (first_free_va == 0u && (end_va - cursor) >= need_total) {
                    first_free_va = cursor;
                    first_free_total = need_total;
                    memcpy(first_free_raw, raw, sizeof(raw));
                    first_free_is_reuse = 0;
                    first_free_needs_ro = caves[ci].requires_rodata_unlock;
                }
                break;
            }

            if (hdr.total_size < PILOT_CPMEM_HDR_BYTES ||
                (hdr.total_size & (PILOT_CPMEM_ALIGN - 1u)) != 0u ||
                hdr.total_size > (end_va - cursor))
                break;

            if (hdr.state == PILOT_CPMEM_STATE_IN_USE && hdr.tag == tag) {
                if (hdr.total_size >= need_total) {
                    *out_va = cursor + PILOT_CPMEM_HDR_BYTES;
                    return PILOT_STATUS_OK;
                }
                return PILOT_STATUS_CONFLICT;
            }

            if (hdr.state == PILOT_CPMEM_STATE_FREE &&
                first_free_va == 0u && hdr.total_size >= need_total) {
                first_free_va = cursor;
                first_free_total = hdr.total_size;
                memcpy(first_free_raw, raw, sizeof(raw));
                first_free_is_reuse = 1;
                first_free_needs_ro = caves[ci].requires_rodata_unlock;
            }
            cursor += hdr.total_size;
        }
    }

    if (first_free_va == 0u)
        return PILOT_STATUS_RANGE;

    if (first_free_needs_ro) {
        PilotStatus rc = pilot_cpmem_ensure_rodata_exec_locked(api, cfg);
        if (rc != PILOT_STATUS_OK)
            return rc;
    }

    /* If reusing a larger FREE block, split the remainder first so the chain stays valid. */
    if (first_free_is_reuse && first_free_total - need_total >= 32u) {
        PilotCpAllocHdr rem_hdr = {
            PILOT_CPMEM_ALLOC_MAGIC,
            first_free_total - need_total,
            0u,
            PILOT_CPMEM_STATE_FREE
        };
        uint8_t rem_bytes[16];
        PilotStatus rc;

        pilot_cpmem_encode_hdr(rem_bytes, &rem_hdr);
        rc = api->cp_mem->patch((uint64_t)(first_free_va + need_total),
                                NULL, rem_bytes, sizeof(rem_bytes));
        if (rc != PILOT_STATUS_OK)
            return rc;
        first_free_total = need_total;
    }

    /* If claiming an uninitialized tail and a following header fits, clear any accidental magic
     * at the new tail sentinel BEFORE exposing the claimed block. */
    if (!first_free_is_reuse) {
        for (uint32_t ci = 0u; ci < cave_count; ++ci) {
            if (first_free_va >= caves[ci].start_va && first_free_va < caves[ci].end_va) {
                uint32_t tail_va = first_free_va + first_free_total;
                if (tail_va <= caves[ci].end_va &&
                    (caves[ci].end_va - tail_va) >= PILOT_CPMEM_HDR_BYTES) {
                    uint8_t tail_raw[16];
                    if (api->cp_mem->read((uint64_t)tail_va, tail_raw, sizeof(tail_raw)) == PILOT_STATUS_OK &&
                        pilot_cpmem_rd_le32(tail_raw) == PILOT_CPMEM_ALLOC_MAGIC) {
                        uint8_t z[16] = {0};
                        (void)api->cp_mem->patch((uint64_t)tail_va, tail_raw, z, sizeof(z));
                    }
                }
                break;
            }
        }
    }

    {
        PilotCpAllocHdr claim = {
            PILOT_CPMEM_ALLOC_MAGIC,
            first_free_total,
            tag,
            PILOT_CPMEM_STATE_IN_USE
        };
        uint8_t claim_bytes[16];
        PilotStatus rc;

        pilot_cpmem_encode_hdr(claim_bytes, &claim);
        rc = api->cp_mem->patch((uint64_t)first_free_va,
                                first_free_raw, claim_bytes, sizeof(claim_bytes));
        if (rc != PILOT_STATUS_OK)
            return rc;
    }

    *out_va = first_free_va + PILOT_CPMEM_HDR_BYTES;
    return PILOT_STATUS_OK;
}

static inline PilotStatus pilot_cpmem_unlock_rodata(const PilotApi *api,
                                                    const PilotCpTargetConfig *cfg)
{
    int lock_fd = -1;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !cfg)
        return PILOT_STATUS_INVALID_ARGUMENT;
    if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
        return PILOT_STATUS_SYSTEM;

    rc = pilot_cpmem_ensure_rodata_exec_locked(api, cfg);
    pilot_cpmem_lock_release(lock_fd);
    return rc;
}

static inline PilotStatus pilot_cpmem_alloc_code(const PilotApi *api,
                                                 const PilotCpTargetConfig *cfg,
                                                 uint32_t tag,
                                                 uint32_t size,
                                                 uint32_t *out_va)
{
    int lock_fd = -1;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !cfg)
        return PILOT_STATUS_INVALID_ARGUMENT;
    if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
        return PILOT_STATUS_SYSTEM;

    rc = pilot_cpmem_alloc_from_pool_locked(api, cfg, cfg->code_caves,
                                            cfg->code_cave_count,
                                            tag, size, out_va);
    pilot_cpmem_lock_release(lock_fd);
    return rc;
}

static inline PilotStatus pilot_cpmem_alloc_state(const PilotApi *api,
                                                  const PilotCpTargetConfig *cfg,
                                                  uint32_t tag,
                                                  uint32_t size,
                                                  uint32_t *out_va)
{
    int lock_fd = -1;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !cfg)
        return PILOT_STATUS_INVALID_ARGUMENT;
    if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
        return PILOT_STATUS_SYSTEM;

    rc = pilot_cpmem_alloc_from_pool_locked(api, cfg, cfg->state_caves,
                                            cfg->state_cave_count,
                                            tag, size, out_va);
    pilot_cpmem_lock_release(lock_fd);
    return rc;
}

static inline PilotStatus pilot_cpmem_free_locked(const PilotApi *api,
                                                  uint32_t payload_va,
                                                  uint32_t expected_tag)
{
    uint32_t hdr_va;
    uint8_t raw[16];
    uint8_t freed[16];
    PilotCpAllocHdr hdr;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch ||
        payload_va < PILOT_CPMEM_HDR_BYTES)
        return PILOT_STATUS_INVALID_ARGUMENT;

    hdr_va = payload_va - PILOT_CPMEM_HDR_BYTES;
    rc = api->cp_mem->read((uint64_t)hdr_va, raw, sizeof(raw));
    if (rc == PILOT_STATUS_OK) {
        pilot_cpmem_decode_hdr(raw, &hdr);
        if (hdr.magic != PILOT_CPMEM_ALLOC_MAGIC ||
            hdr.state != PILOT_CPMEM_STATE_IN_USE ||
            (expected_tag != 0u && hdr.tag != expected_tag)) {
            rc = PILOT_STATUS_NOT_FOUND;
        } else {
            hdr.tag = 0u;
            hdr.state = PILOT_CPMEM_STATE_FREE;
            pilot_cpmem_encode_hdr(freed, &hdr);
            rc = api->cp_mem->patch((uint64_t)hdr_va, raw, freed, sizeof(freed));
        }
    }
    return rc;
}

/* Mark an allocated block as FREE.
 * IMPORTANT: For executable code blocks, the caller MUST unhook all CP callers
 * and wait for any in-flight CP execution to drain BEFORE calling free(). */
static inline PilotStatus pilot_cpmem_free(const PilotApi *api,
                                           uint32_t payload_va,
                                           uint32_t expected_tag)
{
    int lock_fd = -1;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch ||
        payload_va < PILOT_CPMEM_HDR_BYTES)
        return PILOT_STATUS_INVALID_ARGUMENT;

    if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
        return PILOT_STATUS_SYSTEM;

    rc = pilot_cpmem_free_locked(api, payload_va, expected_tag);
    pilot_cpmem_lock_release(lock_fd);
    return rc;
}

static inline int pilot_cpmem_encode_thumb2_branch(uint32_t src_va,
                                                   uint32_t dst_va,
                                                   int with_link,
                                                   uint8_t out[4])
{
    int32_t offset = (int32_t)(dst_va - (src_va + 4u));
    uint32_t uoff;
    uint32_t s, i1, i2, j1, j2, imm10, imm11;
    uint16_t hw1, hw2;

    if ((offset & 1) != 0 || offset < -(1 << 24) || offset >= (1 << 24))
        return -1;
    uoff = (uint32_t)offset;
    s = (uoff >> 24) & 1u;
    i1 = (uoff >> 23) & 1u;
    i2 = (uoff >> 22) & 1u;
    j1 = (~(i1 ^ s)) & 1u;
    j2 = (~(i2 ^ s)) & 1u;
    imm10 = (uoff >> 12) & 0x3FFu;
    imm11 = (uoff >> 1) & 0x7FFu;
    hw1 = (uint16_t)(0xF000u | (s << 10) | imm10);
    hw2 = (uint16_t)((with_link ? 0xD000u : 0x9000u) |
                     (j1 << 13) | (j2 << 11) | imm11);
    out[0] = (uint8_t)(hw1 & 0xFFu);
    out[1] = (uint8_t)((hw1 >> 8) & 0xFFu);
    out[2] = (uint8_t)(hw2 & 0xFFu);
    out[3] = (uint8_t)((hw2 >> 8) & 0xFFu);
    return 0;
}

#define PILOT_CPMEM_ARENA_TAG      0x43504841u /* 'CPHA' */
#define PILOT_CPMEM_ARENA_BOOT_TAG 0x43504142u /* 'CPAB' */
#define PILOT_CPMEM_ARENA_MAGIC    0x43504D41u /* 'CPMA' */
#define PILOT_CPMEM_ARENA_STATE_BYTES 48u
#define PILOT_CPMEM_ARENA_POLL_TRIES  300u
#define PILOT_CPMEM_ARENA_POLL_MS     10u

typedef struct {
    uint32_t rw_va;   /* RW VA (0x036xxxxx for heap alias; same as exec_va for cave) */
    uint32_t exec_va; /* Executable VA (0x037xxxxx for heap alias) */
    uint32_t size;    /* Requested payload bytes */
} PilotCpAlloc;

typedef struct PilotCpCaveService PilotCpCaveService;
struct PilotCpCaveService {
    const PilotApi *api;
    const PilotCpTargetConfig *target;
    PilotStatus (*alloc)(const PilotCpCaveService *self, uint32_t tag, uint32_t size, uint32_t *out_va);
    PilotStatus (*alloc_state)(const PilotCpCaveService *self, uint32_t tag, uint32_t size, uint32_t *out_va);
    PilotStatus (*free)(const PilotCpCaveService *self, uint32_t payload_va, uint32_t expected_tag);
};

typedef struct PilotCpMemService PilotCpMemService;
struct PilotCpMemService {
    const PilotApi *api;
    const PilotCpTargetConfig *target;
    const PilotCpCaveService *cave;
    PilotStatus (*malloc)(const PilotCpMemService *self, uint32_t tag, uint32_t size, PilotCpAlloc *out);
    PilotStatus (*write_code)(const PilotCpMemService *self, const PilotCpAlloc *alloc, uint32_t offset, const void *code, size_t len);
    PilotStatus (*hook_far)(const PilotCpMemService *self, uint32_t hook_site_va, const uint8_t orig[4], int with_link, uint32_t exec_va, uint32_t tag);
    PilotStatus (*free)(const PilotCpMemService *self, const PilotCpAlloc *alloc, uint32_t expected_tag);
};

static inline PilotStatus pilot_cpmem_flush_icache_locked(
    const PilotApi *api,
    const PilotCpTargetConfig *cfg)
{
    uint8_t zeros[64];
    uint8_t hook[4];
    PilotStatus rc;

    if (!cfg || !cfg->icache_flush_stub_bytes || cfg->icache_flush_stub_len == 0u)
        return PILOT_STATUS_OK;
    if (cfg->icache_flush_stub_len > sizeof(zeros) ||
        cfg->icache_flush_stub_len > cfg->uipc_scratch_size ||
        pilot_cpmem_encode_thumb2_branch(cfg->trigger_site_va, cfg->uipc_scratch_va, 1, hook) != 0)
        return PILOT_STATUS_INVALID_ARGUMENT;

    memset(zeros, 0, cfg->icache_flush_stub_len);
    rc = api->cp_mem->patch((uint64_t)cfg->uipc_scratch_va,
                            zeros, cfg->icache_flush_stub_bytes, cfg->icache_flush_stub_len);
    if (rc != PILOT_STATUS_OK)
        return rc;

    rc = api->cp_mem->patch((uint64_t)cfg->trigger_site_va,
                            cfg->trigger_orig_bytes, hook, sizeof(hook));
    if (rc == PILOT_STATUS_OK) {
        (void)api->cp_mem->patch((uint64_t)cfg->trigger_site_va,
                                 hook, cfg->trigger_orig_bytes, sizeof(hook));
    }
    (void)api->cp_mem->patch((uint64_t)cfg->uipc_scratch_va,
                             cfg->icache_flush_stub_bytes, zeros, cfg->icache_flush_stub_len);
    return rc;
}

static inline PilotStatus pilot_cpmem_ensure_heap_arena_locked(
    const PilotApi *api,
    const PilotCpTargetConfig *cfg,
    uint32_t *rw_base_out,
    uint32_t *exec_base_out,
    uint32_t *arena_bytes_out)
{
    uint32_t state_va = 0u, stub_va = 0u;
    uint32_t state_words[8] = {0};
    uint8_t state_blob[PILOT_CPMEM_ARENA_STATE_BYTES] = {0};
    uint8_t stub[1024];
    uint8_t hook[4];
    uint32_t l1_heap = 0u, l1_alias = 0u, arena_sz;
    int patched_state_literal = 0;
    uint32_t phase = 0u;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !cfg ||
        !rw_base_out || !exec_base_out || !arena_bytes_out)
        return PILOT_STATUS_INVALID_ARGUMENT;
    if (!cfg->heap_arena_stub_bytes || cfg->heap_arena_stub_len == 0u ||
        cfg->heap_arena_stub_len > sizeof(stub) || cfg->heap_l1_base_va == 0u)
        return PILOT_STATUS_UNSUPPORTED;

    arena_sz = cfg->heap_arena_default_bytes ? cfg->heap_arena_default_bytes : 0x00040000u;
    rc = pilot_cpmem_alloc_from_pool_locked(api, cfg, cfg->state_caves, cfg->state_cave_count,
                                            PILOT_CPMEM_ARENA_TAG,
                                            PILOT_CPMEM_ARENA_STATE_BYTES, &state_va);
    if (rc != PILOT_STATUS_OK)
        return rc;

    rc = api->cp_mem->read((uint64_t)state_va, state_words, sizeof(state_words));
    if (rc != PILOT_STATUS_OK)
        return rc;

    if (state_words[0] == PILOT_CPMEM_ARENA_MAGIC && state_words[1] == 6u &&
        state_words[6] != 0u && state_words[7] != 0u && state_words[2] != 0u) {
        *arena_bytes_out = state_words[2];
        *rw_base_out = state_words[6];
        *exec_base_out = state_words[7];
        return PILOT_STATUS_OK;
    }
    if (state_words[0] == PILOT_CPMEM_ARENA_MAGIC && state_words[1] != 0u)
        return PILOT_STATUS_IO;

    rc = api->cp_mem->read((uint64_t)(cfg->heap_l1_base_va + cfg->heap_l1_index * 4u),
                           &l1_heap, sizeof(l1_heap));
    if (rc != PILOT_STATUS_OK)
        return rc;
    rc = api->cp_mem->read((uint64_t)(cfg->heap_l1_base_va + cfg->alias_l1_index * 4u),
                           &l1_alias, sizeof(l1_alias));
    if (rc != PILOT_STATUS_OK)
        return rc;
    if (l1_heap != cfg->heap_l1_expected || l1_alias != 0u)
        return PILOT_STATUS_CONFLICT;

    pilot_cpmem_wr_le32(state_blob + 0u, PILOT_CPMEM_ARENA_MAGIC);
    pilot_cpmem_wr_le32(state_blob + 4u, 0u);
    pilot_cpmem_wr_le32(state_blob + 8u, arena_sz);
    rc = pilot_cpmem_write_blob(api, state_va, state_blob, sizeof(state_blob));
    if (rc != PILOT_STATUS_OK)
        return rc;

    rc = pilot_cpmem_alloc_from_pool_locked(api, cfg, cfg->code_caves, cfg->code_cave_count,
                                            PILOT_CPMEM_ARENA_BOOT_TAG,
                                            cfg->heap_arena_stub_len, &stub_va);
    if (rc != PILOT_STATUS_OK)
        return rc;

    memcpy(stub, cfg->heap_arena_stub_bytes, cfg->heap_arena_stub_len);
    for (size_t i = 0u; i + 4u <= cfg->heap_arena_stub_len; i += 4u) {
        if (pilot_cpmem_rd_le32(stub + i) == 0xFEEDC0DEu) {
            pilot_cpmem_wr_le32(stub + i, state_va);
            patched_state_literal = 1;
            break;
        }
    }
    if (!patched_state_literal ||
        pilot_cpmem_encode_thumb2_branch(cfg->trigger_site_va, stub_va, 1, hook) != 0) {
        (void)pilot_cpmem_free_locked(api, stub_va, PILOT_CPMEM_ARENA_BOOT_TAG);
        return PILOT_STATUS_INVALID_ARGUMENT;
    }

    rc = pilot_cpmem_write_blob(api, stub_va, stub, cfg->heap_arena_stub_len);
    if (rc != PILOT_STATUS_OK) {
        (void)pilot_cpmem_free_locked(api, stub_va, PILOT_CPMEM_ARENA_BOOT_TAG);
        return rc;
    }

    rc = api->cp_mem->patch((uint64_t)cfg->trigger_site_va,
                            cfg->trigger_orig_bytes, hook, sizeof(hook));
    if (rc != PILOT_STATUS_OK) {
        (void)pilot_cpmem_free_locked(api, stub_va, PILOT_CPMEM_ARENA_BOOT_TAG);
        return rc;
    }

    for (uint32_t i = 0u; i < PILOT_CPMEM_ARENA_POLL_TRIES; ++i) {
        rc = api->cp_mem->read((uint64_t)state_va, state_words, sizeof(state_words));
        if (rc == PILOT_STATUS_OK && (state_words[1] == 6u || state_words[1] == 0x40u)) {
            phase = state_words[1];
            break;
        }
        PILOT_CPMEM_SLEEP_MS(PILOT_CPMEM_ARENA_POLL_MS);
    }

    if (phase != 6u && phase != 0x40u) {
        /* Timeout: keep hook/stub untouched to avoid freeing live CP code. */
        return PILOT_STATUS_IO;
    }

    (void)api->cp_mem->patch((uint64_t)cfg->trigger_site_va,
                             hook, cfg->trigger_orig_bytes, sizeof(hook));
    (void)pilot_cpmem_free_locked(api, stub_va, PILOT_CPMEM_ARENA_BOOT_TAG);

    if (phase != 6u || state_words[6] == 0u || state_words[7] == 0u)
        return PILOT_STATUS_IO;

    *arena_bytes_out = state_words[2];
    *rw_base_out = state_words[6];
    *exec_base_out = state_words[7];
    return PILOT_STATUS_OK;
}

static inline PilotStatus pilot_cpmem_cave_svc_alloc(
    const PilotCpCaveService *self, uint32_t tag, uint32_t size, uint32_t *out_va)
{
    if (!self || !self->target) return PILOT_STATUS_INVALID_ARGUMENT;
    return pilot_cpmem_alloc_code(self->api, self->target, tag, size, out_va);
}

static inline PilotStatus pilot_cpmem_cave_svc_alloc_state(
    const PilotCpCaveService *self, uint32_t tag, uint32_t size, uint32_t *out_va)
{
    if (!self || !self->target) return PILOT_STATUS_INVALID_ARGUMENT;
    return pilot_cpmem_alloc_state(self->api, self->target, tag, size, out_va);
}

static inline PilotStatus pilot_cpmem_cave_svc_free(
    const PilotCpCaveService *self, uint32_t payload_va, uint32_t expected_tag)
{
    if (!self) return PILOT_STATUS_INVALID_ARGUMENT;
    return pilot_cpmem_free(self->api, payload_va, expected_tag);
}

static inline PilotStatus pilot_cpmem_svc_malloc(
    const PilotCpMemService *self, uint32_t tag, uint32_t size, PilotCpAlloc *out)
{
    int lock_fd = -1;
    uint32_t rw_base = 0u, exec_base = 0u, arena_bytes = 0u, rw_va = 0u;
    PilotCpCaveRange arena;
    PilotStatus rc;

    if (!self || !self->api || !self->target || !out || tag == 0u || size == 0u)
        return PILOT_STATUS_INVALID_ARGUMENT;
    *out = (PilotCpAlloc){0u, 0u, 0u};

    if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
        return PILOT_STATUS_SYSTEM;

    rc = pilot_cpmem_ensure_heap_arena_locked(self->api, self->target,
                                              &rw_base, &exec_base, &arena_bytes);
    if (rc == PILOT_STATUS_OK) {
        arena.start_va = rw_base;
        arena.end_va = rw_base + arena_bytes;
        arena.requires_rodata_unlock = 0u;
        arena.name = "cp_heap_arena";
        rc = pilot_cpmem_alloc_from_pool_locked(self->api, self->target, &arena, 1u,
                                                tag, size, &rw_va);
        if (rc == PILOT_STATUS_OK) {
            out->rw_va = rw_va;
            out->exec_va = exec_base + (rw_va - rw_base);
            out->size = size;
        }
    }

    pilot_cpmem_lock_release(lock_fd);
    return rc;
}

static inline PilotStatus pilot_cpmem_svc_write_code(
    const PilotCpMemService *self,
    const PilotCpAlloc *alloc,
    uint32_t offset,
    const void *code,
    size_t len)
{
    int lock_fd = -1;
    PilotStatus rc;

    if (!self || !self->api || !self->target || !alloc || !alloc->rw_va || !code || len == 0u)
        return PILOT_STATUS_INVALID_ARGUMENT;
    if (offset > alloc->size || len > (size_t)(alloc->size - offset))
        return PILOT_STATUS_RANGE;

    rc = pilot_cpmem_write_blob(self->api, alloc->rw_va + offset, code, len);
    if (rc != PILOT_STATUS_OK)
        return rc;

    if (alloc->exec_va != alloc->rw_va) {
        if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
            return PILOT_STATUS_SYSTEM;
        rc = pilot_cpmem_flush_icache_locked(self->api, self->target);
        pilot_cpmem_lock_release(lock_fd);
    }
    return rc;
}

static inline PilotStatus pilot_cpmem_svc_hook_far(
    const PilotCpMemService *self,
    uint32_t hook_site_va,
    const uint8_t orig[4],
    int with_link,
    uint32_t exec_va,
    uint32_t tag)
{
    uint32_t tramp_va = 0u;
    uint8_t tramp[8];
    uint8_t hook[4];
    PilotStatus rc;

    if (!self || !self->api || !self->target || !orig || !exec_va || !tag)
        return PILOT_STATUS_INVALID_ARGUMENT;

    /* ldr.w pc, [pc, #0] followed by target Thumb address (exec_va | 1). */
    tramp[0] = 0xDFu;
    tramp[1] = 0xF8u;
    tramp[2] = 0x00u;
    tramp[3] = 0xF0u;
    pilot_cpmem_wr_le32(tramp + 4u, exec_va | 1u);

    rc = pilot_cpmem_alloc_code(self->api, self->target, tag, sizeof(tramp), &tramp_va);
    if (rc != PILOT_STATUS_OK)
        return rc;

    if (pilot_cpmem_encode_thumb2_branch(hook_site_va, tramp_va, with_link, hook) != 0)
        return PILOT_STATUS_RANGE;

    rc = pilot_cpmem_write_blob(self->api, tramp_va, tramp, sizeof(tramp));
    if (rc != PILOT_STATUS_OK)
        return rc;

    return self->api->cp_mem->patch((uint64_t)hook_site_va, orig, hook, sizeof(hook));
}

static inline PilotStatus pilot_cpmem_svc_free(
    const PilotCpMemService *self, const PilotCpAlloc *alloc, uint32_t expected_tag)
{
    if (!self || !alloc || !alloc->rw_va)
        return PILOT_STATUS_INVALID_ARGUMENT;
    return pilot_cpmem_free(self->api, alloc->rw_va, expected_tag);
}

static inline void pilot_cpmem_service_bind(
    PilotCpMemService *cpmem_storage,
    PilotCpCaveService *cave_storage,
    const PilotApi *api,
    const PilotCpTargetConfig *target)
{
    *cave_storage = (PilotCpCaveService){
        api, target,
        pilot_cpmem_cave_svc_alloc,
        pilot_cpmem_cave_svc_alloc_state,
        pilot_cpmem_cave_svc_free
    };
    *cpmem_storage = (PilotCpMemService){
        api, target, cave_storage,
        pilot_cpmem_svc_malloc,
        pilot_cpmem_svc_write_code,
        pilot_cpmem_svc_hook_far,
        pilot_cpmem_svc_free
    };
}

#endif
