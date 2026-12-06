/* A6700 Unified Video Modes Pilot Module
 *   (Stock / 2K OpenGate / 6K HS / 1080p 6K OS / 4K OpenGate / 5.76K OpenGate)
 *
 * Combines:
 *   - 2K OpenGate (1920x1280 3:2 on HD 24-60p)
 *   - 6K HS (5760x3240 on XAVC HS 24p NTSC / 50p PAL)
 *   - 1080p 6K OS (5952x3348 full readout on HD 24-60p)
 *   - 4K OpenGate (3840x2560 3:2 on 24p/25p/50p PAL, HS/S/S-I) — Credits: GitHub @resaviewsgit, Instagram @resaviews
 *   - 5.76K OpenGate (5760x3840 3:2 on 24p/25p) — Credits: GitHub @resaviewsgit, Instagram @resaviews
 * into a single mutually-exclusive module:
 *   - Single Pilot Menu enum ("Video Mode")
 *   - Natural 100% mutual exclusion (never collides on CP idx3/idx10 or 3:2 VDF)
 *   - Single config.txt ("mode=0|1|2|3|4|5"), single worker thread (zero CP DMA race)
 *   - Native 0x260 Processing Dialog during hot-switch
 *   - Dynamic native Movie File Format menu text overrides via pilot_menu_ui
 *   - Automatic appFw pipeline reload: movie format (0xCA), display setup
 *     (0x32E for 4K and 5.76K OpenGate), and display output update (0x32F).
 */

#define _GNU_SOURCE
#include "pilot_mod_util.h"
#include "pilot_ui.h"
#include "video_mode_patches.h"
#include "cp_2k_og_tables.h"
#include "cp_1080p_os_tables.h"
#include "al6k_tables.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MODULE_SO_NAME    "pilot_video_modes.so"
#define CONFIG_FILE_NAME  "config.txt"

enum {
    VMODE_STOCK  = 0,
    VMODE_OG2K   = 1,
    VMODE_6K     = 2,
    VMODE_1080OS = 3,
    VMODE_OG4K   = 4,
    VMODE_OG57K  = 5,
    VMODE_COUNT  = 6
};

#include "video_mode_menu.h"

static const char *const kModeNames[VMODE_COUNT] = {
    "Stock",
    "2K OpenGate",
    "6K 420 (24/50p)",
    "1080p (6K OS)",
    "4K OpenGate (24/25/50p)",
    "5.76K OpenGate (24p/25p)"
};

/* --- Shared hardware bases --- */
#define AVCAM_BASE_PHYS   0x401000000ULL

/* --- 6K constants --- */
#define TARGET_6K_W       5760u
#define TARGET_6K_H       3240u
#define TARGET_6K_STRIDE  8640u
#define TARGET_6K_VCORE0  1632u
#define MPR_ROW5_OFF      0x27E60CULL /* XAVC HS 4K 4:2:0 10-bit */
#define MPR_ROW7_OFF      0x27E63CULL /* XAVC HS 4K 4:2:2 10-bit */
#define AVCAM_TIER3_OFF   0x393678ULL
#define CC_ROW_LEN        0x90u
#define ES_ROW_LEN        0x100u
#define AVCAM_6K_COUNT    17u

#define CP_IDX3_VA        0x0199ECBCULL /* 16B: 4K UHD output slot */
#define CP_IDX5_VA0       0x0199ECDCULL /* 4B:  HD output slot 0 */
#define CP_IDX5_VA1       0x0199ECE4ULL /* 4B:  HD output slot 1 */
#define CP_SCALER_UNITS   0x0199EEB0ULL /* 1B:  0 -> 3 (4 scaler units) */
#define CP_BLK_IDX_TBL    0x02579D00ULL
#define CP_BLK_HDR_ARR    0x023A3D00ULL
#define CP_UNIT_ROW_446   0x025B71D8ULL
#define CP_UNIT_ROW_498   0x025B72B0ULL
#define CP_5F2_NEW_SIZE   0x02180000u   /* 33.50 MiB x 3 = 100.5 MiB <= 102 MiB (parent 0x39) */
#define CP_57F_NEW_SIZE   0x02200000u   /* 34.00 MiB x 2 = 68.0 MiB <= 71 MiB (parent 0x6fa) */

/* --- appFw sequence reload offsets (ILCE-6700 2.00) --- */
#define APPFW_GET_SEQ_MGR_OFF       0x328B434ULL
#define APPFW_SET_REQ_SYSMODE_OFF   0x2D89DD4ULL
#define APPFW_SEQ_SET_MOVIE_FMT_OFF 0x33164ACULL
#define APPFW_SEQ_MODE_TRANS_OFF    0x32E193CULL
#define APPFW_SEQ_DISP_SETUP_OFF    0x33B6168ULL
#define APPFW_SEQ_DISP_UPDATE_OFF   0x33CDE20ULL
#define APPFW_SET_PANEL_OUT_OFF     0x3494384ULL /* void (*)(const u32 req[6], u32 *status_out) */
#define APPFW_PANEL_OUT_PENDING_OFF 0x34B8534ULL
#define APPFW_ENTER_REC_MOVIE_OFF   0x34096ECULL /* outer sequence_mode_transition (0x25) */
#define APPFW_VDF_CALL_OFF          0x34AD058ULL /* VDF IPC call wrapper */
#define APPFW_YUV_LAYOUT_CALLER     0x034B8E58u  /* SET_YUV_LAYOUT (0x200D:0x014C) return RVA */
#define CP_VDF_DEV_LCD_DIRTY_VA     0x01214752ULL /* CP_VDF_DEV_LCD_BASE(0x01214658) + 0xFA */
/* Native lookup checks both the running slot and the queue under their lock. */
#define APPFW_SEQ_FIND_PENDING_OFF  0x328BA30ULL
#define APPFW_SYSMODE_OFF           0x8D2E298ULL /* u32: 2=REC_STILL, 3=REC_MOVIE, 4=PLAY_STILL */
#define APPFW_PANEL_OUT_OFF         0x8D62CF8ULL /* u32: 0=EVF, 1=LCD, 2=OFF (from 0x2F876A8) */
#define APPFW_SEQ_ID_MODE_TRANS     0x25u
#define APPFW_SEQ_ID_MOVIE_FMT      0xCAu
#define APPFW_SEQ_ID_DISP_SETUP     0x32Eu
#define APPFW_SEQ_ID_DISP_UPDATE    0x32Fu
#define APPFW_SEQ_ID_PS_START       0x38u /* sequence_req_start_power_save_for_movie_menu */
#define APPFW_SEQ_ID_PS_END         0x39u /* sequence_req_end_power_save_for_movie_menu */

/* --- Sony UI Movie File Format RIDs (string_*_func_j.uxc, ILCE-6700 2.00) --- */
#define RID_XAVC_HS_4K              0x0200856Fu
#define RID_XAVC_S_4K               0x0200851Eu
#define RID_XAVC_SI_4K              0x020086B8u
#define RID_XAVC_S_HD               0x02008455u
#define RID_XAVC_SI_HD              0x0200898Au

static pthread_mutex_t g_init_lock  = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_state_cond = PTHREAD_COND_INITIALIZER;

static const PilotApi *g_api = 0;
static int g_started       = 0;
static int g_cp_ready      = 0;
static int g_desired_mode  = VMODE_STOCK;
static int g_applied_mode  = VMODE_STOCK;
static volatile int g_in_vmod_switch = 0;
static volatile int g_hook_unpatching = 0;
static int g_need_lcd_reinit = 0;
static int g_active_og_lcd = 0;
static u32 g_yuv_layout_events = 0;
static u32 g_yuv_layout_handled = 0;
static int g_switch_blocked = 0;
static int g_stock_saved_for_restart = 0;
static u64 g_appfw_base = 0;

/* Safe sysmodes: 2=REC_STILL, 3=REC_MOVIE, 4=PLAY_STILL, 5=PLAY_MOVIE.
 * On A6700 FW 2.00, S&Q and Time-lapse run with sysmode=3 (REC_MOVIE) while
 * model::exposure_mode (BSS 0x8D3DE48, getter 0x2F82748) distinguishes them:
 *   0..11 = STILL, 12..16 & 27 = MOVIE,
 *   17..21 & 28 = S&Q, 22..26 & 29 = TIMELAPSE. */
#define APPFW_EXPOSURE_MODE_OFF 0x8D3DE48ULL

static inline int is_foreign_sysmode(u32 sm) {
    return sm != 2u && sm != 3u && sm != 4u && sm != 5u;
}

static inline int is_sq_or_tl_exposure_mode(u32 em) {
    return (em >= 17u && em <= 26u) || em == 28u || em == 29u;
}

static u32 read_appfw_exposure_mode(void) {
    u64 base = __atomic_load_n(&g_appfw_base, __ATOMIC_ACQUIRE);
    if (!base)
        base = pm_find_so_base("appFw.so");
    if (!base)
        return 0u;
    return *(const volatile u32 *)(uintptr_t)(base + APPFW_EXPOSURE_MODE_OFF);
}

static u32 read_appfw_sysmode(const PilotApi *api);

static int is_sq_context(const PilotApi *api, u32 *out_sm, u32 *out_em) {
    u32 sm = api ? read_appfw_sysmode(api) : 3u;
    u32 em = read_appfw_exposure_mode();
    if (out_sm) *out_sm = sm;
    if (out_em) *out_em = em;
    return is_foreign_sysmode(sm) || is_sq_or_tl_exposure_mode(em);
}

typedef void *(*find_pending_seq_fn)(void *mgr, u32 seq_id);
typedef uintptr_t (*vdf_call_fn)(u32 route, const u8 *data, u32 size, u8 *reply, u32 reply_size);
static vdf_call_fn g_orig_vdf_call = 0;
static int g_vdf_hook_armed = 0;

/* Backups for byte-exact hot restore */
static u8  g_avc_orig_lvl[374];
static int g_avc_lvl_saved = 0;

static int g_avcam6k_saved = 0;
static u8  g_avcam6k_orig_cc[AVCAM_6K_COUNT][CC_ROW_LEN];
static u8  g_avcam6k_orig_es[AVCAM_6K_COUNT][ES_ROW_LEN];

static int g_cp6k_saved = 0;
static u8  g_cp6k_orig_su = 0;
static u32 g_cp6k_orig_kp446 = 0;
static u32 g_cp6k_kp498 = 0;
static int g_timing_pal = -1;
static u32 g_cp6k_rec46_va = 0;
static u32 g_cp6k_rec8a_va = 0;
static u8  g_cp6k_orig_rec46[60];
static u8  g_cp6k_orig_rec8a[60];

struct avcam_pair {
    u32 src_cc_off, dst_cc_off;
    u32 src_es_off, dst_es_off;
    u32 dst_id;
};

static const struct avcam_pair AVCAM_6K_PAIRS[AVCAM_6K_COUNT] = {
    /* 100M 4:2:0 10-bit (qt=0x1A): 29.97p / 25p / 23.98p */
    {0x3A1878u, 0x3A6C48u, 0x3C4C78u, 0x3CE178u, 100100u},
    {0x3A1BD8u, 0x3A6CD8u, 0x3C5278u, 0x3CE278u, 100101u},
    {0x3A1C68u, 0x3A6D68u, 0x3C5378u, 0x3CE378u, 100200u},
    /* 50M 4:2:0 10-bit (qt=0x22): 29.97p / 25p / 23.98p */
    {0x3A5AD8u, 0x3A5028u, 0x3CC278u, 0x3CAF78u, 100304u},
    {0x3A5B68u, 0x3A50B8u, 0x3CC378u, 0x3CB078u, 100305u},
    {0x3A5BF8u, 0x3A51D8u, 0x3CC478u, 0x3CB278u, 100404u},
    /* 100M 4:2:2 10-bit (qt=0x24): 29.97p / 25p / 23.98p */
    {0x3A4458u, 0x3A3768u, 0x3C9A78u, 0x3C8378u, 100202u},
    {0x3A44E8u, 0x3A37F8u, 0x3C9B78u, 0x3C8478u, 100203u},
    {0x3A4578u, 0x3A3918u, 0x3C9C78u, 0x3C8678u, 100205u},
    /* 30M 4:2:0 10-bit (qt=0x29): 29.97p / 25p / 23.98p */
    {0x3A55C8u, 0x3A2E68u, 0x3CB978u, 0x3C7378u, 100306u},
    {0x3A5658u, 0x3A2EF8u, 0x3CBA78u, 0x3C7478u, 100307u},
    {0x3A56E8u, 0x3A3378u, 0x3CBB78u, 0x3C7C78u, 100405u},
    /* 50p PAL (5 pairs, hardware-verified) */
    {0x3A30A8u, 0x3A2CB8u, 0x3C7778u, 0x3C7078u, 100501u},
    {0x3A1AB8u, 0x3A2D48u, 0x3C5078u, 0x3C7178u, 100503u},
    {0x3A2A78u, 0x3A2DD8u, 0x3C6C78u, 0x3C7278u, 100601u},
    {0x3A7938u, 0x3A2F88u, 0x3CF878u, 0x3C7578u, 100403u},
    {0x3A43C8u, 0x3A3888u, 0x3C9978u, 0x3C8578u, 100204u},
};

/* --- Config persistence --- */
static int load_config_mode(const PilotApi *api) {
    if (!api || !api->file || !api->file->read)
        return VMODE_STOCK;
    char buf[128];
    memset(buf, 0, sizeof(buf));
    if (api->file->read(api->file, CONFIG_FILE_NAME, buf, sizeof(buf)) != PILOT_STATUS_OK)
        return VMODE_STOCK;
    const char *p = strstr(buf, "mode=");
    if (!p) return VMODE_STOCK;
    int m = p[5] - '0';
    return (m >= 0 && m < VMODE_COUNT) ? m : VMODE_STOCK;
}

static int save_config_mode(const PilotApi *api, int mode) {
    PilotStatus status = PILOT_STATUS_UNSUPPORTED;
    if (api && api->file && api->file->write) {
        char buf[32];
        snprintf(buf, sizeof(buf), "mode=%d\n", mode);
        status = api->file->write(api->file, CONFIG_FILE_NAME, buf);
    }
    if (status != PILOT_STATUS_OK) {
        char line[80];
        snprintf(line, sizeof(line), "VMOD_CONFIG_WRITE_FAIL mode=%d rc=%d", mode, (int)status);
        pm_emit_log(api, line);
    }
    return status == PILOT_STATUS_OK;
}

static void show_toast(const char *msg, u32 ms) {
    if (pilot_ui_show_text(msg, ms) != PILOT_STATUS_OK)
        pm_toast_show("vmod", 0, 36, 480, 32, msg, ms);
}

/* Wait for appFw boot / wake init to settle BEFORE touching live CP DMA so the
 * screen never sits in a mismatched DMA-vs-ISP debayer state while waiting. */
static void wait_appfw_settle(const PilotApi *api, u32 settle_ms) {
    u64 appfw = pm_find_so_base("appFw.so");
    if (appfw) {
        typedef void *(*get_seq_mgr_fn)(void);
        get_seq_mgr_fn get_mgr = (get_seq_mgr_fn)(uintptr_t)(appfw + APPFW_GET_SEQ_MGR_OFF);
        find_pending_seq_fn find_pending = (find_pending_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_FIND_PENDING_OFF);
        void *mgr = get_mgr();
        if (mgr) {
            for (u32 w = 0; w < 60u && find_pending(mgr, APPFW_SEQ_ID_MOVIE_FMT); ++w)
                usleep(50000);
        }
    }
    if (settle_ms > 0u)
        usleep((useconds_t)(settle_ms * 1000u));
    (void)api;
}

static u32 read_appfw_sysmode(const PilotApi *api) {
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw || !api || !api->memory_read) return 0u;
    u32 sm = 0u;
    if (api->memory_read((uintptr_t)(appfw + APPFW_SYSMODE_OFF), &sm, sizeof(sm)) != PILOT_STATUS_OK)
        return 0u;
    return sm;
}

static u32 read_appfw_panel_output(const PilotApi *api, u64 appfw) {
    if (!appfw || !api || !api->memory_read) return 0xFFFFFFFFu;
    u32 out = 0xFFFFFFFFu;
    if (api->memory_read((uintptr_t)(appfw + APPFW_PANEL_OUT_OFF), &out, sizeof(out)) != PILOT_STATUS_OK)
        return 0xFFFFFFFFu;
    return out;
}

static int mark_cp_vdf_lcd_dirty(const PilotApi *api) {
    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->write)
        return 0;
    u64 aligned = CP_VDF_DEV_LCD_DIRTY_VA & ~3ULL;
    size_t off = (size_t)(CP_VDF_DEV_LCD_DIRTY_VA - aligned);
    u8 buf[4] = {0};
    if (api->cp_mem->read(aligned, buf, sizeof(buf)) != PILOT_STATUS_OK)
        return 0;
    buf[off] = 1u;
    return api->cp_mem->write(aligned, buf, sizeof(buf)) == PILOT_STATUS_OK;
}

static uintptr_t vdf_call_hook(u32 route, const u8 *data, u32 size,
                               u8 *reply, u32 reply_size) {
    u64 base = __atomic_load_n(&g_appfw_base, __ATOMIC_ACQUIRE);
    u32 caller = (u32)((uintptr_t)__builtin_return_address(0) - (uintptr_t)base);
    int is_yuv_dev7 = (base != 0ULL && caller == APPFW_YUV_LAYOUT_CALLER &&
                       route == 0x92840747u && size == 40u && data &&
                       pm_rd_u16(data, 0) == 0x200du &&
                       pm_rd_u16(data, 2) == 0x014cu && data[8] == 7u);
    uintptr_t res = g_orig_vdf_call(route, data, size, reply, reply_size);
    if (is_yuv_dev7 &&
        __atomic_load_n(&g_active_og_lcd, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_in_vmod_switch, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_switch_blocked, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&g_yuv_layout_events, 1u, __ATOMIC_ACQ_REL);
        if (pthread_mutex_trylock(&g_state_lock) == 0) {
            g_need_lcd_reinit = 1;
            pthread_cond_signal(&g_state_cond);
            pthread_mutex_unlock(&g_state_lock);
        }
    }
    return res;
}

