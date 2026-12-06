/* Included by pilot_shutter_angle_ap.c. */

#include "shutter_capture_rate.h"

#define SHUT_DRIVE_AP        0x034FE984u
#define VAR_SET_AP           0x02355A8Cu
#define VAR_MODEL_AP         0x08D373E8u
#define SHUT_DRIVE_CP        0x00349D54u
#define CP_MANUAL_TV_RESOLVE 0x0032221Cu
#define EC_RECORD            0x020115D8u
#define EC_ROUTE             0x019F0D18u
#define EC_ROUTE_GATE        0x019F06B4u
#define EC_SHUT_BANK         0x019F0818u
#define CP_SHUT_INPUT        0x015BF64Cu
#define MOVIE_FORMAT_AP      0x08D36024u
#define MOVIE_RATE_AP        0x08D36050u
#define SHOOT_SWITCH_AP      0x08D8D1D0u /* appFw getter 0x02F91248, Still/Movie/S&Q switch */
#define SQ_SHOOT_MODE_AP     0x08D3709Cu /* appFw getter 0x02F761A4, S&Q Motion/Time-lapse */
#define VIDEO_REGION_AP      0x08D3E19Cu
#define CP_CRANK_MODE        0x015BF6A8u /* SET_O_U_CRANK_MODE state, capture code at +1 */
#define MODE_TRANSITION      0x034096ECu
#define SEQ_MANAGER_AP       0x0328B434u
#define SEQ_RUNNING_AP       0x032C7694u

typedef void (*NativeShutDrive)(const int32_t request[3], int32_t *reply);
typedef void (*NativeVarMode)(uint32_t mode);

typedef struct {
    uint32_t sent, applied;
    uint32_t ap_mode, cp_mode, active_mode;
    uint16_t tv, bank, angle, denominator;
    uint16_t min_tv, max_tv;
    int eligible, valid, moving;
} VarSample;

static int var_movie_context(uint32_t *format)
{
    uint32_t mode, transition;
    if (pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode)) != PILOT_STATUS_OK ||
        mode != 3u)
        return 0;
    if (pilot->memory_read(appfw + MODE_TRANSITION, &transition, sizeof(transition)) != PILOT_STATUS_OK ||
        transition != 0xA9B67BFDu ||
        pilot->memory_read(appfw + MOVIE_FORMAT_AP, format, sizeof(*format)) != PILOT_STATUS_OK ||
        *format < 5u || *format > 10u)
        return 0;

    typedef int (*SequenceRunning)(void *, uint32_t);
    void *manager = ((ManagerFn)(appfw + SEQ_MANAGER_AP))();
    SequenceRunning running = (SequenceRunning)(appfw + SEQ_RUNNING_AP);
    return manager && !running(manager, 0x25u) && !running(manager, 0xCAu);
}

static const char *var_movie_profile(uint32_t *profile, ShutterCaptureRate *capture_rate)
{
    uint32_t format, shoot_switch;
    if (!var_movie_context(&format))
        return "movie_context";
    if (pilot->memory_read(appfw + SHOOT_SWITCH_AP, &shoot_switch, sizeof(shoot_switch)) != PILOT_STATUS_OK)
        return "shoot_switch_read";

    uint32_t rate;
    if (shoot_switch == 1u) {
        if (pilot->memory_read(appfw + MOVIE_RATE_AP + (format - 5u) * 0x18u,
                               &rate, sizeof(rate)) != PILOT_STATUS_OK ||
            !shutter_movie_rate(rate, capture_rate))
            return "movie_rate";
    } else if (shoot_switch == 2u) {
        uint32_t sq_mode;
        if (pilot->memory_read(appfw + SQ_SHOOT_MODE_AP, &sq_mode, sizeof(sq_mode)) != PILOT_STATUS_OK)
            return "sq_mode_read";
        if (sq_mode != 0u)
            return "sq_not_motion";

        uint8_t crank[4];
        uint32_t region;
        if (pilot->memory_read(appfw + VIDEO_REGION_AP, &region, sizeof(region)) != PILOT_STATUS_OK ||
            pilot->cp_mem->read(CP_CRANK_MODE, crank, sizeof(crank)) != PILOT_STATUS_OK ||
            !shutter_sq_rate(crank[1], region, capture_rate))
            return "sq_capture_rate";
        rate = 0x100u | (region << 9) | crank[1];
    } else {
        return "shoot_switch_not_movie";
    }
    *profile = (format << 16) | rate;
    return NULL;
}

