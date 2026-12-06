#define _GNU_SOURCE

#include "pilot_mod_util.h"
#include "pilot_compat.h"
#include "pilot_ui.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#define SHUTTER_VTABLE          0x04A048A8u
#define SHOW_SLOT               0x04A049F0u
#define SHOW_NATIVE             0x0199E208u
#define REFRESH_SLOT            0x04A04A00u
#define REFRESH_NATIVE          0x0199E0F0u
#define PREPARE_AP              0x0199D348u
#define VIEW_UPDATE             0x019A78E8u
#define SYSTEM_MODE             0x08D2E298u
#define SHUTTER_MOVIE_LIVE_GROUP 0x0535u
#define CP_MANAGER              0x0190903Cu
#define SEND_VIEW               0x01909224u
#define CP_ANGLE                0x016A4B2Au
#define CONFIG_FILE_NAME        "config.txt"
#define MAX_SHUTTER_WIDGETS     8u
#define ANGLE_MIN_CDEG          560u
#define ANGLE_MAX_CDEG          36000u
#define ANGLE_DEFAULT_CDEG      18000u

typedef void (*WidgetFn)(void *widget);
typedef void (*SetMode)(void *widget, int mode);
typedef void *(*ManagerFn)(void);
typedef void (*SendView)(void *manager, const void *message);

static const PilotApi *pilot;
static uintptr_t appfw;
static WidgetFn native_show;
static WidgetFn native_refresh;
static WidgetFn native_prepare_ap;
static WidgetFn native_view_update;
static ManagerFn native_cp_manager;
static SendView native_send_view;

static _Atomic unsigned angle_sample;
static _Atomic int show_angle;
static _Atomic int angle_step_mode;
static _Atomic int angle_view_active;
static atomic_int refresh_hook_ready;
static atomic_uint coarse_request_sequence;
static atomic_uint refresh_call_sequence;
static atomic_uint refresh_nested_sequence;
static atomic_uint_fast64_t refresh_diag_last_ms;
static atomic_uint_fast64_t refresh_nested_diag_last_ms;
static _Thread_local unsigned refresh_callback_depth;
static _Thread_local unsigned show_callback_depth;
static pthread_mutex_t view_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t hook_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    void *widget;
    uint32_t layout;
    uint32_t rect[4];
    unsigned last_cp_visible;
    uint64_t last_cp_hide_ms;
    uint64_t last_seen_ms;
    int ap_prepared;
    int cp_hidden;
    int active;
} ShutterWidgetSlot;

typedef struct {
    uintptr_t widget;
    uintptr_t child_vtable;
    uint32_t mode;
    uint32_t group;
    uint32_t layout;
    uint32_t size;
    uint32_t alternate_size;
    uint32_t flags;
    uint32_t reason;
    unsigned requested;
    unsigned cp_visible;
    unsigned live;
    unsigned angle_active;
} ViewSnapshot;

static ShutterWidgetSlot widget_slots[MAX_SHUTTER_WIDGETS];
static ViewSnapshot previous_view;
static int previous_view_valid;
static const char *previous_reject_reason;
static uintptr_t previous_reject_widget;
static uint32_t previous_reject_layout;
static uintptr_t previous_mismatch_widget;
static uintptr_t previous_mismatch_vtable;

static void log_line(const char *line)
{
    (void)pilot->mlog->print(pilot->mlog, line);
}

static void log_status(const char *stage, PilotStatus status)
{
    char line[112];
    snprintf(line, sizeof(line), "SVA %s status=%d", stage, status);
    log_line(line);
}

static int queue_coarse_angle(int32_t steps, unsigned sequence, uintptr_t caller);
static unsigned coarse_get_display_cdeg(void);
static void coarse_angle_activate(void);
static void coarse_deactivate_to_speed(void);
static void coarse_clear_target(void);
static void save_shutter_config(void);
static void show_shutter(void *opaque);
static void refresh_shutter(void *opaque);
static void sample_shutter_context(uint32_t mode, uint32_t group, unsigned read_errors);
static void sample_shutter_context_event(void);
static void check_refresh_hook(void);

#include "pilot_shutter_input_trace.inc"

static int send_cp_visibility(const uint8_t *widget, uint16_t visible)
{
    uint8_t message[0x60];
    memcpy(message, widget + 0x204u, sizeof(message));
    if (pm_rd_u16(message, 0) != 0x1001u || pm_rd_u16(message, 8) != 5u)
        return 0;
    pm_wr_u16(message, 0x0au, visible);
    void *manager = native_cp_manager();
    if (!manager)
        return 0;
    native_send_view(manager, message);
    return 1;
}

