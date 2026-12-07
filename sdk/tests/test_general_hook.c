#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE

#define PILOT_CPMEM_LOCK_PATH       "/tmp/pilot_test_gh_cp_alloc.lock"
#define PILOT_STILL_HUB_LOCK_PATH   "/tmp/pilot_test_gh_still_hub.lock"
#define PILOT_GENERAL_HOOK_TEST_SHIM 1
#define PILOT_STILL_HEALTH_TICKS     10 /* 20 ms for fast host test */

#include "pilot_general_hook.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ==================== Mock CP Memory + Hardware DMM/ICDT ==================== */

typedef struct {
    uint32_t base;
    uint32_t size;
    uint8_t *buf;
} MockRegion;

static MockRegion g_regions[8];
static int g_region_count = 0;
static pthread_mutex_t g_cp_mu = PTHREAD_MUTEX_INITIALIZER;

static void mock_add_region(uint32_t base, uint32_t size)
{
    assert(g_region_count < 8);
    g_regions[g_region_count].base = base;
    g_regions[g_region_count].size = size;
    g_regions[g_region_count].buf  = (uint8_t *)calloc(1, size);
    assert(g_regions[g_region_count].buf != NULL);
    g_region_count++;
}

static uint8_t *mock_resolve(uint32_t addr, size_t len)
{
    for (int i = 0; i < g_region_count; ++i) {
        if (addr >= g_regions[i].base &&
            (uint64_t)addr + len <= (uint64_t)g_regions[i].base + g_regions[i].size) {
            return g_regions[i].buf + (addr - g_regions[i].base);
        }
    }
    return NULL;
}

static PilotStatus mock_cp_read(uint64_t addr, void *dst, size_t len)
{
    pthread_mutex_lock(&g_cp_mu);
    uint8_t *p = mock_resolve((uint32_t)addr, len);
    if (!p) { pthread_mutex_unlock(&g_cp_mu); return PILOT_STATUS_RANGE; }
    memcpy(dst, p, len);
    pthread_mutex_unlock(&g_cp_mu);
    return PILOT_STATUS_OK;
}

static PilotStatus mock_cp_write(uint64_t addr, const void *src, size_t len)
{
    pthread_mutex_lock(&g_cp_mu);
    uint8_t *p = mock_resolve((uint32_t)addr, len);
    if (!p) { pthread_mutex_unlock(&g_cp_mu); return PILOT_STATUS_RANGE; }
    memcpy(p, src, len);
    pthread_mutex_unlock(&g_cp_mu);
    return PILOT_STATUS_OK;
}

static PilotStatus mock_cp_patch(uint64_t addr, const void *expected,
                                 const void *replacement, size_t len)
{
    pthread_mutex_lock(&g_cp_mu);
    uint8_t *p = mock_resolve((uint32_t)addr, len);
    if (!p) { pthread_mutex_unlock(&g_cp_mu); return PILOT_STATUS_RANGE; }
    if (expected && memcmp(p, expected, len) != 0) {
        pthread_mutex_unlock(&g_cp_mu);
        return PILOT_STATUS_UNSUPPORTED;
    }
    memcpy(p, replacement, len);
    pthread_mutex_unlock(&g_cp_mu);
    return PILOT_STATUS_OK;
}

static PilotStatus mock_mlog_print(const PilotModuleLogApi *self, const char *text)
{
    (void)self;
    printf("[MLOG] %s\n", text);
    return PILOT_STATUS_OK;
}

/* Mock DMM & ICDT */
static int g_dmm_alloc_calls = 0;
static int g_dmm_free_calls  = 0;
static int g_icdt_calls      = 0;
static int g_icdt_busy_left  = 2; /* Inject 2 transient irc=6 busy errors to verify retry */
static uint32_t g_last_icdt_src_h = 0, g_last_icdt_dst_h = 0, g_last_icdt_size = 0;
static uint32_t g_icdt_dst_handles[8];
static uint32_t g_icdt_dst_sizes[8];

static void mock_dmm_alloc(const PilotStillDmmAllocIn *in, PilotStillDmmAllocOut *out)
{
    assert(in->unit_type == PILOT_STILL_DMM_UNIT_JPG_AP);
    g_dmm_alloc_calls++;
    out->unit_type   = in->unit_type;
    out->unit_handle = 0x1000u + (uint32_t)g_dmm_alloc_calls;
    out->phys_addr   = 0x80000000ULL;
    out->size        = 4u * 1024u * 1024u; /* 4 MB for fast host test */
    out->ret_code    = 0;
}

static void mock_dmm_free(const PilotStillDmmFreeIn *in, PilotStillDmmFreeOut *out)
{
    (void)in;
    g_dmm_free_calls++;
    out->ret_code = 0;
}

