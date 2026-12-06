/* Legacy telemetry status bar, now rendered by the unified "mon" panel.
 *
 * The standalone "status" panel used to register a PilotPanel of its own and
 * draw CMOS / body temperature plus the optional USB-PD voltage in a single
 * horizontal pill.  canvas_mon_widget.c now renders exactly that shape in its
 * MON_STYLE_COMPACT mode, and can also expand into a multi-line readout.
 *
 * This file is kept as a thin facade so the existing menu entries
 * ("显示状态条", "尺寸", "锁定位置") and the perspective keys
 * status / status_size / status_lock keep working: they drive the compact
 * style of the monitor panel instead of a separate panel.
 *
 * The panel id stays "mon"; no "status" panel is registered any more, so the
 * canvas panel budget loses one slot. */

#include "pilot_canvas_internal.h"

void canvas_status_widget_init(void)
{
    /* Nothing to register: the mon panel owns the rendering and the
     * drag/layout persistence.  Switch it into the legacy single-row shape. */
    canvas_mon_widget_set_style(MON_STYLE_COMPACT, 0);
}

void canvas_status_widget_set_enabled(int enabled, int invalidate)
{
    canvas_mon_widget_set_enabled(enabled, invalidate);
}

int canvas_status_widget_is_enabled(void)
{
    return canvas_mon_widget_is_enabled();
}

void canvas_status_widget_set_size(int size_idx, int invalidate)
{
    canvas_mon_widget_set_size(size_idx, invalidate);
}

int canvas_status_widget_get_size(void)
{
    return canvas_mon_widget_get_size();
}

void canvas_status_widget_set_locked(int locked)
{
    canvas_mon_widget_set_locked(locked);
}

int canvas_status_widget_is_locked(void)
{
    return canvas_mon_widget_is_locked();
}

void canvas_status_widget_tick(void)
{
    /* Sampling happens in canvas_mon_widget_tick(). */
}
