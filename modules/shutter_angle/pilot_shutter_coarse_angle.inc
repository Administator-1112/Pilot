/* Single-source-of-truth Shutter Angle controller and guardian.
 * Included by pilot_shutter_angle_ap.c. */

#include <dlfcn.h>
#include <errno.h>
#include <time.h>

#ifndef ANGLE_MIN_CDEG
#define ANGLE_MIN_CDEG          560u
#endif
#ifndef ANGLE_MAX_CDEG
#define ANGLE_MAX_CDEG          36000u
#endif
#ifndef ANGLE_DEFAULT_CDEG
#define ANGLE_DEFAULT_CDEG      18000u
#endif
#define COARSE_FALLBACK_MIN_TV  0x1000u
#define COARSE_FALLBACK_MAX_TV  0x1F00u
#define CP_MANUAL_SHUTTER_TV    (EC_SHUT_BANK + 6u)

/* CP D-cache-coherent write infrastructure:
 * - Path 1: CP UIPC v4/v3 data patch (works when CP UIPC maps DATA_START..DATA_END).
 * - Path 2: Persistent code-hold on CP_INSN_MANUAL_BANK_LOAD (`ldrh.w r8, [sb, #6]`)
 *   and CP_INSN_MANUAL_BANK12_LOAD (`ldrh.w r8, [sb, #0x12]`) -> `movw r8, #tv`.
 */
#define CP_INSN_MANUAL_BANK_LOAD   0x00322220u
#define CP_INSN_MANUAL_BANK12_LOAD 0x00322210u
#define CP_UIPC_ROUTE              0x90030001u
#define CP_UIPC_CMD                0x7Eu
#define CP_UIPC_VER_V3             3u
#define CP_UIPC_VER_V4             4u
#define CP_UIPC_STAT_VA            0x00C12FA0u
#define CP_UIPC_PROBE_VA           0x00C12FC0u
#define CP_UIPC_MAGIC              0x50544348u
#define CP_UIPC_BYTES              20u
#define CP_UIPC_V4_HDR_BYTES       8u
#define CP_UIPC_V4_ENT_BYTES       6u
#define CP_UIPC_ALLOC_TIMEOUT_MS   200
#define CP_UIPC_ACK_TIMEOUT_MS     100u

enum AngleStepMode {
    ANGLE_STEP_CINEMA = 0,
    ANGLE_STEP_5_DEG  = 1,
    ANGLE_STEP_15_DEG = 2,
};

enum CpWriteMode {
    CP_WRITE_AUTO      = 0,
    CP_WRITE_UIPC_V4   = 1,
    CP_WRITE_UIPC_V3   = 2,
    CP_WRITE_CODE_HOLD = 3,
};

typedef int (*CpOsalVallocFn)(uint32_t route, void **out_msg, uint32_t size, int32_t timeout);
typedef void (*CpOsalSetSrcFn)(void *msg, uint32_t src);
typedef int (*CpOsalSndFn)(uint32_t route, void *msg);
typedef int (*CpOsalFreeFn)(uint32_t route, void *msg);

static const uint8_t stock_manual_bank_load_insn[4]   = {0xB9u, 0xF8u, 0x06u, 0x80u};
static const uint8_t stock_manual_bank12_load_insn[4] = {0xB9u, 0xF8u, 0x12u, 0x80u};

static const unsigned cinema_angles_cdeg[] = {
    560u, 1125u, 2250u, 3000u, 4500u, 7200u, 8640u, 9000u, 12000u,
    14400u, 15000u, 17280u, 18000u, 21600u, 24000u, 27000u, 30000u, 36000u,
};

static pthread_mutex_t coarse_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t guardian_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t guardian_sync_once = PTHREAD_ONCE_INIT;
static int guardian_cond_monotonic;

static atomic_int coarse_firmware;
static atomic_int guardian_started;
static atomic_int cp_write_mode;
static atomic_int coarse_control_active;

static int cp_osal_resolved;
static CpOsalVallocFn cp_fn_valloc;
static CpOsalSetSrcFn cp_fn_set_src;
static CpOsalSndFn cp_fn_snd;
static CpOsalFreeFn cp_fn_free;
static uint32_t cp_uipc_seq = 0x53410000u;

/* Guardian-thread-only state for CP_WRITE_CODE_HOLD. */
static int cp_hold_active;
static uint16_t cp_hold_tv;
static uint8_t cp_hold_insn[4];

static unsigned desired_cdeg;
static uint32_t applied_profile;
static uint16_t applied_tv;
static unsigned applied_cdeg;
static uint32_t applied_sent;
static uint64_t applied_ms;
static int applied_valid;
static unsigned heal_retries;
static uint64_t last_heal_ms;

static int pending_apply;
static uint32_t pending_profile;
static uint16_t pending_tv;
static unsigned pending_cdeg;
static unsigned pending_seq;
static uintptr_t pending_caller;

static int config_dirty;
static uint64_t config_dirty_ms;
static int var_disabled_by_us;
static int pending_var_restore;

static void init_guardian_sync_once(void)
{
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&guardian_cond, &attr) == 0) {
            guardian_cond_monotonic = 1;
        }
        (void)pthread_condattr_destroy(&attr);
    }
}

static unsigned clamp_angle_cdeg(unsigned cdeg)
{
    if (cdeg < ANGLE_MIN_CDEG)
        return ANGLE_MIN_CDEG;
    if (cdeg > ANGLE_MAX_CDEG)
        return ANGLE_MAX_CDEG;
    return cdeg;
}

static unsigned abs_diff_u(unsigned a, unsigned b)
{
    return a >= b ? a - b : b - a;
}

static double angle_log2(double value)
{
    if (value <= 0.0)
        return 0.0;
    int octaves = 0;
    while (value < 1.0) {
        value *= 2.0;
        --octaves;
    }
    while (value >= 2.0) {
        value *= 0.5;
        ++octaves;
    }
    double x = (value - 1.0) / (value + 1.0);
    double x2 = x * x;
    double fractional = 2.8853900817779268 * x *
                        (1.0 + x2 * (1.0 / 3.0 +
                                     x2 * (1.0 / 5.0 +
                                           x2 * (1.0 / 7.0 + x2 / 9.0))));
    return (double)octaves + fractional;
}