static int mock_icdt_async(const PilotStillIcdtReq *req)
{
    assert(req && req->src && req->dst && req->callback && req->count == 1u);
    if (g_icdt_busy_left > 0) {
        g_icdt_busy_left--;
        req->callback(6, req->user_data); /* Simulate transient ICDT channel busy */
        return 0;
    }
    if (g_icdt_calls < 8) {
        g_icdt_dst_handles[g_icdt_calls] = req->dst->handle;
        g_icdt_dst_sizes[g_icdt_calls]   = req->size;
    }
    g_icdt_calls++;
    g_last_icdt_src_h = req->src->handle;
    g_last_icdt_dst_h = req->dst->handle;
    g_last_icdt_size  = req->size;
    req->callback(0, req->user_data);
    return 0;
}

PilotStillIcdtAsyncFn pilot_still_test_get_icdt(void)      { return mock_icdt_async; }
PilotStillDmmAllocFn  pilot_still_test_get_dmm_alloc(void) { return mock_dmm_alloc; }
PilotStillDmmFreeFn   pilot_still_test_get_dmm_free(void)  { return mock_dmm_free; }

/* ==================== Test Callbacks ==================== */

static int g_order[16];
static int g_order_n = 0;
static uint32_t g_probe_flags = 0;
static uint32_t g_scn_flags = 0;
static uint32_t g_thm_flags = 0;
static PilotStillHub *g_cb_hub = NULL;

static PilotHookAction cb_hdr_consume(PilotStillFrame *f, void *ud)
{
    (void)ud;
    g_order[g_order_n++] = 1;
    assert(f->planned == 3u);
    assert(f->param_ptr == 0x20004000u);

    /* Borrow DMM, do one ICDT copy, publish preview, release DMM */
    uint32_t dh = 0;
    uint8_t *dva = NULL;
    size_t dsz = 0;
    assert(g_cb_hub->dmm_acquire(g_cb_hub, &dh, &dva, &dsz) == 0);
    assert(dva != NULL && dsz == 4u * 1024u * 1024u);
    assert(g_cb_hub->icdt_copy(g_cb_hub, f->yc_handle, 0u, dh, 0u, 4096u) == 0);

    uint8_t prev[64 * 48 * 2];
    memset(prev, 0x80, sizeof(prev));
    assert(g_cb_hub->publish_preview_uyvy(g_cb_hub, f->seq_id, f->frame_idx, prev, 64, 48) == 0);

    g_cb_hub->dmm_release(g_cb_hub);
    return PILOT_HOOK_CONSUMED;
}

static PilotHookAction cb_same_tier_should_skip(PilotStillFrame *f, void *ud)
{
    (void)f; (void)ud;
    g_order[g_order_n++] = 99; /* Must NOT run when cb_hdr_consume returns CONSUMED */
    return PILOT_HOOK_PASS;
}

static PilotHookAction cb_lut_next_tier(PilotStillFrame *f, void *ud)
{
    (void)ud;
    g_order[g_order_n++] = 2;
    assert((f->flags & PILOT_STILL_FLAG_MAIN_MODIFIED) != 0u);
    return PILOT_HOOK_MODIFIED;
}

static PilotHookAction cb_probe_last(PilotStillFrame *f, void *ud)
{
    (void)ud;
    if (f->event == PILOT_STILL_EVT_MAIN_PRE_ENC) {
        g_order[g_order_n++] = 3;
        g_probe_flags = f->flags;
    } else if (f->event == PILOT_STILL_EVT_SCN_PRE_ENC) {
        g_scn_flags = f->flags;
    } else if (f->event == PILOT_STILL_EVT_THM_PRE_ENC) {
        g_thm_flags = f->flags;
    }
    return PILOT_HOOK_PASS;
}

static void *concurrent_acquire_thread(void *arg)
{
    const PilotApi *api = (const PilotApi *)arg;
    return pilot_still_hub_acquire(api);
}

static void wait_for_ap_done(const PilotApi *api, uint32_t slot_addr)
{
    for (int i = 0; i < 200; ++i) {
        uint32_t done = 0;
        assert(api->cp_mem->read(slot_addr + 4u, &done, sizeof(done)) == PILOT_STATUS_OK);
        if (done == 1u) return;
        struct timespec ts = {0, 5000000L}; /* 5 ms */
        nanosleep(&ts, NULL);
    }
    assert(!"Timed out waiting for ap_done");
}

