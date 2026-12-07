/* Pilot Module SDK — Header-Only General CP Still Capture Hook Hub (v1)
 *
 * Pure header-only, zero-extra-module, zero-PilotApi-ABI-change shared hub for
 * Sony ILCE-6700 FW 2.00 CP still capture pipeline:
 *   - Stage_MainEnc        (0x004823b0, r3=0, MainYc @ r4[+0x5b04])
 *   - Stage_EncodeJpeg_SCN (0x004817fa, r3=1, ScrYc  @ r4[+0x5b0c])
 *   - Stage_EncodeJpeg_THM (0x0048207c, r3=2, ThmYc  @ r4[+0x5b14])
 *
 * Multiple independent .so modules (e.g. pilot_cp_hdr.so, pilot_multi_exp.so,
 * LUT/Live-ND modules) simply `#include "pilot_general_hook.h"` and call
 * `pilot_still_hub_acquire(api)` to share ONE in-process hub singleton, ONE
 * CP triple-site hook, ONE 2 ms dispatch thread, ONE mutually-excluded AP DMM
 * 0x649 48 MB hardware pool, and unified ICDT DMA + SCN/THM preview sync.
 */
#ifndef PILOT_GENERAL_HOOK_H
#define PILOT_GENERAL_HOOK_H

#include "pilot_target_select.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ==================== Public Constants & Types ==================== */

#define PILOT_STILL_HOOK_ABI_V1       1u
#define PILOT_STILL_HUB_MAGIC         0x50485542u /* "PHUB" */
#define PILOT_STILL_CP_CODE_TAG       0x53484344u /* "SHCD" */
#define PILOT_STILL_CP_STATE_TAG      0x53485542u /* "SHUB" */
#define PILOT_STILL_MAX_LISTENERS     16
#define PILOT_STILL_MAX_GLOBALS       32
#define PILOT_STILL_MAX_EXCLUSIVES    8

#ifndef PILOT_STILL_HUB_ENV_KEY
#define PILOT_STILL_HUB_ENV_KEY       "PILOT_STILL_HUB_V1"
#endif

#ifndef PILOT_STILL_HUB_LOCK_PATH
#define PILOT_STILL_HUB_LOCK_PATH     "/tmp_wbshd/pilot/still_hub.lock"
#endif

typedef enum {
    PILOT_STILL_EVT_MAIN_PRE_ENC = 1u << 0, /* Stage_MainEnc (0x004823b0, MainYc) */
    PILOT_STILL_EVT_SCN_PRE_ENC  = 1u << 1, /* Stage_EncodeJpeg_SCN (0x004817fa, ScrYc) */
    PILOT_STILL_EVT_THM_PRE_ENC  = 1u << 2, /* Stage_EncodeJpeg_THM (0x0048207c, ThmYc) */
} PilotStillEventMask;

typedef enum {
    PILOT_STILL_FLAG_MAIN_MODIFIED = 1u << 0, /* Upstream listener modified MainYc */
    PILOT_STILL_FLAG_PREVIEW_READY = 1u << 1, /* Upstream listener published preview / hub synced it */
} PilotStillFrameFlags;

typedef struct {
    uint32_t event;       /* Single event bit (MAIN / SCN / THM) */
    uint32_t seq_id;      /* r4[+0x5c0c] */
    uint32_t frame_idx;   /* r4[+0x210] (0..planned-1) */
    uint32_t planned;     /* r4[+0x5c10] */
    uint32_t sub_type;    /* r4[+0x218] */
    uint32_t yc_handle;   /* CP DMM handle (MainYc / ScrYc / ThmYc) */
    uint32_t desc;        /* r4[+0x5f88] */
    uint32_t param_ptr;   /* r4 (ImageParam_Capture*) */
    uint16_t canvas_w;
    uint16_t canvas_h;
    uint16_t valid_w;
    uint16_t valid_h;
    uint32_t fmt_word;    /* [r1+0x18] (0x0 = packed 8-bit UYVY) */
    uint32_t flags;       /* Read/write flags propagated across listener chain */
} PilotStillFrame;

typedef enum {
    PILOT_HOOK_PASS     = 0, /* Unhandled / pass through to next listener */
    PILOT_HOOK_MODIFIED = 1, /* Modified pixels; allow lower-priority listeners to continue */
    PILOT_HOOK_CONSUMED = 2, /* Exclusively handled for this priority tier (priority/100) */
} PilotHookAction;

typedef PilotHookAction (*PilotStillCallback)(PilotStillFrame *frame, void *user_data);

typedef struct {
    const char        *name;        /* Debug name, e.g. "cp_hdr", "multi_exp" */
    uint32_t           event_mask;  /* Subscribed PilotStillEventMask bits */
    int                priority;    /* Smaller runs first: 100=multi-frame, 200=LUT, 300=probe */
    uint32_t           min_planned; /* Filter: 0=any, 3=only planned>=3 */
    uint32_t           max_planned; /* Filter: 0=unlimited, 1=single-shot only, 3=planned<=3 */
    int                enabled;     /* Runtime toggle (0 => CP zero-overhead bypass if all off) */
    PilotStillCallback cb;
    void              *user_data;
} PilotStillListener;

typedef struct PilotStillHub PilotStillHub;

struct PilotStillHub {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t struct_size;

    /* 1. Listener registration / unregistration / runtime enable */
    int (*register_listener)(PilotStillHub *hub, const PilotStillListener *spec, int *out_id);
    int (*unregister_listener)(PilotStillHub *hub, int listener_id);
    int (*set_enabled)(PilotStillHub *hub, int listener_id, int enabled);

    /* 2. Unified hardware ICDT DMA (auto D-Cache clean/inval when handle == hub DMM) */
    int (*icdt_copy)(PilotStillHub *hub,
                     uint32_t src_h, uint32_t src_off,
                     uint32_t dst_h, uint32_t dst_off,
                     uint32_t size);

    /* 3. Mutually-excluded AP DMM 0x649 48 MB hardware pool borrow */
    int  (*dmm_acquire)(PilotStillHub *hub, uint32_t *out_handle, uint8_t **out_va, size_t *out_size);
    void (*dmm_release)(PilotStillHub *hub);

    /* 4. One-call playback preview (SCN) & thumbnail (THM) sync */
    int (*publish_preview_uyvy)(PilotStillHub *hub, uint32_t seq_id, uint32_t frame_idx,
                                const uint8_t *uyvy, int w, int h);

    /* 5. Cross-module Global Domain (shared KV + mutually-exclusive mode locks) */
    int (*global_set)(PilotStillHub *hub, const char *key, uint64_t val, void *ptr);
    int (*global_get)(PilotStillHub *hub, const char *key, uint64_t *out_val, void **out_ptr);
    int (*global_del)(PilotStillHub *hub, const char *key);
    int (*exclusive_acquire)(PilotStillHub *hub, const char *channel, const char *owner);
    int (*exclusive_release)(PilotStillHub *hub, const char *channel, const char *owner);
    int (*exclusive_owner)(PilotStillHub *hub, const char *channel, char *out_owner, size_t cap);
};

/* ==================== Internal Hardware Definitions ==================== */

typedef struct { uint32_t unit_type, mode; } PilotStillDmmAllocIn;
typedef struct {
    uint32_t unit_type, unit_handle;
    uint64_t phys_addr;
    uint32_t size, pad14;
    int32_t  ret_code;
    uint32_t pad1c;
} PilotStillDmmAllocOut;
typedef struct { uint32_t unit_handle; } PilotStillDmmFreeIn;
typedef struct { int32_t ret_code; uint32_t pad[3]; } PilotStillDmmFreeOut;

