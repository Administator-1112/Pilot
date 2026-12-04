/* A6700 Still-Mode PPLUT1-4 Unlock Pilot Module (RAM-only, ILCE-6700 FW 2.00)
 *
 * v12t:
 *   - Still 26MP JPG 3D LUT: 4-ch Tanzaku VFX MLUT + MLUT_SetHV crop fix + EIGain.
 *   - Still LiveView 3D LUT: RC writes into the current frame's scratch area,
 *     then VFX applies the LUT to that frame. VFX completion signals frame ready.
 *   - Resident LV pool selector hook at 0x00B03340 (pool 0x296 only when dfs==2)
 *     and boot-time Still CP cc/gamma patches.
 *   - Monotonic millisecond timestamp (ms=) on PPLUT_DIAG_LV.
 */

#define _GNU_SOURCE
#include "pilot_mod_util.h"
#include "pilot_compat.h"
#include "pilot_ui.h"
#include "cp_still_image.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MODULE_SO_NAME "pilot_pplut_still.so"

/* grp=0x0532 (PRM_setting_picture_profile) value nodes for PPLUT1..4 */
static const uint64_t kPplutNodes[4] = {
    0x4B800B8ULL, /* v=12 PPLUT1 */
    0x4B80158ULL, /* v=13 PPLUT2 */
    0x4B801F8ULL, /* v=14 PPLUT3 */
    0x4B80298ULL, /* v=15 PPLUT4 */
};
static const uint64_t kFlagOffs[3] = { 0x18ULL, 0x28ULL, 0x2EULL };

struct u32_patch {
    uint64_t off;
    uint32_t stock;
    uint32_t patch;
};

struct cp_patch_item {
    uint64_t va;
    uint8_t  len;
    uint8_t  stock[4];
    uint8_t  patch[4];
};

/* fn80 ldrb sites in .text for PPLUT1..4 -> inherit PP11 (#20 = 0x39405014) */
static const struct u32_patch kFn80Patches[4] = {
    { 0x2321578ULL, 0x39405414u, 0x39405014u }, /* PPLUT1: [x0,#21] -> [x0,#20] */
    { 0x2321540ULL, 0x39405814u, 0x39405014u }, /* PPLUT2: [x0,#22] -> [x0,#20] */
    { 0x2321508ULL, 0x39405C14u, 0x39405014u }, /* PPLUT3: [x0,#23] -> [x0,#20] */
    { 0x23214D0ULL, 0x39406014u, 0x39405014u }, /* PPLUT4: [x0,#24] -> [x0,#20] */
};

/* Haita rule[8] (PRM_exposure_mode -> PRM_setting_picture_profile 0x2EC) */
static const struct u32_patch kHaitaRulePatches[4] = {
    { 0x450ADB0ULL, 5u, 0u }, /* STILL_P action list @ 0x450ADA8 + 8 (cnt=5 -> 0) */
    { 0x450AD90ULL, 4u, 0u }, /* STILL_A action list @ 0x450AD88 + 8 (cnt=4 -> 0) */
    { 0x450ADC0ULL, 4u, 0u }, /* STILL_S action list @ 0x450ADB8 + 8 (cnt=4 -> 0) */
    { 0x450ADA0ULL, 4u, 0u }, /* STILL_M action list @ 0x450AD98 + 8 (cnt=4 -> 0) */
};

/* lut_common::is_lut_effective (0x3216168..0x3216174, 16-byte atomic block) */
#define APPFW_IS_LUT_EFF_OFF 0x3216168ULL
static const uint32_t kIsLutEffStock[4] = {
    0x71000C1Fu, /* cmp  w0, #0x3      */
    0x540000C0u, /* b.eq 0x3216184     */
    0x54000203u, /* b.cc 0x32161b0     */
    0x7100141Fu, /* cmp  w0, #0x5      */
};
static const uint32_t kIsLutEffPatch[4] = {
    0x51000800u, /* sub  w0, w0, #0x2  */
    0x7100041Fu, /* cmp  w0, #0x1      */
    0x540000A9u, /* b.ls 0x3216184     */
    0x71000C1Fu, /* cmp  w0, #0x3      */
};

/* AP->CP IPC message builders (order matters for live toggle safety) */
static const struct u32_patch kIpcPatches[3] = {
    { 0x34E94ACULL, 0x510030A5u, 0x17FFFFDAu }, /* set_base_picture_setting_i: b 0x34E9414 */
    { 0x34E9404ULL, 0x52800060u, 0x14000024u }, /* set_base_picture_setting_i: b 0x34E9494 */
    { 0x34E9390ULL, 0x1A9F3021u, 0x54FFFEC2u }, /* set_disp_lut_i: b.cs 0x34E9368          */
};

/* Display LUT / InfraBB Still-mode unlock patches */
static const struct u32_patch kDispLutExpPatches[2] = {
    { 0x34E9374ULL, 0x390020C5u, 0x390020C0u }, /* set_disp_lut_i: strb w5 -> strb w0 (#1) */
    { 0x34B3540ULL, 0x54000100u, 0x54000109u }, /* video_server_set_disp_lut: b.eq -> b.ls */
};

/* Gamma accepts the PPLUT color mode. The color route has its own entry branch. */
#define CP_GAM_PROBE_VA 0x0041FA2CULL
static const uint8_t kCpGammaStock[] = { 0x30u, 0xB1u };
static const uint8_t kCpGammaPatch[] = { 0x00u, 0xBFu };

/* MLUT_SetHV (0x00B976AE): read post-crop fp+0x30/0x34 (1568x4128) instead of
 * pre-crop fp+0x20/0x24 (1584x4128) so MLUT matches Input 0 cropper output. */
static const struct cp_patch_item kCpMlutHvCropPatches[2] = {
    { 0x00B976D4ULL, 2u, { 0x01u, 0x6Au, 0x00u, 0x00u }, { 0x01u, 0x6Bu, 0x00u, 0x00u } }, /* ldr r1,[r0,#32] -> #48 */
    { 0x00B976DAULL, 2u, { 0x40u, 0x6Au, 0x00u, 0x00u }, { 0x40u, 0x6Bu, 0x00u, 0x00u } }, /* ldr r0,[r0,#36] -> #52 */
};
#define CP_MLUT_HV_PROBE_VA    0x00B976D4ULL /* u16: 0x6A01 (stock) or 0x6B01 (crop)*/

/* LV pool selector probe + DFS transition diagnostic addresses */
#define CP_DFS_STATE_VA        0x010DF0A4ULL
#define CP_DFS_E604_VA         0x0199E604ULL
#define CP_DFS_E608_VA         0x0199E608ULL
#define CP_ULUT_SEQ_VA         0x015BF420ULL /* u32: CP 0x4155 handler counter      */

/* Verified AP .bss offsets (relative to appFw.so base) */
#define APPFW_SYSMODE_OFF      0x8D2E298ULL /* u32: 2=REC_STILL, 3=REC_MOVIE        */
#define APPFW_SET_SYSMODE_SLOT_OFF 0x0481E878ULL /* void (*)(u32) slot in .data.rel.ro */
#define APPFW_SET_SYSMODE_FN_OFF   0x02E5C7FCULL /* str w0, [0x8D2E298]; ret           */
#define APPFW_LOGSHOOT_OFF     0x8D36D58ULL /* u32: setting_log_shooting            */
#define APPFW_PRM77C8_OFF      0x8D377C8ULL /* u32: w6 in 0x3215fc0 / w2 set_disp   */
#define APPFW_PP_VAL_OFF       0x8D37D68ULL /* u32: setting_picture_profile         */
#define APPFW_PP_BSS_AVAIL_OFF 0x8D37D6CULL /* u8[28]: PP Haita availability bytes  */
#define APPFW_DISPLUT_OFF      0x8D392B4ULL /* u32: disp_lut (0=ON, 1=OFF)          */
#define APPFW_PRMA024_OFF      0x8D3A024ULL /* u32: w7 in 0x3215fc0 (base look)     */
#define APPFW_GENSHOOT_OFF     0x8D3D938ULL /* u32: general_shooting_mode (0/1)     */
#define APPFW_LUTSLOT0_OFF     0x8D91630ULL /* u32: PPLUT1 linked slot (+0x20 step) */
#define APPFW_SHM_REG_OFF      0x1415EC58ULL
#define APPFW_SHM_L3D_OFF      0x1415EC70ULL