static void install_vdf_call_hook(const PilotApi *api) {
    if (g_vdf_hook_armed || !api || !api->memory_read || !api->memory_patch)
        return;
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) return;

    u64 site = appfw + APPFW_VDF_CALL_OFF;
    static const u32 expected[4] = {
        0xA9B87BFDu,
        0x910003FDu,
        0xA9025BF5u,
        0x9101C3B6u
    };
    u32 orig[4] = {0, 0, 0, 0};
    if (api->memory_read((uintptr_t)site, orig, sizeof(orig)) != PILOT_STATUS_OK ||
        memcmp(orig, expected, sizeof(orig)) != 0) {
        pm_emit_log(api, "VMOD_VDF_HOOK skip=BYTES_MISMATCH");
        return;
    }

    void *island = mmap(0, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (island == MAP_FAILED) {
        pm_emit_log(api, "VMOD_VDF_HOOK skip=MMAP_FAILED");
        return;
    }

    u32 *stub = (u32 *)island;
    stub[0] = expected[0];
    stub[1] = expected[1];
    stub[2] = expected[2];
    stub[3] = expected[3];
    stub[4] = 0x58000050u; /* ldr x16, [pc, #8] */
    stub[5] = 0xD61F0200u; /* br x16 */
    u64 cont = site + 16ULL;
    memcpy(&stub[6], &cont, sizeof(cont));
    __builtin___clear_cache((char *)island, (char *)island + 64);
    if (mprotect(island, 4096, PROT_READ | PROT_EXEC) != 0) {
        munmap(island, 4096);
        pm_emit_log(api, "VMOD_VDF_HOOK skip=MPROTECT_FAILED");
        return;
    }

    __atomic_store_n(&g_appfw_base, appfw, __ATOMIC_RELEASE);
    g_orig_vdf_call = (vdf_call_fn)(uintptr_t)island;
    struct {
        u32 ldr_x16;
        u32 br_x16;
        u64 target;
    } tramp;
    tramp.ldr_x16 = 0x58000050u; /* ldr x16, [pc, #8] */
    tramp.br_x16  = 0xD61F0200u; /* br x16 */
    tramp.target  = (u64)(uintptr_t)vdf_call_hook;
    if (api->memory_patch((uintptr_t)site, orig, &tramp, sizeof(tramp)) == PILOT_STATUS_OK) {
        g_vdf_hook_armed = 1;
        pm_emit_log(api, "VMOD_VDF_HOOK ok=1 site=0x34ad058");
    } else {
        pm_emit_log(api, "VMOD_VDF_HOOK skip=PATCH_FAILED");
    }
}

/* =========================================================================
 *  S&Q pre-entry protection: synchronous unpatch on foreign sysmode writes
 * ========================================================================= */
static int  apply_video_mode(const PilotApi *api, int mode, int enable);
static u32  read_movie_setting(u64 appfw, u32 off);
static int  apply_movie_menu_filter(const PilotApi *api, u64 appfw, int mode, int pal);
static void update_format_labels(int mode);
static void set_lv_spec_mode(const PilotApi *api, int mode);
static void vmod_sync_menu_stock(void);

#define APPFW_SYSMODE_REQ_OFF 0x8D2E29CULL
#define VMOD_SYSMODE_CAVE_OFF 0x370BBE0ULL
#define VMOD_SITE_COMMIT_STR  0x2E5C800ULL /* str w0, [x1, #0x298] */
#define VMOD_SITE_REQ_STR     0x2E5C818ULL /* str w0, [x1, #0x29c] */

typedef void (*vmod_set_req_sysmode_fn)(u32, u32);
static vmod_set_req_sysmode_fn g_orig_sysmode_set = 0;
static int g_sysmode_hook_armed = 0;
static int g_sysmode_commit_hooks_armed = 0;

static void vmod_acquire_switch_lock(void) {
    int exp = 0;
    while (!__atomic_compare_exchange_n(&g_in_vmod_switch, &exp, 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        exp = 0;
        usleep(2000);
    }
}

static int vmod_unpatch_for_foreign(u32 new_sm) {
    int mode = __atomic_load_n(&g_applied_mode, __ATOMIC_ACQUIRE);
    if (mode == VMODE_STOCK || !g_api) {
        update_format_labels(VMODE_STOCK);
        vmod_sync_menu_stock();
        return 1;
    }
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_in_vmod_switch, &expected, 1,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;

    char line[96];
    snprintf(line, sizeof(line), "VMOD_SQ_UNPATCH start mode=%s sm=%u", kModeNames[mode], new_sm);
    pm_emit_log(g_api, line);

    __atomic_store_n(&g_hook_unpatching, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_applied_mode, VMODE_STOCK, __ATOMIC_RELEASE);
    vmod_sync_menu_stock();

    vmod_patch_begin(g_api);
    int done = 0;
    for (int attempt = 0; attempt < 3 && !done; ++attempt) {
        done = apply_video_mode(g_api, mode, 0);
        if (!done)
            usleep(10000);
    }
    if (done) {
        u64 appfw = __atomic_load_n(&g_appfw_base, __ATOMIC_ACQUIRE);
        if (!appfw)
            appfw = pm_find_so_base("appFw.so");
        if (appfw) {
            u32 region = read_movie_setting(appfw, VMOD_REGION_GETTER_OFF);
            if (region <= 1u)
                (void)apply_movie_menu_filter(g_api, appfw, VMODE_STOCK, region == 1u);
        }
    }
    vmod_patch_end();

    if (done) {
        update_format_labels(VMODE_STOCK);
        set_lv_spec_mode(g_api, VMODE_STOCK);
        __atomic_store_n(&g_active_og_lcd, 0, __ATOMIC_RELEASE);
        (void)save_config_mode(g_api, VMODE_STOCK);
    } else {
        __atomic_store_n(&g_applied_mode, mode, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_hook_unpatching, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_in_vmod_switch, 0, __ATOMIC_RELEASE);

    snprintf(line, sizeof(line), "VMOD_SQ_UNPATCH %s sm=%u", done ? "ok" : "FAIL", new_sm);
    pm_emit_log(g_api, line);
    return done;
}

static void sysmode_set_hook(u32 sysmode, u32 option) {
    if (is_foreign_sysmode(sysmode) || is_sq_or_tl_exposure_mode(read_appfw_exposure_mode()))
        (void)vmod_unpatch_for_foreign(sysmode);
    g_orig_sysmode_set(sysmode, option);
}

static void install_sysmode_hook(const PilotApi *api) {
    if (g_sysmode_hook_armed || !api || !api->memory_read || !api->memory_patch)
        return;
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) return;
    __atomic_store_n(&g_appfw_base, appfw, __ATOMIC_RELEASE);

    static const u32 expected[4] = {
        0xA9B67BFDu, 0x910003FDu, 0xA90153F3u, 0x910203B3u
    };
    u64 site = appfw + APPFW_SET_REQ_SYSMODE_OFF;
    u32 orig[4] = {0, 0, 0, 0};
    if (api->memory_read((uintptr_t)site, orig, sizeof(orig)) != PILOT_STATUS_OK ||
        memcmp(orig, expected, sizeof(orig)) != 0) {
        pm_emit_log(api, "VMOD_SYSMODE_HOOK skip=BYTES_MISMATCH");
        return;
    }
    void *island = mmap(0, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (island == MAP_FAILED) {
        pm_emit_log(api, "VMOD_SYSMODE_HOOK skip=MMAP_FAILED");
        return;
    }
    u32 *stub = (u32 *)island;
    stub[0] = expected[0];
    stub[1] = expected[1];
    stub[2] = expected[2];
    stub[3] = expected[3];
    stub[4] = 0x58000050u; /* ldr x16, [pc, #8] */
    stub[5] = 0xD61F0200u; /* br x16 */
    u64 cont = site + 16ULL;
    memcpy(&stub[6], &cont, sizeof(cont));
    __builtin___clear_cache((char *)island, (char *)island + 64);
    if (mprotect(island, 4096, PROT_READ | PROT_EXEC) != 0) {
        munmap(island, 4096);
        pm_emit_log(api, "VMOD_SYSMODE_HOOK skip=MPROTECT_FAILED");
        return;
    }
    g_orig_sysmode_set = (vmod_set_req_sysmode_fn)(uintptr_t)island;
    struct {
        u32 ldr_x16;
        u32 br_x16;
        u64 target;
    } tramp = { 0x58000050u, 0xD61F0200u, (u64)(uintptr_t)sysmode_set_hook };
    if (api->memory_patch((uintptr_t)site, orig, &tramp, sizeof(tramp)) != PILOT_STATUS_OK) {
        pm_emit_log(api, "VMOD_SYSMODE_HOOK skip=PATCH_FAILED");
        return;
    }
    g_sysmode_hook_armed = 1;
    pm_emit_log(api, "VMOD_SYSMODE_HOOK ok=1 site=0x2d89dd4");
}

static void vmod_store_sysmode(u64 off, u32 val) {
    u64 base = __atomic_load_n(&g_appfw_base, __ATOMIC_ACQUIRE);
    if (!base)
        base = pm_find_so_base("appFw.so");
    if (base)
        *(volatile u32 *)(uintptr_t)(base + off) = val;
}

static void sysmode_commit_hook(u32 val) {
    if (is_foreign_sysmode(val) || is_sq_or_tl_exposure_mode(read_appfw_exposure_mode()))
        (void)vmod_unpatch_for_foreign(val);
    vmod_store_sysmode(APPFW_SYSMODE_OFF, val);
}

static void sysmode_req_hook(u32 val) {
    if (is_foreign_sysmode(val) || is_sq_or_tl_exposure_mode(read_appfw_exposure_mode()))
        (void)vmod_unpatch_for_foreign(val);
    vmod_store_sysmode(APPFW_SYSMODE_REQ_OFF, val);
}

static void install_sysmode_commit_hooks(const PilotApi *api) {
    if (g_sysmode_commit_hooks_armed || !api || !api->memory_read || !api->memory_patch)
        return;
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) return;
    __atomic_store_n(&g_appfw_base, appfw, __ATOMIC_RELEASE);

    u8 cave[32];
    if (api->memory_read((uintptr_t)(appfw + VMOD_SYSMODE_CAVE_OFF), cave, sizeof(cave)) != PILOT_STATUS_OK)
        return;
    for (unsigned i = 0; i < sizeof(cave); ++i) {
        if (cave[i] != 0) {
            pm_emit_log(api, "VMOD_SYSMODE_CAVE skip=NOT_ZERO");
            return;
        }
    }

    struct {
        u32 ldr_x17;
        u32 br_x17;
        u64 target;
    } stubs[2] = {
        { 0x58000051u, 0xD61F0220u, (u64)(uintptr_t)sysmode_commit_hook },
        { 0x58000051u, 0xD61F0220u, (u64)(uintptr_t)sysmode_req_hook },
    };
    u8 zeros[32] = {0};
    if (api->memory_patch((uintptr_t)(appfw + VMOD_SYSMODE_CAVE_OFF), zeros,
                          stubs, sizeof(stubs)) != PILOT_STATUS_OK) {
        pm_emit_log(api, "VMOD_SYSMODE_CAVE skip=PATCH_FAILED");
        return;
    }

    u32 orig_commit = 0xB9029820u; /* str w0, [x1, #0x298] */
    u32 br_commit   = 0x14000000u |
        (u32)(((int64_t)(VMOD_SYSMODE_CAVE_OFF - VMOD_SITE_COMMIT_STR) / 4) & 0x3FFFFFF);
    u32 orig_req    = 0xB9029C20u; /* str w0, [x1, #0x29c] */
    u32 br_req      = 0x14000000u |
        (u32)(((int64_t)(VMOD_SYSMODE_CAVE_OFF + 16ULL - VMOD_SITE_REQ_STR) / 4) & 0x3FFFFFF);

    int ok = api->memory_patch((uintptr_t)(appfw + VMOD_SITE_COMMIT_STR), &orig_commit, &br_commit, 4u) == PILOT_STATUS_OK &&
             api->memory_patch((uintptr_t)(appfw + VMOD_SITE_REQ_STR),    &orig_req,    &br_req,    4u) == PILOT_STATUS_OK;
    u8 back[32];
    u32 s0 = 0, s1 = 0;
    if (!ok ||
        api->memory_read((uintptr_t)(appfw + VMOD_SYSMODE_CAVE_OFF), back, 32u) != PILOT_STATUS_OK ||
        memcmp(back, stubs, 32u) != 0 ||
        api->memory_read((uintptr_t)(appfw + VMOD_SITE_COMMIT_STR), &s0, 4u) != PILOT_STATUS_OK || s0 != br_commit ||
        api->memory_read((uintptr_t)(appfw + VMOD_SITE_REQ_STR),    &s1, 4u) != PILOT_STATUS_OK || s1 != br_req) {
        pm_emit_log(api, "VMOD_SYSMODE_CAVE skip=VERIFY_FAILED");
        return;
    }
    g_sysmode_commit_hooks_armed = 1;
    pm_emit_log(api, "VMOD_SYSMODE_CAVE ok=1 cave=0x370bbe0");
}

/* Run a single appFw sequence (e.g. 0x38 / 0x39 power-save pause/resume around
 * live Movie LV) and wait for completion. */
static void run_appfw_seq(const PilotApi *api, u32 seq_id) {
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) return;
    typedef void *(*get_seq_mgr_fn)(void);
    typedef void  (*start_seq_fn)(void *mgr, u32 seq_id, void *arg);

    get_seq_mgr_fn get_mgr = (get_seq_mgr_fn)(uintptr_t)(appfw + APPFW_GET_SEQ_MGR_OFF);
    start_seq_fn   start_s = (start_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_SET_MOVIE_FMT_OFF);
    find_pending_seq_fn find_pending = (find_pending_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_FIND_PENDING_OFF);

    void *mgr = get_mgr();
    if (!mgr) return;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    start_s(mgr, seq_id, 0);
    usleep(30000);
    for (u32 w = 0; w < 60u && find_pending(mgr, seq_id); ++w)
        usleep(30000);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;

    char line[96];
    snprintf(line, sizeof(line), "VMOD_PS seq=0x%x ms=%ld", seq_id, ms);
    pm_emit_log(api, line);
}

/* Trigger sequence_mode_transition (0x25) to switch between REC_MOVIE (3) and
 * PLAY_STILL (4), which runs exit_rec_movie_mode_proc / enter_rec_movie_mode_proc
 * and cleanly frees/reallocates CP DMM 0x57f. Returns 1 if sysmode reached target. */
static int run_mode_transition(const PilotApi *api, u32 target_sysmode) {
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) return 0;
    typedef void *(*get_seq_mgr_fn)(void);
    typedef void  (*set_req_sysmode_fn)(u32 sysmode, u32 option);
    typedef void  (*start_mt_fn)(void *mgr, u32 seq_id, const void *done_cond, u32 flag);

    get_seq_mgr_fn     get_mgr     = (get_seq_mgr_fn)(uintptr_t)(appfw + APPFW_GET_SEQ_MGR_OFF);
    set_req_sysmode_fn set_sysmode = (set_req_sysmode_fn)(uintptr_t)(appfw + APPFW_SET_REQ_SYSMODE_OFF);
    start_mt_fn        start_mt    = (start_mt_fn)(uintptr_t)(appfw + APPFW_SEQ_MODE_TRANS_OFF);
    find_pending_seq_fn find_pending = (find_pending_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_FIND_PENDING_OFF);

    void *mgr = get_mgr();
    if (!mgr) return 0;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    set_sysmode(target_sysmode, 0u);
    u64 done_cond = 0;
    start_mt(mgr, APPFW_SEQ_ID_MODE_TRANS, &done_cond, 1u);
    usleep(50000);
    u32 w = 0;
    for (w = 0; w < 100u && find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS); ++w)
        usleep(30000);
    int still_running = find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS) != NULL;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;

    u32 cur_sm = read_appfw_sysmode(api);
    char line[128];
    snprintf(line, sizeof(line), "VMOD_MODE_TRANS target=%u cur=%u run=%d ms=%ld",
             target_sysmode, cur_sm, still_running, ms);
    pm_emit_log(api, line);
    return (!still_running && cur_sm == target_sysmode);
}

/* These start functions enqueue synchronously. The lookup only observes queue state. */
static int wait_appfw_reload_stage(const PilotApi *api, find_pending_seq_fn find_pending,
                                   void *mgr, u32 seq_id) {
    unsigned waited_ms = 0;
    while (waited_ms < 2500u && find_pending(mgr, seq_id)) {
        usleep(10000);
        waited_ms += 10u;
    }
    int idle = find_pending(mgr, seq_id) == NULL;
    char line[96];
    snprintf(line, sizeof(line), "VMOD_RELOAD_STAGE seq=0x%x idle=%d wait_ms=%u",
             seq_id, idle, waited_ms);
    pm_emit_log(api, line);
    return idle;
}

static int reload_movie_pipeline(const PilotApi *api, int mode, int is_boot) {
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) {
        pm_emit_log(api, "VMOD_RELOAD skip=NO_APPFW");
        return 0;
    }

    typedef void *(*get_seq_mgr_fn)(void);
    typedef void (*start_seq_fn)(void *mgr, u32 seq_id, void *arg);
    typedef void (*start_disp_fn)(void *mgr, u32 seq_id, const void *arg, u32 flag);

    get_seq_mgr_fn get_mgr = (get_seq_mgr_fn)(uintptr_t)(appfw + APPFW_GET_SEQ_MGR_OFF);
    start_seq_fn start_movie = (start_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_SET_MOVIE_FMT_OFF);
    start_disp_fn start_update = (start_disp_fn)(uintptr_t)(appfw + APPFW_SEQ_DISP_UPDATE_OFF);
    find_pending_seq_fn find_pending = (find_pending_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_FIND_PENDING_OFF);

    void *mgr = get_mgr();
    if (!mgr) {
        pm_emit_log(api, "VMOD_RELOAD skip=NO_SEQ_MGR");
        return 0;
    }

    char line[96];
    u32 sysmode = read_appfw_sysmode(api);
    int rebuild_lcd = mode == VMODE_OG4K || mode == VMODE_OG57K;
    __atomic_store_n(&g_active_og_lcd, rebuild_lcd ? 1 : 0, __ATOMIC_RELEASE);
    snprintf(line, sizeof(line), "VMOD_RELOAD mode=%d boot=%d sysmode=%u lcd=%d",
             mode, is_boot, sysmode, rebuild_lcd);
    pm_emit_log(api, line);

    if (!wait_appfw_reload_stage(api, find_pending, mgr, APPFW_SEQ_ID_MODE_TRANS))
        return 0;

    start_movie(mgr, APPFW_SEQ_ID_MOVIE_FMT, NULL);
    if (!wait_appfw_reload_stage(api, find_pending, mgr, APPFW_SEQ_ID_MOVIE_FMT))
        return 0;

    start_update(mgr, APPFW_SEQ_ID_DISP_UPDATE, NULL, 1u);
    return wait_appfw_reload_stage(api, find_pending, mgr, APPFW_SEQ_ID_DISP_UPDATE);
}