static uint16_t angle_cdeg_to_tv(ShutterCaptureRate rate, unsigned angle_cdeg, const VarSample *s)
{
    unsigned cdeg = clamp_angle_cdeg(angle_cdeg);
    /* Sony Tv is APEX with 256 units/stop and 0x1000 at one second. */
    double raw = 4096.0 + 256.0 * angle_log2(shutter_reciprocal_seconds(rate, cdeg));
    int tv = (int)(raw + (raw >= 0.0 ? 0.5 : -0.5));

    int min_tv = COARSE_FALLBACK_MIN_TV;
    int max_tv = COARSE_FALLBACK_MAX_TV;
    if (s) {
        if (s->min_tv >= COARSE_FALLBACK_MIN_TV && s->min_tv <= 0x1E00u)
            min_tv = (int)s->min_tv;
        if (s->max_tv >= (uint16_t)min_tv && s->max_tv <= COARSE_FALLBACK_MAX_TV)
            max_tv = (int)s->max_tv;
    }
    if (tv < min_tv)
        tv = min_tv;
    if (tv > max_tv)
        tv = max_tv;
    return (uint16_t)tv;
}

static unsigned snap_cinema_if_close(unsigned cdeg)
{
    unsigned clamped = clamp_angle_cdeg(cdeg);
    const size_t n = sizeof(cinema_angles_cdeg) / sizeof(cinema_angles_cdeg[0]);
    for (size_t i = 0; i < n; ++i) {
        if (abs_diff_u(clamped, cinema_angles_cdeg[i]) <= 100u)
            return cinema_angles_cdeg[i];
    }
    return clamped;
}

static unsigned step_angle_cdeg(unsigned current_cdeg, int32_t steps, int step_mode)
{
    unsigned cur = clamp_angle_cdeg(current_cdeg);
    if (!steps)
        return cur;

    /* Positive dial steps mean faster shutter = smaller angle. */
    if (step_mode == ANGLE_STEP_5_DEG || step_mode == ANGLE_STEP_15_DEG) {
        int32_t unit = step_mode == ANGLE_STEP_5_DEG ? 500 : 1500;
        int32_t min_val = step_mode == ANGLE_STEP_5_DEG ? (int32_t)ANGLE_MIN_CDEG : 1500;
        int32_t base = ((int32_t)cur + unit / 2) / unit * unit;
        if (abs_diff_u(cur, (unsigned)base) <= 50u) {
            cur = (unsigned)base;
        } else if (steps > 0) {
            base = ((int32_t)cur / unit) * unit;
            if (base < min_val)
                base = min_val;
            cur = (unsigned)base;
            --steps;
        } else {
            base = (((int32_t)cur + unit - 1) / unit) * unit;
            if (base > (int32_t)ANGLE_MAX_CDEG)
                base = (int32_t)ANGLE_MAX_CDEG;
            cur = (unsigned)base;
            ++steps;
        }
        int64_t next = (int64_t)cur - (int64_t)steps * unit;
        if (next < min_val)
            next = min_val;
        if (next > (int64_t)ANGLE_MAX_CDEG)
            next = (int64_t)ANGLE_MAX_CDEG;
        return (unsigned)next;
    }

    const int n = (int)(sizeof(cinema_angles_cdeg) / sizeof(cinema_angles_cdeg[0]));
    int best_idx = 0;
    unsigned best_diff = abs_diff_u(cur, cinema_angles_cdeg[0]);
    for (int i = 1; i < n; ++i) {
        unsigned d = abs_diff_u(cur, cinema_angles_cdeg[i]);
        if (d < best_diff) {
            best_diff = d;
            best_idx = i;
        }
    }

    int target_idx;
    if (best_diff <= 25u) {
        target_idx = best_idx - steps;
    } else if (steps > 0) {
        int lt_idx = 0;
        for (int i = n - 1; i >= 0; --i) {
            if (cinema_angles_cdeg[i] < cur) {
                lt_idx = i;
                break;
            }
        }
        target_idx = lt_idx - (steps - 1);
    } else {
        int gt_idx = n - 1;
        for (int i = 0; i < n; ++i) {
            if (cinema_angles_cdeg[i] > cur) {
                gt_idx = i;
                break;
            }
        }
        target_idx = gt_idx + (-steps - 1);
    }

    if (target_idx < 0)
        target_idx = 0;
    if (target_idx >= n)
        target_idx = n - 1;
    return cinema_angles_cdeg[target_idx];
}

static int coarse_sample_ready(const VarSample *sample)
{
    return sample->eligible &&
           sample->tv >= COARSE_FALLBACK_MIN_TV && sample->tv <= COARSE_FALLBACK_MAX_TV;
}

static void commit_manual_bank_drive(int32_t *out_reply)
{
    int32_t reply = -1;
    const int32_t request[3] = {0, 0, 0};
    ((NativeShutDrive)(appfw + SHUT_DRIVE_AP))(request, &reply);
    if (out_reply)
        *out_reply = reply;
}

static int cp_resolve_osal(void)
{
    if (cp_osal_resolved)
        return 1;
    cp_fn_valloc = (CpOsalVallocFn)dlsym(RTLD_DEFAULT, "osal_valloc_msg_wait");
    cp_fn_set_src = (CpOsalSetSrcFn)dlsym(RTLD_DEFAULT, "osal_set_msg_src");
    cp_fn_snd = (CpOsalSndFn)dlsym(RTLD_DEFAULT, "osal_snd_msg");
    cp_fn_free = (CpOsalFreeFn)dlsym(RTLD_DEFAULT, "osal_free_msg");
    cp_osal_resolved = (cp_fn_valloc && cp_fn_snd && cp_fn_free) ? 1 : 0;
    return cp_osal_resolved;
}

