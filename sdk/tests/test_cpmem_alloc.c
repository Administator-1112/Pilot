#define _GNU_SOURCE
#ifdef _WIN32
/* Minimal host shim so Windows clang can run the allocator & concurrency tests.
 * On Linux / WSL (run_host_tests.sh), the real <sys/file.h> flock + pthreads run. */
#define PILOT_CPMEM_CUSTOM_LOCK_SHIM 1
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <stdint.h>
#define open _open
#define close _close
#define LOCK_EX 2
#define LOCK_UN 8
typedef CRITICAL_SECTION pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER {0}
static volatile LONG g_win_init_done = 0;
static inline int pthread_mutex_lock(pthread_mutex_t *m)
{
    if (!m->DebugInfo) {
        while (InterlockedCompareExchange(&g_win_init_done, 1, 0) != 0) {}
        if (!m->DebugInfo) InitializeCriticalSection(m);
        InterlockedExchange(&g_win_init_done, 0);
    }
    EnterCriticalSection(m);
    return 0;
}
static inline int pthread_mutex_unlock(pthread_mutex_t *m)
{
    LeaveCriticalSection(m);
    return 0;
}
static HANDLE g_win_flock_mtx = NULL;
static inline int flock(int fd, int op)
{
    (void)fd;
    if (!g_win_flock_mtx) {
        HANDLE h = CreateMutexA(NULL, FALSE, NULL);
        if (InterlockedCompareExchangePointer(&g_win_flock_mtx, h, NULL) != NULL)
            CloseHandle(h);
    }
    if (op == LOCK_EX)
        WaitForSingleObject(g_win_flock_mtx, INFINITE);
    else if (op == LOCK_UN)
        ReleaseMutex(g_win_flock_mtx);
    return 0;
}
#define PILOT_CPMEM_LOCK_PATH "test_cp_alloc.lock"
#else
#define PILOT_CPMEM_LOCK_PATH "/tmp/pilot_test_cp_alloc.lock"
#include <pthread.h>
#endif

#include "cp_target_a6700_fw200.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- Mock CP memory backing store covering all A6700 target ranges --- */
typedef struct {
    uint32_t base;
    uint32_t size;
    uint8_t *buf;
} MockRegion;

static MockRegion g_regions[8];
static uint32_t g_region_count = 0;
static uint32_t g_trigger_exec_count = 0;
static uint32_t g_arena_boot_count = 0;
static uint32_t g_icache_flush_count = 0;
static uint32_t g_l1_entries[3];
static const PilotCpTargetConfig *g_active_cfg = NULL;

#ifdef _WIN32
static CRITICAL_SECTION g_mock_cs;
static void mock_lock(void) { EnterCriticalSection(&g_mock_cs); }
static void mock_unlock(void) { LeaveCriticalSection(&g_mock_cs); }
#else
static pthread_mutex_t g_mock_mtx = PTHREAD_MUTEX_INITIALIZER;
static void mock_lock(void) { pthread_mutex_lock(&g_mock_mtx); }
static void mock_unlock(void) { pthread_mutex_unlock(&g_mock_mtx); }
#endif

static uint8_t *mock_ptr(uint64_t addr, size_t len)
{
    for (uint32_t i = 0; i < g_region_count; ++i) {
        if (addr >= g_regions[i].base &&
            addr + len <= (uint64_t)g_regions[i].base + g_regions[i].size) {
            return g_regions[i].buf + (addr - g_regions[i].base);
        }
    }
    return NULL;
}

static PilotStatus mock_cp_read(uint64_t cp_address, void *output, size_t length)
{
    mock_lock();
    uint8_t *p = mock_ptr(cp_address, length);
    if (!p) {
        mock_unlock();
        return PILOT_STATUS_RANGE;
    }
    memcpy(output, p, length);
    mock_unlock();
    return PILOT_STATUS_OK;
}