typedef void (*PilotStillDmmAllocFn)(const PilotStillDmmAllocIn *, PilotStillDmmAllocOut *);
typedef void (*PilotStillDmmFreeFn)(const PilotStillDmmFreeIn *, PilotStillDmmFreeOut *);

typedef struct {
    uint32_t handle;
    uint32_t offset;
} PilotStillIcdtDesc;

typedef struct {
    const PilotStillIcdtDesc *src;
    const PilotStillIcdtDesc *dst;
    uint32_t size;
    uint32_t count;
    void (*callback)(int err, void *ud);
    void *user_data;
} PilotStillIcdtReq;

typedef int (*PilotStillIcdtAsyncFn)(const PilotStillIcdtReq *req);

/* CP shared memory layout: 4 x 64-byte cache lines (256B, 64B aligned) */
typedef struct {
    uint32_t active_event_mask; /* +0x00 */
    uint32_t planned_bitmap;    /* +0x04 */
    uint32_t ap_hub_ptr_lo;     /* +0x08 */
    uint32_t ap_hub_ptr_hi;     /* +0x0c */
    uint32_t timeout_ms;        /* +0x10 */
    uint32_t magic;             /* +0x14 */
    uint32_t pad[10];           /* +0x18..+0x3c */
} PilotStillCpCtrl;

typedef struct {
    uint32_t ready;      /* +0x00 */
    uint32_t ap_done;    /* +0x04 */
    uint32_t seq_id;     /* +0x08 */
    uint32_t frame_idx;  /* +0x0c */
    uint32_t planned;    /* +0x10 */
    uint32_t sub_type;   /* +0x14 */
    uint32_t enc_kind;   /* +0x18 */
    uint32_t yc_handle;  /* +0x1c */
    uint32_t desc_5f88;  /* +0x20 */
    uint32_t canvas_wh;  /* +0x24 */
    uint32_t valid_wh;   /* +0x28 */
    uint32_t fmt_word;   /* +0x2c */
    uint32_t param_ptr;  /* +0x30 */
    uint32_t run_count;  /* +0x34 */
    uint32_t hold_ms;    /* +0x38 */
    uint32_t pad;        /* +0x3c */
} PilotStillCpSlot;

typedef struct {
    PilotStillCpCtrl ctrl;      /* +0x00 */
    PilotStillCpSlot slots[3];  /* +0x40, +0x80, +0xc0 */
} PilotStillCpMem;

_Static_assert(sizeof(PilotStillCpCtrl) == 64, "PilotStillCpCtrl must be 64B");
_Static_assert(sizeof(PilotStillCpSlot) == 64, "PilotStillCpSlot must be 64B");
_Static_assert(sizeof(PilotStillCpMem)  == 256, "PilotStillCpMem must be 256B");

typedef struct {
    int                in_use;
    int                id;
    char               name[32];
    PilotStillListener spec;
} PilotStillListenerEntry;

typedef struct {
    int      in_use;
    char     key[32];
    uint64_t val;
    void    *ptr;
} PilotStillGlobalEntry;

typedef struct {
    int  in_use;
    char channel[32];
    char owner[32];
} PilotStillExclusiveEntry;

typedef struct {
    PilotStillHub pub; /* Must be first member for ABI-safe casting */

    const PilotApi          *api;
    pthread_mutex_t          lock;
    int                      next_listener_id;
    PilotStillListenerEntry  listeners[PILOT_STILL_MAX_LISTENERS];
    PilotStillGlobalEntry    globals[PILOT_STILL_MAX_GLOBALS];
    PilotStillExclusiveEntry exclusives[PILOT_STILL_MAX_EXCLUSIVES];

    /* CP state */
    uint32_t                cp_code_addr;
    uint32_t                cp_state_raw_addr;
    uint32_t                cp_state_addr; /* 64-byte aligned */
    volatile int            stop_worker;
    pthread_t               worker_thread;
    int                     worker_started;

    /* Hardware ICDT & DMM 0x649 */
    PilotStillIcdtAsyncFn   icdt_fn;
    PilotStillDmmAllocFn    dmm_alloc_fn;
    PilotStillDmmFreeFn     dmm_free_fn;
    pthread_mutex_t         dmm_lock;
    int                     dmm_ready;
    int                     dmm_borrowed;
    uint32_t                dmm_handle;
    uint64_t                dmm_phys;
    size_t                  dmm_size;
    int                     dmm_fd;
    uint8_t                *dmm_va;

    /* Preview buffer for automatic SCN/THM sync */
    uint8_t                *preview_uyvy;
    int                     prev_w;
    int                     prev_h;
    uint32_t                prev_seq_id;
    uint32_t                prev_frame_idx;
    int                     prev_done_mask; /* bit0=SCN, bit1=THM */
    struct timespec         prev_ts;
} PilotStillHubImpl;

/* ==================== Internal Helpers ==================== */

static inline void pilot_still_mlog(const PilotApi *api, const char *s)
{
    if (api && api->mlog && api->mlog->print)
        (void)api->mlog->print(api->mlog, s);
}

static inline long pilot_still_elapsed_ms(struct timespec t0, struct timespec t1)
{
    return (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
}

static inline void pilot_still_dcache_clean(const void *addr, size_t len)
{
#if defined(__aarch64__)
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t end = (uintptr_t)addr + len;
    __asm__ volatile("dsb ish" ::: "memory");
    for (; p < end; p += 64u)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)addr; (void)len;
#endif
}

static inline void pilot_still_dcache_clean_inval(const void *addr, size_t len)
{
#if defined(__aarch64__)
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t end = (uintptr_t)addr + len;
    __asm__ volatile("dsb ish" ::: "memory");
    for (; p < end; p += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)addr; (void)len;
#endif
}

static inline uint64_t pilot_still_find_appfw_base(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uint64_t base = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "appFw.so")) continue;
        unsigned long long lo = 0, hi = 0, off = 0;
        char perm[8] = {0};
        if (sscanf(line, "%llx-%llx %7s %llx", &lo, &hi, perm, &off) == 4 &&
            off == 0 && perm[0] == 'r') {
            base = (uint64_t)lo;
            break;
        }
    }
    fclose(f);
    return base;
}

/* Cross-DSO bootstrap lock (mirrors pilot_cpmem_alloc.h) */
static pthread_mutex_t g_pilot_still_local_mu = PTHREAD_MUTEX_INITIALIZER;

static inline int pilot_still_bootstrap_lock(void)
{
    pthread_mutex_lock(&g_pilot_still_local_mu);
    (void)mkdir("/tmp_wbshd", 0777);
    (void)mkdir("/tmp_wbshd/pilot", 0777);
    int fd = open(PILOT_STILL_HUB_LOCK_PATH, O_CREAT | O_RDWR, 0666);
    if (fd >= 0) {
        while (flock(fd, LOCK_EX) != 0) {
            if (errno != EINTR) break;
        }
    }
    return fd;
}

static inline void pilot_still_bootstrap_unlock(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
    pthread_mutex_unlock(&g_pilot_still_local_mu);
}

static inline PilotStillHub *pilot_still_validate_ptr(uint64_t raw)
{
    if (!raw) return NULL;
    PilotStillHub *h = (PilotStillHub *)(uintptr_t)raw;
    if (h->magic == PILOT_STILL_HUB_MAGIC &&
        h->abi_version == PILOT_STILL_HOOK_ABI_V1 &&
        h->struct_size >= sizeof(PilotStillHub)) {
        return h;
    }
    return NULL;
}

static inline PilotStillHub *pilot_still_find_from_env(void)
{
    const char *env = getenv(PILOT_STILL_HUB_ENV_KEY);
    if (!env || !env[0]) return NULL;
    char *end = NULL;
    unsigned long long val = strtoull(env, &end, 16);
    if (!end || *end != '\0') return NULL;
    return pilot_still_validate_ptr((uint64_t)val);
}