static uint32_t cp_uipc_next_seq(void)
{
    uint32_t seq = ++cp_uipc_seq;
    if (seq == 0u)
        seq = ++cp_uipc_seq;
    return seq;
}

static PilotStatus cp_uipc_wait_ack(uint32_t seq, uint32_t *out_res)
{
    uint8_t st[16];
    uint64_t started = trace_time_ms();
    for (;;) {
        if (pilot->cp_mem->read(CP_UIPC_STAT_VA, st, sizeof(st)) == PILOT_STATUS_OK &&
            pm_rd_u32(st, 0) == CP_UIPC_MAGIC &&
            pm_rd_u32(st, 4) == seq) {
            if (out_res)
                *out_res = pm_rd_u32(st, 8);
            return PILOT_STATUS_OK;
        }
        uint64_t now = trace_time_ms();
        if (now >= started && now - started >= CP_UIPC_ACK_TIMEOUT_MS)
            break;
        pm_sleep_ms(1u);
    }
    return PILOT_STATUS_IO;
}

static int cp_uipc_probe(void)
{
    if (!cp_resolve_osal()) {
        log_line("SAC cp_uipc probe: no OSAL symbols -> code_hold");
        return CP_WRITE_CODE_HOLD;
    }

    void *msg = NULL;
    if (cp_fn_valloc(CP_UIPC_ROUTE, &msg, CP_UIPC_BYTES, CP_UIPC_ALLOC_TIMEOUT_MS) != 0 || !msg) {
        log_line("SAC cp_uipc probe: valloc failed -> code_hold");
        return CP_WRITE_CODE_HOLD;
    }
    if (cp_fn_set_src)
        cp_fn_set_src(msg, CP_UIPC_ROUTE);

    uint32_t seq = cp_uipc_next_seq();
    uint8_t *b = (uint8_t *)msg;
    memset(b, 0, CP_UIPC_BYTES);
    b[0] = CP_UIPC_CMD;
    b[1] = CP_UIPC_VER_V4;
    pm_wr_u32(b, 4, seq);
    pm_wr_u32(b, 8, CP_UIPC_PROBE_VA);
    pm_wr_u16(b, 12, 0u);
    pm_wr_u16(b, 14, 0u);
    pm_wr_u32(b, 16, seq);

    if (cp_fn_snd(CP_UIPC_ROUTE, msg) != 0) {
        (void)cp_fn_free(CP_UIPC_ROUTE, msg);
        log_line("SAC cp_uipc probe: snd failed -> code_hold");
        return CP_WRITE_CODE_HOLD;
    }

    uint32_t res = 0u;
    PilotStatus st = cp_uipc_wait_ack(seq, &res);
    char line[128];
    if (st != PILOT_STATUS_OK) {
        snprintf(line, sizeof(line), "SAC cp_uipc probe: ack err=%d -> code_hold", (int)st);
        log_line(line);
        return CP_WRITE_CODE_HOLD;
    }
    if (res == 7u) {
        log_line("SAC cp_uipc probe: v4 ready");
        return CP_WRITE_UIPC_V4;
    }
    if (res == 2u) {
        log_line("SAC cp_uipc probe: v3 ready");
        return CP_WRITE_UIPC_V3;
    }
    snprintf(line, sizeof(line), "SAC cp_uipc probe: res=%u -> code_hold", res);
    log_line(line);
    return CP_WRITE_CODE_HOLD;
}

static PilotStatus cp_uipc_write_u16(int mode, uint32_t addr, uint16_t expected,
                                     uint16_t value, uint32_t *out_res)
{
    if (out_res)
        *out_res = 0u;
    if (!cp_resolve_osal())
        return PILOT_STATUS_UNSUPPORTED;

    const uint32_t msg_bytes = (mode == CP_WRITE_UIPC_V4)
                                 ? (CP_UIPC_V4_HDR_BYTES + CP_UIPC_V4_ENT_BYTES + 2u)
                                 : CP_UIPC_BYTES;
    void *msg = NULL;
    if (cp_fn_valloc(CP_UIPC_ROUTE, &msg, msg_bytes, CP_UIPC_ALLOC_TIMEOUT_MS) != 0 || !msg)
        return PILOT_STATUS_IO;
    if (cp_fn_set_src)
        cp_fn_set_src(msg, CP_UIPC_ROUTE);

    uint32_t seq = cp_uipc_next_seq();
    uint8_t *b = (uint8_t *)msg;
    memset(b, 0, msg_bytes);
    if (mode == CP_WRITE_UIPC_V4) {
        b[0] = CP_UIPC_CMD;
        b[1] = CP_UIPC_VER_V4;
        pm_wr_u32(b, 4, seq);
        pm_wr_u32(b, 8, addr);
        pm_wr_u16(b, 12, 2u);
        pm_wr_u16(b, 14, value);
    } else {
        b[0] = CP_UIPC_CMD;
        b[1] = CP_UIPC_VER_V3;
        b[2] = 2u;
        pm_wr_u32(b, 4, addr);
        pm_wr_u32(b, 8, (uint32_t)expected);
        pm_wr_u32(b, 12, (uint32_t)value);
        pm_wr_u32(b, 16, seq);
    }

    if (cp_fn_snd(CP_UIPC_ROUTE, msg) != 0) {
        (void)cp_fn_free(CP_UIPC_ROUTE, msg);
        return PILOT_STATUS_IO;
    }

    uint32_t res = 0u;
    PilotStatus st = cp_uipc_wait_ack(seq, &res);
    if (out_res)
        *out_res = res;
    if (st != PILOT_STATUS_OK)
        return st;
    if (res == 0u)
        return PILOT_STATUS_OK;
    if (res == 3u)
        return PILOT_STATUS_RANGE;
    if (res == 4u)
        return PILOT_STATUS_CONFLICT;
    return PILOT_STATUS_IO;
}

