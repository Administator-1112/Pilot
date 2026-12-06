/* Lens distance while the camera's shutter half contact is held (A6700 FW 2.00). */
#include "pilot_canvas_internal.h"

#define FOCUS_DIST_WIDTH      148
#define FOCUS_DIST_HEIGHT      24
#define FOCUS_CP_VALID_WORD    0x016A49C8u
#define FOCUS_CP_DISTANCE      0x016A4AB0u
#define FOCUS_CP_LENS_DISTANCE 0x01602BBCu
#define FOCUS_CP_LENS_VALID    0x01602C30u
#define FOCUS_DIST_INFINITY    0x7FFFu

typedef struct {
    int held;
    u8 valid;
    u16 raw;
} FocusDistance;

static PilotPanel *g_focus_distance_panel;
static pthread_mutex_t g_focus_distance_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_focus_distance_enabled;
static int g_focus_input_ready;
static FocusDistance g_focus_distance;

static void focus_distance_format(u16 raw, char *text, size_t capacity)
{
    unsigned mantissa = raw & 0x0FFFu;
    int exponent = raw >> 12;
    if (exponent >= 8)
        exponent -= 16;

    /* LensSerialHalfFloat = mantissa * 10^exponent metres. */
    u64 mm = mantissa;
    for (int i = 0; i < exponent + 3; ++i)
        mm *= 10u;
    for (int i = exponent + 3; i < 0; ++i)
        mm /= 10u;

    if (mm < 5u) {
        snprintf(text, capacity, "<0.01m");
    } else if (mm < 9995u) {
        unsigned cm = (unsigned)((mm + 5u) / 10u);
        snprintf(text, capacity, "~%u.%02um", cm / 100u, cm % 100u);
    } else if (mm < 99950u) {
        unsigned dm = (unsigned)((mm + 50u) / 100u);
        snprintf(text, capacity, "~%u.%um", dm / 10u, dm % 10u);
    } else if (mm < 999500u) {
        snprintf(text, capacity, "~%um", (unsigned)((mm + 500u) / 1000u));
    } else if (mm < 99950000u) {
        unsigned hectometres = (unsigned)((mm + 50000u) / 100000u);
        snprintf(text, capacity, "~%u.%ukm", hectometres / 10u, hectometres % 10u);
    } else {
        snprintf(text, capacity, "~%ukm", (unsigned)((mm + 500000u) / 1000000u));
    }
}

static void draw_infinity(PilotCanvas *canvas, int x, int y, u32 color)
{
    static const char rows[][12] = {
        ".###...###.",
        "##.##.##.##",
        "#...###...#",
        "##.##.##.##",
        ".###...###.",
    };
    for (int row = 0; row < 5; ++row) {
        for (int col = 0; col < 11; ++col) {
            if (rows[row][col] == '#')
                pilot_canvas_fill_rect_v1(canvas, x + 2 * col, y + 2 * row, 2, 2,
                                          color, PILOT_CANVAS_BLEND_NONE);
        }
    }
}

static void focus_distance_render(PilotPanel *panel, PilotCanvas *canvas)
{
    (void)panel;
    pthread_mutex_lock(&g_focus_distance_lock);
    FocusDistance distance = g_focus_distance;
    pthread_mutex_unlock(&g_focus_distance_lock);

    pilot_canvas_begin_batch_v1(canvas);
    if (distance.held) {
        const u32 bg = 0xB0080B10u;
        const u32 fg = 0xFFF1F7FFu;
        if (distance.valid == 1 && distance.raw == FOCUS_DIST_INFINITY) {
            pilot_canvas_fill_rect_v1(canvas, FOCUS_DIST_WIDTH - 34, 0, 34, FOCUS_DIST_HEIGHT,
                                      bg, PILOT_CANVAS_BLEND_NONE);
            draw_infinity(canvas, FOCUS_DIST_WIDTH - 28, 7, fg);
        } else {
            char label[16] = "--";
            if (distance.valid == 1 && (distance.raw & 0x0FFFu) != 0)
                focus_distance_format(distance.raw, label, sizeof(label));
            int text_width = (int)strlen(label) * 12 - 2;
            int width = text_width + 12;
            int x = FOCUS_DIST_WIDTH - width;
            pilot_canvas_fill_rect_v1(canvas, x, 0, width, FOCUS_DIST_HEIGHT, bg,
                                      PILOT_CANVAS_BLEND_NONE);
            pilot_canvas_draw_osd_text_v1(canvas, x + 6, 5, 2, fg, 0, label);
        }
    }
    pilot_canvas_end_batch_v1(canvas);
}

static PilotStatus focus_firmware_check(void)
{
    static const u8 distance_writer[] = {
        0x90, 0xf8, 0xe5, 0x12, 0x88, 0xf8, 0x33, 0x10,
        0xb0, 0xf8, 0x86, 0x12, 0xa8, 0xf8, 0x18, 0x11,
    };
    u8 distance[sizeof(distance_writer)];
    PilotStatus rc = g_api->cp_mem->read(0x004D36BCu, distance, sizeof(distance));
    if (rc != PILOT_STATUS_OK)
        return rc;
    return memcmp(distance, distance_writer, sizeof(distance)) == 0
        ? PILOT_STATUS_OK : PILOT_STATUS_CONFLICT;
}