/* ==================== Control Line Sync ==================== */

static inline uint32_t pilot_still_calc_planned_bits(uint32_t min_p, uint32_t max_p)
{
    if (min_p == 0u && max_p == 0u)
        return 1u; /* bit 0 = wildcard (any planned) */
    uint32_t lo = (min_p == 0u) ? 1u : min_p;
    uint32_t hi = (max_p == 0u) ? 31u : max_p;
    if (lo > 31u || hi < lo)
        return 0u;
    if (hi > 31u)
        hi = 31u;
    uint32_t bits = 0u;
    for (uint32_t k = lo; k <= hi; ++k)
        bits |= (1u << k);
    return bits;
}

/* Caller must hold impl->lock */
static inline void pilot_still_sync_cp_ctrl_locked(PilotStillHubImpl *impl)
{
    uint32_t event_mask = 0u;
    uint32_t planned_bm = 0u;
    uint32_t timeout_ms = 3000u;

    for (int i = 0; i < PILOT_STILL_MAX_LISTENERS; ++i) {
        if (!impl->listeners[i].in_use || !impl->listeners[i].spec.enabled)
            continue;
        const PilotStillListener *s = &impl->listeners[i].spec;
        event_mask |= (s->event_mask & 0x7u);
        planned_bm |= pilot_still_calc_planned_bits(s->min_planned, s->max_planned);
        if (s->priority <= 150)
            timeout_ms = 11000u;
    }

    /* Enable SCN & THM on demand ONLY while a preview is actually pending!
     * When preview_uyvy == NULL, CP bypasses SCN & THM with 0 us overhead. */
    if (impl->preview_uyvy != NULL) {
        event_mask |= (PILOT_STILL_EVT_SCN_PRE_ENC | PILOT_STILL_EVT_THM_PRE_ENC);
        if (planned_bm == 0u)
            planned_bm = 1u;
    }

    PilotStillCpCtrl ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.active_event_mask = event_mask;
    ctrl.planned_bitmap    = planned_bm;
    uint64_t hub_ptr       = (uint64_t)(uintptr_t)&impl->pub;
    ctrl.ap_hub_ptr_lo     = (uint32_t)(hub_ptr & 0xffffffffULL);
    ctrl.ap_hub_ptr_hi     = (uint32_t)(hub_ptr >> 32);
    ctrl.timeout_ms        = timeout_ms;
    ctrl.magic             = PILOT_STILL_CP_STATE_TAG;

    if (impl->api && impl->api->cp_mem && impl->api->cp_mem->write && impl->cp_state_addr) {
        (void)impl->api->cp_mem->write(impl->cp_state_addr, &ctrl, sizeof(ctrl));
    }
}

/* ==================== Hardware DMM & ICDT Services ==================== */

/* Caller must hold impl->dmm_lock */
static inline void pilot_still_dmm_free_hw_locked(PilotStillHubImpl *impl)
{
    if (!impl->dmm_ready) return;
    if (impl->dmm_va && impl->dmm_va != MAP_FAILED) {
#ifdef PILOT_GENERAL_HOOK_TEST_SHIM
        free(impl->dmm_va);
#else
        munmap(impl->dmm_va, impl->dmm_size);
#endif
    }
    if (impl->dmm_fd >= 0) {
        close(impl->dmm_fd);
    }
    if (impl->dmm_free_fn && impl->dmm_handle) {
        PilotStillDmmFreeIn fi = {impl->dmm_handle};
        PilotStillDmmFreeOut fo = {0};
        impl->dmm_free_fn(&fi, &fo);
    }
    impl->dmm_va     = NULL;
    impl->dmm_fd     = -1;
    impl->dmm_handle = 0;
    impl->dmm_phys   = 0;
    impl->dmm_size   = 0;
    impl->dmm_ready  = 0;
}

/* Caller must hold impl->dmm_lock */
static inline int pilot_still_dmm_ensure_hw_locked(PilotStillHubImpl *impl)
{
    if (impl->dmm_ready) return 0;
    if (!impl->dmm_alloc_fn || !impl->dmm_free_fn) return -1;

    PilotStillDmmAllocIn in_ap = {PILOT_STILL_DMM_UNIT_JPG_AP, 0u};
    PilotStillDmmAllocOut out_ap = {0};
    impl->dmm_alloc_fn(&in_ap, &out_ap);
    if (out_ap.ret_code != 0 || out_ap.size == 0)
        return -2;

#ifdef PILOT_GENERAL_HOOK_TEST_SHIM
    uint8_t *va = (uint8_t *)calloc(1, out_ap.size);
    if (!va) {
        PilotStillDmmFreeIn fi = {out_ap.unit_handle};
        PilotStillDmmFreeOut fo = {0};
        impl->dmm_free_fn(&fi, &fo);
        return -4;
    }
    impl->dmm_fd = -1;
#else
    if (!out_ap.phys_addr) {
        PilotStillDmmFreeIn fi = {out_ap.unit_handle};
        PilotStillDmmFreeOut fo = {0};
        impl->dmm_free_fn(&fi, &fo);
        return -2;
    }
    int mfd = open("/dev/mem", O_RDWR);
    if (mfd < 0) {
        PilotStillDmmFreeIn fi = {out_ap.unit_handle};
        PilotStillDmmFreeOut fo = {0};
        impl->dmm_free_fn(&fi, &fo);
        return -3;
    }
    uint8_t *va = (uint8_t *)mmap(NULL, out_ap.size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, mfd, (off_t)out_ap.phys_addr);
    if (va == MAP_FAILED) {
        close(mfd);
        PilotStillDmmFreeIn fi = {out_ap.unit_handle};
        PilotStillDmmFreeOut fo = {0};
        impl->dmm_free_fn(&fi, &fo);
        return -4;
    }
    impl->dmm_fd = mfd;
#endif
    impl->dmm_handle = out_ap.unit_handle;
    impl->dmm_phys   = out_ap.phys_addr;
    impl->dmm_size   = out_ap.size;
    impl->dmm_va     = va;
    impl->dmm_ready  = 1;
    return 0;
}

static int pilot_still_api_dmm_acquire(PilotStillHub *hub, uint32_t *out_handle,
                                       uint8_t **out_va, size_t *out_size)
{
    if (!hub || !out_handle || !out_va || !out_size) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->dmm_lock);
    int rc = pilot_still_dmm_ensure_hw_locked(impl);
    if (rc != 0) {
        pthread_mutex_unlock(&impl->dmm_lock);
        return rc;
    }
    impl->dmm_borrowed = 1;
    *out_handle = impl->dmm_handle;
    *out_va     = impl->dmm_va;
    *out_size   = impl->dmm_size;
    /* Keep dmm_lock held until dmm_release() for strict mutual exclusion */
    return 0;
}

static void pilot_still_api_dmm_release(PilotStillHub *hub)
{
    if (!hub) return;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    impl->dmm_borrowed = 0;
    /* Always return 0x649 immediately so Sony Playback never stalls waiting for it */
    pilot_still_dmm_free_hw_locked(impl);
    pthread_mutex_unlock(&impl->dmm_lock);
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             done;
    int             err;
} PilotStillIcdtWait;