/* Triggered by vdf_call_hook when appFw sends SET_YUV_LAYOUT (dev=7) on
 * re-entry to REC_MOVIE. Waits for 0x25 to finish plus a 240ms stability
 * window, then marks CP_VDF_DEV_LCD_DIRTY_VA=1 and kicks a lightweight 0x32F
 * (DISP_UPDATE, ~10ms). Never invokes 0xCA asynchronously so rapid Playback
 * button presses cannot deadlock appFw's sequence manager. */
static void handle_movie_reentry_lcd_reinit(const PilotApi *api) {
    static struct timespec last_reinit = {0, 0};
    usleep(30000); /* coalesce appFw's back-to-back dev=7 burst */
    pthread_mutex_lock(&g_state_lock);
    u32 ev = __atomic_load_n(&g_yuv_layout_events, __ATOMIC_ACQUIRE);
    g_yuv_layout_handled = ev;
    g_need_lcd_reinit = 0;
    pthread_mutex_unlock(&g_state_lock);

    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw)
        return;

    typedef void *(*get_seq_mgr_fn)(void);
    typedef void (*start_disp_fn)(void *mgr, u32 seq_id, const void *arg, u32 flag);
    get_seq_mgr_fn get_mgr = (get_seq_mgr_fn)(uintptr_t)(appfw + APPFW_GET_SEQ_MGR_OFF);
    start_disp_fn start_update = (start_disp_fn)(uintptr_t)(appfw + APPFW_SEQ_DISP_UPDATE_OFF);
    find_pending_seq_fn find_pending = (find_pending_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_FIND_PENDING_OFF);
    void *mgr = get_mgr();
    if (!mgr)
        return;
    if (find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS))
        (void)wait_appfw_reload_stage(api, find_pending, mgr, APPFW_SEQ_ID_MODE_TRANS);

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (last_reinit.tv_sec != 0 || last_reinit.tv_nsec != 0) {
        long since_ms = (now.tv_sec - last_reinit.tv_sec) * 1000L +
                        (now.tv_nsec - last_reinit.tv_nsec) / 1000000L;
        if (since_ms < 800L)
            return;
    }

    for (u32 step = 0u; step < 6u; ++step) {
        if (read_appfw_sysmode(api) != 3u || read_appfw_panel_output(api, appfw) != 1u ||
            find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS))
            return;
        usleep(40000);
    }

    if (read_appfw_sysmode(api) != 3u || read_appfw_panel_output(api, appfw) != 1u ||
        find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS))
        return;

    (void)mark_cp_vdf_lcd_dirty(api);
    start_update(mgr, APPFW_SEQ_ID_DISP_UPDATE, NULL, 1u);
    (void)wait_appfw_reload_stage(api, find_pending, mgr, APPFW_SEQ_ID_DISP_UPDATE);
    clock_gettime(CLOCK_MONOTONIC, &last_reinit);
}

/* =========================================================================
 *  PART 1: 2K OpenGate (1920x1280 3:2 on HD 24-60p)
 * ========================================================================= */
static const char *apply_libmpr_item(u64 address, u64 offset, const u8 *expected,
                                    const u8 *replacement, size_t len, u32 *skipped) {
    const u8 *current = (const u8 *)(uintptr_t)address;
    if (memcmp(current, replacement, len) == 0) {
        if (skipped) ++*skipped;
        return "APPLY_OK";
    }
    if (memcmp(current, expected, len) != 0) {
        char line[128];
        snprintf(line, sizeof(line),
                 "VMOD_LIBMPR_MISMATCH off=0x%llx len=%zu exp=%02x%02x%02x%02x cur=%02x%02x%02x%02x",
                 (unsigned long long)offset, len,
                 expected[0], len > 1 ? expected[1] : 0, len > 2 ? expected[2] : 0, len > 3 ? expected[3] : 0,
                 current[0], len > 1 ? current[1] : 0, len > 2 ? current[2] : 0, len > 3 ? current[3] : 0);
        pm_emit_log(g_api, line);
        return "LIBMPR_MISMATCH";
    }
    int protection = PROT_READ | (offset < 0x270000ULL ? PROT_EXEC : 0);
    return vmod_patch_ap(address, replacement, len, protection) ? "APPLY_OK" : "LIBMPR_WRITE_FAIL";
}

static const char *apply_og2k_ap(int enable) {
    u64 base = pm_find_so_base("libmpr.so");
    if (!base) return "LIBMPR_NOT_FOUND";
    static const u64 offsets[] = {0x27e5acULL, 0x27e5dcULL, 0x27e624ULL, 0x27e684ULL};
    static const u8 stock[4] = {0x80, 0x07, 0x38, 0x04};
    static const u8 patch[4] = {0x80, 0x07, 0x00, 0x05};
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        const char *rc = apply_libmpr_item(base + offsets[i], offsets[i],
                                          enable ? stock : patch, enable ? patch : stock, 4u, NULL);
        if (strcmp(rc, "APPLY_OK") != 0) return rc;
    }

    /* Playback CompareResolution (0x15e4f4) is applied permanently at boot
     * by apply_always_on_og_playback() so 2K/4K OG clips play in Stock too. */
    return "APPLY_OK";
}

static const char *apply_og2k_avcam(const PilotApi *api, int enable) {
    (void)api;
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return "DEVMEM_OPEN_FAIL";

    const u64 map_off = 0x393000ULL;
    const size_t map_len = 0x52000u;
    void *m = mmap(0, map_len, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd, (off_t)(AVCAM_BASE_PHYS + map_off));
    if (m == MAP_FAILED) { close(fd); return "MMAP_FAIL"; }
    u8 *base = (u8 *)m;

    const u16 from_h = enable ? 1080u : 1280u;
    const u16 to_h   = enable ? 1280u : 1080u;

    u32 cc_count = 0;
    for (u32 i = 0; i < 689u; ++i) {
        u8 *r = base + (0x3936E8u - (u32)map_off) + i * 0x90u;
        u16 w = pm_rd_u16(r, 0x7Eu), h = pm_rd_u16(r, 0x80u);
        if (w == 1920u && (h == 1080u || h == 1280u)) {
            if (h == from_h) {
                u8 height[2];
                pm_wr_u16(height, 0u, to_h);
                u64 address = AVCAM_BASE_PHYS + map_off + (u64)(r - base) + 0x80u;
                if (!vmod_patch_avcam_mapped(r + 0x80u, address, height, sizeof(height)))
                    goto row_write_failed;
            }
            cc_count++;
        }
    }

    u32 avc_count = 0;
    for (u32 idx = 0; idx < 374u; ++idx) {
        u32 off = 0x3ABA78u + idx * 0x100u;
        u8 *r = base + (off - (u32)map_off);
        if (!g_avc_lvl_saved)
            g_avc_orig_lvl[idx] = r[0xA7u];
        u16 w = pm_rd_u16(r, 0x04u), h = pm_rd_u16(r, 0x06u);
        if (w == 1920u && (h == 1080u || h == 1280u)) {
            if (h == from_h) {
                u8 row[ES_ROW_LEN];
                memcpy(row, r, sizeof(row));
                pm_wr_u16(row, 0x06u, to_h);
                pm_wr_u32(row, 0x38u, (u32)to_h);
                pm_wr_u16(row, 0x90u, to_h);
                {
                    u16 from_mb_half = enable ? 0x0210u : 0x0280u;
                    u16 to_mb_half   = enable ? 0x0280u : 0x0210u;
                    if (pm_rd_u16(row, 0x56u) == from_mb_half)
                        pm_wr_u16(row, 0x56u, to_mb_half);
                }
                if (enable) {
                    if (row[0xA7u] < 52u) row[0xA7u] = 52u;
                } else if (g_avc_lvl_saved) {
                    row[0xA7u] = g_avc_orig_lvl[idx];
                }
                if (!vmod_patch_avcam_mapped(r, AVCAM_BASE_PHYS + off, row, sizeof(row)))
                    goto row_write_failed;
            }
            avc_count++;
        }
    }
    g_avc_lvl_saved = 1;

    for (u32 off = 0x3C3078u; off < 0x3E4778u; off += 0x100u) {
        u8 *r = base + (off - (u32)map_off);
        u16 w = pm_rd_u16(r, 0x04u), h = pm_rd_u16(r, 0x06u);
        if (w == 1920u && (h == 1080u || h == 1280u)) {
            if (h == from_h) {
                u8 row[ES_ROW_LEN];
                memcpy(row, r, sizeof(row));
                pm_wr_u16(row, 0x06u, to_h);
                pm_wr_u32(row, 0x38u, (u32)to_h);
                pm_wr_u16(row, 0x8Cu, to_h);
                if (!vmod_patch_avcam_mapped(r, AVCAM_BASE_PHYS + off, row, sizeof(row)))
                    goto row_write_failed;
            }
        }
    }

    munmap(m, map_len);
    close(fd);
    if (cc_count < 100u || avc_count < 100u) return "ROW_COUNT_LOW";
    return "APPLY_OK";

row_write_failed:
    munmap(m, map_len);
    close(fd);
    return "AVCAM_ROW_WRITE_FAIL";
}

static int write_ap_direct(u64 address, const u8 *bytes, size_t len, int protection) {
    u8 *dst = (u8 *)(uintptr_t)address;
    u64 page = address & ~(PM_PAGE_SIZE - 1ULL);
    size_t span = (size_t)((address - page + len + PM_PAGE_SIZE - 1u) & ~(PM_PAGE_SIZE - 1ULL));
    if (mprotect((void *)(uintptr_t)page, span, protection | PROT_WRITE) != 0)
        return 0;
    memcpy(dst, bytes, len);
    __builtin___clear_cache((char *)dst, (char *)dst + len);
    int restored = mprotect((void *)(uintptr_t)page, span, protection) == 0;
    return restored && memcmp(dst, bytes, len) == 0;
}

/* Always-on in-camera playback patches for 2K OG (1920x1280) and 4K OG (3840x2560),
 * plus >4096w guards in libmpr XavcsMovieReader & av-cam ImolaDecCreateCh so
 * 5.76K/6K clips (5760x3840 / 5760x3240) cleanly report "Cannot display" instead
 * of freezing CP. Applied once at boot and never reverted on mode switch. */
static void apply_always_on_og_playback(const PilotApi *api) {
    if (!api)
        return;

    int mpr_ok = 0, av_ok = 0;
    u64 base = pm_find_so_base("libmpr.so");
    if (base) {
        static const struct { u64 off; u8 len; u8 exp[24]; u8 rep[24]; } mpr_pb[] = {
            /* 4K CompareResolution: h >= 2160 (eq -> hs) */
            {0x15e4e4ULL, 4u, {0xe0,0x17,0x9f,0x1a}, {0xe0,0x37,0x9f,0x1a}},
            /* 2K CompareResolution: h >= 1080 (eq -> hs) */
            {0x15e4f4ULL, 4u, {0xe0,0x17,0x9f,0x1a}, {0xe0,0x37,0x9f,0x1a}},
            /* Guard XavcsMovieReader (0x0f1a4c -> unused 8K slot 0x0eaee0): reject
             * width > 4096 (5760x3840 / 5760x3240) on AP and dispatch immediately to
             * Sony's error callback (0x0f21c0 -> 0xdca38) via 0x0f210c -> 0x0eaef4. */
            {0x0eaedcULL, 24u,
             {0x61,0xfb,0xff,0x54, 0x7f,0x40,0x46,0x71, 0x60,0x01,0x00,0x54,
              0x60,0x0a,0x9f,0x52, 0xa0,0x03,0xa0,0x72, 0x7f,0x00,0x00,0x6b},
             {0xdb,0xff,0xff,0x17, 0x29,0x38,0x40,0x79, 0x3f,0x05,0x40,0x71,
              0x09,0x3e,0x03,0x54, 0x40,0x00,0x80,0x52, 0xc0,0x03,0x5f,0xd6}},
            {0x0eaef4ULL, 16u,
             {0xe0,0x00,0x00,0x54, 0x80,0x3b,0x9f,0x52, 0xe0,0x02,0xa0,0x72, 0x7f,0x00,0x00,0x6b},
             {0xe2,0x03,0x00,0x2a, 0x42,0x96,0x03,0x35, 0xd9,0x94,0x03,0x34, 0x85,0x1c,0x00,0x14}},
            {0x0f1a4cULL, 4u, {0x17,0xff,0xff,0x97}, {0x25,0xe5,0xff,0x97}},
            {0x0f210cULL, 4u, {0xe2,0x03,0x00,0x2a}, {0x7a,0xe3,0xff,0x17}},
        };
        mpr_ok = 1;
        for (size_t i = 0; i < sizeof(mpr_pb) / sizeof(mpr_pb[0]); ++i) {
            const u8 *cur = (const u8 *)(uintptr_t)(base + mpr_pb[i].off);
            if (memcmp(cur, mpr_pb[i].rep, mpr_pb[i].len) == 0) continue;
            if (memcmp(cur, mpr_pb[i].exp, mpr_pb[i].len) != 0 ||
                !write_ap_direct(base + mpr_pb[i].off, mpr_pb[i].rep, mpr_pb[i].len, PROT_READ | PROT_EXEC))
                mpr_ok = 0;
        }
    }

    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd >= 0) {
        static const struct { u64 off; u8 len; u8 exp[28]; u8 rep[28]; } av_pb[] = {
            /* 4K pbformat (0x115dac): b.ne -> b.lo */
            {0x115dacULL, 4u, {0x61,0x00,0x00,0x54}, {0x63,0x00,0x00,0x54}},
            /* 2K pbformat (0x115de8): b.ne -> b.lo */
            {0x115de8ULL, 4u, {0xe1,0x00,0x00,0x54}, {0xe3,0x00,0x00,0x54}},
            /* Unified get_aspect_ratio (0x23e520): return 3:2 (enum 1) for 1280 (2K OG) & 2560 (4K OG) */
            {0x23e520ULL, 24u,
             {0x08,0x1c,0x82,0x52, 0xbf,0x02,0x08,0x6b, 0x01,0x06,0x00,0x54,
              0x68,0x3e,0x00,0x12, 0xe9,0x0f,0x17,0x32, 0xea,0x07,0x1f,0x32},
             {0xbf,0x02,0x14,0x71, 0x60,0x00,0x00,0x54, 0xbf,0x02,0x28,0x71,
              0xe1,0x05,0x00,0x54, 0x20,0x00,0x80,0x52, 0x3f,0x00,0x00,0x14}},
            /* avdec8k (0xc00350 + 0x217578..0x217600): 7690x4320 + pools 0x47c/0x47e */
            {0xc00350ULL, 4u, {0x00,0x10,0x70,0x08}, {0x0a,0x1e,0xe0,0x10}},
            {0x217578ULL, 4u, {0xa2,0x8f,0x80,0x52}, {0x82,0x8f,0x80,0x52}},
            {0x217584ULL, 4u, {0xb4,0x8f,0x80,0x52}, {0x94,0x8f,0x80,0x52}},
            {0x2175f4ULL, 4u, {0xe2,0x8f,0x80,0x52}, {0xc2,0x8f,0x80,0x52}},
            {0x217600ULL, 4u, {0xf5,0x8f,0x80,0x52}, {0xd5,0x8f,0x80,0x52}},
            /* Guard ImolaDecCreateCh (0x2177b0): reject width > 4096 cleanly with 0xff */
            {0x2177b0ULL, 20u,
             {0x48,0x02,0x00,0x34, 0x27,0x90,0x01,0x94, 0x65,0xae,0x50,0xb9, 0x68,0xaa,0x50,0xb9, 0xe2,0x03,0x1f,0x2a},
             {0x08,0x02,0x00,0x35, 0x88,0x92,0x40,0x79, 0x1f,0x05,0x40,0x71, 0xa8,0x01,0x00,0x54, 0x0e,0x00,0x00,0x14}},
            /* avdec HD (0xc00378): 1920x1088 -> 1920x1280 */
            {0xc00378ULL, 4u, {0x80,0x07,0x40,0x04}, {0x80,0x07,0x00,0x05}},
        };
        av_ok = 1;
        for (size_t i = 0; i < sizeof(av_pb) / sizeof(av_pb[0]); ++i) {
            u8 cur[32];
            u64 phys = AVCAM_BASE_PHYS + av_pb[i].off;
            if (pread(fd, cur, av_pb[i].len, (off_t)phys) != (ssize_t)av_pb[i].len) {
                av_ok = 0;
                continue;
            }
            if (memcmp(cur, av_pb[i].rep, av_pb[i].len) == 0) continue;
            if (memcmp(cur, av_pb[i].exp, av_pb[i].len) != 0 ||
                pwrite(fd, av_pb[i].rep, av_pb[i].len, (off_t)phys) != (ssize_t)av_pb[i].len)
                av_ok = 0;
        }
        close(fd);
    }

    char msg[96];
    snprintf(msg, sizeof(msg), "VMOD_PB_ALWAYS_ON mpr=%d av=%d", mpr_ok, av_ok);
    pm_emit_log(api, msg);
}