/* Verified CP RAM addresses */
#define CP_MONLUT_VA           0x015BF3C4ULL /* u8[4]: MonitorLutOn[Main,Mon,H,S]    */
#define CP_ULUTBIN_VA          0x015BF3C8ULL /* u32[6]: l3d_lo,hi,reg_lo,hi,sz_l,sz_r*/
#define CP_BASEPIC_VA          0x015BFE58ULL /* u32[5]: base_look,shoot,in,col,tgt   */
#define CP_IBB_STATE_VA        0x016E654CULL /* u32[2]: InfraBB [0x016E64A8+0xA4/A8] */
#define CP_VFX_MLUT_VA         0x019B69F8ULL /* u32[6]: state, lookname, ..., lutid  */
#define CP_VFX_CTRL_VA         0x019CA038ULL /* u32[4]: vfx ctrl shadow (bit21=MLUT) */
#define CP_VFX0_BUSY_VA        0x019CA07CULL /* u32: VFX0 hardware busy flag         */
#define CP_MLUT_OWNER_VA       0x019CA108ULL /* u32: active MLUT VFX handle owner    */
#define CP_RCHV_CTX_VA         0x019A2010ULL /* u32[5]: DispImageProtector RCHV ctx  */
#define CP_KPRINT_VA           0x000E0000ULL /* 128KB CP kprint ring buffer          */
#define CP_KPRINT_LEN          0x00020000u
#define CP_MLUT_WCB_VA         0x01A67A1BULL /* u8: vfx_mlut_wait_cb                 */
#define CP_GAM_IN0_VA          0x020710A4ULL /* u8[0x30]: PQD::Gamma ch0 input       */
#define CP_GAM_IN1_VA          0x02071448ULL /* u8[0x30]: PQD::Gamma ch1 input       */
#define CP_GAM_OUT0_VA         0x02073054ULL /* u32[2]: PQD::Gamma ch0 tbl_no,tbl2   */
#define CP_GAM_OUT1_VA         0x02073AE8ULL /* u32[2]: PQD::Gamma ch1 tbl_no,tbl2   */

struct diag_snap {
    uint32_t sm;
    uint32_t gs;
    uint32_t pp;
    uint32_t lg;
    uint32_t p7;
    uint32_t dl;
    uint32_t pa;
    uint32_t slots[4];
    uint32_t shm_l3d_h;
    uint32_t shm_l3d_sz;
    uint32_t shm_reg_h;
    uint32_t shm_reg_sz;