static void pilot_still_icdt_cb(int err, void *ud)
{
    PilotStillIcdtWait *w = (PilotStillIcdtWait *)ud;
    pthread_mutex_lock(&w->mu);
    w->err  = err;
    w->done = 1;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

static int pilot_still_api_icdt_copy(PilotStillHub *hub,
                                     uint32_t src_h, uint32_t src_off,
                                     uint32_t dst_h, uint32_t dst_off,
                                     uint32_t size)
{
    if (!hub || size == 0u) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    if (!impl->icdt_fn) return -2;

    int src_is_ap = (impl->dmm_ready && src_h == impl->dmm_handle &&
                     (size_t)src_off + (size_t)size <= impl->dmm_size);
    int dst_is_ap = (impl->dmm_ready && dst_h == impl->dmm_handle &&
                     (size_t)dst_off + (size_t)size <= impl->dmm_size);

    PilotStillIcdtDesc s = {src_h, src_off};
    PilotStillIcdtDesc d = {dst_h, dst_off};

    /* Retry transient ICDT channel-busy (irc == 6) during concurrent CP JPEG transfers */
    int rc = -1;
    for (int attempt = 0; attempt < 25; ++attempt) {
        if (src_is_ap && attempt == 0)
            pilot_still_dcache_clean(impl->dmm_va + src_off, size);
        if (dst_is_ap)
            pilot_still_dcache_clean_inval(impl->dmm_va + dst_off, size);

        PilotStillIcdtWait w = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, -1};
        PilotStillIcdtReq req = {&s, &d, size, 1u, pilot_still_icdt_cb, &w};

        rc = impl->icdt_fn(&req);
        if (rc == 0) {
            pthread_mutex_lock(&w.mu);
            while (!w.done)
                pthread_cond_wait(&w.cv, &w.mu);
            rc = w.err;
            pthread_mutex_unlock(&w.mu);
        }
        pthread_mutex_destroy(&w.mu);
        pthread_cond_destroy(&w.cv);

        if (rc != 6)
            break;
        struct timespec backoff = {.tv_sec = 0, .tv_nsec = 10000000L}; /* 10 ms */
        nanosleep(&backoff, NULL);
    }

    if (rc == 0 && dst_is_ap)
        pilot_still_dcache_clean_inval(impl->dmm_va + dst_off, size);
    return rc;
}

/* ==================== Cross-Module Global Domain API ==================== */