static u8  g_og2k_dma_saved[sizeof(CP_2K_DMA) / sizeof(CP_2K_DMA[0])][40];
static u8  g_og2k_dma_has_saved[sizeof(CP_2K_DMA) / sizeof(CP_2K_DMA[0])];

static const char *apply_cp_dma_table_ex(const PilotApi *api,
                                         const struct cp_2k_patch *tbl, size_t n_dma,
                                         int enable, u8 saved_buf[][40], u8 *has_saved,
                                         u32 *applied, u32 *skipped) {
    for (size_t i = 0; i < n_dma; ++i) {
        u8 cur[40];
        u8 ln = tbl[i].len;
        const u8 *exp = enable ? tbl[i].stock : tbl[i].patch;
        const u8 *rep = enable ? tbl[i].patch : tbl[i].stock;

        if (!enable && saved_buf && has_saved && has_saved[i])
            rep = saved_buf[i];

        if (api->cp_mem->read(tbl[i].va, cur, ln) != PILOT_STATUS_OK) {
            char err[96];
            snprintf(err, sizeof(err), "VMOD_DMA_ERR idx=%u va=0x%08x step=rd", (unsigned)i, tbl[i].va);
            pm_emit_log(api, err);
            return "CP_DMA_RD_FAIL";
        }
        if (memcmp(cur, rep, ln) == 0) { (*skipped)++; continue; }
        if (enable && saved_buf && has_saved) {
            /* Accept any stock NTSC/PAL value and preserve it for clean revert */
            memcpy(saved_buf[i], cur, ln);
            has_saved[i] = 1u;
        } else if (memcmp(cur, exp, ln) != 0) {
            char err[128];
            snprintf(err, sizeof(err), "VMOD_DMA_ERR idx=%u va=0x%08x step=cmp cur=%02x%02x%02x%02x",
                     (unsigned)i, tbl[i].va, cur[0], ln > 1u ? cur[1] : 0u,
                     ln > 2u ? cur[2] : 0u, ln > 3u ? cur[3] : 0u);
            pm_emit_log(api, err);
            return "CP_DMA_MISMATCH";
        }
        if (vmod_patch_cp(tbl[i].va, cur, rep, ln, 0, NULL, NULL) != PILOT_STATUS_OK)
            return "CP_DMA_WR_FAIL";
        (*applied)++;
    }
    return "APPLY_OK";
}

static const char *apply_cp_uipc_table(const PilotApi *api,
                                       const struct cp_2k_patch *tbl, size_t n_uipc,
                                       int enable, u32 *applied, u32 *skipped) {
    for (size_t k = 0; k < n_uipc; ++k) {
        size_t i = enable ? k : (n_uipc - 1u - k);
        const u8 *exp = enable ? tbl[i].stock : tbl[i].patch;
        const u8 *rep = enable ? tbl[i].patch : tbl[i].stock;
        PilotStatus rc = vmod_patch_cp(tbl[i].va, exp, rep, tbl[i].len, 1, applied, skipped);
        if (rc != PILOT_STATUS_OK) {
            u8 cur[4] = {0};
            (void)api->cp_mem->read(tbl[i].va, cur, tbl[i].len < 4u ? tbl[i].len : 4u);
            char err[128];
            snprintf(err, sizeof(err),
                     "VMOD_UIPC_ERR idx=%u va=0x%08x len=%u en=%d rc=%d cur=%02x%02x%02x%02x",
                     (unsigned)i, tbl[i].va, (unsigned)tbl[i].len, enable, (int)rc,
                     cur[0], cur[1], cur[2], cur[3]);
            pm_emit_log(api, err);
            return "CP_UIPC_FAIL";
        }
    }
    return "APPLY_OK";
}

static int detect_timing_pal(const PilotApi *api);

static const char *apply_og2k_cp_dma(const PilotApi *api, int enable, u32 *applied, u32 *skipped) {
    const struct cp_2k_patch *tbl = detect_timing_pal(api) ? CP_2K_DMA_PAL : CP_2K_DMA;
    return apply_cp_dma_table_ex(api, tbl, sizeof(CP_2K_DMA) / sizeof(CP_2K_DMA[0]),
                                 enable, g_og2k_dma_saved, g_og2k_dma_has_saved, applied, skipped);
}

static const char *apply_og2k_cp_uipc(const PilotApi *api, int enable, u32 *applied, u32 *skipped) {
    return apply_cp_uipc_table(api, CP_2K_UIPC, sizeof(CP_2K_UIPC) / sizeof(CP_2K_UIPC[0]),
                               enable, applied, skipped);
}

/* =========================================================================
 *  PART 3: 6K -> 1080p Oversampling (5952x3348 full readout on HD 24-60p)
 * ========================================================================= */
static int run_1080os(const PilotApi *api, int enable) {
    u32 w = 0, sk = 0;
    const char *u = apply_cp_uipc_table(api, CP_1080OS_UIPC,
                                        sizeof(CP_1080OS_UIPC) / sizeof(CP_1080OS_UIPC[0]),
                                        enable, &w, &sk);
    char line[192];
    snprintf(line, sizeof(line), "VMOD_1080OS en=%d uipc=%s w=%u sk=%u",
             enable, u, w, sk);
    pm_emit_log(api, line);
    return strcmp(u, "APPLY_OK") == 0;
}

static const char *apply_og2k_cp_idx5(const PilotApi *api, int enable, u32 *applied, u32 *skipped) {
    static const u8 hd_stock[4] = {0x80, 0x07, 0x38, 0x04};
    static const u8 hd_patch[4] = {0x80, 0x07, 0x00, 0x05};
    static const u32 hd_vas[2]  = {(u32)CP_IDX5_VA0, (u32)CP_IDX5_VA1};
    const u8 *exp = enable ? hd_stock : hd_patch;
    const u8 *rep = enable ? hd_patch : hd_stock;
    for (size_t i = 0; i < 2u; ++i) {
        u8 cur[4];
        if (api->cp_mem->read(hd_vas[i], cur, 4u) == PILOT_STATUS_OK &&
            (memcmp(cur, hd_stock, 4u) == 0 || memcmp(cur, hd_patch, 4u) == 0)) {
            if (vmod_patch_cp(hd_vas[i], exp, rep, 4u, 0, applied, skipped) != PILOT_STATUS_OK)
                return "CP_IDX5_FAIL";
        }
    }
    return "APPLY_OK";
}

static int run_og2k(const PilotApi *api, int enable) {
    u32 w = 0, sk = 0;
    const char *ap = apply_og2k_ap(enable);
    const char *av = strcmp(ap, "APPLY_OK") == 0 ? apply_og2k_avcam(api, enable) : "SKIP";
    const char *cp = "SKIP";
    if (strcmp(av, "APPLY_OK") != 0)
        goto done;
    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->write || !api->cp_mem->patch) {
        cp = "CP_API_MISSING";
    } else if (enable) {
        /* Patch cold UIPC tables & idx5 FIRST, live DRVREC_idx10 DMA LAST right before 0xCA
         * so LiveView never runs with mismatched DMA readout vs ISP demosaic geometry. */
        cp = apply_og2k_cp_uipc(api, 1, &w, &sk);
        if (strcmp(cp, "APPLY_OK") == 0) cp = apply_og2k_cp_idx5(api, 1, &w, &sk);
        if (strcmp(cp, "APPLY_OK") == 0) cp = apply_og2k_cp_dma(api, 1, &w, &sk);
    } else {
        cp = apply_og2k_cp_idx5(api, 0, &w, &sk);
        if (strcmp(cp, "APPLY_OK") == 0) cp = apply_og2k_cp_uipc(api, 0, &w, &sk);
        if (strcmp(cp, "APPLY_OK") == 0) cp = apply_og2k_cp_dma(api, 0, &w, &sk);
    }
done:;
    char line[192];
    snprintf(line, sizeof(line), "VMOD_OG2K en=%d ap=%s av=%s cp=%s w=%u skip=%u",
             enable, ap, av, cp, w, sk);
    pm_emit_log(api, line);
    int ok_ap = strcmp(ap, "APPLY_OK") == 0;
    int ok = ok_ap && (strcmp(av, "APPLY_OK") == 0) && (strcmp(cp, "APPLY_OK") == 0);
    return ok;
}

/* =========================================================================
 *  PART 2: 6K XAVC HS 4:2:0 10-bit (5760x3240, 24p/25p/30p/50p)
 *  Note: Only patches MPR_ROW5_OFF (4:2:0 10-bit); MPR_ROW7_OFF (4:2:2 10-bit)
 *  stays stock 4K because 6K 4:2:2 (~44.5 MiB/frame) exceeds CP 0x57F parent
 *  pool (71 MiB for 2 slots).
 * ========================================================================= */
static const char *apply_6k_ap(int enable) {
    u64 base = pm_find_so_base("libmpr.so");
    if (!base) return "LIBMPR_NOT_FOUND";
    static const u8 dim_4k[4] = {0x00, 0x0F, 0x70, 0x08};
    static const u8 dim_6k[4] = {0x80, 0x16, 0xA8, 0x0C};
    const char *rc = apply_libmpr_item(base + MPR_ROW5_OFF, MPR_ROW5_OFF,
                                       enable ? dim_4k : dim_6k,
                                       enable ? dim_6k : dim_4k, 4u, NULL);
    if (strcmp(rc, "APPLY_OK") != 0) return rc;

    /* Reuse the nine verified writer sites in AL6K_57K_LIBMPR, selecting the
     * 5760x3240 dimensions for this mode while keeping the UHD profile IDs.
     * apply_libmpr_item records every change in the transition journal. */
    static const u64 writer_sites[] = {
        0x1ec1b8ULL, 0x1ec1bcULL, 0x1ec2e8ULL, 0x1ec2ecULL,
        0x1ed78cULL, 0x1ef400ULL, 0x1ef828ULL, 0x1ef874ULL, 0x1efa00ULL
    };
    static const u8 height_6k[4] = {0x05, 0x95, 0x81, 0x52}; /* movz w5, #3240 */
    size_t found = 0;
    for (size_t site = 0; site < sizeof(writer_sites) / sizeof(writer_sites[0]); ++site) {
        const al6k_ap_patch_t *item = NULL;
        for (size_t i = 0; i < AL6K_57K_LIBMPR_COUNT; ++i) {
            if (AL6K_57K_LIBMPR[i].addr == writer_sites[site]) {
                item = &AL6K_57K_LIBMPR[i];
                break;
            }
        }
        if (!item) return "6K_WRITER_SITE_MISSING";
        const u8 *replacement = item->new_b;
        if (writer_sites[site] == 0x1ec1b8ULL || writer_sites[site] == 0x1ec2e8ULL)
            replacement = height_6k;
        rc = apply_libmpr_item(base + item->addr, item->addr,
                               enable ? item->old_b : replacement,
                               enable ? replacement : item->old_b,
                               item->len, NULL);
        if (strcmp(rc, "APPLY_OK") != 0) return rc;
        ++found;
    }
    return found == 9u ? "APPLY_OK" : "6K_WRITER_SITE_COUNT";
}

static const char *apply_6k_avcam(int enable) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return "DEVMEM_OPEN_FAIL";
    u8 cc_buf[CC_ROW_LEN], es_buf[ES_ROW_LEN];

    if (!g_avcam6k_saved) {
        for (u32 i = 0; i < AVCAM_6K_COUNT; ++i) {
            const struct avcam_pair *p = &AVCAM_6K_PAIRS[i];
            if (pread(fd, g_avcam6k_orig_cc[i], CC_ROW_LEN, (off_t)(AVCAM_BASE_PHYS + p->dst_cc_off)) != CC_ROW_LEN ||
                pread(fd, g_avcam6k_orig_es[i], ES_ROW_LEN, (off_t)(AVCAM_BASE_PHYS + p->dst_es_off)) != ES_ROW_LEN) {
                close(fd); return "AVCAM_SAVE_FAIL";
            }
            if (pm_rd_u32(g_avcam6k_orig_cc[i], 0x28u) != p->dst_id ||
                pm_rd_u32(g_avcam6k_orig_es[i], 0x20u) != p->dst_id) {
                close(fd); return "AVCAM_ID_MISMATCH";
            }
        }
        g_avcam6k_saved = 1;
    }

    for (u32 i = 0; i < AVCAM_6K_COUNT; ++i) {
        const struct avcam_pair *p = &AVCAM_6K_PAIRS[i];
        if (enable) {
            if (pread(fd, cc_buf, CC_ROW_LEN, (off_t)(AVCAM_BASE_PHYS + p->src_cc_off)) != CC_ROW_LEN ||
                pread(fd, es_buf, ES_ROW_LEN, (off_t)(AVCAM_BASE_PHYS + p->src_es_off)) != ES_ROW_LEN) {
                close(fd); return "AVCAM_SRC_RD_FAIL";
            }
            pm_wr_u32(cc_buf, 0x28u, p->dst_id);
            pm_wr_u32(cc_buf, 0x38u, 2u);
            pm_wr_u32(cc_buf, 0x3Cu, 8u);
            cc_buf[0x78u] = 2u; cc_buf[0x7Au] = 0u; cc_buf[0x85u] = 1u; cc_buf[0x86u] = 4u;
            pm_wr_u16(cc_buf, 0x7Eu, (u16)TARGET_6K_W);
            pm_wr_u16(cc_buf, 0x80u, (u16)TARGET_6K_H);

            pm_wr_u16(es_buf, 0x04u, (u16)TARGET_6K_W);
            pm_wr_u16(es_buf, 0x06u, (u16)TARGET_6K_H);
            pm_wr_u32(es_buf, 0x20u, p->dst_id);
            pm_wr_u32(es_buf, 0x34u, TARGET_6K_W);
            pm_wr_u32(es_buf, 0x38u, TARGET_6K_H);
            pm_wr_u32(es_buf, 0x4Cu, TARGET_6K_STRIDE);
            pm_wr_u16(es_buf, 0x56u, (u16)TARGET_6K_VCORE0);
            pm_wr_u16(es_buf, 0x8Au, (u16)TARGET_6K_W);
            pm_wr_u16(es_buf, 0x8Cu, (u16)TARGET_6K_H);
            es_buf[0x97u] = 1u; es_buf[0x9Eu] = 0xB7u;

            if (!vmod_patch_avcam(fd, AVCAM_BASE_PHYS + p->dst_cc_off, cc_buf, CC_ROW_LEN) ||
                !vmod_patch_avcam(fd, AVCAM_BASE_PHYS + p->dst_es_off, es_buf, ES_ROW_LEN)) {
                close(fd); return "AVCAM_WR_FAIL";
            }
        } else {
            if (!vmod_patch_avcam(fd, AVCAM_BASE_PHYS + p->dst_cc_off, g_avcam6k_orig_cc[i], CC_ROW_LEN) ||
                !vmod_patch_avcam(fd, AVCAM_BASE_PHYS + p->dst_es_off, g_avcam6k_orig_es[i], ES_ROW_LEN)) {
                close(fd); return "AVCAM_RESTORE_FAIL";
            }
        }
    }

    static const u8 tier3_stock[16] = {
        0x00,0x00,0x00,0x00, 0x73,0x04,0x00,0x00, 0x76,0x04,0x00,0x00, 0x79,0x04,0x00,0x00
    };
    static const u8 tier2_map[16] = {
        0x86,0x04,0x00,0x00, 0x74,0x04,0x00,0x00, 0x77,0x04,0x00,0x00, 0x7A,0x04,0x00,0x00
    };
    if (!vmod_patch_avcam(fd, AVCAM_BASE_PHYS + AVCAM_TIER3_OFF,
                          enable ? tier2_map : tier3_stock, 16u)) {
        close(fd); return "AVCAM_TIER3_FAIL";
    }
    close(fd);
    return "APPLY_OK";
}

static void make_cp_rec(u8 rec[20], u32 align_shift, u32 ext_id, u32 sz, u32 fl) {
    pm_wr_u32(rec, 0u,  0u);
    pm_wr_u32(rec, 4u,  align_shift);
    pm_wr_u32(rec, 8u,  ext_id);
    pm_wr_u32(rec, 12u, sz);
    pm_wr_u32(rec, 16u, fl);
}

static u32 cp_lookup_blk(const PilotApi *api, u32 blk_id) {
    u8 b2[2], b4[4];
    if (api->cp_mem->read(CP_BLK_IDX_TBL + (u64)blk_id * 2ULL, b2, 2u) != PILOT_STATUS_OK) return 0;
    u16 bidx = pm_rd_u16(b2, 0u);
    if (bidx >= 0x400u) return 0;
    if (api->cp_mem->read(CP_BLK_HDR_ARR + (u64)bidx * 0x50ULL, b4, 4u) != PILOT_STATUS_OK) return 0;
    return pm_rd_u32(b4, 0u);
}