    int      cp_ok;
    int      cp_rc;
    uint16_t cc_w0;
    uint16_t gam_w0;
    uint16_t tz_w0;
    uint16_t hv_w0;
    uint16_t lv_w0;
    uint16_t pool_w0;
    uint32_t dfs;
    uint32_t e604;
    uint32_t e608;
    uint32_t ulut_seq;
    uint32_t cc_br;
    uint8_t  mon[4];
    uint32_t ulut[6];
    uint32_t bp[5];
    uint32_t ibb[2];
    uint32_t ml[6];
    uint32_t vc[4];
    uint32_t mlut_owner;
    uint8_t  wcb;
    uint8_t  g0_mov;
    uint8_t  g0_cl;
    uint32_t g0_bl;
    uint32_t g0_sh;
    uint32_t g0_out[2];
    uint8_t  g1_mov;
    uint8_t  g1_cl;
    uint32_t g1_bl;
    uint32_t g1_sh;
    uint32_t g1_out[2];
    uint32_t tz[CP_TZ_STATE_WORDS];
    uint32_t lv[CP_LV_STATE_WORDS];
    uint32_t lv_ext[5];
    uint32_t rchv[5];
    uint32_t vfx0_busy;
    uint32_t mono_ms;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cp_still_image g_cp_image;
static const PilotApi *g_api = NULL;
static uint64_t g_appfw_base = 0;
static int g_enabled = 1;
static int g_cc_exp = 1;
static int g_tz_exp = 1;
static int g_tz_mode = 0;
static int g_lv_mode = 1;
static int g_tz_installed = 0;
static int g_lv_installed = 0;
static int g_tz_crop_restore_pending = 0;
static uint32_t g_lv_lut_gen = 0;
static int g_cp_still_code_active = 0;
static int g_cp_tz_active = 0;
static int g_cp_lv_active = 0;
static int g_cp_runtime_failed = 0;
static uint32_t g_cp_fail_sm = 0xFFFFFFFFu;
static uint32_t g_cp_fail_pp = 0xFFFFFFFFu;
static uint32_t g_ap_sysmode = 0xFFFFFFFFu;
static uint32_t g_ap_pp = 0xFFFFFFFFu;
static int g_started = 0;
static PilotUiOption g_options[6];

static const char *const kTzModeChoices[6] = {
    "0:Crop+双口",
    "1:Crop+仅P0",
    "2:Crop+仅P1",
    "3:原宽+仅P0",
    "4:原宽+仅P1",
    "5:仅加载Bypass",
};

static const char *const kLvModeChoices[3] = {
    "0:关闭(直通)",
    "1:开启(单帧)",
    "2:开启(流)",
};

static int patch_byte(const PilotApi *api, uint64_t addr, uint8_t from, uint8_t to)
{
    uint8_t cur = 0;

    if (api->memory_read((uintptr_t)addr, &cur, 1u) != PILOT_STATUS_OK)
        return -1;
    if (cur == to)
        return 0;
    if (cur != from)
        return -2;
    return (api->memory_patch((uintptr_t)addr, &from, &to, 1u) == PILOT_STATUS_OK) ? 0 : -3;
}

static int patch_u32(const PilotApi *api, uint64_t addr, uint32_t from, uint32_t to)
{
    uint32_t cur = 0;

    if (api->memory_read((uintptr_t)addr, &cur, 4u) != PILOT_STATUS_OK)
        return -1;
    if (cur == to)
        return 0;
    if (cur != from)
        return -2;
    return (api->memory_patch((uintptr_t)addr, &from, &to, 4u) == PILOT_STATUS_OK) ? 0 : -3;
}

static int patch_bytes(const PilotApi *api, uint64_t addr,
                       const void *from, const void *to, size_t len)
{
    uint8_t cur[32];

    if (len == 0 || len > sizeof(cur))
        return -1;
    if (api->memory_read((uintptr_t)addr, cur, len) != PILOT_STATUS_OK)
        return -1;
    if (memcmp(cur, to, len) == 0)
        return 0;
    if (memcmp(cur, from, len) != 0)
        return -2;
    return (api->memory_patch((uintptr_t)addr, from, to, len) == PILOT_STATUS_OK) ? 0 : -3;
}

static uint32_t read_ap_u32(const PilotApi *api, uint64_t base, uint64_t off)
{
    uint32_t v = 0xFFFFFFFFu;
    (void)api->memory_read((uintptr_t)(base + off), &v, sizeof(v));
    return v;
}

static uint32_t mono_ms_now(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0u;
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static void capture_diag(const PilotApi *api, uint64_t base, struct diag_snap *s)
{
    uint32_t shm_l3d[6];
    uint32_t shm_reg[6];

    memset(s, 0, sizeof(*s));
    if (!api || !api->memory_read || !base)
        return;

    s->sm = read_ap_u32(api, base, APPFW_SYSMODE_OFF);
    s->gs = read_ap_u32(api, base, APPFW_GENSHOOT_OFF);
    s->pp = read_ap_u32(api, base, APPFW_PP_VAL_OFF);
    s->lg = read_ap_u32(api, base, APPFW_LOGSHOOT_OFF);
    s->p7 = read_ap_u32(api, base, APPFW_PRM77C8_OFF);
    s->dl = read_ap_u32(api, base, APPFW_DISPLUT_OFF);
    s->pa = read_ap_u32(api, base, APPFW_PRMA024_OFF);
    for (size_t i = 0; i < 4u; ++i)
        s->slots[i] = read_ap_u32(api, base, APPFW_LUTSLOT0_OFF + i * 0x20ULL);

    memset(shm_l3d, 0, sizeof(shm_l3d));
    memset(shm_reg, 0, sizeof(shm_reg));
    (void)api->memory_read((uintptr_t)(base + APPFW_SHM_L3D_OFF), shm_l3d, sizeof(shm_l3d));
    (void)api->memory_read((uintptr_t)(base + APPFW_SHM_REG_OFF), shm_reg, sizeof(shm_reg));
    s->shm_l3d_h  = shm_l3d[1];
    s->shm_l3d_sz = shm_l3d[4];
    s->shm_reg_h  = shm_reg[1];
    s->shm_reg_sz = shm_reg[4];

    if ((api->feature_flags & PILOT_FEATURE_CP_MEMORY) && api->cp_mem && api->cp_mem->read) {
        PilotStatus rc = api->cp_mem->read(CP_BASEPIC_VA, s->bp, sizeof(s->bp));
        s->cp_rc = (int)rc;
        if (rc == PILOT_STATUS_OK) {
            uint8_t gin0[0x30];
            uint8_t gin1[0x30];

            s->cp_ok = 1;
            (void)api->cp_mem->read(CP_CC_ENTRY_VA, &s->cc_br, sizeof(s->cc_br));
            (void)api->cp_mem->read(CP_GAM_PROBE_VA, &s->gam_w0, sizeof(s->gam_w0));
            (void)api->cp_mem->read(CP_TZ_HOOK_XFER_VA, &s->tz_w0, sizeof(s->tz_w0));
            (void)api->cp_mem->read(CP_MLUT_HV_PROBE_VA, &s->hv_w0, sizeof(s->hv_w0));
            (void)api->cp_mem->read(CP_LV_HOOK_START_VA, &s->lv_w0, sizeof(s->lv_w0));
            (void)api->cp_mem->read(CP_LV_HOOK_POOLSEL_VA, &s->pool_w0, sizeof(s->pool_w0));
            (void)api->cp_mem->read(CP_DFS_STATE_VA, &s->dfs, sizeof(s->dfs));
            (void)api->cp_mem->read(CP_DFS_E604_VA, &s->e604, sizeof(s->e604));
            (void)api->cp_mem->read(CP_DFS_E608_VA, &s->e608, sizeof(s->e608));
            (void)api->cp_mem->read(CP_ULUT_SEQ_VA, &s->ulut_seq, sizeof(s->ulut_seq));
            (void)api->cp_mem->read(CP_MONLUT_VA, s->mon, sizeof(s->mon));
            (void)api->cp_mem->read(CP_ULUTBIN_VA, s->ulut, sizeof(s->ulut));
            (void)api->cp_mem->read(CP_IBB_STATE_VA, s->ibb, sizeof(s->ibb));
            (void)api->cp_mem->read(CP_VFX_MLUT_VA, s->ml, sizeof(s->ml));
            (void)api->cp_mem->read(CP_VFX_CTRL_VA, s->vc, sizeof(s->vc));
            (void)api->cp_mem->read(CP_MLUT_OWNER_VA, &s->mlut_owner, sizeof(s->mlut_owner));
            (void)api->cp_mem->read(CP_MLUT_WCB_VA, &s->wcb, sizeof(s->wcb));
            pthread_mutex_lock(&g_lock);
            const struct cp_still_image image = g_cp_image;
            pthread_mutex_unlock(&g_lock);
            if (image.cc_va) {
                (void)api->cp_mem->read(image.cc_va, &s->cc_w0, sizeof(s->cc_w0));
                (void)api->cp_mem->read(image.tz_state_va, s->tz, sizeof(s->tz));
                (void)api->cp_mem->read(image.lv_state_va, s->lv, sizeof(s->lv));
                (void)api->cp_mem->read(image.lv_state_va + sizeof(s->lv),
                                        s->lv_ext, sizeof(s->lv_ext));
            }
            (void)api->cp_mem->read(CP_RCHV_CTX_VA, s->rchv, sizeof(s->rchv));
            (void)api->cp_mem->read(CP_VFX0_BUSY_VA, &s->vfx0_busy, sizeof(s->vfx0_busy));
            s->mono_ms = mono_ms_now();

            memset(gin0, 0, sizeof(gin0));
            memset(gin1, 0, sizeof(gin1));
            if (api->cp_mem->read(CP_GAM_IN0_VA, gin0, sizeof(gin0)) == PILOT_STATUS_OK) {
                s->g0_mov = gin0[0x04];
                s->g0_bl  = pm_rd_u32(gin0, 0x24u);
                s->g0_sh  = pm_rd_u32(gin0, 0x28u);
                s->g0_cl  = gin0[0x2D];
            }
            if (api->cp_mem->read(CP_GAM_IN1_VA, gin1, sizeof(gin1)) == PILOT_STATUS_OK) {
                s->g1_mov = gin1[0x04];
                s->g1_bl  = pm_rd_u32(gin1, 0x24u);
                s->g1_sh  = pm_rd_u32(gin1, 0x28u);
                s->g1_cl  = gin1[0x2D];
            }
            (void)api->cp_mem->read(CP_GAM_OUT0_VA, s->g0_out, sizeof(s->g0_out));
            (void)api->cp_mem->read(CP_GAM_OUT1_VA, s->g1_out, sizeof(s->g1_out));
        }
    } else {
        s->cp_rc = PILOT_STATUS_UNSUPPORTED;
    }
    if (s->mono_ms == 0u)
        s->mono_ms = mono_ms_now();
}

static void log_diag(const PilotApi *api, const char *tag, const struct diag_snap *s)
{
    char line[512];

    snprintf(line, sizeof(line),
             "PPLUT_DIAG_AP tag=%s sm=%u gs=%u pp=%u lg=%u p7=%u dl=%u pa=%u sl=%u,%u,%u,%u shm=%x/%x,%x/%x",
             tag, s->sm, s->gs, s->pp, s->lg, s->p7, s->dl, s->pa,
             s->slots[0], s->slots[1], s->slots[2], s->slots[3],
             s->shm_l3d_h, s->shm_l3d_sz, s->shm_reg_h, s->shm_reg_sz);
    pm_emit_log(api, line);

    if (s->cp_ok) {
        snprintf(line, sizeof(line),
                 "PPLUT_DIAG_CP tag=%s cc=%04x/%08x mon=%u,%u,%u,%u ulut=%x/%x(%x),%x/%x(%x) useq=%u pool=%04x dfs=%u/%u,%u bp=%u,%u,%u,%u,%u ml=%u,%u,%u wcb=%u vc=%x,%x,%x,%x mo=%x",
                 tag, (unsigned)s->cc_w0, s->cc_br,
                 (unsigned)s->mon[0], (unsigned)s->mon[1], (unsigned)s->mon[2], (unsigned)s->mon[3],
                 s->ulut[0], s->ulut[1], s->ulut[4], s->ulut[2], s->ulut[3], s->ulut[5],
                 s->ulut_seq, (unsigned)s->pool_w0, s->dfs, s->e604, s->e608,
                 s->bp[0], s->bp[1], s->bp[2], s->bp[3], s->bp[4],
                 s->ml[0], s->ml[1], s->ml[5], (unsigned)s->wcb,
                 s->vc[0], s->vc[1], s->vc[2], s->vc[3], s->mlut_owner);
        pm_emit_log(api, line);

        snprintf(line, sizeof(line),
                 "PPLUT_DIAG_CP2 tag=%s gam=%04x g0=%u/%u/%u/%u->%u,%u g1=%u/%u/%u/%u->%u,%u ibb=%x,%x",
                 tag, (unsigned)s->gam_w0,
                 (unsigned)s->g0_mov, s->g0_bl, s->g0_sh, (unsigned)s->g0_cl,
                 s->g0_out[0], s->g0_out[1],
                 (unsigned)s->g1_mov, s->g1_bl, s->g1_sh, (unsigned)s->g1_cl,
                 s->g1_out[0], s->g1_out[1],
                 s->ibb[0], s->ibb[1]);
        pm_emit_log(api, line);

        snprintf(line, sizeof(line),
                 "PPLUT_DIAG_TZ tag=%s h=%04x hv=%04x md=%u m=%x c=%u/%u acq=%x pre=%x u3d=%x cb=%u/%x w=%u ei=%x xf=%x po=%x fl=%x",
                 tag, (unsigned)s->tz_w0, (unsigned)s->hv_w0, s->tz[22],
                 s->tz[0], s->tz[1], s->tz[2], s->tz[3],
                 s->tz[8], s->tz[9], s->tz[6], s->tz[7], s->tz[12], s->tz[23],
                 s->tz[10], s->tz[11], s->tz[13]);
        pm_emit_log(api, line);

        if (s->tz[0] == 0x545A4D4Cu) {
            snprintf(line, sizeof(line),
                     "PPLUT_DIAG_TZ2 tag=%s loaded_seq=%u loads=%u in=%ux%u crop=%ux%u p0=%ux%u hv=%ux%u",
                     tag, s->tz[14], s->tz[15],
                     s->tz[18] >> 16, s->tz[18] & 0xFFFFu,
                     s->tz[19] >> 16, s->tz[19] & 0xFFFFu,
                     s->tz[24] >> 16, s->tz[24] & 0xFFFFu,
                     s->tz[21] >> 16, s->tz[21] & 0xFFFFu);
            pm_emit_log(api, line);
        }

        snprintf(line, sizeof(line),
                 "PPLUT_DIAG_LV tag=%s ms=%u h=%04x m=%x md=%u gen=%u/%u s=%u e=%u ml=%u vcb=%u(%x) grel=%u frame_pool=%x sk=%u(%x) wh=%ux%u desc=%08x sz=%x",
                 tag, s->mono_ms, (unsigned)s->lv_w0, s->lv[0], s->lv[1], s->lv[2], s->lv[14],
                 s->lv[3], s->lv[4], s->lv[5], s->lv[6], s->lv[21],
                 s->lv[7], s->lv[43], s->lv[8], s->lv[9],
                 s->lv[30] >> 16, s->lv[30] & 0xFFFFu,
                 s->lv[31], s->lv[32]);
        pm_emit_log(api, line);

        if (s->lv[0] == CP_LV_MAGIC) {
            snprintf(line, sizeof(line),
                     "PPLUT_DIAG_LV2 tag=%s acq=%x/%x busy=%u/%u/%u rc=a:%x,p:%x,u:%x(cb=%u/%x,w=%u),e:%x,x:%x,po:%x,r:%x pending=%u irq_notify=%08x frame=%u/%u/%u fail_frame=%u rel=%u",
                     tag, s->lv[10], s->lv[11], s->lv[17], s->lv[16], s->lv[18],
                     s->lv[22], s->lv[23], s->lv[24], s->lv[19], s->lv[20], s->lv[29],
                     s->lv[25], s->lv[26], s->lv[27], s->lv[28],
                     s->lv[35], s->lv[34], s->lv[44], s->lv[45], s->lv[46],
                     s->lv[47], s->lv[52]);
            pm_emit_log(api, line);
            snprintf(line, sizeof(line),
                     "PPLUT_DIAG_LV_OUTPUT frame=%u dst=%x:%08x scratch=%x:%08x rc_pack=%x/%x lut_updates=%u",
                     s->lv[44], s->lv[37], s->lv[36], s->lv[39], s->lv[38],
                     s->lv[12], s->lv[13], s->lv[48]);
            pm_emit_log(api, line);
            snprintf(line, sizeof(line),
                     "PPLUT_DIAG_LV3 tag=%s vdf=%u/%u/%u addr=%08x fl=%x heal=%u rchv=%x,%x,%x,%x vfx0b=%u",
                     tag, s->lv_ext[0], s->lv_ext[1], s->lv_ext[2],
                     s->lv_ext[3], s->lv_ext[4], s->lv[51],
                     s->rchv[1], s->rchv[2], s->rchv[3], s->rchv[4],
                     s->vfx0_busy);
            pm_emit_log(api, line);
        }
    } else {
        snprintf(line, sizeof(line), "PPLUT_DIAG_CP tag=%s cp_unavail rc=%d", tag, s->cp_rc);
        pm_emit_log(api, line);
    }
}

static int apply_cp_cc_exp(const PilotApi *api, int enable)
{
    uint32_t app = 0, sk = 0;
    int fail = 0;
    PilotStatus last_rc = PILOT_STATUS_OK;
    char msg[160];

    if (!api || !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch) {
        pm_emit_log(api, "PPLUT_STILL v12t cp_cc err=no_cp_mem");
        return -1;
    }

    if (enable) {
        last_rc = pplut_cp_still_prepare(api, &g_cp_image);
        if (last_rc == PILOT_STATUS_OK)
            last_rc = pm_cp_patch_idempotent(api, CP_GAM_PROBE_VA, kCpGammaStock,
                                            kCpGammaPatch, sizeof(kCpGammaPatch), &app, &sk);
        if (last_rc == PILOT_STATUS_OK)
            last_rc = pm_cp_patch_idempotent(api, CP_CC_ENTRY_VA, kCpCcEntryStock,
                                            g_cp_image.cc_branch, sizeof(kCpCcEntryStock), &app, &sk);
    } else {
        /* In-flight calls may have fetched the branch. Keep its code resident until CP resets. */
        if (!g_cp_image.cc_va)
            return 0;
        last_rc = pm_cp_patch_idempotent(api, CP_CC_ENTRY_VA, g_cp_image.cc_branch,
                                        kCpCcEntryStock, sizeof(kCpCcEntryStock), &app, &sk);
        if (last_rc == PILOT_STATUS_OK)
            last_rc = pm_cp_patch_idempotent(api, CP_GAM_PROBE_VA, kCpGammaPatch,
                                            kCpGammaStock, sizeof(kCpGammaStock), &app, &sk);
    }
    fail = (last_rc != PILOT_STATUS_OK);

    snprintf(msg, sizeof(msg),
             "PPLUT_STILL v12t cp_cc=%d app=%u sk=%u fail=%d rc=%d",
             enable, app, sk, fail, (int)last_rc);
    pm_emit_log(api, msg);
    return (fail == 0) ? 0 : -3;
}

static int apply_cp_tz_mode(const PilotApi *api, int mode, int active)
{
    uint32_t app = 0, sk = 0;
    int fail = 0;
    int want_crop = (active && mode >= 0 && mode <= 2) ? 1 : 0;
    PilotStatus last_rc = PILOT_STATUS_OK;
    char msg[160];

    if (!api || !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !api->cp_mem->write)
        return -1;

    if (active) {
        uint32_t m = (uint32_t)mode;
        PilotStatus wrc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_TZ_MODE_OFF, m);
        if (wrc != PILOT_STATUS_OK) {
            snprintf(msg, sizeof(msg), "PPLUT_STILL v12t tz_mode=%d control_rc=%d", mode, (int)wrc);
            pm_emit_log(api, msg);
            return -3;
        }
    }

    for (size_t i = 0; i < 2u; ++i) {
        const struct cp_patch_item *p = &kCpMlutHvCropPatches[i];
        PilotStatus rc = want_crop
            ? pm_cp_patch_idempotent(api, p->va, p->stock, p->patch, p->len, &app, &sk)
            : pm_cp_patch_idempotent(api, p->va, p->patch, p->stock, p->len, &app, &sk);
        if (rc != PILOT_STATUS_OK) {
            ++fail;
            last_rc = rc;
        }
    }

    snprintf(msg, sizeof(msg),
             "PPLUT_STILL v12t tz_mode=%d crop=%d app=%u sk=%u fail=%d rc=%d",
             mode, want_crop, app, sk, fail, (int)last_rc);
    pm_emit_log(api, msg);
    return (fail == 0) ? 0 : -3;
}

static int apply_cp_tz_mlut(const PilotApi *api, int enable)
{
    uint32_t app = 0, sk = 0;
    int fail = 0;
    PilotStatus last_rc = PILOT_STATUS_OK;
    char msg[160];

    if (!api || !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !api->cp_mem->write) {
        pm_emit_log(api, "PPLUT_STILL v12t cp_tz err=no_cp_mem");
        return -1;
    }

    if (enable) {
        g_tz_crop_restore_pending = 0;
        last_rc = pplut_cp_still_prepare(api, &g_cp_image);
        /* Hooks stay resident, including the release hooks during mode switches. */
        for (size_t i = 0; last_rc == PILOT_STATUS_OK && i < CP_TZ_HOOK_COUNT; ++i) {
            last_rc = pm_cp_patch_idempotent(api, kCpTzHooks[i].site,
                                            kCpTzHooks[i].stock, g_cp_image.tz_branch[i],
                                            4u, &app, &sk);
        }
        if (last_rc == PILOT_STATUS_OK) {
            uint32_t one = 1u;
            g_tz_installed = 1;
            if (apply_cp_tz_mode(api, g_tz_mode, 1) == 0)
                last_rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_TZ_ENABLE_OFF, one);
            else
                last_rc = PILOT_STATUS_IO;

            if (last_rc != PILOT_STATUS_OK && !g_cp_tz_active)
                g_tz_crop_restore_pending = apply_cp_tz_mode(api, g_tz_mode, 0) != 0;
        }
        fail = last_rc != PILOT_STATUS_OK;
    } else {
        uint32_t zero = 0u;
        uint32_t st[CP_TZ_STATE_WORDS];
        int idle = 0;

        if (!g_cp_image.ctrl_va)
            return 0;
        /* Tell the resident stub to pass through new calls. Only restore MLUT_SetHV
         * when tearing down Still-mode CP patches or when the user disables TZ. */
        last_rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_TZ_ENABLE_OFF, zero);
        if (!g_cp_still_code_active || !g_tz_exp) {
            for (int tries = 0; last_rc == PILOT_STATUS_OK && tries < 15; ++tries) {
                memset(st, 0, sizeof(st));
                if (api->cp_mem->read(g_cp_image.tz_state_va, st, sizeof(st)) == PILOT_STATUS_OK &&
                    (st[0] != 0x545A4D4Cu || (st[3] == 0u && st[28] == 0u))) {
                    idle = 1;
                    break;
                }
                pm_sleep_ms(20u);
            }
            if (idle) {
                if (apply_cp_tz_mode(api, g_tz_mode, 0) != 0)
                    g_tz_crop_restore_pending = 1;
                else
                    g_tz_crop_restore_pending = 0;
            } else {
                g_tz_crop_restore_pending = 1;
            }
        } else {
            g_tz_crop_restore_pending = 0;
        }
        snprintf(msg, sizeof(msg),
                 "PPLUT_STILL v12t cp_tz=0 def=%d app=%u sk=%u fail=%d rc=%d",
                 g_tz_crop_restore_pending, app, sk, (last_rc != PILOT_STATUS_OK) ? 1 : 0, (int)last_rc);
        pm_emit_log(api, msg);
        return (last_rc == PILOT_STATUS_OK) ? 0 : -3;
    }

    snprintf(msg, sizeof(msg),
             "PPLUT_STILL v12t cp_tz=%d app=%u sk=%u fail=%d rc=%d",
             enable, app, sk, fail, (int)last_rc);
    pm_emit_log(api, msg);
    return (fail == 0) ? 0 : -3;
}