static PilotStatus mock_cp_patch(uint64_t cp_address,
                                 const void *expected,
                                 const void *replacement,
                                 size_t length)
{
    mock_lock();
    uint8_t *p = mock_ptr(cp_address, length);
    if (!p) {
        mock_unlock();
        return PILOT_STATUS_RANGE;
    }
    if (expected && memcmp(p, expected, length) != 0) {
        mock_unlock();
        return PILOT_STATUS_CONFLICT;
    }
    memcpy(p, replacement, length);

    /* Simulate CP executing the trigger_site stub when patched away from orig bytes. */
    if (g_active_cfg &&
        cp_address == g_active_cfg->trigger_site_va &&
        length == 4u &&
        memcmp(p, g_active_cfg->trigger_orig_bytes, 4u) != 0) {
        uint8_t *scratch = mock_ptr(g_active_cfg->uipc_scratch_va, 4u);
        if (memcmp(p, g_active_cfg->trigger_patch_bytes, 4u) == 0 && scratch &&
            memcmp(scratch, g_active_cfg->icache_flush_stub_bytes, 4u) == 0) {
            g_icache_flush_count++;
        } else if (memcmp(p, g_active_cfg->trigger_patch_bytes, 4u) == 0) {
            uint8_t *l1 = mock_ptr(g_active_cfg->rodata_l1_start_va,
                                   g_active_cfg->rodata_l1_count * 4u);
            assert(l1 != NULL);
            for (uint32_t i = 0; i < g_active_cfg->rodata_l1_count; ++i) {
                uint32_t v = pilot_cpmem_rd_le32(l1 + i * 4u);
                v &= ~g_active_cfg->rodata_clear_mask;
                pilot_cpmem_wr_le32(l1 + i * 4u, v);
            }
            g_trigger_exec_count++;
        } else {
                /* Simulate CP heap arena bootstrap stub setting state phase=6 + L1[0x37]. */
                uint8_t *st_base = mock_ptr(g_active_cfg->state_caves[0].start_va,
                                            g_active_cfg->state_caves[0].end_va - g_active_cfg->state_caves[0].start_va);
                uint32_t st_len = g_active_cfg->state_caves[0].end_va - g_active_cfg->state_caves[0].start_va;
                for (uint32_t off = 0; off + 32u <= st_len; off += 4u) {
                    if (pilot_cpmem_rd_le32(st_base + off) == PILOT_CPMEM_ARENA_MAGIC &&
                        pilot_cpmem_rd_le32(st_base + off + 4u) == 0u) {
                        pilot_cpmem_wr_le32(st_base + off + 4u, 6u);
                        pilot_cpmem_wr_le32(st_base + off + 16u, 0x0361F100u);
                        pilot_cpmem_wr_le32(st_base + off + 20u, 0x0361F400u);
                        pilot_cpmem_wr_le32(st_base + off + 24u, 0x03620000u);
                        pilot_cpmem_wr_le32(st_base + off + 28u, 0x03720000u);
                        uint8_t *l1_al = mock_ptr(g_active_cfg->heap_l1_base_va + g_active_cfg->alias_l1_index * 4u, 4u);
                        assert(l1_al != NULL);
                        pilot_cpmem_wr_le32(l1_al, 0x0361F401u);
                        g_arena_boot_count++;
                        break;
                    }
                }
        }
    }

    mock_unlock();
    return PILOT_STATUS_OK;
}

static PilotCpMemApi g_mock_cp_mem = {
    .struct_size = sizeof(PilotCpMemApi),
    .read = mock_cp_read,
    .patch = mock_cp_patch,
};

static PilotApi g_mock_api = {
    .abi_version = PILOT_ABI_VERSION,
    .struct_size = sizeof(PilotApi),
    .feature_flags = PILOT_FEATURE_CP_MEMORY,
    .cp_mem = &g_mock_cp_mem,
};