static int set_child_mode(uint8_t *child, int mode)
{
    const uintptr_t *table;
    memcpy(&table, child, sizeof(table));
    if (!table || table[0x150u / 8u] != (uintptr_t)native_view_update)
        return 0;
    ((SetMode)table[0x30u / 8u])(child, mode);
    return 1;
}

static void draw_angle_cdeg(uint8_t *child, unsigned cdeg)
{
    char text[24];
    if (cdeg % 100u == 0u)
        snprintf(text, sizeof(text), "%u\xC2\xB0", cdeg / 100u);
    else if (cdeg % 10u == 0u)
        snprintf(text, sizeof(text), "%u.%u\xC2\xB0", cdeg / 100u, (cdeg % 100u) / 10u);
    else
        snprintf(text, sizeof(text), "%u.%02u\xC2\xB0", cdeg / 100u, cdeg % 100u);

    uint8_t *param = child + 0x1d0u;
    unsigned visible = param[0x2cu];
    uint32_t rid = pm_rd_u32(param, 0x30u);
    uint32_t arg_count = pm_rd_u32(param, 0x328u);
    const char *native_text;
    const char *replacement = text;
    memcpy(&native_text, param + 0x38u, sizeof(native_text));
    param[0x2cu] = 1;
    pm_wr_u32(param, 0x30u, UINT32_MAX);
    memcpy(param + 0x38u, &replacement, sizeof(replacement));
    pm_wr_u32(param, 0x328u, 0);
    native_view_update(child);
    param[0x2cu] = visible;
    pm_wr_u32(param, 0x30u, rid);
    memcpy(param + 0x38u, &native_text, sizeof(native_text));
    pm_wr_u32(param, 0x328u, arg_count);
}

static ShutterWidgetSlot *find_widget_slot(void *widget)
{
    for (size_t i = 0; i < MAX_SHUTTER_WIDGETS; ++i) {
        if (widget_slots[i].widget == widget)
            return &widget_slots[i];
    }
    return NULL;
}

static ShutterWidgetSlot *find_or_alloc_widget_slot(void *widget, uint64_t now)
{
    ShutterWidgetSlot *free_slot = NULL;
    ShutterWidgetSlot *oldest_inactive = NULL;
    ShutterWidgetSlot *oldest_any = &widget_slots[0];

    for (size_t i = 0; i < MAX_SHUTTER_WIDGETS; ++i) {
        ShutterWidgetSlot *slot = &widget_slots[i];
        if (slot->widget == widget) {
            slot->last_seen_ms = now;
            return slot;
        }
        if (!slot->widget && !free_slot)
            free_slot = slot;
        if (!slot->active && (!oldest_inactive || slot->last_seen_ms < oldest_inactive->last_seen_ms))
            oldest_inactive = slot;
        if (slot->last_seen_ms < oldest_any->last_seen_ms)
            oldest_any = slot;
    }

    ShutterWidgetSlot *chosen = free_slot ? free_slot : (oldest_inactive ? oldest_inactive : oldest_any);
    memset(chosen, 0, sizeof(*chosen));
    chosen->widget = widget;
    chosen->last_seen_ms = now;
    return chosen;
}

static void update_global_angle_active(void)
{
    int any = 0;
    for (size_t i = 0; i < MAX_SHUTTER_WIDGETS; ++i) {
        if (widget_slots[i].widget && widget_slots[i].active) {
            any = 1;
            break;
        }
    }
    atomic_store_explicit(&angle_view_active, any, memory_order_relaxed);
}

static void log_activation_reject(const char *reason, uint8_t *widget, uint32_t layout)
{
    uintptr_t child_vtable = 0;
    memcpy(&child_vtable, widget + 0x5a0u, sizeof(child_vtable));
    if (previous_reject_reason && strcmp(previous_reject_reason, reason) == 0 &&
        previous_reject_widget == (uintptr_t)widget && previous_reject_layout == layout)
        return;

    char line[168];
    snprintf(line, sizeof(line),
             "SVA activation rejected reason=%s widget=%016llx layout=%08x child_vtable=%016llx",
             reason, (unsigned long long)(uintptr_t)widget, layout,
             (unsigned long long)child_vtable);
    log_line(line);
    previous_reject_reason = reason;
    previous_reject_widget = (uintptr_t)widget;
    previous_reject_layout = layout;
}