static int apply_cp_lv_mode(const PilotApi *api, int mode)
{
    uint32_t m = (uint32_t)((mode >= 0 && mode <= 2) ? mode : 0);
    PilotStatus rc;
    char msg[128];

    if (!api || !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->write || !g_cp_image.ctrl_va)
        return -1;

    rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_MODE_OFF, m);
    snprintf(msg, sizeof(msg), "PPLUT_STILL v12t lv_mode=%u rc=%d", m, (int)rc);
    pm_emit_log(api, msg);
    return (rc == PILOT_STATUS_OK) ? 0 : -3;
}

static void bump_cp_lv_lutgen(const PilotApi *api, const char *reason)
{
    char msg[128];

    if (!api || !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->write || !g_cp_image.ctrl_va)
        return;

    ++g_lv_lut_gen;
    if (g_lv_lut_gen == 0u)
        g_lv_lut_gen = 1u;
    PilotStatus rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_GEN_OFF,
                                                  g_lv_lut_gen);
    snprintf(msg, sizeof(msg), "PPLUT_STILL v12t lv_lutgen=%u reason=%s rc=%d",
             g_lv_lut_gen, reason, (int)rc);
    pm_emit_log(api, msg);
}

typedef void (*set_sysmode_fn)(uint32_t sm);
static set_sysmode_fn g_orig_set_sysmode = NULL;
static int g_sysmode_hook_installed = 0;