static void focus_distance_trace(int page, int attached, int held)
{
    static u64 next_log;
    static int previous_page = -1, previous_attached = -1, previous_s1 = -1;
    u64 now = canvas_now_ms();
    if (page == previous_page && attached == previous_attached &&
        held == previous_s1 && now < next_log)
        return;

    previous_page = page;
    previous_attached = attached;
    previous_s1 = held;
    next_log = now + 5000u;
    if (!page || !attached) {
        mlogf("CANVAS_FOCUS_TRACE page=%d attached=%d", page, attached);
        return;
    }

    u8 flags[4] = {0}, raw[4] = {0};
    u8 lens_flags[4] = {0}, lens_raw[4] = {0};
    PilotStatus flags_rc = g_api->cp_mem->read(FOCUS_CP_VALID_WORD, flags, sizeof(flags));
    PilotStatus raw_rc = g_api->cp_mem->read(FOCUS_CP_DISTANCE, raw, sizeof(raw));
    PilotStatus lens_flags_rc = g_api->cp_mem->read(FOCUS_CP_LENS_VALID, lens_flags,
                                                   sizeof(lens_flags));
    PilotStatus lens_raw_rc = g_api->cp_mem->read(FOCUS_CP_LENS_DISTANCE, lens_raw,
                                                 sizeof(lens_raw));
    mlogf("CANVAS_FOCUS_TRACE page=%d attached=%d key_held=%d "
          "pub_rc=%d/%d pub=%02x/%02x%02x lens_rc=%d/%d lens=%02x/%02x%02x",
          page, attached, held,
          flags_rc, raw_rc, flags[3], raw[1], raw[0],
          lens_flags_rc, lens_raw_rc, lens_flags[3], lens_raw[3], lens_raw[2]);
}

static FocusDistance focus_distance_read(int page, int attached, int mode)
{
    FocusDistance sample = {0};
    int held = (mode == 2) ? 1 : canvas_shutter_half_held();
    focus_distance_trace(page, attached, held);
    if (!page || !attached || !held)
        return sample;
    sample.held = 1;
    u8 flags[4], raw[4];
    if (g_api->cp_mem->read(FOCUS_CP_VALID_WORD, flags, sizeof(flags)) == PILOT_STATUS_OK &&
        g_api->cp_mem->read(FOCUS_CP_DISTANCE, raw, sizeof(raw)) == PILOT_STATUS_OK) {
        sample.valid = flags[3];
        sample.raw = (u16)(raw[0] | (u16)raw[1] << 8);
    }
    return sample;
}

void canvas_focus_distance_widget_init(void)
{
    if (g_focus_distance_panel)
        return;
    const PilotPanelDesc desc = {
        .id = "focus_distance",
        .default_x = CANVAS_SCREEN_W - FOCUS_DIST_WIDTH - 12,
        .default_y = 72,
        .w = FOCUS_DIST_WIDTH,
        .h = FOCUS_DIST_HEIGHT,
        .on_render = focus_distance_render,
    };
    g_focus_distance_panel = canvas_panel_register(&desc);
    g_focus_input_ready = canvas_install_shutter_input();
}

void canvas_focus_distance_widget_set_enabled(int mode, int invalidate)
{
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    pthread_mutex_lock(&g_focus_distance_lock);
    g_focus_distance_enabled = mode;
    if (!g_focus_distance_enabled)
        g_focus_distance = (FocusDistance){0};
    pthread_mutex_unlock(&g_focus_distance_lock);

    if (invalidate && g_focus_distance_panel)
        canvas_panel_invalidate(g_focus_distance_panel, 0);
}

int canvas_focus_distance_widget_is_enabled(void)
{
    pthread_mutex_lock(&g_focus_distance_lock);
    int mode = g_focus_distance_enabled;
    pthread_mutex_unlock(&g_focus_distance_lock);
    return mode;
}

void canvas_focus_distance_widget_tick(void)
{
    int mode = canvas_focus_distance_widget_is_enabled();
    if (!g_focus_distance_panel ||
        !g_api || !g_api->cp_mem || !g_api->cp_mem->read ||
        mode == 0 || (mode == 1 && !g_focus_input_ready))
        return;
    static int firmware;
    int page = canvas_pilot_page_visible();
    int attached = page && canvas_panel_any_attached();
    if (page && attached) {
        if (firmware == 0) {
            static u64 retry_after_ms;
            const u64 now = canvas_now_ms();
            if (now < retry_after_ms)
                return;
            PilotStatus rc = focus_firmware_check();
            if (rc == PILOT_STATUS_OK)
                firmware = 1;
            else if (rc == PILOT_STATUS_CONFLICT)
                firmware = -1;
            retry_after_ms = now + 1000u;
            mlogf("CANVAS_FOCUS firmware status=%d", rc);
        }
        if (firmware != 1)
            return;
    }
    FocusDistance next = focus_distance_read(page, attached, mode);

    pthread_mutex_lock(&g_focus_distance_lock);
    FocusDistance previous = g_focus_distance;
    int changed = g_focus_distance_enabled &&
        (previous.held != next.held || previous.valid != next.valid || previous.raw != next.raw);
    if (changed)
        g_focus_distance = next;
    pthread_mutex_unlock(&g_focus_distance_lock);

    if (changed) {
        static u64 logged_ms;
        const u64 now = canvas_now_ms();
        if (previous.held != next.held || previous.valid != next.valid || now - logged_ms >= 250u) {
            mlogf("CANVAS_FOCUS s1=%d valid=%u raw=%04x",
                  next.held, (unsigned)next.valid, (unsigned)next.raw);
            logged_ms = now;
        }
        canvas_panel_invalidate(g_focus_distance_panel, 0);
    }
}