static void log_view_state(uint8_t *widget, uint32_t mode, uint32_t group, unsigned sample,
                           unsigned cp_visible, int requested, int live, unsigned reason)
{
    uint8_t *child = widget + 0x5a0u;
    ViewSnapshot current = {0};
    current.widget = (uintptr_t)widget;
    memcpy(&current.child_vtable, child, sizeof(current.child_vtable));
    current.mode = mode;
    current.group = group;
    current.layout = pm_rd_u32(widget, 0x264u);
    current.size = pm_rd_u32(widget, 0x214u);
    current.alternate_size = pm_rd_u32(widget, 0x218u);
    current.flags = (uint32_t)widget[0x2a4u] | ((uint32_t)widget[0x2b4u] << 8);
    current.reason = reason;
    current.requested = (unsigned)requested;
    current.cp_visible = cp_visible;
    current.live = (unsigned)live;
    current.angle_active = (unsigned)atomic_load_explicit(&angle_view_active,
                                                           memory_order_relaxed);

    if (previous_view_valid &&
        current.widget == previous_view.widget &&
        current.child_vtable == previous_view.child_vtable &&
        current.mode == previous_view.mode &&
        current.group == previous_view.group &&
        current.layout == previous_view.layout &&
        current.size == previous_view.size &&
        current.alternate_size == previous_view.alternate_size &&
        current.flags == previous_view.flags &&
        current.reason == previous_view.reason &&
        current.requested == previous_view.requested &&
        current.cp_visible == previous_view.cp_visible &&
        current.live == previous_view.live &&
        current.angle_active == previous_view.angle_active)
        return;
    previous_view = current;
    previous_view_valid = 1;

    char line[216];
    snprintf(line, sizeof(line),
             "SVA view req=%u active=%u sample=%u live=%u reason=%03x mode=%u group=%04x cp=%u flags=%u/%u size=%08x/%08x layout=%08x widget=%016llx child=%016llx",
             current.requested, current.angle_active, sample ? sample - 1u : UINT32_MAX, current.live,
             current.reason, current.mode, current.group, current.cp_visible,
             widget[0x2a4u], widget[0x2b4u],
             current.size, current.alternate_size, current.layout,
             (unsigned long long)current.widget,
             (unsigned long long)current.child_vtable);
    log_line(line);
}

static int check_vtable_slot(uintptr_t slot_offset, WidgetFn native_fn, WidgetFn hook_fn,
                             const char *label, int *previous_state)
{
    WidgetFn current = NULL;
    PilotStatus status = pilot->memory_read(appfw + slot_offset, &current, sizeof(current));
    int installed = status == PILOT_STATUS_OK && current == hook_fn;
    if (status == PILOT_STATUS_OK && !installed && current == native_fn) {
        WidgetFn replacement = hook_fn;
        PilotStatus patch_status = pilot->memory_patch(appfw + slot_offset, &native_fn,
                                                       &replacement, sizeof(replacement));
        char stage[48];
        snprintf(stage, sizeof(stage), "%s hook rearm", label);
        log_status(stage, patch_status);
        if (patch_status == PILOT_STATUS_OK) {
            status = pilot->memory_read(appfw + slot_offset, &current, sizeof(current));
            installed = status == PILOT_STATUS_OK && current == hook_fn;
        }
    }
    int state = status == PILOT_STATUS_OK ? installed : -1;
    if (state != *previous_state) {
        char line[184];
        snprintf(line, sizeof(line),
                 "SVA %s hook status=%d installed=%d current=%016llx expected=%016llx",
                 label, status, installed, (unsigned long long)(uintptr_t)current,
                 (unsigned long long)(uintptr_t)hook_fn);
        log_line(line);
        *previous_state = state;
    }
    return state == 1;
}

static void check_refresh_hook(void)
{
    static int previous_refresh_state = -2;
    static int previous_show_state = -2;
    if (!atomic_load_explicit(&refresh_hook_ready, memory_order_acquire))
        return;

    pthread_mutex_lock(&hook_lock);
    int refresh_ok = check_vtable_slot(REFRESH_SLOT, native_refresh, refresh_shutter,
                                       "refresh", &previous_refresh_state);
    (void)check_vtable_slot(SHOW_SLOT, native_show, show_shutter,
                            "show", &previous_show_state);
    pthread_mutex_unlock(&hook_lock);
    if (!refresh_ok)
        atomic_store_explicit(&angle_view_active, 0, memory_order_relaxed);
}