static void encode_movw_r8(uint16_t imm16, uint8_t out[4])
{
    /* Thumb-2 MOV (immediate) T3: MOVW R8, #imm16. */
    uint16_t hw1 = (uint16_t)(0xF240u | (((imm16 >> 11) & 1u) << 10) | ((imm16 >> 12) & 0xFu));
    uint16_t hw2 = (uint16_t)((((imm16 >> 8) & 7u) << 12) | (8u << 8) | (imm16 & 0xFFu));
    pm_wr_u16(out, 0, hw1);
    pm_wr_u16(out, 2, hw2);
}

static PilotStatus cp_patch_movw_slot(uint32_t addr, const uint8_t stock_insn[4],
                                      const uint8_t expected[4], const uint8_t replacement[4])
{
    PilotStatus st = pilot->cp_mem->patch(addr, expected, replacement, 4u);
    if (st == PILOT_STATUS_CONFLICT) {
        uint8_t cur[4];
        if (pilot->cp_mem->read(addr, cur, sizeof(cur)) == PILOT_STATUS_OK) {
            uint16_t hw1 = pm_rd_u16(cur, 0);
            uint16_t hw2 = pm_rd_u16(cur, 2);
            if (memcmp(cur, stock_insn, 4u) == 0 ||
                ((hw1 & 0xFBF0u) == 0xF240u && (hw2 & 0x0F00u) == 0x0800u)) {
                st = pilot->cp_mem->patch(addr, cur, replacement, 4u);
            }
        }
    }
    return st;
}

static void release_cp_code_hold(const char *reason)
{
    if (!cp_hold_active)
        return;

    PilotStatus st6 = cp_patch_movw_slot(CP_INSN_MANUAL_BANK_LOAD,
                                         stock_manual_bank_load_insn,
                                         cp_hold_insn, stock_manual_bank_load_insn);
    if (st6 != PILOT_STATUS_OK) {
        pm_sleep_ms(10u);
        st6 = cp_patch_movw_slot(CP_INSN_MANUAL_BANK_LOAD,
                                 stock_manual_bank_load_insn,
                                 cp_hold_insn, stock_manual_bank_load_insn);
    }

    PilotStatus st12 = cp_patch_movw_slot(CP_INSN_MANUAL_BANK12_LOAD,
                                          stock_manual_bank12_load_insn,
                                          cp_hold_insn, stock_manual_bank12_load_insn);
    if (st12 != PILOT_STATUS_OK) {
        pm_sleep_ms(10u);
        st12 = cp_patch_movw_slot(CP_INSN_MANUAL_BANK12_LOAD,
                                  stock_manual_bank12_load_insn,
                                  cp_hold_insn, stock_manual_bank12_load_insn);
    }

    cp_hold_active = 0;
    cp_hold_tv = 0u;
    memset(cp_hold_insn, 0, sizeof(cp_hold_insn));

    char line[128];
    snprintf(line, sizeof(line),
             "SAC code_hold released reason=%s st6=%d st12=%d",
             reason ? reason : "unknown", (int)st6, (int)st12);
    log_line(line);
}

static PilotStatus cp_code_hold_tv(uint16_t target_tv, VarSample *out_after, int32_t *out_reply)
{
    uint8_t next_insn[4];
    encode_movw_r8(target_tv, next_insn);

    if (!cp_hold_active || cp_hold_tv != target_tv) {
        const uint8_t *exp6 = cp_hold_active ? cp_hold_insn : stock_manual_bank_load_insn;
        const uint8_t *exp12 = cp_hold_active ? cp_hold_insn : stock_manual_bank12_load_insn;
        PilotStatus st6 = cp_patch_movw_slot(CP_INSN_MANUAL_BANK_LOAD,
                                             stock_manual_bank_load_insn,
                                             exp6, next_insn);
        if (st6 != PILOT_STATUS_OK) {
            char line[128];
            snprintf(line, sizeof(line), "SAC code_hold patch6 failed tv=%04x st=%d",
                     (unsigned)target_tv, (int)st6);
            log_line(line);
            return st6;
        }

        PilotStatus st12 = cp_patch_movw_slot(CP_INSN_MANUAL_BANK12_LOAD,
                                              stock_manual_bank12_load_insn,
                                              exp12, next_insn);
        if (st12 != PILOT_STATUS_OK) {
            if (!cp_hold_active) {
                (void)cp_patch_movw_slot(CP_INSN_MANUAL_BANK_LOAD,
                                         stock_manual_bank_load_insn,
                                         next_insn, stock_manual_bank_load_insn);
            }
            char line[128];
            snprintf(line, sizeof(line), "SAC code_hold patch12 failed tv=%04x st=%d",
                     (unsigned)target_tv, (int)st12);
            log_line(line);
            return st12;
        }

        cp_hold_active = 1;
        cp_hold_tv = target_tv;
        memcpy(cp_hold_insn, next_insn, 4u);
    }

    int32_t reply = -1;
    commit_manual_bank_drive(&reply);
    if (out_reply)
        *out_reply = reply;

    VarSample after;
    memset(&after, 0, sizeof(after));
    int after_ok = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        pm_sleep_ms(10u);
        if (var_sample(&after)) {
            after_ok = 1;
            if (after.tv == target_tv)
                break;
        }
    }
    if (!after_ok)
        (void)var_sample(&after);
    if (out_after)
        *out_after = after;

    return PILOT_STATUS_OK;
}

static const char *cp_write_mode_name(int mode)
{
    switch (mode) {
    case CP_WRITE_UIPC_V4:
        return "uipc_v4";
    case CP_WRITE_UIPC_V3:
        return "uipc_v3";
    case CP_WRITE_CODE_HOLD:
        return "code_hold";
    default:
        return "auto";
    }
}

