/* Included by pilot_shutter_angle_ap.c. */

#define DRIVE_SEQUENCE_SLOT     0x04E42F90u
#define DRIVE_SEQUENCE_EXECUTE  0x0346796Cu
#define MENU_GROUP_MODEL        0x08D34960u
#define LENS_INFO_CP            0x016A4998u
#define LENS_DISTANCE_CP        0x01602BBEu
#define LENS_DISTANCE_FLAG_CP   0x01602C33u

enum InputTraceChoice { TRACE_READY, TRACE_DIAL, TRACE_AF, TRACE_MF };
typedef void (*DriveSequence)(void *sequence);

static atomic_int input_trace_busy;
static atomic_uint dial_samples_left;
static atomic_int trace_live_refresh;
static atomic_uint_fast64_t last_live_refresh;
static DriveSequence native_drive_sequence;

#include "pilot_shutter_source_trace.inc"

static uint64_t trace_time_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void trace_drive_sequence(void *sequence)
{
    if (!sequence || atomic_load(&dial_samples_left) == 0) {
        native_drive_sequence(sequence);
        return;
    }

    const uint8_t *data = sequence;
    int32_t steps = (int32_t)pm_rd_u32(data, 0x1c0);
    uint32_t type = pm_rd_u32(data, 0x1c4);
    native_drive_sequence(sequence);
    if (steps == 0)
        return;

    unsigned remaining = atomic_load(&dial_samples_left);
    while (remaining != 0 && !atomic_compare_exchange_weak(&dial_samples_left, &remaining, remaining - 1))
        ;
    if (remaining == 0)
        return;

    uint32_t mode = UINT32_MAX, group = UINT32_MAX;
    (void)pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode));
    (void)pilot->memory_read(appfw + MENU_GROUP_MODEL, &group, sizeof(group));
    uint64_t refresh = atomic_load(&last_live_refresh);
    uint64_t now = trace_time_ms();
    unsigned age = refresh && now >= refresh && now - refresh < 10000u
        ? (unsigned)(now - refresh) : 10000u;
    char line[128];
    snprintf(line, sizeof(line), "SDT steps=%d type=%u movie_mode=%u menu_group=%04x lv_age_ms=%u",
             steps, type, mode, group, age);
    log_line(line);
}

static void trace_dial(void)
{
    static const uint8_t expected[] = {
        0xfd, 0x7b, 0xbd, 0xa9, 0xfd, 0x03, 0x00, 0x91,
        0x01, 0xbc, 0x41, 0xb9, 0xa1, 0x23, 0x00, 0xb9,
        0x01, 0xc0, 0x41, 0xb9, 0x00, 0xc4, 0x41, 0xb9,
    };
    uint8_t actual[sizeof(expected)];
    if (pilot->memory_read(appfw + DRIVE_SEQUENCE_EXECUTE, actual, sizeof(actual)) != PILOT_STATUS_OK ||
        memcmp(actual, expected, sizeof(actual)) != 0) {
        log_line("SDT firmware signature mismatch");
        return;
    }
    if (!install_model_observer())
        return;
    DriveSequence hook = trace_drive_sequence;
    PilotStatus rc = pilot->memory_patch(appfw + DRIVE_SEQUENCE_SLOT, &native_drive_sequence,
                                          &hook, sizeof(hook));
    log_status("dial trace install", rc);
    if (rc != PILOT_STATUS_OK)
        return;
    atomic_store(&last_live_refresh, 0);
    atomic_store(&trace_live_refresh, 1);
    atomic_store(&source_samples_left, 48);
    atomic_store(&dial_samples_left, 48);
    log_line("SDT dial capture started");
    pm_sleep_ms(20000);
    atomic_store(&dial_samples_left, 0);
    atomic_store(&trace_live_refresh, 0);
    rc = pilot->memory_patch(appfw + DRIVE_SEQUENCE_SLOT, &hook, &native_drive_sequence, sizeof(hook));
    log_status("dial trace restore", rc);
    atomic_store(&source_samples_left, 0);
}

static void trace_focus(int mode)
{
    const char *label = mode == TRACE_AF ? "AF" : "MF";
    uint32_t previous = UINT32_MAX;
    for (unsigned tick = 0; tick < 100; ++tick) {
        uint8_t values[4], flag[4], lens[2], lens_flag[4];
        const struct {
            uint32_t address;
            uint8_t *output;
            size_t length;
        } reads[] = {
            {LENS_INFO_CP + 0x118u, values, sizeof(values)},
            {LENS_INFO_CP + 0x30u, flag, sizeof(flag)},
            {LENS_DISTANCE_CP, lens, sizeof(lens)},
            {LENS_DISTANCE_FLAG_CP - 3u, lens_flag, sizeof(lens_flag)},
        };
        for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); ++i) {
            PilotStatus rc = pilot->cp_mem->read(reads[i].address, reads[i].output, reads[i].length);
            if (rc != PILOT_STATUS_OK) {
                char line[80];
                snprintf(line, sizeof(line), "SFD read address=%08x status=%d", reads[i].address, rc);
                log_line(line);
                return;
            }
        }
        uint16_t distance = pm_rd_u16(values, 0);
        uint16_t source = pm_rd_u16(lens, 0);
        uint32_t state = distance | (uint32_t)flag[3] << 16 | (uint32_t)lens_flag[3] << 24;
        if (tick % 8 == 0 || state != previous || distance != source) {
            char line[132];
            snprintf(line, sizeof(line), "SFD %s tick=%u distance=%04x valid=%u source=%04x source_valid=%u ring=%04x",
                     label, tick, (unsigned)distance, (unsigned)flag[3],
                     (unsigned)source, (unsigned)lens_flag[3], (unsigned)pm_rd_u16(values, 2));
            log_line(line);
        }
        previous = state;
        pm_sleep_ms(200);
    }
    log_line("SFD focus capture done");
}

static void *input_trace_worker(void *arg)
{
    int choice = (int)(uintptr_t)arg;
    if (choice == TRACE_DIAL)
        trace_dial();
    else
        trace_focus(choice);
    atomic_store(&input_trace_busy, 0);
    return NULL;
}

static void select_input_trace(PilotUiOption *option, void *arg)
{
    (void)arg;
    int choice = option->value;
    option->value = TRACE_READY;
    if (choice < TRACE_DIAL || choice > TRACE_MF || atomic_exchange(&input_trace_busy, 1))
        return;
    pthread_t worker;
    if (pthread_create(&worker, NULL, input_trace_worker, (void *)(uintptr_t)choice) != 0) {
        atomic_store(&input_trace_busy, 0);
        log_line("SDT unable to start capture");
        return;
    }
    (void)pthread_detach(worker);
}

static const char *const input_trace_choices[] = {"Ready", "Dial 20 sec", "AF 20 sec", "MF 20 sec"};