static void set_sysmode_hook(uint32_t sm)
{
    if (sm != 2u && __atomic_load_n(&g_cp_lv_active, __ATOMIC_ACQUIRE)) {
        uint32_t ctrl_va = __atomic_load_n(&g_cp_image.ctrl_va, __ATOMIC_ACQUIRE);
        if (ctrl_va && g_api && g_api->cp_mem && g_api->cp_mem->write) {
            uint32_t zero = 0u;
            (void)g_api->cp_mem->write((uint64_t)ctrl_va + CP_STILL_LV_MODE_OFF,
                                       &zero, sizeof(zero));
        }
    }
    g_orig_set_sysmode(sm);
}

static void apply_sysmode_hook(const PilotApi *api, int enable)
{
    uint64_t slot;
    uint64_t cur = 0u;
    char msg[96];

    if (!api || !api->memory_read || !api->memory_patch || !g_appfw_base)
        return;
    slot = g_appfw_base + APPFW_SET_SYSMODE_SLOT_OFF;
    if (enable) {
        uint64_t expected = g_appfw_base + APPFW_SET_SYSMODE_FN_OFF;
        uint64_t hook_ptr = (uint64_t)(uintptr_t)set_sysmode_hook;
        if (g_sysmode_hook_installed)
            return;
        if (api->memory_read((uintptr_t)slot, &cur, sizeof(cur)) != PILOT_STATUS_OK ||
            cur != expected) {
            snprintf(msg, sizeof(msg), "PPLUT_STILL v12t sm_hook=skip cur=0x%llx",
                     (unsigned long long)cur);
            pm_emit_log(api, msg);
            return;
        }
        g_orig_set_sysmode = (set_sysmode_fn)(uintptr_t)expected;
        PilotStatus rc = api->memory_patch((uintptr_t)slot, &expected, &hook_ptr, sizeof(hook_ptr));
        if (rc == PILOT_STATUS_OK)
            g_sysmode_hook_installed = 1;
        snprintf(msg, sizeof(msg), "PPLUT_STILL v12t sm_hook=1 rc=%d", (int)rc);
        pm_emit_log(api, msg);
    } else if (g_sysmode_hook_installed) {
        uint64_t hook_ptr = (uint64_t)(uintptr_t)set_sysmode_hook;
        uint64_t orig = (uint64_t)(uintptr_t)g_orig_set_sysmode;
        PilotStatus rc = api->memory_patch((uintptr_t)slot, &hook_ptr, &orig, sizeof(orig));
        if (rc == PILOT_STATUS_OK)
            g_sysmode_hook_installed = 0;
        snprintf(msg, sizeof(msg), "PPLUT_STILL v12t sm_hook=0 rc=%d", (int)rc);
        pm_emit_log(api, msg);
    }
}

static void clear_lv_cached_frame(const PilotApi *api, uint32_t lv_state_va)
{
    static const uint32_t offsets[5] = {
        40u * 4u, 48u * 4u, 53u * 4u, 55u * 4u, 57u * 4u
    };
    uint32_t zero = 0u;
    if (!api || !api->cp_mem || !api->cp_mem->write || !lv_state_va)
        return;
    for (size_t i = 0; i < 5u; ++i)
        (void)api->cp_mem->write((uint64_t)lv_state_va + offsets[i], &zero, sizeof(zero));
}

static int apply_cp_lv_mlut(const PilotApi *api, int enable)
{
    uint32_t app = 0, sk = 0;
    int fail = 0;
    PilotStatus last_rc = PILOT_STATUS_OK;
    char msg[192];

    if (!api || !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->cp_mem->patch || !api->cp_mem->write) {
        pm_emit_log(api, "PPLUT_STILL v12t cp_lv err=no_cp_mem");
        return -1;
    }

    if (enable) {
        int was_installed = g_lv_installed;
        last_rc = pplut_cp_still_prepare(api, &g_cp_image);
        if (last_rc == PILOT_STATUS_OK && !was_installed) {
            uint32_t zero_mode = 0u;
            last_rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_MODE_OFF, zero_mode);
            if (last_rc == PILOT_STATUS_OK)
                last_rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_GEN_OFF, g_lv_lut_gen);
        }
        /* Install the support hooks, then RC End, then RC Start. */
        for (size_t index = 0; last_rc == PILOT_STATUS_OK && index < CP_LV_HOOK_COUNT; ++index) {
            size_t i = index < CP_LV_HOOK_COUNT - 2u ? index + 2u : CP_LV_HOOK_COUNT - 1u - index;
            last_rc = pm_cp_patch_idempotent(api, kCpLvHooks[i].site,
                                            kCpLvHooks[i].stock, g_cp_image.lv_branch[i],
                                            4u, &app, &sk);
        }
        fail = last_rc != PILOT_STATUS_OK;
        if (!fail)
            g_lv_installed = 1;
        if (fail == 0 && was_installed) {
            ++g_lv_lut_gen;
            if (g_lv_lut_gen == 0u)
                g_lv_lut_gen = 1u;
            PilotStatus wrc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_GEN_OFF, g_lv_lut_gen);
            if (wrc != PILOT_STATUS_OK) {
                ++fail;
                last_rc = wrc;
            }
        }
        if (fail == 0) {
            uint32_t mode = (uint32_t)g_lv_mode;
            clear_lv_cached_frame(api, g_cp_image.lv_state_va);
            PilotStatus wrc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_MODE_OFF, mode);
            if (wrc != PILOT_STATUS_OK) {
                ++fail;
                last_rc = wrc;
            }
        }
    } else {
        if (!g_cp_image.ctrl_va)
            return 0;
        /* Toggle passive purely via UIPC-coherent 32-bit control word.
         * Never unpatch Thumb-2 hooks or overwrite cave bytes while live. */
        uint32_t zero_mode = 0u;
        last_rc = pplut_cp_still_write_control(api, &g_cp_image, CP_STILL_LV_MODE_OFF, zero_mode);
        clear_lv_cached_frame(api, g_cp_image.lv_state_va);
        if (last_rc != PILOT_STATUS_OK)
            ++fail;
    }

    snprintf(msg, sizeof(msg),
             "PPLUT_STILL v12t cp_lv=%d res=%d app=%u sk=%u fail=%d rc=%d",
             enable, g_lv_installed, app, sk, fail, (int)last_rc);
    pm_emit_log(api, msg);
    return (fail == 0) ? 0 : -3;
}

static int is_pplut_profile(uint32_t pp)
{
    return pp >= 12u && pp <= 15u;
}

/* Keep Still CP cc/gamma patches active at boot across pp=0..15; toggle TZ/LV per profile. */
static void reconcile_cp_still_mode_locked(const PilotApi *api,
                                           uint32_t sm,
                                           uint32_t pp)
{
    int in_still = (sm == 2u || sm == 4u);
    int in_pplut = is_pplut_profile(pp);
    int want_still_code = g_enabled && in_still;
    int want_tz_en = g_enabled && in_still && in_pplut && g_tz_exp;
    int want_lv_en = g_enabled && (sm == 2u) && in_pplut && (g_lv_mode != 0);
    int fail = 0;
    char msg[144];

    if (!want_still_code && !want_tz_en && !want_lv_en) {
        g_cp_runtime_failed = 0;
        g_cp_fail_sm = 0xFFFFFFFFu;
        g_cp_fail_pp = 0xFFFFFFFFu;
    } else if (g_cp_runtime_failed && g_cp_fail_sm == sm && g_cp_fail_pp == pp) {
        return;
    } else if (g_cp_fail_sm != sm || g_cp_fail_pp != pp) {
        g_cp_runtime_failed = 0;
    }

    if (want_still_code == g_cp_still_code_active &&
        want_tz_en == g_cp_tz_active &&
        want_lv_en == g_cp_lv_active)
        return;

    if (!want_lv_en && g_cp_lv_active) {
        (void)apply_cp_lv_mlut(api, 0);
        g_cp_lv_active = 0;
    }

    if (want_still_code && !g_cp_still_code_active) {
        if (g_cc_exp && apply_cp_cc_exp(api, 1) != 0)
            ++fail;
        if (fail == 0 && want_tz_en) {
            if (apply_cp_tz_mlut(api, 1) != 0)
                ++fail;
            else
                g_cp_tz_active = 1;
        }
        if (fail == 0) {
            g_cp_still_code_active = 1;
        } else {
            g_cp_still_code_active = 0;
            g_cp_tz_active = 0;
            if (g_tz_installed)
                (void)apply_cp_tz_mlut(api, 0);
            if (g_cc_exp)
                (void)apply_cp_cc_exp(api, 0);
        }
    } else if (want_still_code && g_cp_still_code_active) {
        if (want_tz_en != g_cp_tz_active) {
            if (want_tz_en) {
                if (apply_cp_tz_mlut(api, 1) != 0)
                    ++fail;
                else
                    g_cp_tz_active = 1;
            } else {
                (void)apply_cp_tz_mlut(api, 0);
                g_cp_tz_active = 0;
            }
        }
    } else if (!want_still_code && g_cp_still_code_active) {
        g_cp_still_code_active = 0;
        if (g_tz_installed)
            (void)apply_cp_tz_mlut(api, 0);
        g_cp_tz_active = 0;
        if (g_cc_exp)
            (void)apply_cp_cc_exp(api, 0);
    }

    if (want_lv_en && !g_cp_lv_active && fail == 0) {
        if (apply_cp_lv_mlut(api, 1) != 0)
            ++fail;
        else
            g_cp_lv_active = 1;
    }

    if (fail != 0) {
        g_cp_runtime_failed = 1;
        g_cp_fail_sm = sm;
        g_cp_fail_pp = pp;
    } else {
        g_cp_runtime_failed = 0;
        g_cp_fail_sm = 0xFFFFFFFFu;
        g_cp_fail_pp = 0xFFFFFFFFu;
    }

    snprintf(msg, sizeof(msg),
             "PPLUT_STILL v12t cp_runtime=st:%d,tz:%d,lv:%d sm=%u pp=%u fail=%d",
             g_cp_still_code_active, g_cp_tz_active, g_cp_lv_active, sm, pp, fail);
    pm_emit_log(api, msg);
}