/* Executes ONLY on angle_guardian_worker outside coarse_lock so UIPC/cp_mem stays serialized. */
static PilotStatus write_cp_target_tv(uint16_t target_tv, uint16_t expected_bank,
                                      VarSample *out_after, int *out_mode,
                                      uint32_t *out_cp_res, int32_t *out_reply)
{
    int mode = atomic_load_explicit(&cp_write_mode, memory_order_relaxed);
    if (mode == CP_WRITE_AUTO) {
        mode = cp_uipc_probe();
        atomic_store_explicit(&cp_write_mode, mode, memory_order_release);
    }

    uint32_t cp_res = 0u;
    int32_t reply = -1;
    VarSample after;
    memset(&after, 0, sizeof(after));

    if (mode == CP_WRITE_UIPC_V4 || mode == CP_WRITE_UIPC_V3) {
        uint8_t df0 = 1u;
        if (pilot->cp_mem->read(EC_RECORD + 0xdf0u, &df0, sizeof(df0)) != PILOT_STATUS_OK)
            df0 = 1u;
        const uint32_t addrs[3] = {
            EC_SHUT_BANK + (df0 == 0u ? 0x12u : 0x06u),
            EC_SHUT_BANK + (df0 == 0u ? 0x32u : 0x26u),
            EC_SHUT_BANK + (df0 == 0u ? 0x52u : 0x46u),
        };

        PilotStatus st = cp_uipc_write_u16(mode, addrs[0], expected_bank, target_tv, &cp_res);
        if (st == PILOT_STATUS_OK && cp_res == 0u) {
            if (mode == CP_WRITE_UIPC_V4) {
                uint32_t sub_res = 0u;
                (void)cp_uipc_write_u16(mode, addrs[1], expected_bank, target_tv, &sub_res);
                (void)cp_uipc_write_u16(mode, addrs[2], expected_bank, target_tv, &sub_res);
            }
            commit_manual_bank_drive(&reply);
            for (unsigned i = 0; i < 8u; ++i) {
                pm_sleep_ms(10u);
                if (var_sample(&after) && after.tv == target_tv) {
                    if (out_after)
                        *out_after = after;
                    if (out_mode)
                        *out_mode = mode;
                    if (out_cp_res)
                        *out_cp_res = cp_res;
                    if (out_reply)
                        *out_reply = reply;
                    return PILOT_STATUS_OK;
                }
            }
            char line[144];
            snprintf(line, sizeof(line),
                     "SAC uipc write acked tv=%04x but sample.tv=%04x -> code_hold",
                     (unsigned)target_tv, (unsigned)after.tv);
            log_line(line);
            atomic_store_explicit(&cp_write_mode, CP_WRITE_CODE_HOLD, memory_order_release);
        } else {
            char line[144];
            snprintf(line, sizeof(line),
                     "SAC uipc write mode=%s st=%d res=%u tv=%04x -> code_hold",
                     cp_write_mode_name(mode), (int)st, cp_res, (unsigned)target_tv);
            log_line(line);
            if (cp_res == 3u || st == PILOT_STATUS_UNSUPPORTED)
                atomic_store_explicit(&cp_write_mode, CP_WRITE_CODE_HOLD, memory_order_release);
        }
    }

    PilotStatus hold_st = cp_code_hold_tv(target_tv, &after, &reply);
    if (out_after)
        *out_after = after;
    if (out_mode)
        *out_mode = CP_WRITE_CODE_HOLD;
    if (out_cp_res)
        *out_cp_res = cp_res;
    if (out_reply)
        *out_reply = reply;
    return hold_st;
}

static void set_applied_state_locked(uint32_t profile, uint16_t target_tv,
                                     unsigned target_cdeg, uint32_t sent, uint64_t now)
{
    desired_cdeg = target_cdeg;
    applied_profile = profile;
    applied_tv = target_tv;
    applied_cdeg = target_cdeg;
    applied_sent = sent;
    applied_ms = now;
    applied_valid = 1;
}

static void coarse_clear_target(void)
{
    pthread_mutex_lock(&coarse_lock);
    applied_valid = 0;
    pending_apply = 0;
    pthread_mutex_unlock(&coarse_lock);
}

static void coarse_mark_config_dirty_locked(void)
{
    config_dirty = 1;
    config_dirty_ms = trace_time_ms();
}

static void coarse_set_initial_cdeg(unsigned cdeg)
{
    pthread_mutex_lock(&coarse_lock);
    desired_cdeg = (cdeg >= ANGLE_MIN_CDEG && cdeg <= ANGLE_MAX_CDEG) ? cdeg : 0u;
    pthread_mutex_unlock(&coarse_lock);
}

static void coarse_get_persisted_state(unsigned *out_cdeg)
{
    pthread_mutex_lock(&coarse_lock);
    *out_cdeg = desired_cdeg >= ANGLE_MIN_CDEG && desired_cdeg <= ANGLE_MAX_CDEG
        ? desired_cdeg : ANGLE_DEFAULT_CDEG;
    pthread_mutex_unlock(&coarse_lock);
}

static unsigned coarse_get_display_cdeg(void)
{
    if (atomic_load_explicit(&coarse_firmware, memory_order_acquire) != 1 ||
        !atomic_load_explicit(&coarse_control_active, memory_order_acquire))
        return 0;

    /* The Angle control shows the requested setting while manual shutter control is active. */
    pthread_mutex_lock(&coarse_lock);
    unsigned cdeg = desired_cdeg;
    pthread_mutex_unlock(&coarse_lock);
    return cdeg;
}

