#define _GNU_SOURCE
#include "video_mode_patches.h"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define VMOD_PATCH_MAX_BYTES 256u

enum PatchRegion { PATCH_AP, PATCH_AVCAM, PATCH_CP };

struct PatchWrite {
    uint64_t address;
    enum PatchRegion region;
    int protection;
    size_t len;
    uint8_t before[VMOD_PATCH_MAX_BYTES];
    uint8_t after[VMOD_PATCH_MAX_BYTES];
};

/* Only the video mode worker can open a journal or write mode tables. */
static const PilotApi *journal_api;
static struct PatchWrite *journal;
static size_t journal_count;
static size_t journal_capacity;
static int uncertain_cp_write;

void vmod_patch_begin(const PilotApi *api) {
    journal_api = api;
    journal_count = 0;
    uncertain_cp_write = 0;
}

size_t vmod_patch_checkpoint(void) {
    return journal_count;
}

void vmod_patch_end(void) {
    free(journal);
    journal = NULL;
    journal_count = 0;
    journal_capacity = 0;
    journal_api = NULL;
}

static int record_write(enum PatchRegion region, uint64_t address, int protection,
                        const uint8_t *before, const uint8_t *after, size_t len) {
    if (!journal_api || len == 0 || len > VMOD_PATCH_MAX_BYTES)
        return 0;
    if (journal_count == journal_capacity) {
        size_t capacity = journal_capacity ? journal_capacity * 2u : 128u;
        struct PatchWrite *entries = realloc(journal, capacity * sizeof(*journal));
        if (!entries) {
            pm_emit_log(journal_api, "VMOD_PATCH_LOG_ALLOC_FAIL");
            return 0;
        }
        journal = entries;
        journal_capacity = capacity;
    }
    struct PatchWrite *entry = &journal[journal_count++];
    entry->address = address;
    entry->region = region;
    entry->protection = protection;
    entry->len = len;
    memcpy(entry->before, before, len);
    memcpy(entry->after, after, len);
    return 1;
}

static int write_ap(uint64_t address, const uint8_t *bytes, size_t len, int protection) {
    uint8_t *dst = (uint8_t *)(uintptr_t)address;
    uint64_t page = address & ~(PM_PAGE_SIZE - 1ULL);
    size_t span = (size_t)((address - page + len + PM_PAGE_SIZE - 1u) & ~(PM_PAGE_SIZE - 1ULL));
    if (mprotect((void *)(uintptr_t)page, span, protection | PROT_WRITE) != 0)
        return 0;
    memcpy(dst, bytes, len);
    __builtin___clear_cache((char *)dst, (char *)dst + len);
    int restored = mprotect((void *)(uintptr_t)page, span, protection) == 0;
    return restored && memcmp(dst, bytes, len) == 0;
}

static int read_avcam(int fd, uint64_t address, uint8_t *bytes, size_t len) {
    return pread(fd, bytes, len, (off_t)address) == (ssize_t)len;
}

static int write_avcam(int fd, uint64_t address, const uint8_t *bytes, size_t len) {
    uint64_t page = address & ~(PM_PAGE_SIZE - 1ULL);
    size_t offset = (size_t)(address - page);
    size_t span = (offset + len > PM_PAGE_SIZE) ? 2u * PM_PAGE_SIZE : PM_PAGE_SIZE;
    void *map = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)page);
    if (map == MAP_FAILED)
        return 0;
    uint8_t *dst = (uint8_t *)map + offset;
    memcpy(dst, bytes, len);
    pm_dcache_clean_inval(dst, len);
    munmap(map, span);
    uint8_t readback[VMOD_PATCH_MAX_BYTES];
    return read_avcam(fd, address, readback, len) && memcmp(readback, bytes, len) == 0;
}

int vmod_patch_ap(uint64_t address, const uint8_t *after, size_t len, int protection) {
    const uint8_t *before = (const uint8_t *)(uintptr_t)address;
    return record_write(PATCH_AP, address, protection, before, after, len) &&
           write_ap(address, after, len, protection);
}

int vmod_patch_avcam(int fd, uint64_t address, const uint8_t *after, size_t len) {
    uint8_t before[VMOD_PATCH_MAX_BYTES];
    if (len == 0 || len > sizeof(before) || !read_avcam(fd, address, before, len))
        return 0;
    if (memcmp(before, after, len) == 0)
        return 1;
    return record_write(PATCH_AVCAM, address, 0, before, after, len) &&
           write_avcam(fd, address, after, len);
}