static const char *apply_6k_cp(const PilotApi *api, int enable) {
    if (!api || !api->cp_mem || !api->cp_mem->read || !api->cp_mem->write)
        return "CP_API_MISSING";

    if (!g_cp6k_saved) {
        u8 su = 0xff, r446[8], r498[8];
        if (api->cp_mem->read(CP_SCALER_UNITS, &su, 1u) != PILOT_STATUS_OK || (su != 0u && su != 3u))
            return "CP_SU_RD_FAIL";
        if (api->cp_mem->read(CP_UNIT_ROW_446, r446, 8u) != PILOT_STATUS_OK ||
            api->cp_mem->read(CP_UNIT_ROW_498, r498, 8u) != PILOT_STATUS_OK)
            return "CP_ROW_RD_FAIL";
        u32 id446 = pm_rd_u32(r446, 0u), kp446 = pm_rd_u32(r446, 4u);
        u32 id498 = pm_rd_u32(r498, 0u), kp498 = pm_rd_u32(r498, 4u);
        if ((id446 != 0x446u && id446 != 0x43Fu) || id498 != 0x498u || kp498 < 0x025B8000u)
            return "CP_ROW_FOREIGN";
        u32 r46 = cp_lookup_blk(api, 0x46u), r8a = cp_lookup_blk(api, 0x8Au);
        if (r46 < 0x02570000u || r46 >= 0x02600000u || r8a < 0x02570000u || r8a >= 0x02600000u)
            return "CP_BLK_RANGE_FAIL";
        if (api->cp_mem->read(r46, g_cp6k_orig_rec46, 60u) != PILOT_STATUS_OK ||
            api->cp_mem->read(r8a, g_cp6k_orig_rec8a, 60u) != PILOT_STATUS_OK)
            return "CP_REC_RD_FAIL";
        if (pm_rd_u32(g_cp6k_orig_rec46, 8u) != 0x05F2u || pm_rd_u32(g_cp6k_orig_rec8a, 8u) != 0x057Fu)
            return "CP_REC_FOREIGN";
        g_cp6k_orig_su = 0u;
        g_cp6k_orig_kp446 = kp446;
        g_cp6k_kp498 = kp498;
        g_cp6k_rec46_va = r46;
        g_cp6k_rec8a_va = r8a;
        g_cp6k_saved = 1;
    }

    static const u8 idx3_stock[16] = {
        0x00,0x0F,0x70,0x08, 0x3E,0x04,0x00,0x00, 0x00,0x0F,0x70,0x08, 0xD9,0x02,0x00,0x00
    };
    static const u8 idx3_patch[16] = {
        0x80,0x16,0xA8,0x0C, 0x3E,0x04,0x00,0x00, 0x80,0x16,0xA8,0x0C, 0x3F,0x04,0x00,0x00
    };

    u8 su_val = enable ? 3u : g_cp6k_orig_su;
    u8 row446[8];
    pm_wr_u32(row446, 0u, enable ? 0x0000043Fu : 0x00000446u);
    pm_wr_u32(row446, 4u, enable ? g_cp6k_kp498 : g_cp6k_orig_kp446);

    u8 rec46[60], rec8a[60];
    if (enable) {
        for (int i = 0; i < 3; ++i)
            make_cp_rec(rec46 + i * 20, 7u, 0x05F2u, CP_5F2_NEW_SIZE, 0x0000010Fu);
        make_cp_rec(rec8a + 0,  7u, 0x057Fu, CP_57F_NEW_SIZE, 0x0000010Fu);
        make_cp_rec(rec8a + 20, 7u, 0x057Fu, CP_57F_NEW_SIZE, 0x0000010Fu);
        make_cp_rec(rec8a + 40, 4u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x0000010Fu);

        if (vmod_patch_cp(CP_SCALER_UNITS, NULL, &su_val, 1u, 0, NULL, NULL) != PILOT_STATUS_OK) return "CP_SU_WR_FAIL";
        if (vmod_patch_cp(CP_UNIT_ROW_446, NULL, row446, 8u, 0, NULL, NULL) != PILOT_STATUS_OK)  return "CP_ROW_WR_FAIL";
        if (vmod_patch_cp(g_cp6k_rec46_va, NULL, rec46, 60u, 0, NULL, NULL) != PILOT_STATUS_OK)  return "CP_R46_WR_FAIL";
        if (vmod_patch_cp(g_cp6k_rec8a_va, NULL, rec8a, 60u, 0, NULL, NULL) != PILOT_STATUS_OK)  return "CP_R8A_WR_FAIL";
        if (vmod_patch_cp(CP_IDX3_VA, NULL, idx3_patch, 16u, 0, NULL, NULL) != PILOT_STATUS_OK)  return "CP_IDX3_WR_FAIL";
    } else {
        if (vmod_patch_cp(CP_IDX3_VA, NULL, idx3_stock, 16u, 0, NULL, NULL) != PILOT_STATUS_OK)           return "CP_IDX3_UN_FAIL";
        if (vmod_patch_cp(g_cp6k_rec8a_va, NULL, g_cp6k_orig_rec8a, 60u, 0, NULL, NULL) != PILOT_STATUS_OK) return "CP_R8A_UN_FAIL";
        if (vmod_patch_cp(g_cp6k_rec46_va, NULL, g_cp6k_orig_rec46, 60u, 0, NULL, NULL) != PILOT_STATUS_OK) return "CP_R46_UN_FAIL";
        if (vmod_patch_cp(CP_UNIT_ROW_446, NULL, row446, 8u, 0, NULL, NULL) != PILOT_STATUS_OK)           return "CP_ROW_UN_FAIL";
        if (vmod_patch_cp(CP_SCALER_UNITS, NULL, &su_val, 1u, 0, NULL, NULL) != PILOT_STATUS_OK)          return "CP_SU_UN_FAIL";
    }
    return "APPLY_OK";
}

static int run_6k(const PilotApi *api, int enable) {
    const char *ap = apply_6k_ap(enable);
    const char *av = strcmp(ap, "APPLY_OK") == 0 ? apply_6k_avcam(enable) : "SKIP";
    const char *cp = strcmp(av, "APPLY_OK") == 0 ? apply_6k_cp(api, enable) : "SKIP";
    char line[192];
    snprintf(line, sizeof(line), "VMOD_6K en=%d ap=%s av=%s cp=%s", enable, ap, av, cp);
    pm_emit_log(api, line);
    int ok_ap = strcmp(ap, "APPLY_OK") == 0;
    int ok = ok_ap && (strcmp(av, "APPLY_OK") == 0) && (strcmp(cp, "APPLY_OK") == 0);
    return ok;
}

/* =========================================================================
 *  PART 4: 4K OpenGate (3840x2560) & 5.76K OpenGate (5760x3840)
 *          Credits: GitHub @resaviewsgit, Instagram @resaviews
 * ========================================================================= */
#define AL6K_DMM_WS_PTR_VA    0x019D8058ULL
#define AL6K_DMM_UNITS_PTR_VA 0x019D7BACULL
#define AL6K_DMM_WS_UNITS_OFF 0x000107E0u
#define AL6K_DMM_N_OBJ        1408u
#define AL6K_DMM_OBJ_SIZE     80u
#define AL6K_DMM_POOL_BYTES   (AL6K_DMM_N_OBJ * AL6K_DMM_OBJ_SIZE)
#define AL6K_CP_LO            0x01000000u
#define AL6K_CP_HI            0x03000000u

/* Check CP DMM unit objects for live divisions of movie buffer keys
 * (0x57f, 0x634, 0x635). Returns 1 if busy (or unreadable), 0 if clear. */
static int check_al_dmm_busy(const PilotApi *api, u32 *out_key) {
    if (out_key) *out_key = 0u;
    if (!api || !api->cp_mem || !api->cp_mem->read)
        return 1;

    u8 b_ws[4], b_units[4];
    if (api->cp_mem->read(AL6K_DMM_WS_PTR_VA, b_ws, 4u) != PILOT_STATUS_OK ||
        api->cp_mem->read(AL6K_DMM_UNITS_PTR_VA, b_units, 4u) != PILOT_STATUS_OK)
        return 1;

    u32 ws    = pm_rd_u32(b_ws, 0u);
    u32 units = pm_rd_u32(b_units, 0u);
    if ((ws & 3u) || ws < AL6K_CP_LO || ws >= AL6K_CP_HI ||
        units != ws + AL6K_DMM_WS_UNITS_OFF ||
        (u64)units + AL6K_DMM_POOL_BYTES > AL6K_CP_HI) {
        return 1;
    }

    static u8 pool[AL6K_DMM_POOL_BYTES];
    for (u32 done = 0u; done < AL6K_DMM_POOL_BYTES; ) {
        u32 chunk = AL6K_DMM_POOL_BYTES - done;
        if (chunk > 4096u) chunk = 4096u;
        if (api->cp_mem->read((u64)units + done, pool + done, chunk) != PILOT_STATUS_OK)
            return 1;
        done += chunk;
    }

    static const u32 busy_keys[3] = {0x57Fu, 0x634u, 0x635u};
    for (u32 i = 0u; i < AL6K_DMM_N_OBJ; ++i) {
        const u8 *o = pool + i * AL6K_DMM_OBJ_SIZE;
        u32 key    = pm_rd_u32(o, 0x24u);
        u32 size   = pm_rd_u32(o, 0x14u);
        u32 parent = pm_rd_u32(o, 0x20u);
        int listed = 0;
        for (u32 k = 0u; k < 3u; ++k) {
            if (key == busy_keys[k]) { listed = 1; break; }
        }
        if (!listed || (key == 0u && size == 0u))
            continue;
        int live = 1;
        if (parent >= units && parent < units + AL6K_DMM_POOL_BYTES &&
            ((parent - units) % AL6K_DMM_OBJ_SIZE) == 0u) {
            live = (pool[(parent - units) + 2u] & 1u) ? 1 : 0;
        }
        if (live) {
            if (out_key) *out_key = key;
            return 1;
        }
    }
    return 0;
}

static int detect_timing_pal(const PilotApi *api) {
    if (g_timing_pal >= 0)
        return g_timing_pal;
    u8 b = 0;
    if (!api || !api->cp_mem || !api->cp_mem->read ||
        api->cp_mem->read(0x025DAEACULL + 0xBCULL, &b, 1u) != PILOT_STATUS_OK)
        return 0;
    if (b == 0x66u || b == 0x22u) {
        g_timing_pal = 1;
        return 1;
    }
    if (b == 0x7Fu || b == 0x3Eu) {
        g_timing_pal = 0;
        return 0;
    }
    return 0;
}

static const char *apply_al_libmpr_items(const al6k_ap_patch_t *items, size_t count,
                                         int enable, u32 *applied, u32 *skipped) {
    u64 base = pm_find_so_base("libmpr.so");
    if (!base) return "LIBMPR_NOT_FOUND";
    for (size_t i = 0; i < count; ++i) {
        const al6k_ap_patch_t *it = &items[i];
        const u8 *exp = enable ? it->old_b : it->new_b;
        const u8 *rep = enable ? it->new_b : it->old_b;
        u32 before = *skipped;
        const char *rc = apply_libmpr_item(base + it->addr, it->addr, exp, rep, it->len, skipped);
        if (strcmp(rc, "APPLY_OK") != 0) return rc;
        if (*skipped == before) ++*applied;
    }
    return "APPLY_OK";
}

static const char *apply_al_avcam_items(const al6k_ap_patch_t *items, size_t count,
                                        int enable, u32 *applied, u32 *skipped) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return "DEVMEM_OPEN_FAIL";
    u8 cur[32];
    for (size_t i = 0; i < count; ++i) {
        const al6k_ap_patch_t *it = &items[i];
        const u8 *exp = enable ? it->old_b : it->new_b;
        const u8 *rep = enable ? it->new_b : it->old_b;
        u64 phys = AVCAM_BASE_PHYS + it->addr;
        if (it->len == 0u || it->len > sizeof(cur)) { close(fd); return "AVCAM_LEN_ERR"; }
        if (pread(fd, cur, it->len, (off_t)phys) != (ssize_t)it->len) { close(fd); return "AVCAM_RD_FAIL"; }
        if (memcmp(cur, rep, it->len) == 0) { (*skipped)++; continue; }
        if (memcmp(cur, exp, it->len) != 0) { close(fd); return "AVCAM_MISMATCH"; }
        if (!vmod_patch_avcam(fd, phys, rep, it->len)) {
            close(fd);
            return "AVCAM_WRITE_FAIL";
        }
        (*applied)++;
    }
    close(fd);
    return "APPLY_OK";
}

static const char *apply_al_cp_ro_items(const PilotApi *api, const al6k_cp_patch_t *items,
                                        size_t count, int enable, u32 *applied, u32 *skipped) {
    for (size_t k = 0; k < count; ++k) {
        size_t i = enable ? k : (count - 1u - k);
        const al6k_cp_patch_t *it = &items[i];
        const u8 *exp = enable ? it->old_b : it->new_b;
        const u8 *rep = enable ? it->new_b : it->old_b;
        PilotStatus rc = vmod_patch_cp((u64)it->addr, exp, rep, (size_t)it->len, 1, applied, skipped);
        if (rc != PILOT_STATUS_OK) {
            u8 cur[4] = {0};
            (void)api->cp_mem->read((u64)it->addr, cur, it->len < 4u ? it->len : 4u);
            char err[128];
            snprintf(err, sizeof(err),
                     "VMOD_UIPC_ERR idx=%u va=0x%08x len=%u en=%d rc=%d cur=%02x%02x%02x%02x",
                     (unsigned)i, it->addr, (unsigned)it->len, enable, (int)rc,
                     cur[0], cur[1], cur[2], cur[3]);
            pm_emit_log(api, err);
            return "CP_UIPC_FAIL";
        }
    }
    return "APPLY_OK";
}

static const char *apply_al_cp_ram_items(const PilotApi *api, const al6k_cp_patch_t *items,
                                         size_t count, int enable, u32 *applied, u32 *skipped) {
    u8 cur[64];
    for (size_t k = 0; k < count; ++k) {
        size_t i = enable ? k : (count - 1u - k);
        const al6k_cp_patch_t *it = &items[i];
        const u8 *exp = enable ? it->old_b : it->new_b;
        const u8 *rep = enable ? it->new_b : it->old_b;
        if (it->len == 0u || it->len > sizeof(cur)) return "CP_LEN_ERR";
        if (api->cp_mem->read((u64)it->addr, cur, it->len) != PILOT_STATUS_OK) return "CP_DMA_RD_FAIL";
        if (memcmp(cur, rep, it->len) == 0) { (*skipped)++; continue; }
        if (memcmp(cur, exp, it->len) != 0) {
            char err[128];
            snprintf(err, sizeof(err), "VMOD_DMA_ERR idx=%u va=0x%08x step=cmp cur=%02x%02x%02x%02x",
                     (unsigned)i, it->addr, cur[0], it->len > 1u ? cur[1] : 0u,
                     it->len > 2u ? cur[2] : 0u, it->len > 3u ? cur[3] : 0u);
            pm_emit_log(api, err);
            return "CP_DMA_MISMATCH";
        }
        if (vmod_patch_cp(it->addr, cur, rep, it->len, 0, NULL, NULL) != PILOT_STATUS_OK)
            return "CP_DMA_WR_FAIL";
        (*applied)++;
    }
    return "APPLY_OK";
}