static int var_firmware_matches(void)
{
    static const uint8_t ap_signature[] = {
        0xfd, 0x7b, 0xbb, 0xa9, 0xa2, 0x00, 0x80, 0x52,
        0xfd, 0x03, 0x00, 0x91, 0xf7, 0x1b, 0x00, 0xf9,
        0xf7, 0x03, 0x01, 0xaa, 0x01, 0x00, 0x40, 0xb9,
    };
    static const uint8_t cp_signature[] = {
        0x4f, 0xf2, 0x60, 0x3c, 0x90, 0xf9, 0x08, 0x10,
        0xc0, 0xf2, 0x5b, 0x1c, 0xdc, 0xf8, 0xec, 0x22,
        0x0a, 0x44, 0xcc, 0xf8, 0xec, 0x22, 0x43, 0x7a,
    };
    static const uint8_t setter_signature[] = {
        0xfd, 0x7b, 0xba, 0xa9, 0xfd, 0x03, 0x00, 0x91,
        0xf3, 0x53, 0x01, 0xa9, 0xb3, 0x43, 0x01, 0x91,
        0xf7, 0x1b, 0x00, 0xf9, 0xf7, 0x03, 0x00, 0x2a,
    };
    static const uint8_t target_signature[] = {
        0xb9, 0xf8, 0x46, 0x00, 0xb9, 0xf8, 0x06, 0x80,
        0x08, 0x90, 0xb9, 0xf8, 0x26, 0x00, 0x07, 0x90,
    };
    uint8_t ap_bytes[sizeof(ap_signature)], cp_bytes[sizeof(cp_signature)];
    uint8_t setter_bytes[sizeof(setter_signature)], target_bytes[sizeof(target_signature)];
    uint32_t manager, running;
    return pilot->memory_read(appfw + SHUT_DRIVE_AP, ap_bytes, sizeof(ap_bytes)) == PILOT_STATUS_OK &&
           memcmp(ap_signature, ap_bytes, sizeof(ap_bytes)) == 0 &&
           pilot->memory_read(appfw + VAR_SET_AP, setter_bytes, sizeof(setter_bytes)) == PILOT_STATUS_OK &&
           memcmp(setter_signature, setter_bytes, sizeof(setter_bytes)) == 0 &&
           pilot->memory_read(appfw + SEQ_MANAGER_AP, &manager, sizeof(manager)) == PILOT_STATUS_OK &&
           manager == 0xB00876A0u &&
           pilot->memory_read(appfw + SEQ_RUNNING_AP, &running, sizeof(running)) == PILOT_STATUS_OK &&
           running == 0xA9BA7BFDu &&
           pilot->cp_mem->read(SHUT_DRIVE_CP, cp_bytes, sizeof(cp_bytes)) == PILOT_STATUS_OK &&
           memcmp(cp_signature, cp_bytes, sizeof(cp_bytes)) == 0 &&
           pilot->cp_mem->read(CP_MANUAL_TV_RESOLVE, target_bytes, sizeof(target_bytes)) == PILOT_STATUS_OK &&
           memcmp(target_signature, target_bytes, sizeof(target_bytes)) == 0;
}