static void handle_shutter_widget_locked(uint8_t *widget, int just_shown,
                                         int native_changed_layout_or_rect,
                                         int angle_requested, uint32_t mode, uint32_t group,
                                         int mode_read, int group_read)
{
    uintptr_t vtable = 0;
    memcpy(&vtable, widget, sizeof(vtable));
    if (vtable != appfw + SHUTTER_VTABLE) {
        ShutterWidgetSlot *stale = find_widget_slot(widget);
        if (stale && stale->active) {
            if (previous_mismatch_widget != (uintptr_t)widget ||
                previous_mismatch_vtable != vtable) {
                char line[144];
                snprintf(line, sizeof(line),
                         "SVA active widget type changed req=%d widget=%016llx old=%016llx new=%016llx",
                         angle_requested, (unsigned long long)(uintptr_t)widget,
                         (unsigned long long)(appfw + SHUTTER_VTABLE),
                         (unsigned long long)vtable);
                log_line(line);
                previous_mismatch_widget = (uintptr_t)widget;
                previous_mismatch_vtable = vtable;
            }
            stale->active = 0;
            stale->ap_prepared = 0;
            stale->cp_hidden = 0;
            update_global_angle_active();
        }
        return;
    }
    previous_mismatch_widget = 0;
    previous_mismatch_vtable = 0;

    uint64_t now = trace_time_ms();
    ShutterWidgetSlot *slot = find_or_alloc_widget_slot(widget, now);
    uint32_t layout = pm_rd_u32(widget, 0x264u);
    uint32_t rect[4] = {
        pm_rd_u32(widget, 0x268u),
        pm_rd_u32(widget, 0x26cu),
        pm_rd_u32(widget, 0x270u),
        pm_rd_u32(widget, 0x274u),
    };
    unsigned cp_visible = pm_rd_u16(widget, 0x20eu);

    if (just_shown || native_changed_layout_or_rect ||
        slot->layout != layout ||
        memcmp(slot->rect, rect, sizeof(rect)) != 0 ||
        slot->last_cp_visible != cp_visible) {
        slot->cp_hidden = 0;
        if (just_shown)
            slot->ap_prepared = 0;
    }

    uint8_t *child = widget + 0x5a0u;
    int native_live = angle_requested && mode_read && mode == 3u &&
        cp_visible == 1u && widget[0x2a4u] && widget[0x2b4u];

    unsigned sampled = 0;
    unsigned display_cdeg = 0;
    if (native_live) {
        uint8_t raw[2];
        if (pilot->cp_mem->read(CP_ANGLE, raw, sizeof(raw)) == PILOT_STATUS_OK) {
            unsigned half_degrees = pm_rd_u16(raw, 0);
            if (half_degrees > 0u && half_degrees <= 20000u)
                sampled = half_degrees + 1u;
        }
        atomic_store_explicit(&angle_sample, sampled, memory_order_relaxed);
        display_cdeg = coarse_get_display_cdeg();
        if (!display_cdeg && sampled)
            display_cdeg = (sampled - 1u) * 50u;
    }

    int display_enabled = angle_requested && display_cdeg > 0u;
    unsigned reason = (!display_enabled ? 1u : 0u) |
        (!mode_read || mode != 3u ? 2u : 0u) |
        (cp_visible != 1u ? 4u : 0u) |
        (!widget[0x2a4u] ? 8u : 0u) |
        (!widget[0x2b4u] ? 16u : 0u) |
        (pm_rd_u32(widget, 0x214u) != ((446u << 16) | 4u) ? 32u : 0u) |
        (pm_rd_u32(widget, 0x218u) != ((32u << 16) | 18u) ? 64u : 0u) |
        (!mode_read ? 128u : 0u) |
        (angle_requested && (!group_read || group != SHUTTER_MOVIE_LIVE_GROUP) ? 256u : 0u);
    log_view_state(widget, mode, group, sampled, cp_visible, angle_requested, native_live, reason);
    if (native_live)
        atomic_store_explicit(&last_live_refresh, now, memory_order_relaxed);

    if (!display_enabled || !native_live) {
        if (slot->active) {
            slot->active = 0;
            slot->ap_prepared = 0;
            slot->cp_hidden = 0;
            (void)set_child_mode(child, 3);
            if (send_cp_visibility(widget, (uint16_t)cp_visible))
                log_line("SVA native speed restored");
            else
                log_line("SVA native restore request rejected");
        }
        slot->layout = layout;
        memcpy(slot->rect, rect, sizeof(rect));
        slot->last_cp_visible = cp_visible;
        update_global_angle_active();
        return;
    }

    if (!slot->ap_prepared || slot->layout != layout) {
        if (!pm_rd_u32(widget, 0x2b8u)) {
            log_activation_reject("missing native AP shutter value", widget, layout);
            slot->active = 0;
            update_global_angle_active();
            return;
        }
        if (!set_child_mode(child, 3)) {
            log_activation_reject("unexpected AP child type", widget, layout);
            slot->active = 0;
            update_global_angle_active();
            return;
        }
        widget[0x2b4u] = 0;
        native_prepare_ap(widget);
        widget[0x2b4u] = 1;
        slot->ap_prepared = 1;
        slot->layout = layout;
        if (!slot->active)
            log_line("SVA angle view active");
    }

    if (!slot->cp_hidden || now < slot->last_cp_hide_ms || now - slot->last_cp_hide_ms >= 1000u) {
        if (!send_cp_visibility(widget, 0)) {
            (void)set_child_mode(child, 3);
            log_activation_reject("CP visibility request", widget, layout);
            slot->active = 0;
            slot->ap_prepared = 0;
            slot->cp_hidden = 0;
            update_global_angle_active();
            return;
        }
        slot->cp_hidden = 1;
        slot->last_cp_hide_ms = now;
    }

    memcpy(slot->rect, rect, sizeof(rect));
    slot->last_cp_visible = cp_visible;

    /* Native refresh/show can revert AP child visibility; reassert on every pass. */
    if (!set_child_mode(child, 0)) {
        log_activation_reject("child mode reset", widget, layout);
        (void)set_child_mode(child, 3);
        (void)send_cp_visibility(widget, (uint16_t)cp_visible);
        slot->active = 0;
        slot->ap_prepared = 0;
        slot->cp_hidden = 0;
        update_global_angle_active();
        return;
    }
    draw_angle_cdeg(child, display_cdeg);
    previous_reject_reason = NULL;
    slot->active = 1;
    update_global_angle_active();
}

