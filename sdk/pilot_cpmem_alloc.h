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

/* Mark an allocated block as FREE.
 * IMPORTANT: For executable code blocks, the caller MUST unhook all CP callers
 * and wait for any in-flight CP execution to drain BEFORE calling free(). */
static inline PilotStatus pilot_cpmem_free(const PilotApi *api,
                                           uint32_t payload_va,
                                           uint32_t expected_tag)
{
    int lock_fd = -1;
    uint32_t hdr_va;
    uint8_t raw[16];
    uint8_t freed[16];
    PilotCpAllocHdr hdr;
    PilotStatus rc;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch ||
        payload_va < PILOT_CPMEM_HDR_BYTES)
        return PILOT_STATUS_INVALID_ARGUMENT;

    hdr_va = payload_va - PILOT_CPMEM_HDR_BYTES;
    if (pilot_cpmem_lock_acquire(&lock_fd) != 0)
        return PILOT_STATUS_SYSTEM;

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

#endif