static void reset_mock_cp(const PilotCpTargetConfig *cfg)
{
    for (uint32_t i = 0; i < g_region_count; ++i) {
        free(g_regions[i].buf);
        g_regions[i].buf = NULL;
    }
    g_region_count = 0;
    g_trigger_exec_count = 0;
    g_arena_boot_count = 0;
    g_icache_flush_count = 0;
    g_active_cfg = cfg;

    /* 1. Trigger site + surrounding bytes */
    g_regions[g_region_count++] = (MockRegion){ 0x004A7E00u, 0x100u, calloc(1, 0x100u) };
    memcpy(g_regions[0].buf + (cfg->trigger_site_va - 0x004A7E00u),
           cfg->trigger_orig_bytes, 4u);

    /* 2. Scratchpad (zeros) */
    g_regions[g_region_count++] = (MockRegion){ cfg->uipc_scratch_va, cfg->uipc_scratch_size, calloc(1, cfg->uipc_scratch_size) };

    /* 3. L1 entries (stock XN=1: 0x00D18C1E, 0x00E18C1E, 0x00F18C1E) */
    g_regions[g_region_count++] = (MockRegion){ 0x01AD4000u, 0x100u, calloc(1, 0x100u) };
    g_l1_entries[0] = 0x00D18C1Eu;
    g_l1_entries[1] = 0x00E18C1Eu;
    g_l1_entries[2] = 0x00F18C1Eu;
    for (uint32_t i = 0; i < 3u; ++i) {
        pilot_cpmem_wr_le32(g_regions[2].buf + (cfg->rodata_l1_start_va - 0x01AD4000u) + i * 4u,
                            g_l1_entries[i]);
    }

    /* 4. Dead-code .text cave filled with non-zero stock garbage to test non-zero initialization */
    uint32_t cc_sz = cfg->code_caves[0].end_va - cfg->code_caves[0].start_va;
    uint8_t *cc_buf = malloc(cc_sz);
    memset(cc_buf, 0xA5, cc_sz);
    g_regions[g_region_count++] = (MockRegion){ cfg->code_caves[0].start_va, cc_sz, cc_buf };

    /* 5. Audited .rodata cave (requires_rodata_unlock = 1) */
    g_regions[g_region_count++] = (MockRegion){ 0x00E00000u, 0x1000u, calloc(1, 0x1000u) };

    /* 6. State .bss cave */
    uint32_t st_sz = cfg->state_caves[0].end_va - cfg->state_caves[0].start_va;
    g_regions[g_region_count++] = (MockRegion){ cfg->state_caves[0].start_va, st_sz, calloc(1, st_sz) };

    /* 7. L1 heap/alias entries + CP heap arena backing (0x03620000..0x03660000) */
    pilot_cpmem_wr_le32(g_regions[2].buf + cfg->heap_l1_index * 4u, cfg->heap_l1_expected);
    pilot_cpmem_wr_le32(g_regions[2].buf + cfg->alias_l1_index * 4u, 0u);
    g_regions[g_region_count++] = (MockRegion){ 0x03620000u, cfg->heap_arena_default_bytes, calloc(1, cfg->heap_arena_default_bytes) };
}

typedef struct {
    const PilotCpTargetConfig *cfg;
    uint32_t tag;
    uint32_t size;
    uint32_t out_va;
    PilotStatus rc;
} ThreadJob;

#ifdef _WIN32
static DWORD WINAPI worker_fn(LPVOID arg)
#else
static void *worker_fn(void *arg)
#endif
{
    ThreadJob *job = (ThreadJob *)arg;
    job->rc = pilot_cpmem_alloc_code(&g_mock_api, job->cfg, job->tag, job->size, &job->out_va);
    return 0;
}