static int var_read_sample(VarSample *s, int report)
{
    uint32_t mode;
    if (pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode)) != PILOT_STATUS_OK || mode != 3u) {
        if (report)
            log_line("SVT movie mode unavailable");
        return 0;
    }
    if (pilot->memory_read(appfw + VAR_MODEL_AP, &s->ap_mode, sizeof(s->ap_mode)) != PILOT_STATUS_OK) {
        if (report)
            log_line("SVT AP Var. Shutter setting read failed");
        return 0;
    }

    uint8_t ec[0x824], route[8], gate[4], bank[8], input[20], exposure[4];
    const struct {
        uint32_t address;
        uint8_t *output;
        size_t size;
    } reads[] = {
        {EC_RECORD, ec, sizeof(ec)}, {EC_ROUTE, route, sizeof(route)},
        {EC_ROUTE_GATE, gate, sizeof(gate)}, {EC_SHUT_BANK, bank, sizeof(bank)},
        {CP_ANGLE, exposure, sizeof(exposure)}, {CP_SHUT_INPUT, input, sizeof(input)},
    };
    for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); ++i) {
        PilotStatus rc = pilot->cp_mem->read(reads[i].address, reads[i].output, reads[i].size);
        if (rc != PILOT_STATUS_OK) {
            if (report) {
                char line[88];
                snprintf(line, sizeof(line), "SVT read address=%08x status=%d", reads[i].address, rc);
                log_line(line);
            }
            return 0;
        }
    }

    s->sent = pm_rd_u32(input, 0);
    s->applied = pm_rd_u32(ec, 0x3a0);
    s->moving = ec[0x39c] != 0;
    s->tv = pm_rd_u16(ec, 0x78);
    s->max_tv = pm_rd_u16(ec, 0xa0);
    s->min_tv = pm_rd_u16(ec, 0xa2);
    s->bank = pm_rd_u16(bank, 6);
    s->angle = pm_rd_u16(exposure, 0);
    s->denominator = pm_rd_u16(exposure, 2);
    s->cp_mode = pm_rd_u32(input, 12);
    s->active_mode = pm_rd_u32(ec, 0x578);
    s->eligible = route[7] == 0 && gate[0] == 0 && pm_rd_u32(ec, 0x820) == 2 &&
                  pm_rd_u32(ec, 0x30c) == 1 && ec[0x481] == 1 && ec[0x68] == 1 &&
                  pm_rd_u32(ec, 0x5a8) == 0 && pm_rd_u32(input, 16) == 0 &&
                  pm_rd_u32(ec, 0x580) == 0;
    s->valid = s->eligible && s->ap_mode == 0u && s->cp_mode == 1u && s->active_mode == 1u;
    if (report && !s->eligible) {
        char line[176];
        snprintf(line, sizeof(line),
                 "SVT route selectors path=%u/%u/%u drive=%u manual=%u/%u mr=%u var=%u/%u rapid=%u/%u",
                 (unsigned)route[7], pm_rd_u32(ec, 0x820), (unsigned)gate[0],
                 pm_rd_u32(ec, 0x30c), (unsigned)ec[0x481], (unsigned)ec[0x68],
                 pm_rd_u32(ec, 0x5a8), pm_rd_u32(input, 12), pm_rd_u32(ec, 0x578),
                 pm_rd_u32(input, 16), pm_rd_u32(ec, 0x580));
        log_line(line);
    }
    return 1;
}

static int var_sample(VarSample *s)
{
    return var_read_sample(s, 1);
}

static void var_log_sample(const char *stage, const VarSample *s)
{
    char line[204];
    snprintf(line, sizeof(line),
             "SVT %s tv=%04x bank=%04x raw=%u denom=%u sent=%u applied=%u route=%d moving=%d var=%u/%u/%u",
             stage, (unsigned)s->tv, (unsigned)s->bank, (unsigned)s->angle,
             (unsigned)s->denominator, s->sent, s->applied, s->eligible, s->moving,
             s->ap_mode, s->cp_mode, s->active_mode);
    log_line(line);
}

static int var_set_mode_wait(VarSample *s, NativeVarMode set_mode, uint32_t target_ap_mode,
                             int (*cancelled)(void))
{
    const uint32_t expected_cp = target_ap_mode == 0u ? 1u : 0u;
    if (s->ap_mode == target_ap_mode && s->cp_mode == expected_cp &&
        s->active_mode == expected_cp && !s->moving && s->tv == s->bank)
        return 1;
    if (cancelled && cancelled())
        return 0;

    const uint32_t before = s->sent;
    /* AP model uses 0 for On and 1 for Off; CP mirrors as 1 and 0. */
    set_mode(target_ap_mode);
    log_line(target_ap_mode == 0u ? "SVT requested native Var. Shutter On"
                                  : "SVT requested native Var. Shutter Off");
    for (unsigned attempt = 0; attempt < 24u; ++attempt) {
        if (cancelled && cancelled()) {
            var_log_sample(target_ap_mode == 0u ? "enable cancelled" : "disable cancelled", s);
            return 0;
        }
        pm_sleep_ms(75);
        if (!var_sample(s))
            return 0;
        if (!s->eligible || s->sent != before || s->applied != before) {
            var_log_sample(target_ap_mode == 0u ? "enable interrupted" : "disable interrupted", s);
            return 0;
        }
        if (s->ap_mode == target_ap_mode && s->cp_mode == expected_cp &&
            s->active_mode == expected_cp && !s->moving && s->tv == s->bank) {
            var_log_sample(target_ap_mode == 0u ? "Var. Shutter On confirmed"
                                                : "Var. Shutter Off confirmed", s);
            return 1;
        }
    }
    var_log_sample(target_ap_mode == 0u ? "enable timeout" : "disable timeout", s);
    return 0;
}

static int var_disable(VarSample *s, NativeVarMode set_mode, int (*cancelled)(void))
{
    return var_set_mode_wait(s, set_mode, 1u, cancelled);
}

static int var_enable(VarSample *s, NativeVarMode set_mode, int (*cancelled)(void))
{
    return var_set_mode_wait(s, set_mode, 0u, cancelled);
}