static int apply_disp_exp(const PilotApi *api, int enable)
{
    int ok = 0, fail = 0;
    char msg[128];

    if (!api || !api->memory_read || !api->memory_patch || !g_appfw_base)
        return -1;

    for (size_t i = 0; i < 2u; ++i) {
        uint64_t addr = g_appfw_base + kDispLutExpPatches[i].off;
        int r = enable ? patch_u32(api, addr, kDispLutExpPatches[i].stock, kDispLutExpPatches[i].patch)
                       : patch_u32(api, addr, kDispLutExpPatches[i].patch, kDispLutExpPatches[i].stock);
        if (r == 0) ++ok; else ++fail;
    }

    snprintf(msg, sizeof(msg), "PPLUT_STILL v12t disp_exp=%d ok=%d/%d", enable, ok, ok + fail);
    pm_emit_log(api, msg);
    return (fail == 0) ? 0 : -3;
}

static int apply_state(const PilotApi *api, int enable)
{
    int flag_ok = 0, flag_fail = 0;
    int fn_ok = 0, fn_fail = 0;
    int haita_ok = 0, haita_fail = 0;
    int lut_ok = 0, lut_fail = 0;
    int ipc_ok = 0, ipc_fail = 0;
    uint8_t bss[28];
    char msg[192];

    if (!api || !api->memory_read || !api->memory_patch)
        return -1;
    if (!g_appfw_base)
        g_appfw_base = pm_find_so_base("appFw.so");
    if (!g_appfw_base) {
        pm_emit_log(api, "PPLUT_STILL err=no_appfw_base");
        return -2;
    }

    for (size_t i = 0; i < 4u; ++i) {
        for (size_t j = 0; j < 3u; ++j) {
            uint64_t addr = g_appfw_base + kPplutNodes[i] + kFlagOffs[j];
            int r = enable ? patch_byte(api, addr, 0x00u, 0x01u)
                           : patch_byte(api, addr, 0x01u, 0x00u);
            if (r == 0) ++flag_ok; else ++flag_fail;
        }
    }

    for (size_t i = 0; i < 4u; ++i) {
        uint64_t addr = g_appfw_base + kFn80Patches[i].off;
        int r = enable ? patch_u32(api, addr, kFn80Patches[i].stock, kFn80Patches[i].patch)
                       : patch_u32(api, addr, kFn80Patches[i].patch, kFn80Patches[i].stock);
        if (r == 0) ++fn_ok; else ++fn_fail;
    }

    for (size_t i = 0; i < 4u; ++i) {
        uint64_t addr = g_appfw_base + kHaitaRulePatches[i].off;
        int r = enable ? patch_u32(api, addr, kHaitaRulePatches[i].stock, kHaitaRulePatches[i].patch)
                       : patch_u32(api, addr, kHaitaRulePatches[i].patch, kHaitaRulePatches[i].stock);
        if (r == 0) ++haita_ok; else ++haita_fail;
    }

    {
        uint64_t addr = g_appfw_base + APPFW_IS_LUT_EFF_OFF;
        int r = enable ? patch_bytes(api, addr, kIsLutEffStock, kIsLutEffPatch, sizeof(kIsLutEffStock))
                       : patch_bytes(api, addr, kIsLutEffPatch, kIsLutEffStock, sizeof(kIsLutEffStock));
        if (r == 0) ++lut_ok; else ++lut_fail;
    }

    if (enable) {
        for (size_t i = 0; i < 3u; ++i) {
            uint64_t addr = g_appfw_base + kIpcPatches[i].off;
            int r = patch_u32(api, addr, kIpcPatches[i].stock, kIpcPatches[i].patch);
            if (r == 0) ++ipc_ok; else ++ipc_fail;
        }
    } else {
        for (size_t i = 3u; i > 0u; --i) {
            uint64_t addr = g_appfw_base + kIpcPatches[i - 1u].off;
            int r = patch_u32(api, addr, kIpcPatches[i - 1u].patch, kIpcPatches[i - 1u].stock);
            if (r == 0) ++ipc_ok; else ++ipc_fail;
        }
    }

    memset(bss, 0xFF, sizeof(bss));
    (void)api->memory_read((uintptr_t)(g_appfw_base + APPFW_PP_BSS_AVAIL_OFF),
                           bss, sizeof(bss));

    snprintf(msg, sizeof(msg),
             "PPLUT_STILL v12t en=%d flags=%d/%d fn80=%d/%d haita=%d/%d luteff=%d/%d ipc=%d/%d bss[8,20..24]=%u,%u,%u,%u,%u,%u",
             enable, flag_ok, flag_ok + flag_fail,
             fn_ok, fn_ok + fn_fail,
             haita_ok, haita_ok + haita_fail,
             lut_ok, lut_ok + lut_fail,
             ipc_ok, ipc_ok + ipc_fail,
             (unsigned)bss[8], (unsigned)bss[20],
             (unsigned)bss[21], (unsigned)bss[22], (unsigned)bss[23], (unsigned)bss[24]);
    pm_emit_log(api, msg);
    return (flag_fail == 0 && fn_fail == 0 && haita_fail == 0 && lut_fail == 0 && ipc_fail == 0) ? 0 : -3;
}

static int diag_changed(const struct diag_snap *a, const struct diag_snap *b)
{
    if (a->sm != b->sm || a->gs != b->gs || a->pp != b->pp ||
        a->lg != b->lg || a->p7 != b->p7 || a->dl != b->dl || a->pa != b->pa ||
        memcmp(a->slots, b->slots, sizeof(a->slots)) != 0 ||
        a->shm_l3d_h != b->shm_l3d_h || a->shm_l3d_sz != b->shm_l3d_sz ||
        a->shm_reg_h != b->shm_reg_h || a->shm_reg_sz != b->shm_reg_sz)
        return 1;
    if (a->cp_ok != b->cp_ok)
        return 1;
    if (a->cp_ok) {
        if (a->cc_w0 != b->cc_w0 || a->cc_br != b->cc_br ||
            a->gam_w0 != b->gam_w0 || a->tz_w0 != b->tz_w0 || a->hv_w0 != b->hv_w0 ||
            a->lv_w0 != b->lv_w0 || a->pool_w0 != b->pool_w0 ||
            a->ulut_seq != b->ulut_seq ||
            memcmp(a->bp, b->bp, sizeof(a->bp)) != 0 ||
            memcmp(a->ulut, b->ulut, sizeof(a->ulut)) != 0 ||
            a->ibb[0] != b->ibb[0] || a->ibb[1] != b->ibb[1] ||
            a->g0_sh != b->g0_sh || a->g1_sh != b->g1_sh ||
            a->g0_out[0] != b->g0_out[0] || a->g1_out[0] != b->g1_out[0] ||
            memcmp(a->ml, b->ml, sizeof(a->ml)) != 0 || a->mlut_owner != b->mlut_owner ||
            memcmp(a->mon, b->mon, sizeof(a->mon)) != 0 ||
            memcmp(a->vc, b->vc, sizeof(a->vc)) != 0 ||
            memcmp(a->tz, b->tz, sizeof(a->tz)) != 0 ||
            a->lv[0] != b->lv[0] || a->lv[1] != b->lv[1] ||
            a->lv[2] != b->lv[2] || a->lv[14] != b->lv[14] ||
            ((a->lv[3] == 0u) != (b->lv[3] == 0u)) ||
            ((a->lv[5] == 0u) != (b->lv[5] == 0u)) ||
            ((a->lv[6] == 0u) != (b->lv[6] == 0u)) ||
            a->lv[7] != b->lv[7] || a->lv[9] != b->lv[9] ||
            a->lv[10] != b->lv[10] || a->lv[11] != b->lv[11] ||
            a->lv[22] != b->lv[22] || a->lv[23] != b->lv[23] ||
            a->lv[24] != b->lv[24] || a->lv[25] != b->lv[25] ||
            a->lv[26] != b->lv[26] || a->lv[27] != b->lv[27] ||
            a->lv[28] != b->lv[28] || a->lv[30] != b->lv[30] ||
            a->lv[31] != b->lv[31] || a->lv[32] != b->lv[32] ||
            a->lv[34] != b->lv[34] || a->lv[43] != b->lv[43] ||
            a->lv[51] != b->lv[51] || a->lv[52] != b->lv[52] ||
            a->lv_ext[2] != b->lv_ext[2] || a->lv_ext[3] != b->lv_ext[3] ||
            a->lv_ext[4] != b->lv_ext[4])
            return 1;
    }
    return 0;
}