static void show_shutter(void *opaque)
{
    if (show_callback_depth) {
        native_show(opaque);
        return;
    }
    show_callback_depth = 1;
    native_show(opaque);

    if (!opaque) {
        show_callback_depth = 0;
        return;
    }

    int angle_requested = atomic_load_explicit(&show_angle, memory_order_relaxed);
    int trace_enabled = atomic_load_explicit(&trace_live_refresh, memory_order_relaxed);
    uint32_t mode = 0;
    uint32_t group = UINT32_MAX;
    int mode_read = !(angle_requested || trace_enabled) ||
        pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode)) == PILOT_STATUS_OK;
    int group_read = !(angle_requested || trace_enabled) ||
        pilot->memory_read(appfw + MENU_GROUP_MODEL, &group, sizeof(group)) == PILOT_STATUS_OK;

    pthread_mutex_lock(&view_lock);
    handle_shutter_widget_locked((uint8_t *)opaque, 1, 1, angle_requested, mode, group,
                                 mode_read, group_read);
    pthread_mutex_unlock(&view_lock);
    show_callback_depth = 0;
}

static void refresh_shutter(void *opaque)
{
    unsigned call_sequence = atomic_fetch_add_explicit(&refresh_call_sequence, 1u,
                                                        memory_order_relaxed) + 1u;
    if (refresh_callback_depth) {
        unsigned nested = atomic_fetch_add_explicit(&refresh_nested_sequence, 1u,
                                                    memory_order_relaxed) + 1u;
        uint64_t now = trace_time_ms();
        uint64_t previous = atomic_load_explicit(&refresh_nested_diag_last_ms,
                                                  memory_order_relaxed);
        if (!previous || now < previous || now - previous >= 1000u) {
            if (atomic_compare_exchange_strong_explicit(&refresh_nested_diag_last_ms, &previous, now,
                                                        memory_order_relaxed,
                                                        memory_order_relaxed)) {
                char line[144];
                snprintf(line, sizeof(line),
                         "SVA refresh nested skipped call=%u nested=%u widget=%016llx",
                         call_sequence, nested, (unsigned long long)(uintptr_t)opaque);
                log_line(line);
            }
        }
        return;
    }

    refresh_callback_depth = 1;
    uint64_t started = trace_time_ms();

    int had_shutter_vtable = 0;
    uint32_t before_layout = 0;
    uint32_t before_rect[4] = {0};
    unsigned before_cp_visible = 0;
    if (opaque) {
        const uint8_t *w = (const uint8_t *)opaque;
        uintptr_t pre_vt = 0;
        memcpy(&pre_vt, w, sizeof(pre_vt));
        if (pre_vt == appfw + SHUTTER_VTABLE) {
            had_shutter_vtable = 1;
            before_layout = pm_rd_u32(w, 0x264u);
            before_rect[0] = pm_rd_u32(w, 0x268u);
            before_rect[1] = pm_rd_u32(w, 0x26cu);
            before_rect[2] = pm_rd_u32(w, 0x270u);
            before_rect[3] = pm_rd_u32(w, 0x274u);
            before_cp_visible = pm_rd_u16(w, 0x20eu);
        }
    }

    native_refresh(opaque);

    int angle_requested = atomic_load_explicit(&show_angle, memory_order_relaxed);
    int trace_enabled = atomic_load_explicit(&trace_live_refresh, memory_order_relaxed);
    uint32_t mode = 0;
    uint32_t group = UINT32_MAX;
    int mode_read = !(angle_requested || trace_enabled) ||
        pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode)) == PILOT_STATUS_OK;
    int group_read = !(angle_requested || trace_enabled) ||
        pilot->memory_read(appfw + MENU_GROUP_MODEL, &group, sizeof(group)) == PILOT_STATUS_OK;
    if (angle_requested) {
        unsigned read_errors = (!mode_read ? 1u : 0u) | (!group_read ? 2u : 0u);
        sample_shutter_context(mode, group, read_errors);
    }
    if (!opaque) {
        refresh_callback_depth = 0;
        return;
    }

    int native_changed = 0;
    if (had_shutter_vtable) {
        const uint8_t *w = (const uint8_t *)opaque;
        uintptr_t post_vt = 0;
        memcpy(&post_vt, w, sizeof(post_vt));
        if (post_vt == appfw + SHUTTER_VTABLE) {
            native_changed = pm_rd_u32(w, 0x264u) != before_layout ||
                pm_rd_u32(w, 0x268u) != before_rect[0] ||
                pm_rd_u32(w, 0x26cu) != before_rect[1] ||
                pm_rd_u32(w, 0x270u) != before_rect[2] ||
                pm_rd_u32(w, 0x274u) != before_rect[3] ||
                pm_rd_u16(w, 0x20eu) != before_cp_visible;
        }
    }

    pthread_mutex_lock(&view_lock);
    uint64_t acquired = trace_time_ms();
    handle_shutter_widget_locked((uint8_t *)opaque, 0, native_changed, angle_requested, mode, group,
                                 mode_read, group_read);
    pthread_mutex_unlock(&view_lock);
    refresh_callback_depth = 0;

    uint64_t finished = trace_time_ms();
    uint64_t previous = atomic_load_explicit(&refresh_diag_last_ms, memory_order_relaxed);
    if (!previous || finished < previous || finished - previous >= 1000u) {
        if (atomic_compare_exchange_strong_explicit(&refresh_diag_last_ms, &previous, finished,
                                                    memory_order_relaxed,
                                                    memory_order_relaxed)) {
            char line[184];
            snprintf(line, sizeof(line),
                     "SVA refresh callback call=%u nested=%u req=%d active=%d wait_ms=%llu hold_ms=%llu widget=%016llx",
                     call_sequence,
                     atomic_load_explicit(&refresh_nested_sequence, memory_order_relaxed),
                     atomic_load_explicit(&show_angle, memory_order_relaxed),
                     atomic_load_explicit(&angle_view_active, memory_order_relaxed),
                     (unsigned long long)(acquired - started),
                     (unsigned long long)(finished - acquired),
                     (unsigned long long)(uintptr_t)opaque);
            log_line(line);
        }
    }
}