static int run_al_og(const PilotApi *api, int is_4k, int enable) {
    u32 w_cp = 0, sk_cp = 0, w_mp = 0, sk_mp = 0, w_av = 0, sk_av = 0;
    const char *rc_mp = "SKIP", *rc_av = "SKIP", *rc_lcd = "SKIP";
    const char *rc_sen_ro = "SKIP", *rc_dmm = "SKIP", *rc_sen_ram = "SKIP";
    const char *rc_srec = "SKIP", *rc_cp = "SKIP";
    const char *rc_50ro = "SKIP", *rc_50ram = "SKIP", *rc_50sr = "SKIP";

    int pal = detect_timing_pal(api);
    int use_50p = is_4k && pal;
    const al6k_cp_patch_t *srec_ptr = pal ? AL6K_SREC_PAL_CP_RAM : AL6K_SREC_NTSC_CP_RAM;
    size_t srec_n = pal ? AL6K_SREC_PAL_CP_RAM_COUNT : AL6K_SREC_NTSC_CP_RAM_COUNT;
    const al6k_cp_patch_t *mode_cp = is_4k ? AL6K_4K_CP_RAM : AL6K_57K_CP_RAM;
    size_t mode_cp_n = is_4k ? AL6K_4K_CP_RAM_COUNT : AL6K_57K_CP_RAM_COUNT;
    const al6k_ap_patch_t *mode_mp = is_4k ? AL6K_4K_LIBMPR : AL6K_57K_LIBMPR;
    size_t mode_mp_n = is_4k ? AL6K_4K_LIBMPR_COUNT : AL6K_57K_LIBMPR_COUNT;
    const al6k_ap_patch_t *mode_av = is_4k ? AL6K_4K_AVCAM : AL6K_57K_AVCAM;
    size_t mode_av_n = is_4k ? AL6K_4K_AVCAM_COUNT : AL6K_57K_AVCAM_COUNT;

    if (enable) {
        /* Cold AP + AV-CAM + CP RO tables first; live DMM/Sensor/idx3 RAM last right before 0xCA.
         * Gate every layer on the previous layer succeeding to avoid half-patched hybrids. */
        rc_mp = apply_al_libmpr_items(mode_mp, mode_mp_n, 1, &w_mp, &sk_mp);
        if (strcmp(rc_mp, "APPLY_OK") == 0)
            rc_av = apply_al_avcam_items(mode_av, mode_av_n, 1, &w_av, &sk_av);
        if (strcmp(rc_av, "APPLY_OK") == 0)
            rc_lcd = apply_al_cp_ro_items(api, AL6K_LCD_CP_RO, AL6K_LCD_CP_RO_COUNT, 1, &w_cp, &sk_cp);
        if (strcmp(rc_lcd, "APPLY_OK") == 0)
            rc_sen_ro = apply_al_cp_ro_items(api, AL6K_SENSOR_CP_RO, AL6K_SENSOR_CP_RO_COUNT, 1, &w_cp, &sk_cp);
        if (strcmp(rc_sen_ro, "APPLY_OK") == 0)
            rc_50ro = use_50p
                ? apply_al_cp_ro_items(api, AL6K_50P_SENSOR_CP_RO, AL6K_50P_SENSOR_CP_RO_COUNT, 1, &w_cp, &sk_cp)
                : "APPLY_OK";
        if (strcmp(rc_50ro, "APPLY_OK") == 0)
            rc_dmm = apply_al_cp_ram_items(api, AL6K_DMM_CP_RAM, AL6K_DMM_CP_RAM_COUNT, 1, &w_cp, &sk_cp);
        if (strcmp(rc_dmm, "APPLY_OK") == 0)
            rc_sen_ram = apply_al_cp_ram_items(api, AL6K_SENSOR_CP_RAM, AL6K_SENSOR_CP_RAM_COUNT, 1, &w_cp, &sk_cp);
        if (strcmp(rc_sen_ram, "APPLY_OK") == 0)
            rc_srec = apply_al_cp_ram_items(api, srec_ptr, srec_n, 1, &w_cp, &sk_cp);
        if (strcmp(rc_srec, "APPLY_OK") == 0)
            rc_50ram = use_50p
                ? apply_al_cp_ram_items(api, AL6K_50P_SENSOR_CP_RAM, AL6K_50P_SENSOR_CP_RAM_COUNT, 1, &w_cp, &sk_cp)
                : "APPLY_OK";
        if (strcmp(rc_50ram, "APPLY_OK") == 0)
            rc_50sr = use_50p
                ? apply_al_cp_ram_items(api, AL6K_50P_SREC_PAL_CP_RAM, AL6K_50P_SREC_PAL_CP_RAM_COUNT, 1, &w_cp, &sk_cp)
                : "APPLY_OK";
        if (strcmp(rc_50sr, "APPLY_OK") == 0)
            rc_cp = apply_al_cp_ram_items(api, mode_cp, mode_cp_n, 1, &w_cp, &sk_cp);
    } else {
        rc_cp = apply_al_cp_ram_items(api, mode_cp, mode_cp_n, 0, &w_cp, &sk_cp);
        if (strcmp(rc_cp, "APPLY_OK") == 0)
            rc_50sr = use_50p
                ? apply_al_cp_ram_items(api, AL6K_50P_SREC_PAL_CP_RAM, AL6K_50P_SREC_PAL_CP_RAM_COUNT, 0, &w_cp, &sk_cp)
                : "APPLY_OK";
        if (strcmp(rc_50sr, "APPLY_OK") == 0)
            rc_50ram = use_50p
                ? apply_al_cp_ram_items(api, AL6K_50P_SENSOR_CP_RAM, AL6K_50P_SENSOR_CP_RAM_COUNT, 0, &w_cp, &sk_cp)
                : "APPLY_OK";
        if (strcmp(rc_50ram, "APPLY_OK") == 0)
            rc_srec = apply_al_cp_ram_items(api, srec_ptr, srec_n, 0, &w_cp, &sk_cp);
        if (strcmp(rc_srec, "APPLY_OK") == 0)
            rc_sen_ram = apply_al_cp_ram_items(api, AL6K_SENSOR_CP_RAM, AL6K_SENSOR_CP_RAM_COUNT, 0, &w_cp, &sk_cp);
        if (strcmp(rc_sen_ram, "APPLY_OK") == 0)
            rc_dmm = apply_al_cp_ram_items(api, AL6K_DMM_CP_RAM, AL6K_DMM_CP_RAM_COUNT, 0, &w_cp, &sk_cp);
        if (strcmp(rc_dmm, "APPLY_OK") == 0)
            rc_50ro = use_50p
                ? apply_al_cp_ro_items(api, AL6K_50P_SENSOR_CP_RO, AL6K_50P_SENSOR_CP_RO_COUNT, 0, &w_cp, &sk_cp)
                : "APPLY_OK";
        if (strcmp(rc_50ro, "APPLY_OK") == 0)
            rc_sen_ro = apply_al_cp_ro_items(api, AL6K_SENSOR_CP_RO, AL6K_SENSOR_CP_RO_COUNT, 0, &w_cp, &sk_cp);
        if (strcmp(rc_sen_ro, "APPLY_OK") == 0)
            rc_lcd = apply_al_cp_ro_items(api, AL6K_LCD_CP_RO, AL6K_LCD_CP_RO_COUNT, 0, &w_cp, &sk_cp);
        if (strcmp(rc_lcd, "APPLY_OK") == 0)
            rc_mp = apply_al_libmpr_items(mode_mp, mode_mp_n, 0, &w_mp, &sk_mp);
        if (strcmp(rc_mp, "APPLY_OK") == 0)
            rc_av = apply_al_avcam_items(mode_av, mode_av_n, 0, &w_av, &sk_av);
    }

    char line[288];
    snprintf(line, sizeof(line),
             "%s en=%d pal=%d dmm=%s sro=%s sram=%s srec=%s s50=%s/%s/%s cp=%s lcd=%s mpr=%s av=%s w=%u/%u/%u sk=%u/%u/%u",
             is_4k ? "VMOD_OG4K" : "VMOD_OG57K", enable, pal,
             rc_dmm, rc_sen_ro, rc_sen_ram, rc_srec, rc_50ro, rc_50ram, rc_50sr,
             rc_cp, rc_lcd, rc_mp, rc_av,
             w_cp, w_mp, w_av, sk_cp, sk_mp, sk_av);
    pm_emit_log(api, line);

    return (strcmp(rc_dmm, "APPLY_OK") == 0) &&
           (strcmp(rc_sen_ro, "APPLY_OK") == 0) &&
           (strcmp(rc_sen_ram, "APPLY_OK") == 0) &&
           (strcmp(rc_srec, "APPLY_OK") == 0) &&
           (strcmp(rc_50ro, "APPLY_OK") == 0) &&
           (strcmp(rc_50ram, "APPLY_OK") == 0) &&
           (strcmp(rc_50sr, "APPLY_OK") == 0) &&
           (strcmp(rc_cp, "APPLY_OK") == 0) &&
           (strcmp(rc_lcd, "APPLY_OK") == 0) &&
           (strcmp(rc_mp, "APPLY_OK") == 0) &&
           (strcmp(rc_av, "APPLY_OK") == 0);
}

/* Direct swap between 4K OG and 5.76K OG without tearing down shared L13/L5/S16
 * (avoids 640+ UIPC calls and keeps DMM 0x57f untouched). On PAL, also toggles
 * Q5 (50p sensor mode 0x830) since 4K OG supports 50p while 5.76K OG does not. */
static int swap_al_og(const PilotApi *api, int from_is_4k, int to_is_4k) {
    u32 w_cp = 0, sk_cp = 0, w_mp = 0, sk_mp = 0, w_av = 0, sk_av = 0;
    int pal = detect_timing_pal(api);
    const al6k_cp_patch_t *old_cp   = from_is_4k ? AL6K_4K_CP_RAM : AL6K_57K_CP_RAM;
    size_t                 old_cp_n = from_is_4k ? AL6K_4K_CP_RAM_COUNT : AL6K_57K_CP_RAM_COUNT;
    const al6k_ap_patch_t *old_mp   = from_is_4k ? AL6K_4K_LIBMPR : AL6K_57K_LIBMPR;
    size_t                 old_mp_n = from_is_4k ? AL6K_4K_LIBMPR_COUNT : AL6K_57K_LIBMPR_COUNT;
    const al6k_ap_patch_t *old_av   = from_is_4k ? AL6K_4K_AVCAM : AL6K_57K_AVCAM;
    size_t                 old_av_n = from_is_4k ? AL6K_4K_AVCAM_COUNT : AL6K_57K_AVCAM_COUNT;

    const al6k_cp_patch_t *new_cp   = to_is_4k ? AL6K_4K_CP_RAM : AL6K_57K_CP_RAM;
    size_t                 new_cp_n = to_is_4k ? AL6K_4K_CP_RAM_COUNT : AL6K_57K_CP_RAM_COUNT;
    const al6k_ap_patch_t *new_mp   = to_is_4k ? AL6K_4K_LIBMPR : AL6K_57K_LIBMPR;
    size_t                 new_mp_n = to_is_4k ? AL6K_4K_LIBMPR_COUNT : AL6K_57K_LIBMPR_COUNT;
    const al6k_ap_patch_t *new_av   = to_is_4k ? AL6K_4K_AVCAM : AL6K_57K_AVCAM;
    size_t                 new_av_n = to_is_4k ? AL6K_4K_AVCAM_COUNT : AL6K_57K_AVCAM_COUNT;

    const char *rc_ocp = "SKIP", *rc_omp = "SKIP", *rc_oav = "SKIP";
    const char *rc_ncp = "SKIP", *rc_nmp = "SKIP", *rc_nav = "SKIP";
    const char *rc_50ro = "APPLY_OK", *rc_50ram = "APPLY_OK", *rc_50sr = "APPLY_OK";

    rc_omp = apply_al_libmpr_items(old_mp, old_mp_n, 0, &w_mp, &sk_mp);
    if (strcmp(rc_omp, "APPLY_OK") == 0)
        rc_oav = apply_al_avcam_items(old_av, old_av_n, 0, &w_av, &sk_av);
    if (strcmp(rc_oav, "APPLY_OK") == 0)
        rc_nmp = apply_al_libmpr_items(new_mp, new_mp_n, 1, &w_mp, &sk_mp);
    if (strcmp(rc_nmp, "APPLY_OK") == 0)
        rc_nav = apply_al_avcam_items(new_av, new_av_n, 1, &w_av, &sk_av);
    if (strcmp(rc_nav, "APPLY_OK") == 0 && pal && from_is_4k && !to_is_4k) {
        rc_50sr = apply_al_cp_ram_items(api, AL6K_50P_SREC_PAL_CP_RAM, AL6K_50P_SREC_PAL_CP_RAM_COUNT, 0, &w_cp, &sk_cp);
        if (strcmp(rc_50sr, "APPLY_OK") == 0)
            rc_50ram = apply_al_cp_ram_items(api, AL6K_50P_SENSOR_CP_RAM, AL6K_50P_SENSOR_CP_RAM_COUNT, 0, &w_cp, &sk_cp);
        if (strcmp(rc_50ram, "APPLY_OK") == 0)
            rc_50ro = apply_al_cp_ro_items(api, AL6K_50P_SENSOR_CP_RO, AL6K_50P_SENSOR_CP_RO_COUNT, 0, &w_cp, &sk_cp);
    } else if (strcmp(rc_nav, "APPLY_OK") == 0 && pal && !from_is_4k && to_is_4k) {
        rc_50ro = apply_al_cp_ro_items(api, AL6K_50P_SENSOR_CP_RO, AL6K_50P_SENSOR_CP_RO_COUNT, 1, &w_cp, &sk_cp);
        if (strcmp(rc_50ro, "APPLY_OK") == 0)
            rc_50ram = apply_al_cp_ram_items(api, AL6K_50P_SENSOR_CP_RAM, AL6K_50P_SENSOR_CP_RAM_COUNT, 1, &w_cp, &sk_cp);
        if (strcmp(rc_50ram, "APPLY_OK") == 0)
            rc_50sr = apply_al_cp_ram_items(api, AL6K_50P_SREC_PAL_CP_RAM, AL6K_50P_SREC_PAL_CP_RAM_COUNT, 1, &w_cp, &sk_cp);
    }
    if (strcmp(rc_nav, "APPLY_OK") == 0 &&
        strcmp(rc_50ro, "APPLY_OK") == 0 &&
        strcmp(rc_50ram, "APPLY_OK") == 0 &&
        strcmp(rc_50sr, "APPLY_OK") == 0)
        rc_ocp = apply_al_cp_ram_items(api, old_cp, old_cp_n, 0, &w_cp, &sk_cp);
    if (strcmp(rc_ocp, "APPLY_OK") == 0)
        rc_ncp = apply_al_cp_ram_items(api, new_cp, new_cp_n, 1, &w_cp, &sk_cp);

    char line[288];
    snprintf(line, sizeof(line),
             "VMOD_AL_SWAP %s->%s pal=%d ocp=%s omp=%s oav=%s ncp=%s nmp=%s nav=%s s50=%s/%s/%s w=%u/%u/%u sk=%u/%u/%u",
             from_is_4k ? "4K" : "57K", to_is_4k ? "4K" : "57K", pal,
             rc_ocp, rc_omp, rc_oav, rc_ncp, rc_nmp, rc_nav, rc_50ro, rc_50ram, rc_50sr,
             w_cp, w_mp, w_av, sk_cp, sk_mp, sk_av);
    pm_emit_log(api, line);

    return (strcmp(rc_ocp, "APPLY_OK") == 0) &&
           (strcmp(rc_omp, "APPLY_OK") == 0) &&
           (strcmp(rc_oav, "APPLY_OK") == 0) &&
           (strcmp(rc_ncp, "APPLY_OK") == 0) &&
           (strcmp(rc_nmp, "APPLY_OK") == 0) &&
           (strcmp(rc_nav, "APPLY_OK") == 0) &&
           (strcmp(rc_50ro, "APPLY_OK") == 0) &&
           (strcmp(rc_50ram, "APPLY_OK") == 0) &&
           (strcmp(rc_50sr, "APPLY_OK") == 0);
}

/* --- Native movie settings and menu filtering --- */
typedef const volatile u32 *(*movie_setting_get_fn)(void);
typedef void (*movie_setting_set_fn)(u32 value);

static u32 read_movie_setting(u64 appfw, u32 off) {
    movie_setting_get_fn get = (movie_setting_get_fn)(uintptr_t)(appfw + off);
    return *get();
}

static int write_movie_setting(u64 appfw, VmodMovieSetting setting, u32 value) {
    /* Use the menu group's enum writer. The normal Video Modes reload follows. */
    movie_setting_set_fn set = (movie_setting_set_fn)(uintptr_t)(appfw + setting.set_value);
    set(value);
    return read_movie_setting(appfw, setting.get_value) == value;
}

static int apply_movie_menu_filter(const PilotApi *api, u64 appfw, int mode, int pal) {
    const u64 hide = appfw + VMOD_MENU_HIDE_OFF;
    const u32 bit = 1u << (unsigned)mode;
    unsigned written = 0, skipped = 0, failed = 0;
    char line[144];

    for (size_t i = 0; i < sizeof(kMovieMenuItems) / sizeof(kMovieMenuItems[0]); ++i) {
        const VmodMenuItem *item = &kMovieMenuItems[i];
        u64 slot = appfw + item->slot;
        u64 stock = appfw + item->stock;
        u64 wanted = (item->hide_mask & bit) && (!item->pal_only || pal) ? hide : stock;
        u64 current;
        memcpy(&current, (const void *)(uintptr_t)slot, sizeof(current));
        if (current == wanted) {
            ++skipped;
            continue;
        }
        if ((current == stock || current == hide) &&
            vmod_patch_ap(slot, (const u8 *)&wanted, sizeof(wanted), PROT_READ)) {
            ++written;
            continue;
        }
        ++failed;
        snprintf(line, sizeof(line), "VMOD_MENU_SLOT mode=%d slot=0x%x orig=0x%llx",
                 mode, item->slot, (unsigned long long)(current - appfw));
        pm_emit_log(api, line);
    }

    snprintf(line, sizeof(line), "VMOD_FPS_MENU mode=%d pal=%d w=%u sk=%u fail=%u",
             mode, pal, written, skipped, failed);
    pm_emit_log(api, line);
    return failed == 0;
}

static int apply_movie_settings(const PilotApi *api, int mode, int *restore_ok) {
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw) {
        pm_emit_log(api, "VMOD_MOVIE_SETTING error=NO_APPFW");
        return 0;
    }

    u32 region = read_movie_setting(appfw, VMOD_REGION_GETTER_OFF);
    if (region > 1u) {
        char line[80];
        snprintf(line, sizeof(line), "VMOD_MOVIE_SETTING error=REGION value=%u", region);
        pm_emit_log(api, line);
        return 0;
    }
    int pal = region == 1u;
    if (!apply_movie_menu_filter(api, appfw, mode, pal))
        return 0;
    if (mode == VMODE_STOCK)
        return 1;

    struct MovieSettingChange {
        VmodMovieSetting setting;
        u32 old_value;
        u32 new_value;
    } changes[3];

    u32 old_format = read_movie_setting(appfw, kMovieFileFormat.get_value);
    u32 format = movie_target_format(mode, pal, old_format);
    VmodMovieSetting fps = kMovieFrameRates[format - VMOD_FMT_HS_4K];
    u32 old_rate = read_movie_setting(appfw, fps.get_value);
    u32 rate = movie_target_rate(mode, pal, format, old_format == format ? old_rate : UINT32_MAX);

    /* Stage the destination recording banks before selecting the file format. */
    unsigned count = 0;
    if (mode == VMODE_6K) {
        VmodMovieSetting quality = pal ? kHs4kQuality50p : kHs4kQuality24p;
        u32 old_quality = read_movie_setting(appfw, quality.get_value);
        changes[count++] = (struct MovieSettingChange){
            quality, old_quality, movie_target_6k_quality(rate,
                old_format == format && old_rate == rate ? old_quality : UINT32_MAX)
        };
    }
    changes[count++] = (struct MovieSettingChange){ fps, old_rate, rate };
    changes[count++] = (struct MovieSettingChange){ kMovieFileFormat, old_format, format };

    char line[148];
    snprintf(line, sizeof(line),
             "VMOD_MOVIE_SETTING mode=%d pal=%d fmt=%u->%u fps_enum=%u->%u quality_enum=%u->%u",
             mode, pal, old_format, format, old_rate, rate,
             mode == VMODE_6K ? changes[0].old_value : 0u,
             mode == VMODE_6K ? changes[0].new_value : 0u);
    pm_emit_log(api, line);

    for (unsigned i = 0; i < count; ++i) {
        const struct MovieSettingChange *change = &changes[i];
        if (change->old_value == change->new_value ||
            write_movie_setting(appfw, change->setting, change->new_value))
            continue;
        snprintf(line, sizeof(line), "VMOD_MOVIE_SETTING error=READBACK setter=0x%x wanted=%u got=%u",
                 change->setting.set_value, change->new_value,
                 read_movie_setting(appfw, change->setting.get_value));
        pm_emit_log(api, line);
        for (unsigned j = i + 1; j > 0; --j) {
            const struct MovieSettingChange *previous = &changes[j - 1];
            if (read_movie_setting(appfw, previous->setting.get_value) != previous->old_value &&
                !write_movie_setting(appfw, previous->setting, previous->old_value)) {
                *restore_ok = 0;
                snprintf(line, sizeof(line), "VMOD_MOVIE_SETTING error=RESTORE setter=0x%x wanted=%u",
                         previous->setting.set_value, previous->old_value);
                pm_emit_log(api, line);
            }
        }
        return 0;
    }
    return 1;
}

/* =========================================================================
 *  Dynamic Native UI File Format Label Overrides
 * ========================================================================= */