#include "pplut_lut_diag.inc"

static uint8_t g_kprint_buf[CP_KPRINT_LEN];

static void dump_cp_kprint(const PilotApi *api, const char *tag)
{
    char msg[128];
    PilotStatus rc = PILOT_STATUS_OK;

    if (!api || !api->cp_mem || !api->cp_mem->read || !api->file || !api->file->write_bytes)
        return;

    for (uint32_t off = 0u; off < CP_KPRINT_LEN; off += 0x1000u) {
        rc = api->cp_mem->read(CP_KPRINT_VA + off, g_kprint_buf + off, 0x1000u);
        if (rc != PILOT_STATUS_OK)
            break;
    }
    if (rc == PILOT_STATUS_OK)
        rc = api->file->write_bytes(api->file, "cp_kprint.txt", g_kprint_buf, CP_KPRINT_LEN);
    snprintf(msg, sizeof(msg), "PPLUT_KPRINT_DUMP tag=%s rc=%d", tag, (int)rc);
    pm_emit_log(api, msg);
}

static void *boot_and_diag_worker(void *unused)
{
    const PilotApi *api = g_api;
    uint64_t base = g_appfw_base;
    struct diag_snap prev, cur;
    int has_prev = 0;
    int cp_ready = 0;
    uint32_t last_payload_seq = UINT32_MAX;
    uint32_t last_pp = 0xFFFFFFFFu;
    uint32_t last_slot = 0xFFFFFFFFu;
    uint32_t last_shm_h = 0xFFFFFFFFu;
    int rearm_lutgen = 0;
    uint32_t stuck_frame = 0u;
    uint32_t stuck_polls = 0u;
    uint32_t kprint_dumps = 0u;
    uint32_t last_dump_ms = 0u;

    (void)unused;
    if (!api || !base)
        return NULL;

    /* Wait for the CP color route to be readable before applying any patch. */
    if ((api->feature_flags & PILOT_FEATURE_CP_MEMORY) && api->cp_mem && api->cp_mem->read) {
        for (int tries = 0; tries < 100; ++tries) {
            uint8_t entry[sizeof(kCpCcEntryStock)];
            uint8_t gamma[sizeof(kCpGammaPatch)];
            if (api->cp_mem->read(CP_CC_ENTRY_VA, entry, sizeof(entry)) == PILOT_STATUS_OK &&
                (memcmp(entry, kCpCcEntryStock, sizeof(entry)) == 0 ||
                 (api->cp_mem->read(CP_GAM_PROBE_VA, gamma, sizeof(gamma)) == PILOT_STATUS_OK &&
                  memcmp(gamma, kCpGammaPatch, sizeof(gamma)) == 0))) {
                cp_ready = 1;
                break;
            }
            pm_sleep_ms(100u);
        }
    }

    if (cp_ready) {
        pm_sleep_ms(1500u);
        uint32_t sm = read_ap_u32(api, base, APPFW_SYSMODE_OFF);
        uint32_t pp = read_ap_u32(api, base, APPFW_PP_VAL_OFF);
        if (sm != 0xFFFFFFFFu && pp != 0xFFFFFFFFu) {
            pthread_mutex_lock(&g_lock);
            g_ap_sysmode = sm;
            g_ap_pp = pp;
            reconcile_cp_still_mode_locked(api, sm, pp);
            pthread_mutex_unlock(&g_lock);
        }
    } else {
        pm_emit_log(api, "PPLUT_STILL v12t cp_ready=0");
    }

    for (;;) {
        capture_diag(api, base, &cur);

        if (cp_ready && cur.sm != 0xFFFFFFFFu && cur.pp != 0xFFFFFFFFu) {
            pthread_mutex_lock(&g_lock);
            g_ap_sysmode = cur.sm;
            g_ap_pp = cur.pp;
            reconcile_cp_still_mode_locked(api, cur.sm, cur.pp);
            pthread_mutex_unlock(&g_lock);
        }

        /* LUT reload is now driven inside CP: the stub watches CP's own 0x4155 IPC
         * counter (bumped after AP finishes the .cube PCIe DMA), so no AP-side
         * pp_chg/pp_rearm timing guess is needed. */
        (void)rearm_lutgen;
        (void)last_pp;
        (void)last_slot;
        (void)last_shm_h;

        /* Complete deferred MLUT_SetHV restore once Tanzaku has drained. */
        if (cur.cp_ok && g_tz_crop_restore_pending &&
            (cur.tz[0] != 0x545A4D4Cu || (cur.tz[3] == 0u && cur.tz[28] == 0u))) {
            pthread_mutex_lock(&g_lock);
            if (g_tz_crop_restore_pending && (!g_cp_still_code_active || !g_tz_exp) &&
                apply_cp_tz_mode(api, g_tz_mode, 0) == 0) {
                g_tz_crop_restore_pending = 0;
            }
            pthread_mutex_unlock(&g_lock);
        }

        if (!has_prev) {
            log_diag(api, "boot", &cur);
            prev = cur;
            has_prev = 1;
        } else if (diag_changed(&prev, &cur)) {
            log_diag(api, "chg", &cur);
            prev = cur;
        }

        if (cur.cp_ok && cur.lv[0] == CP_LV_MAGIC) {
            if (cur.lv[35] == 1u) {
                if (cur.lv[44] == stuck_frame)
                    stuck_polls++;
                else {
                    stuck_frame = cur.lv[44];
                    stuck_polls = 1u;
                }
            } else {
                stuck_polls = 0u;
            }
            if ((stuck_polls >= 2u || cur.lv[18] != 0u) &&
                kprint_dumps < 3u && (cur.mono_ms - last_dump_ms) >= 3000u) {
                log_diag(api, stuck_polls >= 2u ? "stuck_pend" : "stuck_guard", &cur);
                dump_cp_kprint(api, stuck_polls >= 2u ? "stuck_pend" : "stuck_guard");
                last_dump_ms = cur.mono_ms;
                kprint_dumps++;
            }
        }

        /* Auto-reapply CP RAM patches if CP rebooted / woke from standby */
        if (cur.cp_ok && (cur.sm == 2u || cur.sm == 4u)) {
            int in_pplut = is_pplut_profile(cur.pp);
            if (in_pplut) {
                if (cur.ulut_seq != last_payload_seq && cur.ulut[0] &&
                    log_cp_lut_payload(api, base, &cur))
                    last_payload_seq = cur.ulut_seq;
            } else {
                last_payload_seq = UINT32_MAX;
            }
            int need_cc = (cur.cc_br == pm_rd_u32(kCpCcEntryStock, 0) || cur.gam_w0 == 0xB130u);
            int need_tz = in_pplut && (cur.tz_w0 == 0xF0CCu);
            int need_lv = in_pplut && (cur.lv_w0 == 0xF014u || cur.pool_w0 == 0xF247u);
            if (need_cc || need_tz || need_lv) {
                pthread_mutex_lock(&g_lock);
                int do_cc = (g_enabled && g_cp_still_code_active && g_cc_exp && need_cc);
                int do_tz = (g_enabled && g_cp_tz_active && g_tz_exp && need_tz);
                int do_lv = (g_enabled && g_cp_lv_active && g_lv_mode != 0 && need_lv);
                pthread_mutex_unlock(&g_lock);
                if (do_cc || do_tz || do_lv) {
                    pm_sleep_ms(1000u);
                    pthread_mutex_lock(&g_lock);
                    if (g_enabled && g_cc_exp && do_cc)
                        (void)apply_cp_cc_exp(api, 1);
                    if (g_enabled && g_tz_exp && do_tz) {
                        g_tz_installed = 0;
                        (void)apply_cp_tz_mlut(api, 1);
                    }
                    if (g_enabled && do_lv) {
                        g_lv_installed = 0;
                        (void)apply_cp_lv_mlut(api, 1);
                    }
                    pthread_mutex_unlock(&g_lock);
                }
            }
        } else {
            last_payload_seq = UINT32_MAX;
        }
        for (int i = 0; i < 12; ++i) {
            pm_sleep_ms(25u);
            uint32_t sm = read_ap_u32(api, base, APPFW_SYSMODE_OFF);
            uint32_t pp = read_ap_u32(api, base, APPFW_PP_VAL_OFF);
            if (cp_ready && sm != 0xFFFFFFFFu && pp != 0xFFFFFFFFu) {
                pthread_mutex_lock(&g_lock);
                if (sm != g_ap_sysmode || pp != g_ap_pp) {
                    g_ap_sysmode = sm;
                    g_ap_pp = pp;
                    char mode_msg[112];
                    snprintf(mode_msg, sizeof(mode_msg),
                             "PPLUT_STILL v12t mode sm=%u pp=%u", sm, pp);
                    pm_emit_log(api, mode_msg);
                }
                reconcile_cp_still_mode_locked(api, sm, pp);
                pthread_mutex_unlock(&g_lock);
            }
        }
    }
    return NULL;
}