#include "pilot_shutter_var_test.inc"
#include "pilot_shutter_coarse_angle.inc"

static void save_shutter_config(void)
{
    const PilotFileApi *file = pm_file_api(pilot);
    if (!PM_FILE_HAS(file, write))
        return;
    unsigned cdeg = 0;
    coarse_get_persisted_state(&cdeg);
    char buf[128];
    snprintf(buf, sizeof(buf), "display=%d\nstep_mode=%d\nangle_cdeg=%u\n",
             atomic_load_explicit(&show_angle, memory_order_relaxed) ? 1 : 0,
             atomic_load_explicit(&angle_step_mode, memory_order_relaxed),
             cdeg);
    PilotStatus rc = file->write(file, CONFIG_FILE_NAME, buf);
    if (rc != PILOT_STATUS_OK)
        log_status("config save", rc);
}

static void select_display(PilotUiOption *option, void *arg)
{
    (void)arg;
    int enable = option->value != 0;
    atomic_store_explicit(&show_angle, enable, memory_order_relaxed);
    if (!enable) {
        coarse_deactivate_to_speed();
        atomic_store_explicit(&angle_sample, 0u, memory_order_relaxed);
        atomic_store_explicit(&angle_view_active, 0, memory_order_relaxed);
    } else {
        coarse_angle_activate();
    }
    atomic_store_explicit(&angle_request_samples_left, enable ? 32u : 0u,
                          memory_order_relaxed);
    save_shutter_config();
    char line[80];
    snprintf(line, sizeof(line), "SVA requested display=%s option=%d input_log=%u",
             enable ? "angle" : "speed", option->value,
             enable ? 32u : 0u);
    log_line(line);
    check_refresh_hook();
}