static int queue_coarse_angle(int32_t steps, unsigned sequence, uintptr_t caller)
{
    if (!steps || !atomic_load_explicit(&show_angle, memory_order_relaxed) ||
        atomic_load_explicit(&coarse_firmware, memory_order_acquire) != 1)
        return 0;

    uint32_t profile;
    ShutterCaptureRate capture_rate;
    const char *blocked = var_movie_profile(&profile, &capture_rate);
    if (blocked) {
        char line[104];
        snprintf(line, sizeof(line), "SAC dial blocked seq=%u stage=%s", sequence, blocked);
        log_line(line);
        return 0;
    }

    VarSample current;
    if (!var_sample(&current) || !coarse_sample_ready(&current))
        return 0;

    if (steps > 8)
        steps = 8;
    if (steps < -8)
        steps = -8;

    uint64_t started = trace_time_ms();
    int step_mode = atomic_load_explicit(&angle_step_mode, memory_order_relaxed);
    pthread_mutex_lock(&coarse_lock);
    if (!atomic_load_explicit(&show_angle, memory_order_relaxed)) {
        pthread_mutex_unlock(&coarse_lock);
        return 0;
    }

    const int new_profile = !applied_valid || applied_profile != profile;
    if (new_profile && (current.moving || current.sent != current.applied)) {
        pthread_mutex_unlock(&coarse_lock);
        var_log_sample("dial waiting for settled profile", &current);
        return 1;
    }

    unsigned from_cdeg;
    if (desired_cdeg >= ANGLE_MIN_CDEG && desired_cdeg <= ANGLE_MAX_CDEG &&
        (new_profile || pending_apply ||
         current.tv == applied_tv ||
         (started >= applied_ms && started - applied_ms < 1000u))) {
        from_cdeg = desired_cdeg;
    } else if (current.angle > 0u && current.angle <= 20000u) {
        from_cdeg = clamp_angle_cdeg(current.angle * 50u);
    } else {
        from_cdeg = desired_cdeg >= ANGLE_MIN_CDEG && desired_cdeg <= ANGLE_MAX_CDEG
            ? desired_cdeg : ANGLE_DEFAULT_CDEG;
    }

    /* Angle mode: left increases the angle, right decreases it. */
    const unsigned target_cdeg = step_angle_cdeg(from_cdeg, -steps, step_mode);
    const uint16_t target_tv = angle_cdeg_to_tv(capture_rate, target_cdeg, &current);
    const int need_queue = pending_apply || current.tv != target_tv || current.bank != target_tv;

    set_applied_state_locked(profile, target_tv, target_cdeg, current.sent, started);
    atomic_store_explicit(&coarse_control_active, 1, memory_order_release);
    heal_retries = 0;
    coarse_mark_config_dirty_locked();
    if (need_queue) {
        pending_apply = 1;
        pending_profile = profile;
        pending_tv = target_tv;
        pending_cdeg = target_cdeg;
        pending_seq = sequence;
        pending_caller = caller;
        (void)pthread_cond_signal(&guardian_cond);
    }
    pthread_mutex_unlock(&coarse_lock);

    char line[224];
    snprintf(line, sizeof(line),
             "SAC dial caller=%08llx seq=%u steps=%d cdeg=%u->%u tv=%04x->%04x profile=%08x queued=%d elapsed_ms=%llu",
             (unsigned long long)caller, sequence, steps, from_cdeg, target_cdeg,
             (unsigned)current.tv, (unsigned)target_tv, profile, need_queue,
             (unsigned long long)(trace_time_ms() - started));
    log_line(line);
    return 1;
}

static int guardian_cancelled_on_off(void)
{
    return !atomic_load_explicit(&show_angle, memory_order_relaxed);
}

static int guardian_cancelled_on_enable(void)
{
    return atomic_load_explicit(&show_angle, memory_order_relaxed);
}