static void on_toggle_changed(PilotUiOption *opt, void *user)
{
    int en = (opt && opt->value) ? 1 : 0;
    (void)user;

    pthread_mutex_lock(&g_lock);
    g_enabled = en;
    g_cp_runtime_failed = 0;
    g_cp_fail_sm = 0xFFFFFFFFu;
    g_cp_fail_pp = 0xFFFFFFFFu;
    (void)apply_state(g_api, en);
    if (en) {
        (void)apply_disp_exp(g_api, 1);
        g_cc_exp = 1;
        g_options[1].value = 1;
        g_tz_exp = 1;
        g_options[2].value = 1;
        if (g_lv_mode == 0) {
            g_lv_mode = 1;
            g_options[4].value = 1;
        }
        reconcile_cp_still_mode_locked(g_api, g_ap_sysmode, g_ap_pp);
    } else {
        (void)apply_cp_lv_mlut(g_api, 0);
        g_cp_still_code_active = 0;
        if (g_tz_installed)
            (void)apply_cp_tz_mlut(g_api, 0);
        (void)apply_cp_cc_exp(g_api, 0);
        g_cp_lv_active = 0;
        g_cp_tz_active = 0;
        g_tz_exp = 0;
        g_cc_exp = 0;
        g_options[1].value = 0;
        g_options[2].value = 0;
        (void)apply_disp_exp(g_api, 0);
    apply_sysmode_hook(g_api, 0);
    }
    pthread_mutex_unlock(&g_lock);
}

static void on_cc_exp_changed(PilotUiOption *opt, void *user)
{
    int en = (opt && opt->value) ? 1 : 0;
    int r;
    (void)user;

    pthread_mutex_lock(&g_lock);
    g_cc_exp = en;
    r = (g_enabled && g_cp_still_code_active) ? apply_cp_cc_exp(g_api, en) : 0;
    g_cc_exp = (r == 0) ? en : 0;
    if (r != 0 && opt)
        opt->value = 0;
    pthread_mutex_unlock(&g_lock);

    (void)pilot_ui_show_text((r == 0) ? (en ? "CP S-Log3: ON" : "CP S-Log3: OFF")
                                      : "CP S-Log3: FAIL", 2500u);
}

static void on_tz_exp_changed(PilotUiOption *opt, void *user)
{
    int en = (opt && opt->value) ? 1 : 0;
    int r = 0;
    (void)user;

    pthread_mutex_lock(&g_lock);
    g_tz_exp = en;
    if (g_enabled && g_cp_still_code_active) {
        if (en && is_pplut_profile(g_ap_pp)) {
            r = apply_cp_tz_mlut(g_api, 1);
            if (r == 0)
                g_cp_tz_active = 1;
        } else if (!en && (g_cp_tz_active || g_tz_installed)) {
            r = apply_cp_tz_mlut(g_api, 0);
            g_cp_tz_active = 0;
        }
    }
    g_tz_exp = (r == 0) ? en : 0;
    if (r != 0 && opt)
        opt->value = 0;
    pthread_mutex_unlock(&g_lock);

    (void)pilot_ui_show_text((r == 0) ? (en ? "Still 3D LUT: ON" : "Still 3D LUT: OFF")
                                      : "Still 3D LUT: FAIL", 2500u);
}

static void on_tz_mode_changed(PilotUiOption *opt, void *user)
{
    int md = (opt && opt->value >= 0 && opt->value < 6) ? (int)opt->value : 0;
    int r;
    char toast[96];
    (void)user;

    pthread_mutex_lock(&g_lock);
    g_tz_mode = md;
    r = (g_enabled && g_cp_still_code_active && g_tz_exp)
        ? apply_cp_tz_mode(g_api, g_tz_mode, 1) : 0;
    pthread_mutex_unlock(&g_lock);

    snprintf(toast, sizeof(toast), "Mode %s%s", kTzModeChoices[md], (r == 0) ? "" : " FAIL");
    (void)pilot_ui_show_text(toast, 2500u);
}

static void on_lv_mode_changed(PilotUiOption *opt, void *user)
{
    int md = (opt && opt->value >= 0 && opt->value < 3) ? (int)opt->value : 0;
    int r = 0;
    char toast[96];
    (void)user;

    pthread_mutex_lock(&g_lock);
    g_lv_mode = md;
    if (g_enabled && g_ap_sysmode == 2u && is_pplut_profile(g_ap_pp)) {
        if (md == 0) {
            r = apply_cp_lv_mlut(g_api, 0);
            g_cp_lv_active = 0;
        } else {
            r = apply_cp_lv_mlut(g_api, 1);
            if (r == 0) {
                g_cp_lv_active = 1;
                r = apply_cp_lv_mode(g_api, g_lv_mode);
            }
            if (r == 0)
                bump_cp_lv_lutgen(g_api, "ui_mode");
        }
    }
    pthread_mutex_unlock(&g_lock);

    snprintf(toast, sizeof(toast), "LV %s%s", kLvModeChoices[md], (r == 0) ? "" : " FAIL");
    (void)pilot_ui_show_text(toast, 2500u);
}

static void on_diag_snapshot(PilotUiOption *opt, void *user)
{
    struct diag_snap cur;
    char toast[128];

    (void)opt;
    (void)user;
    if (!g_api || !g_appfw_base)
        return;

    capture_diag(g_api, g_appfw_base, &cur);
    log_diag(g_api, "manual", &cur);
    dump_cp_kprint(g_api, "manual");

    if (cur.cp_ok) {
        snprintf(toast, sizeof(toast),
                 "pp=%u tz=%u/%u lv=%u/%u g=%u",
                 cur.pp, cur.tz[1], cur.tz[2], cur.lv[5], cur.lv[6], cur.lv[7]);
    } else {
        snprintf(toast, sizeof(toast), "sm=%u pp=%u p7=%u cp=%d",
                 cur.sm, cur.pp, cur.p7, cur.cp_rc);
    }
    (void)pilot_ui_show_text(toast, 4000u);
}

static PilotUiOption g_options[6] = {
    {
        .label     = "拍照 PPLUT1-4",
        .kind      = PILOT_UI_OPT_BOOL,
        .value     = 1,
        .on_change = on_toggle_changed,
    },
    {
        .label     = "CP S-Log3",
        .kind      = PILOT_UI_OPT_BOOL,
        .value     = 1,
        .on_change = on_cc_exp_changed,
    },
    {
        .label     = "拍照3D LUT",
        .kind      = PILOT_UI_OPT_BOOL,
        .value     = 1,
        .on_change = on_tz_exp_changed,
    },
    {
        .label        = "LUT调试模式",
        .kind         = PILOT_UI_OPT_ENUM,
        .value        = 0,
        .choices      = kTzModeChoices,
        .choice_count = 6u,
        .on_change    = on_tz_mode_changed,
    },
    {
        .label        = "取景3D LUT",
        .kind         = PILOT_UI_OPT_ENUM,
        .value        = 1,
        .choices      = kLvModeChoices,
        .choice_count = 3u,
        .on_change    = on_lv_mode_changed,
    },
    {
        .label       = "诊断快照",
        .kind        = PILOT_UI_OPT_ACTION,
        .action_text = "记录",
        .on_change   = on_diag_snapshot,
    },
};

__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api)
{
    pthread_t tid;
    pthread_attr_t attr;

    if (!pm_api_compatible(api, sizeof(PilotApi)))
        return PILOT_STATUS_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_lock);
    if (g_started) {
        pthread_mutex_unlock(&g_lock);
        return PILOT_STATUS_OK;
    }
    g_api = api;
    g_started = 1;
    g_enabled = 1;
    g_cc_exp = 1;
    g_tz_exp = 1;
    g_tz_mode = 0;
    g_lv_mode = 1;
    g_tz_installed = 0;
    g_lv_installed = 0;
    g_tz_crop_restore_pending = 0;
    g_lv_lut_gen = 1;
    g_cp_still_code_active = 0;
    g_cp_tz_active = 0;
    g_cp_lv_active = 0;
    g_cp_runtime_failed = 0;
    g_cp_fail_sm = 0xFFFFFFFFu;
    g_cp_fail_pp = 0xFFFFFFFFu;
    g_ap_sysmode = 0xFFFFFFFFu;
    g_ap_pp = 0xFFFFFFFFu;
    g_options[0].value = 1;
    g_options[1].value = 1;
    g_options[2].value = 1;
    g_options[3].value = 0;
    g_options[4].value = 1;

    (void)apply_state(api, 1);
    (void)apply_disp_exp(api, 1);
    apply_sysmode_hook(api, 1);

    (void)pilot_ui_register_options(MODULE_SO_NAME, g_options,
                                    sizeof(g_options) / sizeof(g_options[0]));

    if (g_appfw_base) {
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        (void)pthread_create(&tid, &attr, boot_and_diag_worker, NULL);
        pthread_attr_destroy(&attr);
    }

    pthread_mutex_unlock(&g_lock);
    return PILOT_STATUS_OK;
}