static void select_step_mode(PilotUiOption *option, void *arg)
{
    (void)arg;
    int mode = option->value;
    if (mode < ANGLE_STEP_CINEMA || mode > ANGLE_STEP_15_DEG)
        mode = ANGLE_STEP_CINEMA;
    option->value = mode;
    atomic_store_explicit(&angle_step_mode, mode, memory_order_relaxed);
    save_shutter_config();
    char line[80];
    snprintf(line, sizeof(line), "SVA step mode=%d", mode);
    log_line(line);
}

static void sample_shutter_context(uint32_t mode, uint32_t group, unsigned read_errors)
{
    static pthread_mutex_t context_lock = PTHREAD_MUTEX_INITIALIZER;
    static int previous_valid;
    static uint32_t previous_status;
    static uint32_t previous_mode;
    static uint32_t previous_group;
    static uint32_t previous_transition;
    static uint32_t previous_format;
    static uint32_t previous_rate;
    uint32_t transition = UINT32_MAX;
    uint32_t format = UINT32_MAX;
    uint32_t rate = UINT32_MAX;
    uint32_t status = read_errors;
    if (pilot->memory_read(appfw + MODE_TRANSITION, &transition, sizeof(transition)) != PILOT_STATUS_OK)
        status |= 4u;
    if (pilot->memory_read(appfw + MOVIE_FORMAT_AP, &format, sizeof(format)) != PILOT_STATUS_OK)
        status |= 8u;
    if (format >= 5u && format <= 10u) {
        if (pilot->memory_read(appfw + MOVIE_RATE_AP + (format - 5u) * 0x18u,
                               &rate, sizeof(rate)) != PILOT_STATUS_OK)
            status |= 16u;
    }
    pthread_mutex_lock(&context_lock);
    if (previous_valid && status == previous_status && mode == previous_mode &&
        group == previous_group && transition == previous_transition &&
        format == previous_format && rate == previous_rate) {
        pthread_mutex_unlock(&context_lock);
        return;
    }

    char line[160];
    snprintf(line, sizeof(line),
             "SVA context readerr=%02x mode=%u group=%04x transition=%08x format=%u rate=%u",
             status, mode, group, transition, format, rate);
    log_line(line);
    previous_valid = 1;
    previous_status = status;
    previous_mode = mode;
    previous_group = group;
    previous_transition = transition;
    previous_format = format;
    previous_rate = rate;
    pthread_mutex_unlock(&context_lock);
}

static void sample_shutter_context_event(void)
{
    if (!atomic_load_explicit(&show_angle, memory_order_relaxed))
        return;
    uint32_t mode = UINT32_MAX;
    uint32_t group = UINT32_MAX;
    unsigned read_errors = 0;
    if (pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode)) != PILOT_STATUS_OK)
        read_errors |= 1u;
    if (pilot->memory_read(appfw + MENU_GROUP_MODEL, &group, sizeof(group)) != PILOT_STATUS_OK)
        read_errors |= 2u;
    sample_shutter_context(mode, group, read_errors);
}

static const char *const choices[] = {"Speed", "Angle"};
static const char *const step_choices[] = {"Cinema", "5 deg", "15 deg"};
static PilotUiOption options[] = {{
    .label = "Shutter Display",
    .kind = PILOT_UI_OPT_ENUM,
    .choices = choices,
    .choice_count = sizeof(choices) / sizeof(choices[0]),
    .on_change = select_display,
}, {
    .label = "Angle Step",
    .kind = PILOT_UI_OPT_ENUM,
    .choices = step_choices,
    .choice_count = sizeof(step_choices) / sizeof(step_choices[0]),
    .on_change = select_step_mode,
}, {
    .label = "Input Trace",
    .kind = PILOT_UI_OPT_ENUM,
    .choices = input_trace_choices,
    .choice_count = sizeof(input_trace_choices) / sizeof(input_trace_choices[0]),
    .on_change = select_input_trace,
}};