int vmod_patch_avcam_mapped(uint8_t *dst, uint64_t address, const uint8_t *after, size_t len) {
    if (!record_write(PATCH_AVCAM, address, 0, dst, after, len))
        return 0;
    const struct PatchWrite *entry = &journal[journal_count - 1u];
    for (size_t i = 0; i < len; ++i) {
        if (entry->before[i] != after[i])
            dst[i] = after[i];
    }
    pm_dcache_clean_inval(dst, len);
    return memcmp(dst, after, len) == 0;
}

PilotStatus vmod_patch_cp(uint64_t address, const uint8_t *expected, const uint8_t *after,
                          size_t len, int code, uint32_t *applied, uint32_t *skipped) {
    if (!journal_api || !journal_api->cp_mem || !journal_api->cp_mem->read || !journal_api->cp_mem->patch)
        return PILOT_STATUS_UNSUPPORTED;
    uint8_t before[VMOD_PATCH_MAX_BYTES], readback[VMOD_PATCH_MAX_BYTES];
    if (len == 0 || len > sizeof(before))
        return PILOT_STATUS_RANGE;
    const PilotCpMemApi *cp = journal_api->cp_mem;
    PilotStatus rc = cp->read(address, before, len);
    if (rc != PILOT_STATUS_OK)
        return rc;
    if (memcmp(before, after, len) == 0) {
        if (skipped) ++*skipped;
        return PILOT_STATUS_OK;
    }
    if (expected && memcmp(before, expected, len) != 0)
        return PILOT_STATUS_CONFLICT;
    if (!record_write(PATCH_CP, address, 0, before, after, len))
        return PILOT_STATUS_SYSTEM;
    rc = cp->patch(address, before, after, len);
    /* An unacknowledged code write can still be pending in CP's queue. */
    if (code && rc == PILOT_STATUS_IO)
        uncertain_cp_write = 1;
    if (rc != PILOT_STATUS_OK)
        return rc;
    if (cp->read(address, readback, len) != PILOT_STATUS_OK || memcmp(readback, after, len) != 0)
        return PILOT_STATUS_IO;
    if (applied) ++*applied;
    return PILOT_STATUS_OK;
}

static int restore_write(const struct PatchWrite *entry, int fd) {
    uint8_t current[VMOD_PATCH_MAX_BYTES], restored[VMOD_PATCH_MAX_BYTES];
    size_t len = entry->len;
    uint64_t address = entry->address;
    const PilotCpMemApi *cp = journal_api->cp_mem;
    if (entry->region == PATCH_AP)
        memcpy(current, (const void *)(uintptr_t)address, len);
    else if (entry->region == PATCH_AVCAM) {
        if (fd < 0 || !read_avcam(fd, address, current, len))
            return 0;
    } else if (cp->read(address, current, len) != PILOT_STATUS_OK) {
        return 0;
    }

    /* Restore only changed bytes and reject a third-party edit to those bytes. */
    memcpy(restored, current, len);
    for (size_t i = 0; i < len; ++i) {
        if (entry->before[i] == entry->after[i])
            continue;
        if (current[i] != entry->before[i] && current[i] != entry->after[i])
            return 0;
        restored[i] = entry->before[i];
    }

    if (entry->region == PATCH_AP)
        return write_ap(address, restored, len, entry->protection);
    if (memcmp(current, restored, len) == 0)
        return 1;
    if (entry->region == PATCH_AVCAM)
        return write_avcam(fd, address, restored, len);
    return cp->patch(address, current, restored, len) == PILOT_STATUS_OK &&
           cp->read(address, current, len) == PILOT_STATUS_OK &&
           memcmp(current, restored, len) == 0;
}

int vmod_patch_rollback(size_t checkpoint) {
    int ok = !uncertain_cp_write;
    int fd = -1;
    size_t writes = journal_count - checkpoint;
    while (journal_count > checkpoint) {
        const struct PatchWrite *entry = &journal[--journal_count];
        if (entry->region == PATCH_AVCAM && fd < 0)
            fd = open("/dev/mem", O_RDWR | O_SYNC);
        if (!restore_write(entry, fd)) {
            char line[112];
            snprintf(line, sizeof(line), "VMOD_ROLLBACK_WRITE_FAIL region=%d addr=0x%llx len=%zu",
                     entry->region, (unsigned long long)entry->address, entry->len);
            pm_emit_log(journal_api, line);
            ok = 0;
        }
    }
    if (fd >= 0)
        close(fd);
    char line[96];
    snprintf(line, sizeof(line), "VMOD_ROLLBACK writes=%zu verified=%d cp_unacked=%d",
             writes, ok, uncertain_cp_write);
    pm_emit_log(journal_api, line);
    return ok;
}