static int pilot_still_api_global_set(PilotStillHub *hub, const char *key,
                                      uint64_t val, void *ptr)
{
    if (!hub || !key || !key[0]) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);

    int free_slot = -1;
    for (int i = 0; i < PILOT_STILL_MAX_GLOBALS; ++i) {
        if (impl->globals[i].in_use) {
            if (strncmp(impl->globals[i].key, key, sizeof(impl->globals[i].key)) == 0) {
                impl->globals[i].val = val;
                impl->globals[i].ptr = ptr;
                pthread_mutex_unlock(&impl->lock);
                return 0;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        pthread_mutex_unlock(&impl->lock);
        return -2;
    }
    impl->globals[free_slot].in_use = 1;
    snprintf(impl->globals[free_slot].key, sizeof(impl->globals[free_slot].key), "%s", key);
    impl->globals[free_slot].val = val;
    impl->globals[free_slot].ptr = ptr;
    pthread_mutex_unlock(&impl->lock);
    return 0;
}

static int pilot_still_api_global_get(PilotStillHub *hub, const char *key,
                                      uint64_t *out_val, void **out_ptr)
{
    if (!hub || !key || !key[0]) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);
    for (int i = 0; i < PILOT_STILL_MAX_GLOBALS; ++i) {
        if (impl->globals[i].in_use &&
            strncmp(impl->globals[i].key, key, sizeof(impl->globals[i].key)) == 0) {
            if (out_val) *out_val = impl->globals[i].val;
            if (out_ptr) *out_ptr = impl->globals[i].ptr;
            pthread_mutex_unlock(&impl->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&impl->lock);
    return -2;
}

static int pilot_still_api_global_del(PilotStillHub *hub, const char *key)
{
    if (!hub || !key || !key[0]) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);
    for (int i = 0; i < PILOT_STILL_MAX_GLOBALS; ++i) {
        if (impl->globals[i].in_use &&
            strncmp(impl->globals[i].key, key, sizeof(impl->globals[i].key)) == 0) {
            memset(&impl->globals[i], 0, sizeof(impl->globals[i]));
            pthread_mutex_unlock(&impl->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&impl->lock);
    return -2;
}

static int pilot_still_api_exclusive_acquire(PilotStillHub *hub,
                                             const char *channel, const char *owner)
{
    if (!hub || !channel || !channel[0] || !owner || !owner[0]) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);

    int free_slot = -1;
    for (int i = 0; i < PILOT_STILL_MAX_EXCLUSIVES; ++i) {
        if (impl->exclusives[i].in_use) {
            if (strncmp(impl->exclusives[i].channel, channel, sizeof(impl->exclusives[i].channel)) == 0) {
                int same = (strncmp(impl->exclusives[i].owner, owner,
                                    sizeof(impl->exclusives[i].owner)) == 0);
                pthread_mutex_unlock(&impl->lock);
                return same ? 0 : -EBUSY;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        pthread_mutex_unlock(&impl->lock);
        return -2;
    }
    impl->exclusives[free_slot].in_use = 1;
    snprintf(impl->exclusives[free_slot].channel, sizeof(impl->exclusives[free_slot].channel), "%s", channel);
    snprintf(impl->exclusives[free_slot].owner, sizeof(impl->exclusives[free_slot].owner), "%s", owner);
    pthread_mutex_unlock(&impl->lock);
    return 0;
}

static int pilot_still_api_exclusive_release(PilotStillHub *hub,
                                             const char *channel, const char *owner)
{
    if (!hub || !channel || !channel[0] || !owner || !owner[0]) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);
    for (int i = 0; i < PILOT_STILL_MAX_EXCLUSIVES; ++i) {
        if (impl->exclusives[i].in_use &&
            strncmp(impl->exclusives[i].channel, channel, sizeof(impl->exclusives[i].channel)) == 0) {
            if (strncmp(impl->exclusives[i].owner, owner, sizeof(impl->exclusives[i].owner)) != 0) {
                pthread_mutex_unlock(&impl->lock);
                return -EPERM;
            }
            memset(&impl->exclusives[i], 0, sizeof(impl->exclusives[i]));
            pthread_mutex_unlock(&impl->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&impl->lock);
    return 0;
}

static int pilot_still_api_exclusive_owner(PilotStillHub *hub, const char *channel,
                                           char *out_owner, size_t cap)
{
    if (!hub || !channel || !channel[0]) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);
    for (int i = 0; i < PILOT_STILL_MAX_EXCLUSIVES; ++i) {
        if (impl->exclusives[i].in_use &&
            strncmp(impl->exclusives[i].channel, channel, sizeof(impl->exclusives[i].channel)) == 0) {
            if (out_owner && cap > 0)
                snprintf(out_owner, cap, "%s", impl->exclusives[i].owner);
            pthread_mutex_unlock(&impl->lock);
            return 1;
        }
    }
    if (out_owner && cap > 0) out_owner[0] = '\0';
    pthread_mutex_unlock(&impl->lock);
    return 0;
}

/* ==================== Listener Management API ==================== */

static int pilot_still_api_register(PilotStillHub *hub, const PilotStillListener *spec, int *out_id)
{
    if (!hub || !spec || !spec->cb) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);

    int slot = -1;
    for (int i = 0; i < PILOT_STILL_MAX_LISTENERS; ++i) {
        if (!impl->listeners[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&impl->lock);
        return -2;
    }

    int id = ++impl->next_listener_id;
    PilotStillListenerEntry *e = &impl->listeners[slot];
    memset(e, 0, sizeof(*e));
    e->in_use = 1;
    e->id     = id;
    if (spec->name) {
        snprintf(e->name, sizeof(e->name), "%s", spec->name);
    } else {
        snprintf(e->name, sizeof(e->name), "listener_%d", id);
    }
    e->spec      = *spec;
    e->spec.name = e->name;

    pilot_still_sync_cp_ctrl_locked(impl);
    pthread_mutex_unlock(&impl->lock);

    if (out_id) *out_id = id;
    return 0;
}

static int pilot_still_api_unregister(PilotStillHub *hub, int listener_id)
{
    if (!hub || listener_id <= 0) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);

    int found = 0;
    for (int i = 0; i < PILOT_STILL_MAX_LISTENERS; ++i) {
        if (impl->listeners[i].in_use && impl->listeners[i].id == listener_id) {
            memset(&impl->listeners[i], 0, sizeof(impl->listeners[i]));
            found = 1;
            break;
        }
    }
    if (found)
        pilot_still_sync_cp_ctrl_locked(impl);

    pthread_mutex_unlock(&impl->lock);
    return found ? 0 : -2;
}

static int pilot_still_api_set_enabled(PilotStillHub *hub, int listener_id, int enabled)
{
    if (!hub || listener_id <= 0) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    pthread_mutex_lock(&impl->lock);

    int found = 0;
    for (int i = 0; i < PILOT_STILL_MAX_LISTENERS; ++i) {
        if (impl->listeners[i].in_use && impl->listeners[i].id == listener_id) {
            impl->listeners[i].spec.enabled = enabled ? 1 : 0;
            found = 1;
            break;
        }
    }
    if (found)
        pilot_still_sync_cp_ctrl_locked(impl);

    pthread_mutex_unlock(&impl->lock);
    return found ? 0 : -2;
}

/* ==================== Preview Sync (SCN & THM) ==================== */

static int pilot_still_api_publish_preview(PilotStillHub *hub, uint32_t seq_id, uint32_t frame_idx,
                                           const uint8_t *uyvy, int w, int h)
{
    if (!hub || !uyvy || w < 16 || h < 16 || (w & 1) != 0) return -1;
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    size_t bytes = (size_t)w * (size_t)h * 2u;
    uint8_t *copy = (uint8_t *)malloc(bytes);
    if (!copy) return -2;
    memcpy(copy, uyvy, bytes);

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    pthread_mutex_lock(&impl->lock);
    free(impl->preview_uyvy);
    impl->preview_uyvy   = copy;
    impl->prev_w         = w;
    impl->prev_h         = h;
    impl->prev_seq_id    = seq_id;
    impl->prev_frame_idx = frame_idx;
    impl->prev_done_mask = 0;
    impl->prev_ts        = now;
    pilot_still_sync_cp_ctrl_locked(impl);
    pthread_mutex_unlock(&impl->lock);
    return 0;
}

/* Scale UYVY (sw x sh) -> dst (dvw x dvh, stride dcw*2) and ICDT write-back to yc_handle */
static inline int pilot_still_write_scaled_preview(PilotStillHubImpl *impl,
                                                   const uint8_t *src_uyvy, int sw, int sh,
                                                   const PilotStillFrame *frame)
{
    int dcw = (int)frame->canvas_w;
    int dch = (int)frame->canvas_h;
    int dvw = (int)frame->valid_w;
    int dvh = (int)frame->valid_h;
    if (!src_uyvy || sw < 16 || sh < 16 || dcw < 32 || dch < 32 || dvw > dcw || dvh > dch)
        return -51;

    size_t dstride = (size_t)dcw * 2u;
    size_t dbytes  = dstride * (size_t)dch;

    uint32_t dmm_h = 0;
    uint8_t *dmm_va = NULL;
    size_t   dmm_sz = 0;
    int rc = pilot_still_api_dmm_acquire(&impl->pub, &dmm_h, &dmm_va, &dmm_sz);
    if (rc != 0) return -52;
    if (dbytes > dmm_sz) {
        pilot_still_api_dmm_release(&impl->pub);
        return -53;
    }

    size_t sstride = (size_t)sw * 2u;
    for (int y = 0; y < dvh; ++y) {
        int sy = (int)(((int64_t)y * sh) / dvh);
        if (sy >= sh) sy = sh - 1;
        const uint8_t *srow = src_uyvy + (size_t)sy * sstride;
        uint8_t *drow = dmm_va + (size_t)y * dstride;
        for (int x = 0; x < dvw; x += 2) {
            int sx0 = (int)(((int64_t)x * sw) / dvw);
            int sx1 = (int)(((int64_t)(x + 1) * sw) / dvw);
            if (sx0 >= sw) sx0 = sw - 1;
            if (sx1 >= sw) sx1 = sw - 1;
            const uint8_t *p0 = srow + (size_t)(sx0 & ~1) * 2u;
            const uint8_t *p1 = srow + (size_t)(sx1 & ~1) * 2u;
            uint8_t y0 = (sx0 & 1) ? p0[3] : p0[1];
            uint8_t y1 = (sx1 & 1) ? p1[3] : p1[1];
            uint8_t cb = (uint8_t)((p0[0] + p1[0] + 1) >> 1);
            uint8_t cr = (uint8_t)((p0[2] + p1[2] + 1) >> 1);
            size_t o = (size_t)x * 2u;
            drow[o + 0u] = cb;
            drow[o + 1u] = y0;
            drow[o + 2u] = cr;
            drow[o + 3u] = y1;
        }
        if (dcw > dvw) {
            uint8_t *pad = drow + (size_t)dvw * 2u;
            for (int x = dvw; x < dcw; x += 2) {
                pad[0] = 128u; pad[1] = 0u; pad[2] = 128u; pad[3] = 0u;
                pad += 4;
            }
        }
    }
    if (dch > dvh) {
        for (int y = dvh; y < dch; ++y)
            memcpy(dmm_va + (size_t)y * dstride, dmm_va + (size_t)(dvh - 1) * dstride, dstride);
    }

    int irc = pilot_still_api_icdt_copy(&impl->pub, dmm_h, 0u,
                                        frame->yc_handle, 0u, (uint32_t)dbytes);
    pilot_still_api_dmm_release(&impl->pub);
    return (irc == 0) ? 0 : -54;
}

/* ==================== Frame Dispatch Engine ==================== */

static inline void pilot_still_slot_to_frame(const PilotStillCpSlot *st, uint32_t evt_bit,
                                             PilotStillFrame *out)
{
    memset(out, 0, sizeof(*out));
    out->event     = evt_bit;
    out->seq_id    = st->seq_id;
    out->frame_idx = st->frame_idx;
    out->planned   = st->planned;
    out->sub_type  = st->sub_type;
    out->yc_handle = st->yc_handle;
    out->desc      = st->desc_5f88;
    out->param_ptr = st->param_ptr;
    out->canvas_w  = (uint16_t)(st->canvas_wh & 0xffffu);
    out->canvas_h  = (uint16_t)(st->canvas_wh >> 16);
    out->valid_w   = (uint16_t)(st->valid_wh & 0xffffu);
    out->valid_h   = (uint16_t)(st->valid_wh >> 16);
    out->fmt_word  = st->fmt_word;
    out->flags     = 0u;
}

static inline int pilot_still_listener_matches(const PilotStillListener *s,
                                               const PilotStillFrame *f)
{
    if (!s->enabled || !s->cb) return 0;
    if ((s->event_mask & f->event) == 0u) return 0;
    if (s->min_planned != 0u && f->planned < s->min_planned) return 0;
    if (s->max_planned != 0u && f->planned > s->max_planned) return 0;
    return 1;
}

static inline void pilot_still_dispatch_frame(PilotStillHubImpl *impl, PilotStillFrame *frame)
{
    /* Snapshot matching listeners under lock and sort by priority ascending */
    PilotStillListener snapshot[PILOT_STILL_MAX_LISTENERS];
    int count = 0;

    pthread_mutex_lock(&impl->lock);
    for (int i = 0; i < PILOT_STILL_MAX_LISTENERS; ++i) {
        if (!impl->listeners[i].in_use) continue;
        if (pilot_still_listener_matches(&impl->listeners[i].spec, frame)) {
            snapshot[count++] = impl->listeners[i].spec;
        }
    }
    pthread_mutex_unlock(&impl->lock);

    /* Insertion sort by priority (stable, small N <= 16) */
    for (int i = 1; i < count; ++i) {
        PilotStillListener key = snapshot[i];
        int j = i - 1;
        while (j >= 0 && snapshot[j].priority > key.priority) {
            snapshot[j + 1] = snapshot[j];
            --j;
        }
        snapshot[j + 1] = key;
    }

    int has_consumed_tier = 0;
    int consumed_tier = 0;
    for (int i = 0; i < count; ++i) {
        int tier = snapshot[i].priority / 100;
        if (has_consumed_tier && tier == consumed_tier)
            continue;
        PilotHookAction act = snapshot[i].cb(frame, snapshot[i].user_data);
        if (act == PILOT_HOOK_MODIFIED) {
            if (frame->event == PILOT_STILL_EVT_MAIN_PRE_ENC)
                frame->flags |= PILOT_STILL_FLAG_MAIN_MODIFIED;
        } else if (act == PILOT_HOOK_CONSUMED) {
            if (frame->event == PILOT_STILL_EVT_MAIN_PRE_ENC)
                frame->flags |= PILOT_STILL_FLAG_MAIN_MODIFIED;
            has_consumed_tier = 1;
            consumed_tier = tier;
        }
    }
}

static inline void pilot_still_clear_preview(PilotStillHubImpl *impl)
{
    pthread_mutex_lock(&impl->lock);
    if (impl->preview_uyvy) {
        free(impl->preview_uyvy);
        impl->preview_uyvy   = NULL;
        impl->prev_w         = 0;
        impl->prev_h         = 0;
        impl->prev_seq_id    = 0;
        impl->prev_frame_idx = 0;
        impl->prev_done_mask = 0;
        pilot_still_sync_cp_ctrl_locked(impl);
    }
    pthread_mutex_unlock(&impl->lock);

    /* Release cached DMM if nobody currently borrows it */
    pthread_mutex_lock(&impl->dmm_lock);
    if (!impl->dmm_borrowed && impl->dmm_ready)
        pilot_still_dmm_free_hw_locked(impl);
    pthread_mutex_unlock(&impl->dmm_lock);
}

static inline int pilot_still_install_cp_hooks(PilotStillHubImpl *impl);

static void *pilot_still_worker_main(void *arg)
{
    PilotStillHubImpl *impl = (PilotStillHubImpl *)arg;
    const struct timespec wait = {.tv_sec = 0, .tv_nsec = 2000000L}; /* 2 ms */
    uint32_t last_run[3] = {0, 0, 0};
    int wait_ticks[3] = {0, 0, 0};
    int health_ticks = 0;

    while (!impl->stop_worker) {
        /* Periodically (~1 s) verify CP did not cold-reboot (soft power-off / WBI wake).
         * If CP RAM was wiped back to stock, transparently re-install the triple-site
         * stub and re-sync all registered listeners' control line! */
#ifndef PILOT_STILL_HEALTH_TICKS
#define PILOT_STILL_HEALTH_TICKS 500 /* ~1 s at 2 ms poll */
#endif

        if (++health_ticks >= PILOT_STILL_HEALTH_TICKS) {
            health_ticks = 0;
            PilotStillCpCtrl ctrl;
            memset(&ctrl, 0, sizeof(ctrl));
            if (impl->api->cp_mem->read(impl->cp_state_addr, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK &&
                ctrl.magic != PILOT_STILL_CP_STATE_TAG) {
                uint8_t site12[12];
                if (impl->api->cp_mem->read(PILOT_STILL_SITE_MAIN_VA, site12, 12) == PILOT_STATUS_OK &&
                    memcmp(site12, kPilotStillStockMain, 12) == 0) {
                    pilot_still_mlog(impl->api, "STILL_HUB cp_wipe_detected -> rearming");
                    if (pilot_still_install_cp_hooks(impl) == 0) {
                        pthread_mutex_lock(&impl->lock);
                        pilot_still_sync_cp_ctrl_locked(impl);
                        pthread_mutex_unlock(&impl->lock);
                        last_run[0] = last_run[1] = last_run[2] = 0u;
                        wait_ticks[0] = wait_ticks[1] = wait_ticks[2] = 0;
                        char rmsg[128];
                        snprintf(rmsg, sizeof(rmsg),
                                 "STILL_HUB rearmed code=0x%08x state=0x%08x",
                                 impl->cp_code_addr, impl->cp_state_addr);
                        pilot_still_mlog(impl->api, rmsg);
                    }
                }
            }
        }

        PilotStillCpSlot slots[3];
        memset(slots, 0, sizeof(slots));
        uint32_t slots_addr = impl->cp_state_addr + (uint32_t)sizeof(PilotStillCpCtrl);

        if (impl->api->cp_mem->read(slots_addr, slots, sizeof(slots)) == PILOT_STATUS_OK) {
            /* 1) Always handle Slot 0 (MAIN_PRE_ENC) first */
            if (slots[0].ready == 1u && slots[0].run_count != last_run[0]) {
                last_run[0] = slots[0].run_count;
                PilotStillFrame frame;
                pilot_still_slot_to_frame(&slots[0], PILOT_STILL_EVT_MAIN_PRE_ENC, &frame);
                pilot_still_dispatch_frame(impl, &frame);

                uint32_t done = 1u;
                (void)impl->api->cp_mem->write(slots_addr + 4u, &done, sizeof(done));
                continue; /* Re-poll SCN/THM immediately without sleeping */
            }

            /* 2) Handle Slot 1 (SCN) and Slot 2 (THM) */
            for (int k = 1; k <= 2; ++k) {
                if (slots[k].ready == 1u && slots[k].run_count != last_run[k]) {
                    const PilotStillCpSlot *st = &slots[k];
                    uint32_t evt = (k == 1) ? PILOT_STILL_EVT_SCN_PRE_ENC
                                            : PILOT_STILL_EVT_THM_PRE_ENC;
                    PilotStillFrame frame;
                    pilot_still_slot_to_frame(st, evt, &frame);

                    /* Check if a matching preview is ready to auto-sync */
                    uint8_t *prev_copy = NULL;
                    int pw = 0, ph = 0;
                    int has_any_preview = 0;
                    pthread_mutex_lock(&impl->lock);
                    if (impl->preview_uyvy) {
                        has_any_preview = 1;
                        if (impl->prev_seq_id == st->seq_id &&
                            impl->prev_frame_idx == st->frame_idx) {
                            pw = impl->prev_w;
                            ph = impl->prev_h;
                            size_t bytes = (size_t)pw * (size_t)ph * 2u;
                            prev_copy = (uint8_t *)malloc(bytes);
                            if (prev_copy) memcpy(prev_copy, impl->preview_uyvy, bytes);
                        }
                    }
                    pthread_mutex_unlock(&impl->lock);

                    if (prev_copy) {
                        last_run[k] = st->run_count;
                        wait_ticks[k] = 0;
                        struct timespec pt0, pt1;
                        clock_gettime(CLOCK_MONOTONIC, &pt0);
                        int prc = pilot_still_write_scaled_preview(impl, prev_copy, pw, ph, &frame);
                        clock_gettime(CLOCK_MONOTONIC, &pt1);
                        free(prev_copy);
                        if (prc == 0)
                            frame.flags |= PILOT_STILL_FLAG_PREVIEW_READY;

                        char pmsg[160];
                        snprintf(pmsg, sizeof(pmsg),
                                 "STILL_HUB %s rc=%d seq=0x%08x f=%u h=0x%x %ux%u ms=%ld",
                                 (k == 1) ? "scn" : "thm", prc, st->seq_id, st->frame_idx,
                                 st->yc_handle, frame.valid_w, frame.valid_h,
                                 pilot_still_elapsed_ms(pt0, pt1));
                        pilot_still_mlog(impl->api, pmsg);

                        pilot_still_dispatch_frame(impl, &frame);

                        uint32_t done = 1u;
                        (void)impl->api->cp_mem->write(slots_addr + (uint32_t)k * 64u + 4u,
                                                       &done, sizeof(done));

                        int done_both = 0;
                        pthread_mutex_lock(&impl->lock);
                        if (impl->preview_uyvy && impl->prev_seq_id == st->seq_id &&
                            impl->prev_frame_idx == st->frame_idx) {
                            impl->prev_done_mask |= (1 << (k - 1));
                            done_both = (impl->prev_done_mask == 3);
                        }
                        pthread_mutex_unlock(&impl->lock);
                        if (done_both)
                            pilot_still_clear_preview(impl);
                    } else if (!has_any_preview) {
                        /* Normal dispatch (no preview pending); ACK immediately */
                        last_run[k] = st->run_count;
                        wait_ticks[k] = 0;
                        pilot_still_dispatch_frame(impl, &frame);
                        uint32_t done = 1u;
                        (void)impl->api->cp_mem->write(slots_addr + (uint32_t)k * 64u + 4u,
                                                       &done, sizeof(done));
                    } else {
                        /* Guard against SCN/THM arriving briefly before Main (100 ms cap) */
                        wait_ticks[k]++;
                        if (wait_ticks[k] > 50) {
                            last_run[k] = st->run_count;
                            wait_ticks[k] = 0;
                            pilot_still_dispatch_frame(impl, &frame);
                            uint32_t done = 1u;
                            (void)impl->api->cp_mem->write(slots_addr + (uint32_t)k * 64u + 4u,
                                                           &done, sizeof(done));
                        }
                    }
                }
            }

            /* 3) Expire stale preview buffer after 1.5 s idle */
            int expired = 0;
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            pthread_mutex_lock(&impl->lock);
            if (impl->preview_uyvy && pilot_still_elapsed_ms(impl->prev_ts, now) > 1500L)
                expired = 1;
            pthread_mutex_unlock(&impl->lock);
            if (expired)
                pilot_still_clear_preview(impl);
        }
        nanosleep(&wait, NULL);
    }
    return NULL;
}

/* ==================== Bootstrap & Public Entry Point ==================== */

static inline int pilot_still_install_cp_hooks(PilotStillHubImpl *impl)
{
    const PilotApi *api = impl->api;
    uint8_t act[12];

    /* Verify all 3 stock CP sites before touching anything */
    if (api->cp_mem->read(PILOT_STILL_SITE_MAIN_VA, act, 12) != PILOT_STATUS_OK ||
        memcmp(act, kPilotStillStockMain, 12) != 0) {
        pilot_still_mlog(api, "STILL_HUB abort reason=main_site_mismatch");
        return -10;
    }
    if (api->cp_mem->read(PILOT_STILL_SITE_SCN_VA, act, 12) != PILOT_STATUS_OK ||
        memcmp(act, kPilotStillStockScn, 12) != 0) {
        pilot_still_mlog(api, "STILL_HUB abort reason=scn_site_mismatch");
        return -11;
    }
    if (api->cp_mem->read(PILOT_STILL_SITE_THM_VA, act, 12) != PILOT_STATUS_OK ||
        memcmp(act, kPilotStillStockThm, 12) != 0) {
        pilot_still_mlog(api, "STILL_HUB abort reason=thm_site_mismatch");
        return -12;
    }

    PilotCpTargetConfig target = PILOT_ACTIVE_CP_TARGET_CONFIG;
    target.code_cave_count = 1u;
    target.rodata_unlock_enabled = 0u;

    uint32_t code_addr = 0, raw_state_addr = 0;
    /* Allocate 256 + 64 = 320B so we can strictly 64-byte align PilotStillCpMem */
    if (pilot_cpmem_alloc_code(api, &target, PILOT_STILL_CP_CODE_TAG,
                               sizeof(PILOT_ACTIVE_STILL_HOOK_CODE), &code_addr) != PILOT_STATUS_OK ||
        pilot_cpmem_alloc_state(api, &target, PILOT_STILL_CP_STATE_TAG,
                                sizeof(PilotStillCpMem) + 64u, &raw_state_addr) != PILOT_STATUS_OK) {
        pilot_still_mlog(api, "STILL_HUB abort reason=cpmem_alloc");
        return -13;
    }

    uint32_t aligned_state = (raw_state_addr + 63u) & ~63u;
    impl->cp_code_addr      = code_addr;
    impl->cp_state_raw_addr = raw_state_addr;
    impl->cp_state_addr     = aligned_state;

    PilotStillCpMem zmem;
    memset(&zmem, 0, sizeof(zmem));
    if (api->cp_mem->write(aligned_state, &zmem, sizeof(zmem)) != PILOT_STATUS_OK) {
        pilot_still_mlog(api, "STILL_HUB abort reason=zero_state");
        return -14;
    }

    uint8_t code[sizeof(PILOT_ACTIVE_STILL_HOOK_CODE)];
    memcpy(code, PILOT_ACTIVE_STILL_HOOK_CODE, sizeof(code));
    pilot_cpmem_wr_le32(code + PILOT_ACTIVE_STILL_STATE_ADDR_OFF, aligned_state);
    if (pilot_cpmem_write_blob(api, code_addr, code, sizeof(code)) != PILOT_STATUS_OK) {
        pilot_still_mlog(api, "STILL_HUB abort reason=write_code");
        return -15;
    }

    uint32_t entry_va = code_addr + PILOT_ACTIVE_STILL_HOOK_ENTRY_OFF;
    uint8_t br_main[4], br_scn[4], br_thm[4];
    if (pilot_cpmem_encode_thumb2_branch(PILOT_STILL_SITE_MAIN_VA, entry_va, 1, br_main) != 0 ||
        pilot_cpmem_encode_thumb2_branch(PILOT_STILL_SITE_SCN_VA,  entry_va, 1, br_scn)  != 0 ||
        pilot_cpmem_encode_thumb2_branch(PILOT_STILL_SITE_THM_VA,  entry_va, 1, br_thm)  != 0) {
        pilot_still_mlog(api, "STILL_HUB abort reason=branch_range");
        return -16;
    }

    if (api->cp_mem->patch(PILOT_STILL_SITE_MAIN_VA, kPilotStillStockMain, br_main, 4) != PILOT_STATUS_OK) {
        pilot_still_mlog(api, "STILL_HUB abort reason=patch_main");
        return -17;
    }
    if (api->cp_mem->patch(PILOT_STILL_SITE_SCN_VA, kPilotStillStockScn, br_scn, 4) != PILOT_STATUS_OK) {
        (void)api->cp_mem->patch(PILOT_STILL_SITE_MAIN_VA, br_main, kPilotStillStockMain, 4);
        pilot_still_mlog(api, "STILL_HUB abort reason=patch_scn");
        return -18;
    }
    if (api->cp_mem->patch(PILOT_STILL_SITE_THM_VA, kPilotStillStockThm, br_thm, 4) != PILOT_STATUS_OK) {
        (void)api->cp_mem->patch(PILOT_STILL_SITE_SCN_VA, br_scn, kPilotStillStockScn, 4);
        (void)api->cp_mem->patch(PILOT_STILL_SITE_MAIN_VA, br_main, kPilotStillStockMain, 4);
        pilot_still_mlog(api, "STILL_HUB abort reason=patch_thm");
        return -19;
    }

    return 0;
}

static inline int pilot_still_resolve_hw_syms(PilotStillHubImpl *impl)
{
#ifdef PILOT_GENERAL_HOOK_TEST_SHIM
    extern PilotStillIcdtAsyncFn pilot_still_test_get_icdt(void);
    extern PilotStillDmmAllocFn  pilot_still_test_get_dmm_alloc(void);
    extern PilotStillDmmFreeFn   pilot_still_test_get_dmm_free(void);
    impl->icdt_fn      = pilot_still_test_get_icdt();
    impl->dmm_alloc_fn = pilot_still_test_get_dmm_alloc();
    impl->dmm_free_fn  = pilot_still_test_get_dmm_free();
    return (impl->icdt_fn && impl->dmm_alloc_fn && impl->dmm_free_fn) ? 0 : -1;
#else
    uint64_t base = pilot_still_find_appfw_base();
    if (!base) {
        pilot_still_mlog(impl->api, "STILL_HUB abort reason=no_appfw");
        return -1;
    }
    uint32_t insn = *(const volatile uint32_t *)(uintptr_t)(base + PILOT_STILL_APPFW_IMPL_DMM_ALLOC);
    if (insn != PILOT_STILL_APPFW_INSN_DMM_ALLOC) {
        char msg[128];
        snprintf(msg, sizeof(msg), "STILL_HUB abort reason=dmm_fp insn=0x%08x", insn);
        pilot_still_mlog(impl->api, msg);
        return -2;
    }
    impl->icdt_fn = (PilotStillIcdtAsyncFn)dlsym(RTLD_DEFAULT, "interchip_transfer_async");
    if (!impl->icdt_fn) {
        pilot_still_mlog(impl->api, "STILL_HUB abort reason=no_icdt_sym");
        return -3;
    }
    impl->dmm_alloc_fn = (PilotStillDmmAllocFn)(uintptr_t)(base + PILOT_STILL_APPFW_THUNK_DMM_ALLOC);
    impl->dmm_free_fn  = (PilotStillDmmFreeFn)(uintptr_t)(base + PILOT_STILL_APPFW_THUNK_DMM_FREE);
    return 0;
#endif
}

static inline PilotStillHub *pilot_still_hub_acquire(const PilotApi *api)
{
    const size_t needed = offsetof(PilotApi, cp_mem) + sizeof(api->cp_mem);
    if (!api || api->abi_version != PILOT_ABI_VERSION || api->struct_size < needed ||
        !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->write || !api->cp_mem->patch) {
        return NULL;
    }

    int lock_fd = pilot_still_bootstrap_lock();

    /* Fast path: already bootstrapped by another module in this process */
    PilotStillHub *existing = pilot_still_find_from_env();
    if (existing) {
        pilot_still_bootstrap_unlock(lock_fd);
        return existing;
    }

    /* Fallback discovery: check CP shared state Line 0 for ap_hub_ptr */
    {
        PilotCpTargetConfig target = PILOT_ACTIVE_CP_TARGET_CONFIG;
        target.code_cave_count = 1u;
        target.rodata_unlock_enabled = 0u;
        uint32_t raw_state = 0;
        if (pilot_cpmem_alloc_state(api, &target, PILOT_STILL_CP_STATE_TAG,
                                    sizeof(PilotStillCpMem) + 64u, &raw_state) == PILOT_STATUS_OK) {
            uint32_t aligned = (raw_state + 63u) & ~63u;
            PilotStillCpCtrl ctrl;
            memset(&ctrl, 0, sizeof(ctrl));
            if (api->cp_mem->read(aligned, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK &&
                ctrl.magic == PILOT_STILL_CP_STATE_TAG) {
                uint64_t ptr = ((uint64_t)ctrl.ap_hub_ptr_hi << 32) | (uint64_t)ctrl.ap_hub_ptr_lo;
                existing = pilot_still_validate_ptr(ptr);
                if (existing) {
                    char hex[32];
                    snprintf(hex, sizeof(hex), "%llx", (unsigned long long)ptr);
                    (void)setenv(PILOT_STILL_HUB_ENV_KEY, hex, 1);
                    pilot_still_bootstrap_unlock(lock_fd);
                    return existing;
                }
            }
        }
    }

    /* Bootstrap Owner: allocate singleton, arm CP triple-hook, start 2 ms worker */
    PilotStillHubImpl *impl = (PilotStillHubImpl *)calloc(1, sizeof(PilotStillHubImpl));
    if (!impl) {
        pilot_still_bootstrap_unlock(lock_fd);
        return NULL;
    }

    impl->pub.magic                = PILOT_STILL_HUB_MAGIC;
    impl->pub.abi_version          = PILOT_STILL_HOOK_ABI_V1;
    impl->pub.struct_size          = (uint32_t)sizeof(PilotStillHub);
    impl->pub.register_listener    = pilot_still_api_register;
    impl->pub.unregister_listener  = pilot_still_api_unregister;
    impl->pub.set_enabled          = pilot_still_api_set_enabled;
    impl->pub.icdt_copy            = pilot_still_api_icdt_copy;
    impl->pub.dmm_acquire          = pilot_still_api_dmm_acquire;
    impl->pub.dmm_release          = pilot_still_api_dmm_release;
    impl->pub.publish_preview_uyvy = pilot_still_api_publish_preview;
    impl->pub.global_set           = pilot_still_api_global_set;
    impl->pub.global_get           = pilot_still_api_global_get;
    impl->pub.global_del           = pilot_still_api_global_del;
    impl->pub.exclusive_acquire    = pilot_still_api_exclusive_acquire;
    impl->pub.exclusive_release    = pilot_still_api_exclusive_release;
    impl->pub.exclusive_owner      = pilot_still_api_exclusive_owner;

    impl->api    = api;
    impl->dmm_fd = -1;
    pthread_mutex_init(&impl->lock, NULL);
    pthread_mutex_init(&impl->dmm_lock, NULL);

    if (pilot_still_resolve_hw_syms(impl) != 0 ||
        pilot_still_install_cp_hooks(impl) != 0) {
        pthread_mutex_destroy(&impl->lock);
        pthread_mutex_destroy(&impl->dmm_lock);
        free(impl);
        pilot_still_bootstrap_unlock(lock_fd);
        return NULL;
    }

    /* Publish initial control line (active_event_mask=0 => zero-overhead bypass) */
    pthread_mutex_lock(&impl->lock);
    pilot_still_sync_cp_ctrl_locked(impl);
    pthread_mutex_unlock(&impl->lock);

    /* Start the single 2 ms dispatch thread */
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        pthread_mutex_destroy(&impl->lock);
        pthread_mutex_destroy(&impl->dmm_lock);
        free(impl);
        pilot_still_bootstrap_unlock(lock_fd);
        return NULL;
    }
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int trc = pthread_create(&impl->worker_thread, &attr, pilot_still_worker_main, impl);
    pthread_attr_destroy(&attr);
    if (trc != 0) {
        pilot_still_mlog(api, "STILL_HUB abort reason=pthread_create");
        pthread_mutex_destroy(&impl->lock);
        pthread_mutex_destroy(&impl->dmm_lock);
        free(impl);
        pilot_still_bootstrap_unlock(lock_fd);
        return NULL;
    }
    impl->worker_started = 1;

    char hex[32];
    snprintf(hex, sizeof(hex), "%llx", (unsigned long long)(uintptr_t)&impl->pub);
    (void)setenv(PILOT_STILL_HUB_ENV_KEY, hex, 1);

    char msg[160];
    snprintf(msg, sizeof(msg), "STILL_HUB armed v1 code=0x%08x state=0x%08x hub=0x%s",
             impl->cp_code_addr, impl->cp_state_addr, hex);
    pilot_still_mlog(api, msg);

    pilot_still_bootstrap_unlock(lock_fd);
    return &impl->pub;
}

#endif /* PILOT_GENERAL_HOOK_H */