int main(void)
{
#ifdef _WIN32
    InitializeCriticalSection(&g_mock_cs);
#endif
    /* Build a test target config that includes both the real .text cave and an .rodata cave */
    PilotCpCaveRange mixed_caves[2] = {
        kPilotCpCodeCaves_a6700_fw200[0],
        { 0x00E00000u, 0x00E01000u, 1u, "test_rodata_cave" }
    };
    PilotCpTargetConfig cfg = kPilotCpTarget_a6700_fw200;
    cfg.code_caves = mixed_caves;
    cfg.code_cave_count = 2u;

    reset_mock_cp(&cfg);

    /* 1. Multi-threaded race across 8 threads (overlapping sizes spill into .rodata cave) */
    ThreadJob jobs[8];
#ifdef _WIN32
    HANDLE th[8];
#else
    pthread_t th[8];
#endif
    for (int i = 0; i < 8; ++i) {
        jobs[i].cfg = &cfg;
        jobs[i].tag = 0x54414730u + (uint32_t)i;
        jobs[i].size = 700u; /* 8 * (16 + 704) = 5760 B -> spills from 3672B .text into .rodata */
        jobs[i].out_va = 0u;
        jobs[i].rc = PILOT_STATUS_SYSTEM;
#ifdef _WIN32
        th[i] = CreateThread(NULL, 0, worker_fn, &jobs[i], 0, NULL);
        assert(th[i] != NULL);
#else
        assert(pthread_create(&th[i], NULL, worker_fn, &jobs[i]) == 0);
#endif
    }
    for (int i = 0; i < 8; ++i) {
#ifdef _WIN32
        WaitForSingleObject(th[i], INFINITE);
        CloseHandle(th[i]);
#else
        pthread_join(th[i], NULL);
#endif
        assert(jobs[i].rc == PILOT_STATUS_OK);
        assert((jobs[i].out_va & 15u) == 0u);
        for (int j = 0; j < i; ++j) {
            uint32_t a0 = jobs[i].out_va - PILOT_CPMEM_HDR_BYTES;
            uint32_t a1 = jobs[i].out_va + 704u;
            uint32_t b0 = jobs[j].out_va - PILOT_CPMEM_HDR_BYTES;
            uint32_t b1 = jobs[j].out_va + 704u;
            assert(a1 <= b0 || b1 <= a0);
        }
    }

    /* Verify .rodata unlock triggered ONCE and restored trigger_site + scratch */
    assert(g_trigger_exec_count == 1u);
    uint8_t trig_now[4];
    assert(mock_cp_read(cfg.trigger_site_va, trig_now, 4u) == PILOT_STATUS_OK);
    assert(memcmp(trig_now, cfg.trigger_orig_bytes, 4u) == 0);
    uint8_t l1_after[12];
    assert(mock_cp_read(cfg.rodata_l1_start_va, l1_after, 12u) == PILOT_STATUS_OK);
    assert(pilot_cpmem_rd_le32(l1_after + 0u) == 0x00D18C0Eu);
    assert(pilot_cpmem_rd_le32(l1_after + 4u) == 0x00E18C0Eu);
    assert(pilot_cpmem_rd_le32(l1_after + 8u) == 0x00F18C0Eu);

    /* 2. Idempotent tag reuse & size conflict check */
    uint32_t reuse_va = 0u;
    assert(pilot_cpmem_alloc_code(&g_mock_api, &cfg, jobs[0].tag, 500u, &reuse_va) == PILOT_STATUS_OK);
    assert(reuse_va == jobs[0].out_va);
    assert(pilot_cpmem_alloc_code(&g_mock_api, &cfg, jobs[0].tag, 1200u, &reuse_va) == PILOT_STATUS_CONFLICT);

    /* 3. Free + split reuse */
    assert(pilot_cpmem_free(&g_mock_api, jobs[1].out_va, jobs[1].tag) == PILOT_STATUS_OK);
    uint32_t split_va = 0u;
    assert(pilot_cpmem_alloc_code(&g_mock_api, &cfg, 0x4E455731u, 128u, &split_va) == PILOT_STATUS_OK);
    assert(split_va == jobs[1].out_va);

    /* 4. State cave allocation + >4096 B blob write */
    uint32_t st_va = 0u;
    assert(pilot_cpmem_alloc_state(&g_mock_api, &cfg, 0x53543031u, 4500u, &st_va) == PILOT_STATUS_OK);
    assert(st_va == cfg.state_caves[0].start_va + PILOT_CPMEM_HDR_BYTES);
    uint8_t big_blob[4500];
    for (size_t i = 0; i < sizeof(big_blob); ++i)
        big_blob[i] = (uint8_t)(i * 7u + 3u);
    assert(pilot_cpmem_write_blob(&g_mock_api, st_va, big_blob, sizeof(big_blob)) == PILOT_STATUS_OK);
    uint8_t rd_blob[4500];
    assert(mock_cp_read(st_va, rd_blob, 4096u) == PILOT_STATUS_OK);
    assert(mock_cp_read(st_va + 4096u, rd_blob + 4096u, 404u) == PILOT_STATUS_OK);
    assert(memcmp(big_blob, rd_blob, sizeof(big_blob)) == 0);

    /* 5. Thumb-2 B.W encoding check (0x004A7E52 -> 0x00C12D68 == 6a f3 89 b7) */
    uint8_t bw[4];
    assert(pilot_cpmem_encode_thumb2_branch(0x004A7E52u, 0x00C12D68u, 0, bw) == 0);
    assert(bw[0] == 0x6Au && bw[1] == 0xF3u && bw[2] == 0x89u && bw[3] == 0xB7u);

    /* 6. Service-style sdk->cpmem->cave & sdk->cpmem->malloc / write_code / hook_far */
    PilotCpMemService cpmem_svc;
    PilotCpCaveService cave_svc;
    pilot_cpmem_service_bind(&cpmem_svc, &cave_svc, &g_mock_api, &cfg);

    uint32_t cave_va = 0u;
    assert(cpmem_svc.cave->alloc(cpmem_svc.cave, 0x43415631u, 32u, &cave_va) == PILOT_STATUS_OK);
    assert(cave_va >= cfg.code_caves[0].start_va && cave_va < cfg.code_caves[0].end_va);
    assert(cpmem_svc.cave->free(cpmem_svc.cave, cave_va, 0x43415631u) == PILOT_STATUS_OK);

    PilotCpAlloc blk1 = {0}, blk2 = {0}, blk1_reuse = {0};
    assert(cpmem_svc.malloc(&cpmem_svc, 0x50504C31u, 8192u, &blk1) == PILOT_STATUS_OK);
    assert(g_arena_boot_count == 1u);
    assert(blk1.rw_va == 0x03620000u + PILOT_CPMEM_HDR_BYTES);
    assert(blk1.exec_va == 0x03720000u + PILOT_CPMEM_HDR_BYTES);
    assert(blk1.size == 8192u);

    /* Idempotent tag reuse & second allocation without re-bootstrapping CP arena */
    assert(cpmem_svc.malloc(&cpmem_svc, 0x50504C31u, 8192u, &blk1_reuse) == PILOT_STATUS_OK);
    assert(blk1_reuse.rw_va == blk1.rw_va && blk1_reuse.exec_va == blk1.exec_va);
    assert(cpmem_svc.malloc(&cpmem_svc, 0x50504C32u, 4096u, &blk2) == PILOT_STATUS_OK);
    assert(g_arena_boot_count == 1u);
    assert(blk2.rw_va >= blk1.rw_va + 8192u + PILOT_CPMEM_HDR_BYTES);
    assert((blk2.exec_va - 0x03720000u) == (blk2.rw_va - 0x03620000u));

    uint8_t sample_code[64];
    for (size_t i = 0; i < sizeof(sample_code); ++i)
        sample_code[i] = (uint8_t)(i + 1u);
    assert(cpmem_svc.write_code(&cpmem_svc, &blk1, 0u, sample_code, sizeof(sample_code)) == PILOT_STATUS_OK);
    assert(g_icache_flush_count == 1u);
    uint8_t rd_code[64];
    assert(mock_cp_read(blk1.rw_va, rd_code, sizeof(rd_code)) == PILOT_STATUS_OK);
    assert(memcmp(sample_code, rd_code, sizeof(sample_code)) == 0);

    assert(cpmem_svc.hook_far(&cpmem_svc, cfg.trigger_site_va, cfg.trigger_orig_bytes, 1, blk1.exec_va, 0x484B3031u) == PILOT_STATUS_OK);
    assert(mock_cp_read(cfg.trigger_site_va, trig_now, 4u) == PILOT_STATUS_OK);
    assert(memcmp(trig_now, cfg.trigger_orig_bytes, 4u) != 0);
    assert(cpmem_svc.free(&cpmem_svc, &blk2, 0x50504C32u) == PILOT_STATUS_OK);

    printf("TEST_CPMEM_ALLOC_ALL_PASS\n");
    return 0;
}