int main(void)
{
    unsetenv(PILOT_STILL_HUB_ENV_KEY);

    /* Set up mock CP memory regions matching A6700 FW 2.00 */
    mock_add_region(0x00481000u, 0x2000u);   /* Hook sites: 0x4817fa, 0x48207c, 0x4823b0 */
    mock_add_region(0x005965E4u, 0x1000u);   /* Code cave */
    mock_add_region(0x01AC1000u, 0x4000u);   /* State cave */
    mock_add_region(0x00C12D00u, 0x400u);    /* UIPC scratch (for icache flush if called) */

    /* Populate stock 12-byte site fingerprints */
    memcpy(mock_resolve(PILOT_STILL_SITE_MAIN_VA, 12), kPilotStillStockMain, 12);
    memcpy(mock_resolve(PILOT_STILL_SITE_SCN_VA,  12), kPilotStillStockScn,  12);
    memcpy(mock_resolve(PILOT_STILL_SITE_THM_VA,  12), kPilotStillStockThm,  12);

    PilotModuleLogApi mlog_api = { .print = mock_mlog_print };
    PilotCpMemApi cp_api = {
        .read  = mock_cp_read,
        .write = mock_cp_write,
        .patch = mock_cp_patch,
    };
    PilotApi api;
    memset(&api, 0, sizeof(api));
    api.abi_version   = PILOT_ABI_VERSION;
    api.struct_size   = (uint32_t)sizeof(PilotApi);
    api.feature_flags = PILOT_FEATURE_CP_MEMORY;
    api.mlog          = &mlog_api;
    api.cp_mem        = &cp_api;

    /* 1. Concurrent multi-thread singleton acquire */
    pthread_t th[4];
    PilotStillHub *hubs[4] = {0};
    for (int i = 0; i < 4; ++i)
        assert(pthread_create(&th[i], NULL, concurrent_acquire_thread, &api) == 0);
    for (int i = 0; i < 4; ++i) {
        void *ret = NULL;
        assert(pthread_join(th[i], &ret) == 0);
        hubs[i] = (PilotStillHub *)ret;
        assert(hubs[i] != NULL);
        assert(hubs[i] == hubs[0]);
    }
    PilotStillHub *hub = hubs[0];
    PilotStillHubImpl *impl = (PilotStillHubImpl *)hub;
    g_cb_hub = hub;

    /* Verify 64-byte alignment of CP state and patched sites */
    assert((impl->cp_state_addr & 63u) == 0u);
    assert(memcmp(mock_resolve(PILOT_STILL_SITE_MAIN_VA, 4), kPilotStillStockMain, 4) != 0);
    assert(memcmp(mock_resolve(PILOT_STILL_SITE_SCN_VA,  4), kPilotStillStockScn,  4) != 0);
    assert(memcmp(mock_resolve(PILOT_STILL_SITE_THM_VA,  4), kPilotStillStockThm,  4) != 0);

    /* 2. Fallback discovery via CP Line 0 when env var is cleared */
    unsetenv(PILOT_STILL_HUB_ENV_KEY);
    PilotStillHub *hub_cp = pilot_still_hub_acquire(&api);
    assert(hub_cp == hub);
    assert(getenv(PILOT_STILL_HUB_ENV_KEY) != NULL);

    /* 3. Initial control line must be zero-overhead bypass (active_event_mask == 0) */
    PilotStillCpCtrl ctrl;
    assert(mock_cp_read(impl->cp_state_addr, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK);
    assert(ctrl.active_event_mask == 0u);
    assert(ctrl.planned_bitmap == 0u);
    assert(ctrl.magic == PILOT_STILL_CP_STATE_TAG);

    /* 4. Register listeners & check control line updates */
    int id_hdr = 0, id_me = 0, id_lut = 0, id_probe = 0;
    PilotStillListener l_hdr = {
        .name = "cp_hdr", .event_mask = PILOT_STILL_EVT_MAIN_PRE_ENC,
        .priority = 100, .min_planned = 3, .max_planned = 3, .enabled = 1,
        .cb = cb_hdr_consume, .user_data = NULL
    };
    PilotStillListener l_me = {
        .name = "multi_exp_disabled", .event_mask = PILOT_STILL_EVT_MAIN_PRE_ENC,
        .priority = 120, .min_planned = 3, .max_planned = 3, .enabled = 1,
        .cb = cb_same_tier_should_skip, .user_data = NULL
    };
    PilotStillListener l_lut = {
        .name = "lut", .event_mask = PILOT_STILL_EVT_MAIN_PRE_ENC,
        .priority = 200, .min_planned = 3, .max_planned = 3, .enabled = 1,
        .cb = cb_lut_next_tier, .user_data = NULL
    };
    PilotStillListener l_probe = {
        .name = "probe",
        .event_mask = PILOT_STILL_EVT_MAIN_PRE_ENC | PILOT_STILL_EVT_SCN_PRE_ENC | PILOT_STILL_EVT_THM_PRE_ENC,
        .priority = 300, .min_planned = 3, .max_planned = 3, .enabled = 1,
        .cb = cb_probe_last, .user_data = NULL
    };

    assert(hub->register_listener(hub, &l_probe, &id_probe) == 0);
    assert(hub->register_listener(hub, &l_lut,   &id_lut)   == 0);
    assert(hub->register_listener(hub, &l_me,    &id_me)    == 0);
    assert(hub->register_listener(hub, &l_hdr,   &id_hdr)   == 0);

    assert(mock_cp_read(impl->cp_state_addr, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK);
    assert(ctrl.active_event_mask == 0x7u);
    assert(ctrl.planned_bitmap == (1u << 3));
    assert(ctrl.timeout_ms == 11000u);

    /* 5. Simulate CP triggering MAIN -> SCN -> THM on seq=0x42, frame_idx=2, planned=3 */
    uint32_t slots_base = impl->cp_state_addr + 64u;
    PilotStillCpSlot s_main;
    memset(&s_main, 0, sizeof(s_main));
    s_main.ready     = 1u;
    s_main.ap_done   = 0u;
    s_main.seq_id    = 0x42u;
    s_main.frame_idx = 2u;
    s_main.planned   = 3u;
    s_main.enc_kind  = 0u;
    s_main.yc_handle = 0xAA01u;
    s_main.param_ptr = 0x20004000u;
    s_main.canvas_wh = (4128u << 16) | 6272u;
    s_main.valid_wh  = (4128u << 16) | 6192u;
    s_main.run_count = 1u;
    assert(mock_cp_write(slots_base, &s_main, sizeof(s_main)) == PILOT_STATUS_OK);
    wait_for_ap_done(&api, slots_base);

    /* Verify priority order & CONSUMED skipping same-tier l_me (99) */
    assert(g_order_n == 3);
    assert(g_order[0] == 1 && g_order[1] == 2 && g_order[2] == 3);
    assert((g_probe_flags & PILOT_STILL_FLAG_MAIN_MODIFIED) != 0u);
    /* Verify transient irc=6 busy retries were exhausted and succeeded */
    assert(g_icdt_busy_left == 0);
    /* DMM MUST be freed immediately on dmm_release() so Playback never stalls! */
    assert(g_dmm_alloc_calls == 1 && g_dmm_free_calls == 1);

    /* Simulate SCN (160x120 / 192x120) */
    PilotStillCpSlot s_scn;
    memset(&s_scn, 0, sizeof(s_scn));
    s_scn.ready     = 1u;
    s_scn.seq_id    = 0x42u;
    s_scn.frame_idx = 2u;
    s_scn.planned   = 3u;
    s_scn.enc_kind  = 1u;
    s_scn.yc_handle = 0xBB02u;
    s_scn.canvas_wh = (120u << 16) | 192u;
    s_scn.valid_wh  = (120u << 16) | 160u;
    s_scn.run_count = 1u;
    assert(mock_cp_write(slots_base + 64u, &s_scn, sizeof(s_scn)) == PILOT_STATUS_OK);
    wait_for_ap_done(&api, slots_base + 64u);
    assert((g_scn_flags & PILOT_STILL_FLAG_PREVIEW_READY) != 0u);

    /* Simulate THM (80x60 / 96x60) */
    PilotStillCpSlot s_thm;
    memset(&s_thm, 0, sizeof(s_thm));
    s_thm.ready     = 1u;
    s_thm.seq_id    = 0x42u;
    s_thm.frame_idx = 2u;
    s_thm.planned   = 3u;
    s_thm.enc_kind  = 2u;
    s_thm.yc_handle = 0xCC03u;
    s_thm.canvas_wh = (60u << 16) | 96u;
    s_thm.valid_wh  = (60u << 16) | 80u;
    s_thm.run_count = 1u;
    assert(mock_cp_write(slots_base + 128u, &s_thm, sizeof(s_thm)) == PILOT_STATUS_OK);
    wait_for_ap_done(&api, slots_base + 128u);
    assert((g_thm_flags & PILOT_STILL_FLAG_PREVIEW_READY) != 0u);

    /* Verify ICDT wrote to ScrYc (0xBB02) and ThmYc (0xCC03), and every DMM borrow was freed */
    assert(g_icdt_calls == 3);
    assert(g_icdt_dst_handles[1] == 0xBB02u && g_icdt_dst_sizes[1] == 192u * 120u * 2u);
    assert(g_icdt_dst_handles[2] == 0xCC03u && g_icdt_dst_sizes[2] == 96u * 60u * 2u);
    assert(g_dmm_alloc_calls == 3 && g_dmm_free_calls == 3);

    /* 5b. Test Global Domain (KV + mutually exclusive mode locks) */
    uint64_t gval = 0;
    void *gptr = NULL;
    int dummy_obj = 42;
    assert(hub->global_set(hub, "multi_exp.shots", 3u, &dummy_obj) == 0);
    assert(hub->global_get(hub, "multi_exp.shots", &gval, &gptr) == 0);
    assert(gval == 3u && gptr == &dummy_obj);
    assert(hub->global_del(hub, "multi_exp.shots") == 0);
    assert(hub->global_get(hub, "multi_exp.shots", &gval, NULL) != 0);

    char owner_buf[32] = {0};
    assert(hub->exclusive_owner(hub, "still.pipeline", owner_buf, sizeof(owner_buf)) == 0);
    assert(hub->exclusive_acquire(hub, "still.pipeline", "cp_hdr") == 0);
    assert(hub->exclusive_acquire(hub, "still.pipeline", "cp_hdr") == 0); /* idempotent */
    assert(hub->exclusive_acquire(hub, "still.pipeline", "multi_exp") == -EBUSY);
    assert(hub->exclusive_owner(hub, "still.pipeline", owner_buf, sizeof(owner_buf)) == 1);
    assert(strcmp(owner_buf, "cp_hdr") == 0);
    assert(hub->exclusive_release(hub, "still.pipeline", "multi_exp") == -EPERM);
    assert(hub->exclusive_release(hub, "still.pipeline", "cp_hdr") == 0);
    assert(hub->exclusive_acquire(hub, "still.pipeline", "multi_exp") == 0);
    assert(hub->exclusive_release(hub, "still.pipeline", "multi_exp") == 0);

    /* 6. Disable all listeners -> CP control line returns to zero-overhead bypass */
    assert(hub->set_enabled(hub, id_hdr,   0) == 0);
    assert(hub->set_enabled(hub, id_me,    0) == 0);
    assert(hub->set_enabled(hub, id_lut,   0) == 0);
    assert(hub->set_enabled(hub, id_probe, 0) == 0);
    assert(mock_cp_read(impl->cp_state_addr, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK);
    assert(ctrl.active_event_mask == 0u);
    assert(ctrl.planned_bitmap == 0u);

    /* 7. Re-enable ONLY MAIN listener -> SCN & THM must stay OFF until preview is published! */
    assert(hub->set_enabled(hub, id_hdr, 1) == 0);
    assert(mock_cp_read(impl->cp_state_addr, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK);
    assert(ctrl.active_event_mask == PILOT_STILL_EVT_MAIN_PRE_ENC);

    /* 8. Simulate soft power-off / WBI CP reboot (wipes CP caves & restores stock sites) */
    pthread_mutex_lock(&g_cp_mu);
    memset(mock_resolve(0x005965E4u, 0x1000u), 0, 0x1000u);
    memset(mock_resolve(0x01AC1000u, 0x4000u), 0, 0x4000u);
    memcpy(mock_resolve(PILOT_STILL_SITE_MAIN_VA, 12), kPilotStillStockMain, 12);
    memcpy(mock_resolve(PILOT_STILL_SITE_SCN_VA,  12), kPilotStillStockScn,  12);
    memcpy(mock_resolve(PILOT_STILL_SITE_THM_VA,  12), kPilotStillStockThm,  12);
    pthread_mutex_unlock(&g_cp_mu);

    /* Wait up to 200 ms for Hub to detect CP wipe and automatically re-arm */
    int rearmed = 0;
    for (int i = 0; i < 40; ++i) {
        struct timespec w = {0, 5000000L};
        nanosleep(&w, NULL);
        if (mock_cp_read(impl->cp_state_addr, &ctrl, sizeof(ctrl)) == PILOT_STATUS_OK &&
            ctrl.magic == PILOT_STILL_CP_STATE_TAG &&
            ctrl.active_event_mask == PILOT_STILL_EVT_MAIN_PRE_ENC &&
            memcmp(mock_resolve(PILOT_STILL_SITE_MAIN_VA, 4), kPilotStillStockMain, 4) != 0) {
            rearmed = 1;
            break;
        }
    }
    assert(rearmed == 1);

    /* Clean shutdown for test */
    impl->stop_worker = 1;
    struct timespec ts = {0, 10000000L};
    nanosleep(&ts, NULL);

    printf("test_general_hook: ALL PASSED!\n");
    return 0;
}