static void load_shutter_config(void)
{
    const PilotFileApi *file = pm_file_api(pilot);
    if (!PM_FILE_HAS(file, read))
        return;
    char buf[256];
    if (file->read(file, CONFIG_FILE_NAME, buf, sizeof(buf)) != PILOT_STATUS_OK)
        return;

    int disp = -1;
    int step_mode = -1;
    unsigned angle_cdeg = 0;
    char *p = buf;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol)
            *eol = '\0';
        int iv = 0;
        unsigned uv = 0;
        if (sscanf(p, "display=%d", &iv) == 1)
            disp = iv;
        else if (sscanf(p, "step_mode=%d", &iv) == 1)
            step_mode = iv;
        else if (sscanf(p, "angle_cdeg=%u", &uv) == 1)
            angle_cdeg = uv;
        if (!eol)
            break;
        p = eol + 1;
    }

    if (step_mode >= ANGLE_STEP_CINEMA && step_mode <= ANGLE_STEP_15_DEG) {
        atomic_store_explicit(&angle_step_mode, step_mode, memory_order_relaxed);
        options[1].value = step_mode;
    }
    if (angle_cdeg >= ANGLE_MIN_CDEG && angle_cdeg <= ANGLE_MAX_CDEG)
        coarse_set_initial_cdeg(angle_cdeg);
    if (disp == 1) {
        options[0].value = 1;
        atomic_store_explicit(&show_angle, 1, memory_order_relaxed);
    } else if (disp == 0) {
        options[0].value = 0;
        atomic_store_explicit(&show_angle, 0, memory_order_relaxed);
    }

    char line[128];
    snprintf(line, sizeof(line),
             "SVA config loaded display=%d step_mode=%d angle_cdeg=%u",
             options[0].value, options[1].value, angle_cdeg);
    log_line(line);
}

__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api)
{
    if (!pm_api_compatible(api, offsetof(PilotApi, cp_mem) + sizeof(api->cp_mem)) ||
        api->abi_version != PILOT_ABI_VERSION || !api->memory_read ||
        !api->memory_patch || !PM_CP_HAS(api->cp_mem, read) || !PM_CP_HAS(api->cp_mem, patch) ||
        !api->mlog || !api->mlog->print)
        return PILOT_STATUS_UNSUPPORTED;
    appfw = (uintptr_t)pm_find_so_base("appFw.so");
    if (!appfw)
        return PILOT_STATUS_NOT_FOUND;
    pilot = api;
    native_show = (WidgetFn)(appfw + SHOW_NATIVE);
    native_refresh = (WidgetFn)(appfw + REFRESH_NATIVE);
    native_prepare_ap = (WidgetFn)(appfw + PREPARE_AP);
    native_view_update = (WidgetFn)(appfw + VIEW_UPDATE);
    native_cp_manager = (ManagerFn)(appfw + CP_MANAGER);
    native_send_view = (SendView)(appfw + SEND_VIEW);
    native_drive_sequence = (DriveSequence)(appfw + DRIVE_SEQUENCE_EXECUTE);

    WidgetFn refresh_rep = refresh_shutter;
    WidgetFn show_rep = show_shutter;
    PilotStatus rc = api->memory_patch(appfw + REFRESH_SLOT, &native_refresh,
                                       &refresh_rep, sizeof(refresh_rep));
    log_status("refresh hook", rc);
    PilotStatus show_rc = api->memory_patch(appfw + SHOW_SLOT, &native_show,
                                            &show_rep, sizeof(show_rep));
    log_status("show hook", show_rc);

    atomic_store_explicit(&refresh_hook_ready, 1, memory_order_release);
    check_refresh_hook();
    load_shutter_config();
    if (atomic_load_explicit(&show_angle, memory_order_relaxed))
        coarse_angle_activate();
    if (rc == PILOT_STATUS_OK)
        log_status("menu registration", pilot_ui_register_options("pilot_shutter_angle_ap.so", options,
                                                                  sizeof(options) / sizeof(options[0])));
    return PILOT_STATUS_OK;
}