static void guardian_wait_locked(uint32_t wait_ms)
{
    if (pending_apply)
        return;

    struct timespec ts;
    clockid_t clk = guardian_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    if (clock_gettime(clk, &ts) != 0) {
        pthread_mutex_unlock(&coarse_lock);
        pm_sleep_ms(wait_ms);
        pthread_mutex_lock(&coarse_lock);
        return;
    }
    ts.tv_sec += (time_t)(wait_ms / 1000u);
    ts.tv_nsec += (long)(wait_ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    while (!pending_apply) {
        int rc = pthread_cond_timedwait(&guardian_cond, &coarse_lock, &ts);
        if (rc == ETIMEDOUT)
            break;
    }
}

static void *angle_guardian_worker(void *arg)
{
    (void)arg;
    uint32_t settle_profile = 0;
    uint16_t settle_tv = 0;
    uint16_t settle_angle = 0;
    unsigned settle_count = 0;

    for (;;) {
        int active = atomic_load_explicit(&show_angle, memory_order_relaxed);

        pthread_mutex_lock(&coarse_lock);
        guardian_wait_locked(active ? 200u : 500u);

        active = atomic_load_explicit(&show_angle, memory_order_relaxed);
        uint64_t now = trace_time_ms();
        int do_save = 0;
        int do_restore_var = 0;
        if (config_dirty && (!active || (now >= config_dirty_ms && now - config_dirty_ms >= 1000u))) {
            config_dirty = 0;
            do_save = 1;
        }
        if (!active) {
            pending_apply = 0;
            if (pending_var_restore)
                do_restore_var = 1;
        }
        pthread_mutex_unlock(&coarse_lock);

        check_refresh_hook();

        if (do_save)
            save_shutter_config();

        if (!active) {
            atomic_store_explicit(&coarse_control_active, 0, memory_order_release);
            settle_count = 0;
            int had_hold = cp_hold_active;
            release_cp_code_hold("speed_mode");
            if (do_restore_var) {
                uint32_t format;
                VarSample s;
                if (var_movie_context(&format) && var_read_sample(&s, 0) &&
                    s.eligible && !s.moving) {
                    if (s.tv != s.bank) {
                        if (had_hold)
                            commit_manual_bank_drive(NULL);
                    } else if (var_enable(&s, (NativeVarMode)(appfw + VAR_SET_AP),
                                          guardian_cancelled_on_enable)) {
                        pthread_mutex_lock(&coarse_lock);
                        pending_var_restore = 0;
                        var_disabled_by_us = 0;
                        pthread_mutex_unlock(&coarse_lock);
                    }
                }
            }
            continue;
        }

        uint32_t profile;
        ShutterCaptureRate capture_rate;
        if (var_movie_profile(&profile, &capture_rate)) {
            atomic_store_explicit(&coarse_control_active, 0, memory_order_release);
            settle_count = 0;
            coarse_clear_target();
            release_cp_code_hold("not_movie");
            continue;
        }

        VarSample s;
        if (!var_read_sample(&s, 0) || !s.eligible) {
            atomic_store_explicit(&coarse_control_active, 0, memory_order_release);
            settle_count = 0;
            coarse_clear_target();
            release_cp_code_hold("ineligible");
            continue;
        }

        /* Step A: Keep native Var. Shutter OFF while Angle mode is active. */
        if (s.ap_mode == 0u || s.cp_mode == 1u || s.active_mode == 1u) {
            atomic_store_explicit(&coarse_control_active, 0, memory_order_release);
            if (s.moving) {
                settle_count = 0;
                continue;
            }
            release_cp_code_hold("var_on");
            pthread_mutex_lock(&coarse_lock);
            var_disabled_by_us = 1;
            pending_var_restore = 0;
            applied_valid = 0;
            pthread_mutex_unlock(&coarse_lock);
            if (var_disable(&s, (NativeVarMode)(appfw + VAR_SET_AP), guardian_cancelled_on_off))
                settle_count = 0;
            continue;
        }

        atomic_store_explicit(&coarse_control_active, 1, memory_order_release);

        /* Priority path: Execute queued dial step on this single CP-writer thread. */
        int do_pending = 0;
        uint16_t req_tv = 0;
        unsigned req_cdeg = 0;
        unsigned req_seq = 0;
        uintptr_t req_caller = 0;
        pthread_mutex_lock(&coarse_lock);
        if (pending_apply) {
            if (pending_profile == profile) {
                do_pending = 1;
                req_tv = pending_tv;
                req_cdeg = pending_cdeg;
                req_seq = pending_seq;
                req_caller = pending_caller;
            }
            pending_apply = 0;
        }
        pthread_mutex_unlock(&coarse_lock);

        if (do_pending) {
            uint64_t t0 = trace_time_ms();
            VarSample after;
            int used_mode = CP_WRITE_AUTO;
            uint32_t cp_res = 0u;
            int32_t reply = -1;
            PilotStatus st = write_cp_target_tv(req_tv, s.bank, &after, &used_mode, &cp_res, &reply);

            pthread_mutex_lock(&coarse_lock);
            if (applied_valid && applied_profile == profile && applied_tv == req_tv) {
                applied_sent = after.sent;
                applied_ms = trace_time_ms();
            }
            pthread_mutex_unlock(&coarse_lock);

            char line[300];
            snprintf(line, sizeof(line),
                     "SAC apply caller=%08llx seq=%u method=%s fps=%u/%u cdeg=%u target_denom=%.3f cp_denom=%u tv=%04x->%04x(got=%04x,bank=%04x) res=%u reply=%d st=%d elapsed_ms=%llu",
                     (unsigned long long)req_caller, req_seq, cp_write_mode_name(used_mode),
                     capture_rate.numerator, capture_rate.denominator, req_cdeg,
                     shutter_reciprocal_seconds(capture_rate, req_cdeg), (unsigned)after.denominator,
                     (unsigned)s.tv, (unsigned)req_tv,
                     (unsigned)after.tv, (unsigned)after.bank, cp_res, reply, (int)st,
                     (unsigned long long)(trace_time_ms() - t0));
            log_line(line);
            continue;
        }

        if (!coarse_sample_ready(&s) || s.moving || s.sent != s.applied) {
            settle_count = 0;
            continue;
        }

        /* Step B: Reapply the requested angle when the capture profile changes. */
        pthread_mutex_lock(&coarse_lock);
        int need_profile = !applied_valid || applied_profile != profile;
        pthread_mutex_unlock(&coarse_lock);

        if (need_profile) {
            if (settle_profile == profile && settle_tv == s.tv && settle_angle == s.angle) {
                ++settle_count;
            } else {
                settle_profile = profile;
                settle_tv = s.tv;
                settle_angle = s.angle;
                settle_count = 1;
            }
            if (settle_count < 2u)
                continue;

            int need_apply = 0;
            uint16_t target_tv = s.tv;
            unsigned target_cdeg = 0;

            pthread_mutex_lock(&coarse_lock);
            if (!atomic_load_explicit(&show_angle, memory_order_relaxed) ||
                (applied_valid && applied_profile == profile)) {
                pthread_mutex_unlock(&coarse_lock);
                continue;
            }
            target_cdeg = desired_cdeg;
            if (target_cdeg < ANGLE_MIN_CDEG || target_cdeg > ANGLE_MAX_CDEG) {
                if (s.angle == 0u || s.angle > 20000u) {
                    pthread_mutex_unlock(&coarse_lock);
                    continue;
                }
                target_cdeg = snap_cinema_if_close(s.angle * 50u);
                coarse_mark_config_dirty_locked();
            }
            target_tv = angle_cdeg_to_tv(capture_rate, target_cdeg, &s);

            set_applied_state_locked(profile, target_tv, target_cdeg, s.sent, now);
            heal_retries = 0;
            if (!pending_apply && s.tv != target_tv)
                need_apply = 1;
            pthread_mutex_unlock(&coarse_lock);

            if (need_apply) {
                VarSample after;
                int used_mode = CP_WRITE_AUTO;
                uint32_t cp_res = 0u;
                int32_t reply = -1;
                PilotStatus st = write_cp_target_tv(target_tv, s.bank, &after, &used_mode, &cp_res, &reply);

                pthread_mutex_lock(&coarse_lock);
                if (applied_valid && applied_profile == profile && applied_tv == target_tv) {
                    applied_sent = after.sent;
                    applied_ms = trace_time_ms();
                }
                pthread_mutex_unlock(&coarse_lock);

                char line[275];
                snprintf(line, sizeof(line),
                         "SAC guardian recalc profile=%08x fps=%u/%u method=%s cdeg=%u target_denom=%.3f cp_denom=%u tv=%04x->%04x(got=%04x) res=%u reply=%d st=%d",
                         profile, capture_rate.numerator, capture_rate.denominator,
                         cp_write_mode_name(used_mode), target_cdeg,
                         shutter_reciprocal_seconds(capture_rate, target_cdeg), (unsigned)after.denominator,
                         (unsigned)s.tv, (unsigned)target_tv, (unsigned)after.tv,
                         cp_res, reply, (int)st);
                log_line(line);
            } else {
                char line[184];
                snprintf(line, sizeof(line),
                         "SAC guardian profile=%08x fps=%u/%u cdeg=%u target_denom=%.3f cp_denom=%u tv=%04x",
                         profile, capture_rate.numerator, capture_rate.denominator,
                         target_cdeg, shutter_reciprocal_seconds(capture_rate, target_cdeg),
                         (unsigned)s.denominator, (unsigned)s.tv);
                log_line(line);
            }
            continue;
        }

        /* Step C: Heal unexpected CP snap-back without fighting legitimate native steps. */
        int do_heal = 0;
        int do_sync_hold = 0;
        int do_log_clamp = 0;
        uint16_t heal_tv = 0;
        unsigned heal_cdeg = 0;
        unsigned retry_num = 0;
        uint16_t clamp_from_tv = 0;

        pthread_mutex_lock(&coarse_lock);
        if (!pending_apply && applied_valid && applied_profile == profile &&
            s.tv != applied_tv && (now < applied_ms || now - applied_ms >= 350u)) {
            if (s.sent != applied_sent) {
                if (s.angle > 0u && s.angle <= 20000u)
                    desired_cdeg = clamp_angle_cdeg(s.angle * 50u);
                applied_tv = s.tv;
                applied_cdeg = desired_cdeg;
                applied_sent = s.sent;
                applied_ms = now;
                heal_retries = 0;
                coarse_mark_config_dirty_locked();
                if (cp_hold_active) {
                    do_sync_hold = 1;
                    heal_tv = s.tv;
                }
            } else if (cp_hold_active && cp_hold_tv == applied_tv) {
                clamp_from_tv = applied_tv;
                applied_tv = s.tv;
                applied_ms = now;
                do_log_clamp = 1;
            } else if (heal_retries < 3u && (now < last_heal_ms || now - last_heal_ms >= 300u)) {
                do_heal = 1;
                heal_tv = applied_tv;
                heal_cdeg = applied_cdeg ? applied_cdeg : desired_cdeg;
                applied_ms = now;
                ++heal_retries;
                retry_num = heal_retries;
                last_heal_ms = now;
            }
        }
        pthread_mutex_unlock(&coarse_lock);

        if (do_sync_hold) {
            VarSample after;
            int32_t reply = -1;
            (void)cp_code_hold_tv(heal_tv, &after, &reply);
            pthread_mutex_lock(&coarse_lock);
            if (applied_valid && applied_profile == profile && applied_tv == heal_tv) {
                applied_sent = after.sent;
                applied_ms = trace_time_ms();
            }
            pthread_mutex_unlock(&coarse_lock);
        } else if (do_log_clamp) {
            char line[128];
            snprintf(line, sizeof(line), "SAC guardian clamped tv=%04x->%04x",
                     (unsigned)clamp_from_tv, (unsigned)s.tv);
            log_line(line);
        } else if (do_heal) {
            atomic_store_explicit(&cp_write_mode, CP_WRITE_CODE_HOLD, memory_order_release);
            VarSample after;
            int used_mode = CP_WRITE_CODE_HOLD;
            uint32_t cp_res = 0u;
            int32_t reply = -1;
            PilotStatus st = write_cp_target_tv(heal_tv, s.bank, &after, &used_mode, &cp_res, &reply);

            pthread_mutex_lock(&coarse_lock);
            if (applied_valid && applied_profile == profile && applied_tv == heal_tv) {
                applied_sent = after.sent;
                applied_ms = trace_time_ms();
            }
            pthread_mutex_unlock(&coarse_lock);

            char line[192];
            snprintf(line, sizeof(line),
                     "SAC guardian healed snap method=%s tv=%04x->%04x(got=%04x) cdeg=%u retry=%u res=%u reply=%d st=%d",
                     cp_write_mode_name(used_mode), (unsigned)s.tv, (unsigned)heal_tv,
                     (unsigned)after.tv, heal_cdeg, retry_num, cp_res, reply, (int)st);
            log_line(line);
        }
    }
    return NULL;
}

static void coarse_angle_activate(void)
{
    (void)pthread_once(&guardian_sync_once, init_guardian_sync_once);

    pthread_mutex_lock(&coarse_lock);
    pending_var_restore = 0;
    pthread_mutex_unlock(&coarse_lock);

    if (!atomic_load_explicit(&coarse_firmware, memory_order_acquire)) {
        int available = var_firmware_matches() && install_model_observer();
        atomic_store_explicit(&coarse_firmware, available ? 1 : -1, memory_order_release);
        if (!available) {
            log_line("SAC manual shutter bank or dial hook unavailable");
            return;
        }
    }
    if (atomic_load_explicit(&coarse_firmware, memory_order_acquire) == 1 &&
        !atomic_exchange(&guardian_started, 1)) {
        pthread_t worker;
        if (pthread_create(&worker, NULL, angle_guardian_worker, NULL) == 0)
            (void)pthread_detach(worker);
        else
            atomic_store(&guardian_started, 0);
    }
}

static void coarse_deactivate_to_speed(void)
{
    atomic_store_explicit(&coarse_control_active, 0, memory_order_release);
    pthread_mutex_lock(&coarse_lock);
    applied_valid = 0;
    pending_apply = 0;
    if (var_disabled_by_us)
        pending_var_restore = 1;
    config_dirty = 1;
    config_dirty_ms = trace_time_ms();
    (void)pthread_cond_signal(&guardian_cond);
    pthread_mutex_unlock(&coarse_lock);
}