static void update_format_labels(int mode) {
    if (mode == VMODE_6K) {
        (void)pilot_ui_set_rid_override(RID_XAVC_HS_4K, "HS 6K 420 (24/50p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_S_4K,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_HD,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_HD, 0);
    } else if (mode == VMODE_OG2K) {
        (void)pilot_ui_set_rid_override(RID_XAVC_HS_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_4K,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_HD,  "S 2K OG (24-60p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_HD, "S-I 2K OG (24-60p)");
    } else if (mode == VMODE_1080OS) {
        (void)pilot_ui_set_rid_override(RID_XAVC_HS_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_4K,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_HD,  "S HD 6KOS (24-60p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_HD, "S-I HD 6KOS (24-60p)");
    } else if (mode == VMODE_OG4K) {
        (void)pilot_ui_set_rid_override(RID_XAVC_HS_4K, "HS 4K OG (24/50p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_S_4K,  "S 4K OG (24/25/50p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_4K, "S-I 4K OG (24/25/50p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_S_HD,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_HD, 0);
    } else if (mode == VMODE_OG57K) {
        (void)pilot_ui_set_rid_override(RID_XAVC_HS_4K, "HS 5.76K OG (24p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_S_4K,  "S 5.76K OG (24p/25p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_4K, "S-I 5.76K OG (24p/25p)");
        (void)pilot_ui_set_rid_override(RID_XAVC_S_HD,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_HD, 0);
    } else {
        (void)pilot_ui_set_rid_override(RID_XAVC_HS_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_4K,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_4K, 0);
        (void)pilot_ui_set_rid_override(RID_XAVC_S_HD,  0);
        (void)pilot_ui_set_rid_override(RID_XAVC_SI_HD, 0);
    }
}

/* =========================================================================
 *  Live View Native Movie Spec Text Hook (view_movie_format::update)
 * ========================================================================= */
#define APPFW_MOVIE_FMT_VTABLE_UPDATE_OFF 0x4A039C8ULL
#define APPFW_MOVIE_FMT_UPDATE_ORIG_OFF   0x19989DCULL
#define APPFW_VIEW_STRING_UPDATE_OFF      0x19A78E8ULL
#define MOVIE_FMT_VISIBLE_OFF             0x1FCu
#define MOVIE_FMT_ROW_OFF                 0x200u
#define MOVIE_FMT_STR_WIDGET_OFF          0x568u
#define MOVIE_FMT_STR_PARAM_OFF           0x738u /* 0x568 + 0x1D0 */
#define LV_STR_PARAM_VISIBLE_OFF          0x2Cu
#define LV_STR_PARAM_RID_OFF              0x30u
#define LV_STR_PARAM_CSTR_OFF             0x38u
#define LV_STR_PARAM_ARGC_OFF             0x328u

typedef void (*movie_format_update_fn)(void *widget);
typedef void (*lv_view_string_update_fn)(void *str_widget);

static movie_format_update_fn g_orig_movie_format_update = 0;
static int g_movie_fmt_hook_armed = 0;
static int g_lv_spec_mode = VMODE_STOCK;
static int g_lv_spec_last_logged_mode = -1;
static u32 g_lv_spec_last_logged_fmt = UINT32_MAX;

static const char *vmod_lv_spec_label(int mode, u32 fmt) {
    if (mode == VMODE_OG2K && (fmt == VMOD_FMT_S_HD || fmt == VMOD_FMT_SI_HD))
        return "2K";
    if (mode == VMODE_1080OS && (fmt == VMOD_FMT_S_HD || fmt == VMOD_FMT_SI_HD))
        return "OS";
    if (mode == VMODE_6K && fmt == VMOD_FMT_HS_4K)
        return "6K";
    if (mode == VMODE_OG4K &&
        (fmt == VMOD_FMT_HS_4K || fmt == VMOD_FMT_S_4K || fmt == VMOD_FMT_SI_4K))
        return "4G";
    if (mode == VMODE_OG57K &&
        (fmt == VMOD_FMT_HS_4K || fmt == VMOD_FMT_S_4K || fmt == VMOD_FMT_SI_4K))
        return "5G";
    return 0;
}

static void vmod_movie_format_update_hook(void *widget) {
    movie_format_update_fn orig = g_orig_movie_format_update;
    if (!orig)
        return;

    int mode = __atomic_load_n(&g_lv_spec_mode, __ATOMIC_ACQUIRE);
    u64 appfw = __atomic_load_n(&g_appfw_base, __ATOMIC_ACQUIRE);
    if (!widget || !appfw || mode == VMODE_STOCK) {
        orig(widget);
        return;
    }

    uint8_t *w = (uint8_t *)widget;
    if (w[MOVIE_FMT_VISIBLE_OFF] == 0u) {
        orig(widget);
        return;
    }

    u32 fmt = read_movie_setting(appfw, kMovieFileFormat.get_value);
    const char *spec = vmod_lv_spec_label(mode, fmt);
    if (!spec) {
        orig(widget);
        return;
    }

    /* Force text mode (row=2) during orig() so view_image is hidden and
     * view_string font/style is prepared, then render spec via setString(cstr). */
    int32_t orig_row = 0;
    memcpy(&orig_row, w + MOVIE_FMT_ROW_OFF, sizeof(orig_row));
    int32_t text_row = 2;
    memcpy(w + MOVIE_FMT_ROW_OFF, &text_row, sizeof(text_row));
    orig(widget);
    memcpy(w + MOVIE_FMT_ROW_OFF, &orig_row, sizeof(orig_row));

    uint8_t *str_widget = w + MOVIE_FMT_STR_WIDGET_OFF;
    uint8_t *param = w + MOVIE_FMT_STR_PARAM_OFF;
    uint8_t p_vis = param[LV_STR_PARAM_VISIBLE_OFF];
    uint32_t p_rid = 0;
    const char *p_cstr = 0;
    uint32_t p_argc = 0;
    memcpy(&p_rid, param + LV_STR_PARAM_RID_OFF, sizeof(p_rid));
    memcpy(&p_cstr, param + LV_STR_PARAM_CSTR_OFF, sizeof(p_cstr));
    memcpy(&p_argc, param + LV_STR_PARAM_ARGC_OFF, sizeof(p_argc));

    param[LV_STR_PARAM_VISIBLE_OFF] = 1u;
    uint32_t no_rid = 0xFFFFFFFFu;
    uint32_t zero_argc = 0u;
    memcpy(param + LV_STR_PARAM_RID_OFF, &no_rid, sizeof(no_rid));
    memcpy(param + LV_STR_PARAM_CSTR_OFF, &spec, sizeof(spec));
    memcpy(param + LV_STR_PARAM_ARGC_OFF, &zero_argc, sizeof(zero_argc));

    lv_view_string_update_fn str_update =
        (lv_view_string_update_fn)(uintptr_t)(appfw + APPFW_VIEW_STRING_UPDATE_OFF);
    str_update(str_widget);

    param[LV_STR_PARAM_VISIBLE_OFF] = p_vis;
    memcpy(param + LV_STR_PARAM_RID_OFF, &p_rid, sizeof(p_rid));
    memcpy(param + LV_STR_PARAM_CSTR_OFF, &p_cstr, sizeof(p_cstr));
    memcpy(param + LV_STR_PARAM_ARGC_OFF, &p_argc, sizeof(p_argc));

    if (g_api && (g_lv_spec_last_logged_mode != mode || g_lv_spec_last_logged_fmt != fmt)) {
        g_lv_spec_last_logged_mode = mode;
        g_lv_spec_last_logged_fmt = fmt;
        char msg[96];
        snprintf(msg, sizeof(msg), "VMOD_LV_SPEC mode=%d fmt=%u row=%d spec=%s",
                 mode, fmt, (int)orig_row, spec);
        pm_emit_log(g_api, msg);
    }
}

static void install_movie_format_hook(const PilotApi *api) {
    if (g_movie_fmt_hook_armed || !api || !api->memory_read || !api->memory_patch)
        return;
    u64 appfw = pm_find_so_base("appFw.so");
    if (!appfw)
        return;

    uintptr_t slot = (uintptr_t)(appfw + APPFW_MOVIE_FMT_VTABLE_UPDATE_OFF);
    uintptr_t expected = (uintptr_t)(appfw + APPFW_MOVIE_FMT_UPDATE_ORIG_OFF);
    uintptr_t cur = 0;
    if (api->memory_read(slot, &cur, sizeof(cur)) != PILOT_STATUS_OK || cur != expected) {
        pm_emit_log(api, "VMOD_LV_SPEC_HOOK skip=SLOT_MISMATCH");
        return;
    }

    __atomic_store_n(&g_appfw_base, appfw, __ATOMIC_RELEASE);
    g_orig_movie_format_update = (movie_format_update_fn)cur;
    uintptr_t hook = (uintptr_t)vmod_movie_format_update_hook;
    if (api->memory_patch(slot, &cur, &hook, sizeof(hook)) == PILOT_STATUS_OK) {
        g_movie_fmt_hook_armed = 1;
        pm_emit_log(api, "VMOD_LV_SPEC_HOOK ok=1 slot=0x4a039c8");
    } else {
        pm_emit_log(api, "VMOD_LV_SPEC_HOOK skip=PATCH_FAILED");
    }
}

static void set_lv_spec_mode(const PilotApi *api, int mode) {
    __atomic_store_n(&g_lv_spec_mode, mode, __ATOMIC_RELEASE);
    if (mode != VMODE_STOCK)
        install_movie_format_hook(api);
}

/* =========================================================================
 *  Mutually-Exclusive State Machine
 *  (Stock <-> 2K OG <-> 6K <-> 1080p 6K OS <-> 4K OG <-> 5.76K OG)
 * ========================================================================= */
static int mode_uses_uipc(int mode) {
    return mode == VMODE_OG2K || mode == VMODE_1080OS ||
           mode == VMODE_OG4K || mode == VMODE_OG57K;
}

/* This SDK exposes the CP memory operations used by the mode writers. */
static int check_mode_uipc(const PilotApi *api, int from_mode, int to_mode) {
    if (!mode_uses_uipc(from_mode) && !mode_uses_uipc(to_mode))
        return 1;

    const PilotCpMemApi *cp = api->cp_mem;
    if (cp && cp->read && cp->write && cp->patch)
        return 1;

    pm_emit_log(api, "VMOD_UIPC_PREFLIGHT result=CP_MEM_UNAVAILABLE");
    show_toast("Video Mode: CP memory unavailable", 4000u);
    return 0;
}

static int apply_video_mode(const PilotApi *api, int mode, int enable) {
    switch (mode) {
    case VMODE_STOCK: return 1;
    case VMODE_OG2K: return run_og2k(api, enable);
    case VMODE_6K: return run_6k(api, enable);
    case VMODE_1080OS: return run_1080os(api, enable);
    case VMODE_OG4K: return run_al_og(api, 1, enable);
    case VMODE_OG57K: return run_al_og(api, 0, enable);
    default: return 0;
    }
}

enum SwitchResult {
    SWITCH_RESTART = -1,
    SWITCH_FAILED = 0,
    SWITCH_OK = 1
};

static void block_mode_switches(const PilotApi *api) {
    pthread_mutex_lock(&g_state_lock);
    __atomic_store_n(&g_switch_blocked, 1, __ATOMIC_RELEASE);
    g_desired_mode = g_applied_mode;
    g_stock_saved_for_restart = save_config_mode(api, VMODE_STOCK);
    pthread_mutex_unlock(&g_state_lock);
    pm_emit_log(api, g_stock_saved_for_restart ? "VMOD_SWITCH_BLOCKED next_boot=Stock"
                                             : "VMOD_SWITCH_BLOCKED stock_save_failed");
    show_toast(g_stock_saved_for_restart ? "Video Mode: restart to restore Stock"
                                        : "Video Mode: disable module and restart", 6000u);
}

/* DMM-backed modes must release the movie buffers before editing their tables. */
static int prepare_al_dmm(const PilotApi *api, u32 original_sysmode, int *in_playback) {
    u32 busy_key = 0;
    int busy = check_al_dmm_busy(api, &busy_key);
    char line[96];
    snprintf(line, sizeof(line), "VMOD_DMM_PRE busy=%d key=0x%x sm=%u",
             busy, busy_key, original_sysmode);
    pm_emit_log(api, line);
    if (original_sysmode != 3u && !busy)
        return 1;
    if (!run_mode_transition(api, 4u))
        return 0;
    *in_playback = original_sysmode != 4u;
    usleep(250000);
    busy = check_al_dmm_busy(api, &busy_key);
    snprintf(line, sizeof(line), "VMOD_DMM_POST_PB busy=%d key=0x%x", busy, busy_key);
    pm_emit_log(api, line);
    return !busy;
}

static enum SwitchResult switch_mode(const PilotApi *api, int from_mode, int to_mode, int is_boot) {
    if (from_mode == to_mode)
        return SWITCH_OK;
    if (to_mode != VMODE_STOCK) {
        u32 entry_sm = 0, entry_em = 0;
        if (is_sq_context(api, &entry_sm, &entry_em)) {
            char rline[96];
            snprintf(rline, sizeof(rline), "VMOD_SWITCH_REFUSED sm=%u em=%u to=%d",
                     entry_sm, entry_em, to_mode);
            pm_emit_log(api, rline);
            show_toast("Video Mode: disabled in S&Q", 4000u);
            return SWITCH_FAILED;
        }
    }
    if (!check_mode_uipc(api, from_mode, to_mode))
        return SWITCH_FAILED;

    struct timespec start, finish;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int from_al = from_mode == VMODE_OG4K || from_mode == VMODE_OG57K;
    int to_al = to_mode == VMODE_OG4K || to_mode == VMODE_OG57K;
    int direct_swap = from_al && to_al;
    u32 original_sysmode = read_appfw_sysmode(api);
    int did_ps = !is_boot && original_sysmode == 3u &&
                 (direct_swap ||
                  (!from_al && !to_al && (from_mode == VMODE_1080OS || to_mode == VMODE_1080OS)));
    int in_playback = 0;
    int left_playback = 0;
    size_t playback_writes = 0;
    int ok = 1;
    int rollback_ok = 1;
    int settings_restore_ok = 1;

    vmod_acquire_switch_lock();
    vmod_patch_begin(api);
    if (from_al != to_al)
        ok = prepare_al_dmm(api, original_sysmode, &in_playback);
    if (did_ps)
        run_appfw_seq(api, APPFW_SEQ_ID_PS_START);

    if (ok && direct_swap) {
        ok = swap_al_og(api, from_mode == VMODE_OG4K, to_mode == VMODE_OG4K);
    } else if (ok) {
        ok = apply_video_mode(api, from_mode, 0);
        if (ok && in_playback && !to_al) {
            playback_writes = vmod_patch_checkpoint();
            ok = run_mode_transition(api, original_sysmode);
            if (ok) {
                in_playback = 0;
                left_playback = 1;
                wait_appfw_settle(api, 150u);
            }
        }
        if (ok)
            ok = apply_video_mode(api, to_mode, 1);
    }
    if (ok)
        ok = apply_movie_settings(api, to_mode, &settings_restore_ok);

    int wrote = vmod_patch_checkpoint() != 0;
    if (!ok) {
        if (left_playback) {
            rollback_ok = vmod_patch_rollback(playback_writes);
            if (playback_writes) {
                in_playback = run_mode_transition(api, 4u);
                rollback_ok = in_playback && vmod_patch_rollback(0) && rollback_ok;
            }
        } else if (!in_playback || read_appfw_sysmode(api) == 4u) {
            rollback_ok = vmod_patch_rollback(0);
        } else {
            rollback_ok = 0;
        }
    }
    vmod_patch_end();
    __atomic_store_n(&g_in_vmod_switch, 0, __ATOMIC_RELEASE);

    if (did_ps)
        run_appfw_seq(api, APPFW_SEQ_ID_PS_END);
    if (ok) {
        update_format_labels(to_mode);
        set_lv_spec_mode(api, to_mode);
        __atomic_store_n(&g_active_og_lcd, (to_mode == VMODE_OG4K || to_mode == VMODE_OG57K) ? 1 : 0,
                         __ATOMIC_RELEASE);
    }
    int movie_ready = 1;
    if (in_playback || (from_al != to_al && original_sysmode == 3u &&
                        read_appfw_sysmode(api) != original_sysmode))
        movie_ready = run_mode_transition(api, original_sysmode);
    int reload_ok = 0;
    if (ok) {
        u32 sm_now = 0, em_now = 0;
        if (is_sq_context(api, &sm_now, &em_now)) {
            char rline[96];
            snprintf(rline, sizeof(rline), "VMOD_RELOAD skip=SQ sm=%u em=%u", sm_now, em_now);
            pm_emit_log(api, rline);
            reload_ok = 1;
        } else {
            reload_ok = movie_ready && reload_movie_pipeline(api, to_mode, is_boot);
        }
    } else if (rollback_ok && settings_restore_ok && movie_ready && wrote) {
        rollback_ok = reload_movie_pipeline(api, from_mode, is_boot);
    }

    clock_gettime(CLOCK_MONOTONIC, &finish);
    long ms = (finish.tv_sec - start.tv_sec) * 1000L + (finish.tv_nsec - start.tv_nsec) / 1000000L;
    char line[192];
    snprintf(line, sizeof(line), "VMOD_SWITCH %s -> %s ok=%d reload=%d rollback=%d ms=%ld",
             kModeNames[from_mode], kModeNames[to_mode], ok, reload_ok, rollback_ok, ms);
    pm_emit_log(api, line);

    if (!rollback_ok || !settings_restore_ok || !movie_ready || (ok && !reload_ok)) {
        block_mode_switches(api);
        return SWITCH_RESTART;
    }
    char toast[96];
    if (ok)
        snprintf(toast, sizeof(toast), "Video Mode: %s", kModeNames[to_mode]);
    else
        snprintf(toast, sizeof(toast), "Video Mode err (%s)", kModeNames[to_mode]);
    show_toast(toast, 4000u);
    return ok ? SWITCH_OK : SWITCH_FAILED;
}

/* --- Declarative Pilot Menu Option --- */
static void on_vmode_changed(PilotUiOption *opt, void *user) {
    (void)user;
    if (!opt) return;
    int next = opt->value;
    if (next < 0 || next >= VMODE_COUNT) next = VMODE_STOCK;

    if (next != VMODE_STOCK && g_api) {
        u32 sm = 0, em = 0;
        if (is_sq_context(g_api, &sm, &em)) {
            char rline[96];
            snprintf(rline, sizeof(rline), "VMOD_MENU_REFUSED sm=%u em=%u to=%d", sm, em, next);
            pm_emit_log(g_api, rline);
            show_toast("Video Mode: disabled in S&Q", 4000u);
            pthread_mutex_lock(&g_state_lock);
            opt->value = VMODE_STOCK;
            g_desired_mode = VMODE_STOCK;
            pthread_mutex_unlock(&g_state_lock);
            return;
        }
    }

    int need_switch;
    pthread_mutex_lock(&g_state_lock);
    if (__atomic_load_n(&g_switch_blocked, __ATOMIC_ACQUIRE)) {
        opt->value = g_applied_mode;
        int stock_saved = g_stock_saved_for_restart;
        pthread_mutex_unlock(&g_state_lock);
        show_toast(stock_saved ? "Video Mode: restart to restore Stock"
                               : "Video Mode: disable module and restart", 6000u);
        return;
    }
    need_switch = g_cp_ready && next != g_applied_mode;
    pthread_mutex_unlock(&g_state_lock);

    char line[112];
    snprintf(line, sizeof(line), "VMOD_MENU_SET desired=%d(%s)", next, kModeNames[next]);
    pm_emit_log(g_api, line);

    if (need_switch) {
        char busy[128];
        snprintf(busy, sizeof(busy), "Switching to %s...\nPlease wait", kModeNames[next]);
        (void)pilot_ui_show_busy(busy);
    }

    pthread_mutex_lock(&g_state_lock);
    int blocked = __atomic_load_n(&g_switch_blocked, __ATOMIC_ACQUIRE);
    if (blocked) {
        opt->value = g_applied_mode;
    } else {
        g_desired_mode = next;
        pthread_cond_signal(&g_state_cond);
    }
    pthread_mutex_unlock(&g_state_lock);
    if (blocked && need_switch)
        (void)pilot_ui_hide_busy();
}

static PilotUiOption g_vmode_options[] = {
    {
        .label = "Video Mode",
        .kind = PILOT_UI_OPT_ENUM,
        .value = VMODE_STOCK,
        .choices = kModeNames,
        .choice_count = VMODE_COUNT,
        .on_change = on_vmode_changed,
    },
};

static void vmod_sync_menu_stock(void) {
    pthread_mutex_lock(&g_state_lock);
    g_desired_mode = VMODE_STOCK;
    g_vmode_options[0].value = VMODE_STOCK;
    pthread_cond_signal(&g_state_cond);
    pthread_mutex_unlock(&g_state_lock);
}

/* Check whether CP RAM was wiped back to stock (e.g., after soft power-off/on
 * STR wake or Auto Power Off standby wake where AP stays alive while CP reboots).
 * Returns 1 ONLY when CP DMA read succeeds AND bytes explicitly match stock. */
static int check_cp_reset_to_stock(const PilotApi *api, int mode) {
    if (!api || !api->cp_mem || !api->cp_mem->read || mode == VMODE_STOCK)
        return 0;

    if (mode == VMODE_OG2K) {
        u8 b_dma[4] = {0}, b_uipc[4] = {0};
        const struct cp_2k_patch *p_dma  = &CP_2K_DMA[1];  /* DRVREC_idx10_0x054 (2B) */
        const struct cp_2k_patch *p_uipc = &CP_2K_UIPC[0]; /* DIST_ASP_0x4C9684  (1B) */
        if (api->cp_mem->read(p_dma->va, b_dma, p_dma->len) == PILOT_STATUS_OK &&
            memcmp(b_dma, p_dma->stock, p_dma->len) == 0)
            return 1;
        if (api->cp_mem->read(p_uipc->va, b_uipc, p_uipc->len) == PILOT_STATUS_OK &&
            memcmp(b_uipc, p_uipc->stock, p_uipc->len) == 0)
            return 1;
        return 0;
    }

    if (mode == VMODE_1080OS) {
        u8 b_uipc[4] = {0};
        const struct cp_2k_patch *p_uipc = &CP_1080OS_UIPC[0];
        if (api->cp_mem->read(p_uipc->va, b_uipc, p_uipc->len) == PILOT_STATUS_OK &&
            memcmp(b_uipc, p_uipc->stock, p_uipc->len) == 0)
            return 1;
        return 0;
    }

    if (mode == VMODE_6K) {
        static const u8 idx3_4k[4] = {0x00, 0x0F, 0x70, 0x08};
        u8 cur[4] = {0};
        if (api->cp_mem->read(CP_IDX3_VA, cur, 4u) == PILOT_STATUS_OK &&
            memcmp(cur, idx3_4k, 4u) == 0)
            return 1;
        return 0;
    }

    if (mode == VMODE_OG4K || mode == VMODE_OG57K) {
        static const u8 idx3_4k[4] = {0x00, 0x0F, 0x70, 0x08};
        u8 cur[4] = {0};
        if (api->cp_mem->read(0x0199ECC4ULL, cur, 4u) == PILOT_STATUS_OK &&
            memcmp(cur, idx3_4k, 4u) == 0)
            return 1;
        return 0;
    }

    return 0;
}

static void reapply_mode_after_wake(const PilotApi *api, int cur) {
    char line[128];
    u32 cur_sm = 0, cur_em = 0;
    int in_sq = is_sq_context(api, &cur_sm, &cur_em);
    if (cur_sm != 3u || in_sq || __atomic_load_n(&g_hook_unpatching, __ATOMIC_ACQUIRE)) {
        snprintf(line, sizeof(line), "VMOD_WAKE_REAPPLY skip sm=%u em=%u", cur_sm, cur_em);
        pm_emit_log(api, line);
        return;
    }
    PilotStatus ready = pm_cp_wait_nonzero_u16(api, CP_IDX3_VA, 16u, 50u, 50u);
    if (ready != PILOT_STATUS_OK || !check_mode_uipc(api, cur, cur)) {
        snprintf(line, sizeof(line), "VMOD_WAKE_REAPPLY mode=%s preflight_fail ready=%d",
                 kModeNames[cur], (int)ready);
        pm_emit_log(api, line);
        block_mode_switches(api);
        return;
    }

    wait_appfw_settle(api, 0u);
    vmod_acquire_switch_lock();
    vmod_patch_begin(api);
    u32 original_sysmode = read_appfw_sysmode(api);
    int in_playback = 0;
    int uses_al = cur == VMODE_OG4K || cur == VMODE_OG57K;
    int ok = (!uses_al || prepare_al_dmm(api, original_sysmode, &in_playback)) &&
             apply_video_mode(api, cur, 1);
    int settings_restore_ok = 1;
    if (ok)
        ok = apply_movie_settings(api, cur, &settings_restore_ok);
    if (!ok)
        (void)vmod_patch_rollback(0);
    vmod_patch_end();
    __atomic_store_n(&g_in_vmod_switch, 0, __ATOMIC_RELEASE);
    int restore_mode = in_playback ||
                       (uses_al && original_sysmode == 3u && read_appfw_sysmode(api) != original_sysmode);
    if (ok) {
        update_format_labels(cur);
        set_lv_spec_mode(api, cur);
        __atomic_store_n(&g_active_og_lcd, uses_al ? 1 : 0, __ATOMIC_RELEASE);
    }
    int movie_ready = !restore_mode || run_mode_transition(api, original_sysmode);
    int reload_ok = 0;
    if (ok && movie_ready)
        reload_ok = reload_movie_pipeline(api, cur, 1);
    int cp_still_stock = reload_ok && check_cp_reset_to_stock(api, cur);
    snprintf(line, sizeof(line), "VMOD_WAKE_REAPPLY mode=%s ok=%d reload=%d cp_still_stock=%d",
             kModeNames[cur], ok, reload_ok, cp_still_stock);
    pm_emit_log(api, line);
    /* The wake baseline can already contain stale AP and AV-CAM state. */
    if (!ok || !settings_restore_ok || !reload_ok || cp_still_stock)
        block_mode_switches(api);
    __atomic_store_n(&g_in_vmod_switch, 0, __ATOMIC_RELEASE);
}

/* A saved OpenGate mode needs the movie buffers released and reallocated.
 * Let native playback finish before starting our own transition for that work. */
static int wait_open_gate_boot_mode(const PilotApi *api, int mode) {
    int deferred = 0;
    while (mode == VMODE_OG4K || mode == VMODE_OG57K) {
        u64 appfw = pm_find_so_base("appFw.so");
        if (appfw) {
            typedef void *(*get_seq_mgr_fn)(void);
            get_seq_mgr_fn get_mgr = (get_seq_mgr_fn)(uintptr_t)(appfw + APPFW_GET_SEQ_MGR_OFF);
            find_pending_seq_fn find_pending = (find_pending_seq_fn)(uintptr_t)(appfw + APPFW_SEQ_FIND_PENDING_OFF);
            void *mgr = get_mgr();
            if (mgr && !find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS) &&
                !find_pending(mgr, APPFW_SEQ_ID_MOVIE_FMT) &&
                read_appfw_sysmode(api) == 3u &&
                !find_pending(mgr, APPFW_SEQ_ID_MODE_TRANS))
                break;
        }
        if (!deferred) {
            pm_emit_log(api, "VMOD_INIT_OG wait=REC_MOVIE_IDLE");
            deferred = 1;
        }
        usleep(50000);
        pthread_mutex_lock(&g_state_lock);
        mode = g_desired_mode;
        pthread_mutex_unlock(&g_state_lock);
    }
    if (deferred)
        pm_emit_log(api, "VMOD_INIT_OG wait=COMPLETE");
    return mode;
}

/* --- Single Background Worker --- */
static void *vmode_worker(void *unused) {
    (void)unused;
    const PilotApi *api = g_api;
    char line[128];

    pm_emit_log(api, "VMOD_START unified=1 modes=Stock|2K_OG|6K_HS|1080p_6K_OS|4K_OG|5.76K_OG");

    /* Wait until CP output table (idx3/idx5) is initialized & /dev/pcidma ready */
    PilotStatus prc = pm_cp_wait_nonzero_u16(api, CP_IDX3_VA, 16u, 150u, 100u);
    if (prc != PILOT_STATUS_OK) {
        snprintf(line, sizeof(line), "VMOD_CP_NOT_READY rc=%d", (int)prc);
        pm_emit_log(api, line);
        block_mode_switches(api);
        return 0;
    }

    pthread_mutex_lock(&g_state_lock);
    g_cp_ready = 1;
    int init_mode = g_desired_mode;
    pthread_mutex_unlock(&g_state_lock);

    apply_always_on_og_playback(api);
    install_sysmode_hook(api);
    install_sysmode_commit_hooks(api);

    if (init_mode != VMODE_STOCK) {
        u32 boot_sm = 0, boot_em = 0;
        if (is_sq_context(api, &boot_sm, &boot_em)) {
            snprintf(line, sizeof(line), "VMOD_BOOT_FOREIGN sm=%u em=%u -> Stock", boot_sm, boot_em);
            pm_emit_log(api, line);
            init_mode = VMODE_STOCK;
            update_format_labels(VMODE_STOCK);
            set_lv_spec_mode(api, VMODE_STOCK);
            vmod_sync_menu_stock();
            (void)save_config_mode(api, VMODE_STOCK);
        }
    }

    if (init_mode != VMODE_STOCK)
        wait_appfw_settle(api, (init_mode == VMODE_OG4K || init_mode == VMODE_OG57K) ? 1500u : 0u);
    init_mode = wait_open_gate_boot_mode(api, init_mode);
    install_vdf_call_hook(api);

    if (init_mode != VMODE_STOCK) {
        enum SwitchResult result = switch_mode(api, VMODE_STOCK, init_mode, 1);
        if (result == SWITCH_FAILED && !is_sq_context(api, NULL, NULL)) {
            snprintf(line, sizeof(line), "VMOD_BOOT_RETRY init=%d", init_mode);
            pm_emit_log(api, line);
            sleep(2);
            result = switch_mode(api, VMODE_STOCK, init_mode, 1);
        }
        pthread_mutex_lock(&g_state_lock);
        if (result == SWITCH_OK)
            g_applied_mode = init_mode;
        if (g_desired_mode == init_mode || result == SWITCH_RESTART || result != SWITCH_OK) {
            g_desired_mode = g_applied_mode;
            g_vmode_options[0].value = g_applied_mode;
        }
        if (result != SWITCH_RESTART)
            save_config_mode(api, g_applied_mode);
        __atomic_store_n(&g_active_og_lcd,
                         (g_applied_mode == VMODE_OG4K || g_applied_mode == VMODE_OG57K) ? 1 : 0,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&g_in_vmod_switch, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_state_lock);
    } else {
        pm_emit_log(api, "VMOD_INIT_STOCK config mode=0");
    }

    while (!__atomic_load_n(&g_switch_blocked, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_state_lock);
        int do_wake_reapply = 0;
        int do_lcd_reinit = 0;
        while (g_desired_mode == g_applied_mode && !g_need_lcd_reinit &&
               __atomic_load_n(&g_yuv_layout_events, __ATOMIC_ACQUIRE) == g_yuv_layout_handled) {
            if (g_applied_mode == VMODE_STOCK) {
                pthread_cond_wait(&g_state_cond, &g_state_lock);
            } else {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 250000000L; /* 250ms wake watchdog */
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                (void)pthread_cond_timedwait(&g_state_cond, &g_state_lock, &ts);
                if (g_desired_mode == g_applied_mode && !g_need_lcd_reinit &&
                    __atomic_load_n(&g_yuv_layout_events, __ATOMIC_ACQUIRE) == g_yuv_layout_handled) {
                    int active = g_applied_mode;
                    pthread_mutex_unlock(&g_state_lock);
                    u32 sm = 0, em = 0;
                    if (is_sq_context(api, &sm, &em)) {
                        snprintf(line, sizeof(line), "VMOD_FOREIGN_REVERT sm=%u em=%u active=%d", sm, em, active);
                        pm_emit_log(api, line);
                        show_toast("Video Mode: reverted to Stock (S&Q)", 4000u);
                        pthread_mutex_lock(&g_state_lock);
                        g_desired_mode = VMODE_STOCK;
                        g_vmode_options[0].value = VMODE_STOCK;
                        break;
                    }
                    if (sm == 3u &&
                        !__atomic_load_n(&g_hook_unpatching, __ATOMIC_ACQUIRE) &&
                        check_cp_reset_to_stock(api, active)) {
                        usleep(50000);
                        if (!is_sq_context(api, &sm, NULL) && sm == 3u &&
                            !__atomic_load_n(&g_hook_unpatching, __ATOMIC_ACQUIRE) &&
                            __atomic_load_n(&g_applied_mode, __ATOMIC_ACQUIRE) == active &&
                            check_cp_reset_to_stock(api, active)) {
                            do_wake_reapply = 1;
                            pthread_mutex_lock(&g_state_lock);
                            break;
                        }
                    }
                    pthread_mutex_lock(&g_state_lock);
                }
            }
        }
        int cur    = g_applied_mode;
        int target = g_desired_mode;
        if (g_need_lcd_reinit ||
            __atomic_load_n(&g_yuv_layout_events, __ATOMIC_ACQUIRE) != g_yuv_layout_handled) {
            do_lcd_reinit = 1;
            g_need_lcd_reinit = 0;
        }
        pthread_mutex_unlock(&g_state_lock);

        if (do_wake_reapply && target == cur && cur != VMODE_STOCK) {
            reapply_mode_after_wake(api, cur);
            continue;
        }

        if (do_lcd_reinit && target == cur) {
            if (cur == VMODE_OG4K || cur == VMODE_OG57K) {
                handle_movie_reentry_lcd_reinit(api);
            } else {
                pthread_mutex_lock(&g_state_lock);
                g_yuv_layout_handled = __atomic_load_n(&g_yuv_layout_events, __ATOMIC_ACQUIRE);
                g_need_lcd_reinit = 0;
                pthread_mutex_unlock(&g_state_lock);
            }
            continue;
        }

        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        enum SwitchResult result = switch_mode(api, cur, target, 0);
        pthread_mutex_lock(&g_state_lock);
        if (result == SWITCH_OK)
            g_applied_mode = target;
        if (g_desired_mode == target || result == SWITCH_RESTART) {
            g_desired_mode = g_applied_mode;
            g_vmode_options[0].value = g_applied_mode;
        }
        if (result == SWITCH_OK)
            save_config_mode(api, g_applied_mode);
        __atomic_store_n(&g_active_og_lcd,
                         (g_applied_mode == VMODE_OG4K || g_applied_mode == VMODE_OG57K) ? 1 : 0,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&g_in_vmod_switch, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_state_lock);

        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
        if (ms < 280L)
            usleep((useconds_t)((280L - ms) * 1000L));
        (void)pilot_ui_hide_busy();
    }
    return 0;
}

__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api) {
    if (!api || api->abi_version < PILOT_ABI_VERSION || api->struct_size < sizeof(PilotApi))
        return PILOT_STATUS_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_init_lock);
    if (g_started) {
        pthread_mutex_unlock(&g_init_lock);
        return PILOT_STATUS_OK;
    }
    g_api = api;
    g_started = 1;

    int saved = load_config_mode(api);
    g_desired_mode = saved;
    g_vmode_options[0].value = saved;
    update_format_labels(VMODE_STOCK);
    set_lv_spec_mode(api, VMODE_STOCK);

    PilotStatus ust = pilot_ui_register_options(
        MODULE_SO_NAME,
        g_vmode_options,
        sizeof(g_vmode_options) / sizeof(g_vmode_options[0]));
    if (ust != PILOT_STATUS_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "VMOD_MENU_REG_FAIL status=%d", (int)ust);
        pm_emit_log(api, msg);
    } else {
        char msg[96];
        snprintf(msg, sizeof(msg), "VMOD_MENU_READY mode=%d(%s)", saved, kModeNames[saved]);
        pm_emit_log(api, msg);
    }
    pthread_mutex_unlock(&g_init_lock);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, vmode_worker, 0);
    pthread_attr_destroy(&attr);
    if (rc != 0) return PILOT_STATUS_SYSTEM;
    return PILOT_STATUS_OK;
}
