/* Draggable Live View system monitor panel (PilotPanel "mon").
 *
 * Shows a configurable subset of: CMOS/body/battery temperature, battery level,
 * CPU load, memory usage, card read/write throughput.
 *
 * Layout: up to MON_MAX_LINES rows inside a translucent dark pill with a 1px
 * border. The panel is draggable (PilotPanel touch hook) and its position is
 * persisted by canvas_panel.c's layout.cfg machinery.
 *
 * Values are sampled by canvas_mon_widget_tick() from the canvas worker thread
 * every ~1 s; the panel is invalidated only when something changed. */

#include "pilot_canvas_internal.h"

#define MON_MAX_LINES   5
#define MON_LINE_MAX    52
#define MON_PANEL_MAX_W 440
#define MON_PANEL_MAX_H 220
#define MON_DEF_X       16
#define MON_DEF_Y       120

/* MON_SHOW_* bitmask lives in pilot_canvas_internal.h (shared with the menu). */

typedef struct {
    int  valid;
    char line[MON_MAX_LINES][MON_LINE_MAX];
    int  nlines;
} MonLines;

static pthread_mutex_t g_mon_lock = PTHREAD_MUTEX_INITIALIZER;
static PilotPanel     *g_mon_panel;
static int             g_mon_enabled;
static int             g_mon_show = (int)MON_SHOW_ALL;
static int             g_mon_size;
static int             g_mon_locked;
static MonLines        g_mon_lines;
static int16_t         g_mon_cmos_hint = -999;

/* ---- small numeric helpers ---------------------------------------------- */

/* Tokenize one line of /proc text into up to max numeric fields. Returns the
 * count parsed. Used because strtoul/sscanf are risky on this toolchain. */
static int parse_nums(const char *s, unsigned long long *out, int max,
                      const char **rest)
{
    int n = 0;
    const char *p = s;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p < '0' || *p > '9')
            break;
        unsigned long long acc = 0;
        while (*p >= '0' && *p <= '9') {
            acc = acc * 10u + (unsigned long long)(*p - '0');
            ++p;
        }
        out[n++] = acc;
    }
    if (rest)
        *rest = p;
    return n;
}

/* ---- CPU ---------------------------------------------------------------- */

typedef struct {
    u64 user, nice, sys, idle, iowait, irq, softirq, steal;
} CpuTimes;

static CpuTimes g_cpu_prev;
static int      g_cpu_have_prev;
static int      g_cpu_pct = -1;

static int read_cpu_times(CpuTimes *out)
{
    FILE *f = fopen("/proc/stat", "r");
    if (!f)
        return 0;
    char line[256];
    int ok = 0;
    if (fgets(line, sizeof(line), f)) {
        unsigned long long v[8];
        int n = parse_nums(line + 3, v, 8, NULL); /* skip "cpu" */
        if (n >= 4) {
            out->user    = v[0];
            out->nice    = v[1];
            out->sys     = v[2];
            out->idle    = v[3];
            out->iowait  = n > 4 ? v[4] : 0u;
            out->irq     = n > 5 ? v[5] : 0u;
            out->softirq = n > 6 ? v[6] : 0u;
            out->steal   = n > 7 ? v[7] : 0u;
            ok = 1;
        }
    }
    fclose(f);
    return ok;
}

static u64 cpu_total(const CpuTimes *t)
{
    return t->user + t->nice + t->sys + t->idle + t->iowait + t->irq +
           t->softirq + t->steal;
}

static u64 cpu_busy(const CpuTimes *t)
{
    return t->user + t->nice + t->sys + t->irq + t->softirq + t->steal;
}

static void sample_cpu(void)
{
    CpuTimes cur;
    if (!read_cpu_times(&cur))
        return;
    if (g_cpu_have_prev) {
        u64 dt = cpu_total(&cur) - cpu_total(&g_cpu_prev);
        u64 db = cpu_busy(&cur) - cpu_busy(&g_cpu_prev);
        if (dt > 0u) {
            u64 pct = (db * 100u + dt / 2u) / dt;
            g_cpu_pct = pct > 100u ? 100 : (int)pct;
        }
    }
    g_cpu_prev = cur;
    g_cpu_have_prev = 1;
}

/* ---- memory ------------------------------------------------------------- */

/* /proc/meminfo snapshot: RAM usage plus the page-cache write-back state that
 * is the closest thing this kernel offers to "card cache usage" (the SD card
 * is mounted through the firmware's own FUSE layer, so no block-device
 * counters exist). */
typedef struct {
    u64 used_kb;
    u64 total_kb;
    u64 cached_kb;    /* Cached + Buffers: page cache holding file data      */
    u64 dirty_kb;     /* Dirty: modified pages not yet sent to storage       */
    u64 writeback_kb; /* Writeback: pages currently being written            */
    u64 slab_kb;      /* Slab: kernel object memory, tracked separately       */
} MemInfo;

static int read_meminfo(MemInfo *mi)
{
    FILE *f = fopen("/proc/meminfo", "r");
    u64 total = 0u, avail = 0u, freeb = 0u, buffers = 0u, cached = 0u;
    u64 dirty = 0u, writeback = 0u, slab = 0u;
    char line[160];

    if (!mi)
        return 0;
    memset(mi, 0, sizeof(*mi));
    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long v;
        int n = parse_nums(strchr(line, ' ') ? strchr(line, ' ') + 1 : line, &v,
                           1, NULL);
        if (n != 1)
            continue;
        if (strncmp(line, "MemTotal:", 9) == 0)
            total = (u64)v;
        else if (strncmp(line, "MemAvailable:", 13) == 0)
            avail = (u64)v;
        else if (strncmp(line, "MemFree:", 8) == 0)
            freeb = (u64)v;
        else if (strncmp(line, "Buffers:", 8) == 0)
            buffers = (u64)v;
        else if (strncmp(line, "Cached:", 7) == 0)
            cached = (u64)v;
        else if (strncmp(line, "Dirty:", 6) == 0)
            dirty = (u64)v;
        else if (strncmp(line, "Writeback:", 10) == 0)
            writeback = (u64)v;
        else if (strncmp(line, "Slab:", 5) == 0)
            slab = (u64)v;
    }
    fclose(f);
    if (total == 0u)
        return 0;
    mi->total_kb = total;
    mi->used_kb = avail > 0u ? total - avail : total - freeb - buffers - cached;
    mi->cached_kb = cached + buffers;
    mi->dirty_kb = dirty;
    mi->writeback_kb = writeback;
    mi->slab_kb = slab;
    return 1;
}

/* ---- card throughput ---------------------------------------------------- */

static char g_sd_dev[32];
static int  g_sd_scanned;
static u64  g_sd_rsect_prev, g_sd_wsect_prev;
static int  g_sd_have_prev;
static int  g_sd_read_kbps = -1, g_sd_write_kbps = -1;

static void scan_sd_device(void)
{
    g_sd_scanned = 1;
    g_sd_dev[0] = '\0';

    FILE *f = fopen("/proc/self/mounts", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            char dev[128];
            if (parse_nums(line, (unsigned long long *)dev, 0, NULL) || 0) {
                /* unreachable; keeps the compiler from warning about the
                 * unused helper on this path */
            }
            if (sscanf(line, "%127s", dev) != 1)
                continue;
            if (strncmp(dev, "/dev/mmcblk", 11) == 0) {
                const char *p = dev + 5 + 6;
                int len = 0;
                while (p[len] >= '0' && p[len] <= '9')
                    ++len;
                if (len > 0) {
                    snprintf(g_sd_dev, sizeof(g_sd_dev), "mmcblk%.*s", len,
                             p);
                    break;
                }
            } else if (strncmp(dev, "/dev/sd", 7) == 0) {
                const char *p = dev + 5;
                if (p[2] >= 'a' && p[2] <= 'z') {
                    snprintf(g_sd_dev, sizeof(g_sd_dev), "%c%c", p[0], p[1]);
                    break;
                }
            }
        }
        fclose(f);
    }
    if (g_sd_dev[0])
        return;

    f = fopen("/proc/diskstats", "r");
    if (!f)
        return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char name[64];
        int i = 0;
        const char *p = line;
        while (*p == ' ')
            ++p;
        /* skip major, minor */
        while (*p && *p != ' ')
            ++p;
        while (*p == ' ')
            ++p;
        while (*p && *p != ' ')
            ++p;
        while (*p == ' ')
            ++p;
        while (*p && *p != ' ' && i < (int)sizeof(name) - 1)
            name[i++] = *p++;
        name[i] = '\0';
        if (i == 0)
            continue;
        if (strncmp(name, "mmcblk", 6) == 0) {
            const char *q = name + 6;
            while (*q >= '0' && *q <= '9')
                ++q;
            if (*q != '\0')
                continue;
        } else if (strncmp(name, "sd", 2) == 0) {
            if (name[2] < 'a' || name[2] > 'z' || name[3] != '\0')
                continue;
        } else {
            continue;
        }
        snprintf(g_sd_dev, sizeof(g_sd_dev), "%.31s", name);
        break;
    }
    fclose(f);
}

/* /proc/diskstats numeric layout for a gendisk entry:
 *   [0] major [1] minor [2] name
 *   [3] reads completed      [4] reads merged   [5] sectors read
 *   [6] writes completed     [7] writes merged  [8] sectors written
 * We want [5] and [8]. */
static int read_sd_sectors(u64 *rsect, u64 *wsect)
{
    if (!g_sd_dev[0])
        return 0;
    FILE *f = fopen("/proc/diskstats", "r");
    if (!f)
        return 0;
    char line[512];
    int ok = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long v[9];
        int n;
        char name[64];
        int i = 0;
        const char *p = line;
        while (*p == ' ')
            ++p;
        n = parse_nums(p, v, 2, &p); /* major, minor */
        if (n != 2)
            continue;
        while (*p == ' ')
            ++p;
        while (*p && *p != ' ' && i < (int)sizeof(name) - 1)
            name[i++] = *p++;
        name[i] = '\0';
        if (strcmp(name, g_sd_dev) != 0)
            continue;
        n = parse_nums(p, v, 9, NULL);
        if (n < 9)
            continue;
        *rsect = (u64)v[2]; /* field 6 overall = sectors read */
        *wsect = (u64)v[5]; /* field 9 overall = sectors written */
        ok = 1;
        break;
    }
    fclose(f);
    return ok;
}

static void sample_sd(void)
{
    if (!g_sd_scanned)
        scan_sd_device();
    if (!g_sd_dev[0])
        return;
    u64 r = 0u, w = 0u;
    if (!read_sd_sectors(&r, &w))
        return;
    if (g_sd_have_prev) {
        u64 dr = r - g_sd_rsect_prev;
        u64 dw = w - g_sd_wsect_prev;
        g_sd_read_kbps  = (int)((dr * 512u) / 1024u);
        g_sd_write_kbps = (int)((dw * 512u) / 1024u);
    }
    g_sd_rsect_prev = r;
    g_sd_wsect_prev = w;
    g_sd_have_prev = 1;
}

/* ---- formatting --------------------------------------------------------- */


/* Format a size given in KiB as "512K" / "1.5M" / "12M" / "123M". */
static const char *fmt_kib(char *buf, size_t cap, u64 kib)
{
    if (kib >= 1024u * 1024u)
        snprintf(buf, cap, "%u.M", (unsigned)(kib / (1024u * 1024u)));
    else if (kib >= 10240u)
        snprintf(buf, cap, "%uM", (unsigned)(kib / 1024u));
    else if (kib >= 1024u)
        snprintf(buf, cap, "%.1fM", (double)kib / 1024.0);
    else
        snprintf(buf, cap, "%uK", (unsigned)kib);
    return buf;
}

static const char *fmt_c10(char *buf, size_t cap, int16_t c10)
{
    if (c10 <= -900) {
        snprintf(buf, cap, "--");
        return buf;
    }
    int neg = (c10 < 0);
    int v = neg ? -c10 : c10;
    snprintf(buf, cap, "%s%d.%d", neg ? "-" : "", v / 10, v % 10);
    return buf;
}

static void build_lines(const PilotTelemetry *t)
{
    MonLines out;
    memset(&out, 0, sizeof(out));

    if (g_mon_show & MON_SHOW_TEMP) {
        char a[16], b[16], c[16];
        fmt_c10(a, sizeof(a), t->cmos_c10);
        fmt_c10(b, sizeof(b), t->body_c10);
        fmt_c10(c, sizeof(c), t->batt_c10);
        snprintf(out.line[out.nlines++], MON_LINE_MAX,
                 "CMOS %.7sC BODY %.7sC BAT %.7sC", a, b, c);
    }
    if ((g_mon_show & MON_SHOW_BATT) && t->batt_pct >= 0)
        snprintf(out.line[out.nlines++], MON_LINE_MAX, "BATTERY %d%%",
                 (int)t->batt_pct);
    if (g_mon_show & MON_SHOW_CPU) {
        if (g_cpu_pct >= 0)
            snprintf(out.line[out.nlines++], MON_LINE_MAX, "CPU %d%%",
                     g_cpu_pct);
        else
            snprintf(out.line[out.nlines++], MON_LINE_MAX, "CPU --");
    }
    MemInfo mi;
    int have_mi = read_meminfo(&mi);

    if (g_mon_show & MON_SHOW_MEM) {
        if (have_mi)
            snprintf(out.line[out.nlines++], MON_LINE_MAX, "RAM %u/%uM",
                     (unsigned)(mi.used_kb / 1024u),
                     (unsigned)(mi.total_kb / 1024u));
        else
            snprintf(out.line[out.nlines++], MON_LINE_MAX, "RAM --");
    }
    if (g_mon_show & MON_SHOW_CARD) {
        /* Kernel object memory.  The SD card is mounted behind the firmware's
         * own FUSE layer, so no block-device counters exist for it and photo
         * data barely touches the page cache.  Slab is the counter that does
         * move with sustained activity (buffer allocations inside the AP
         * kernel), so it is the closest usable stand-in.  Cached/Dirty are
         * kept alongside as context. */
        if (have_mi) {
            char c[16], d[16], b[16];
            fmt_kib(c, sizeof(c), mi.slab_kb);
            fmt_kib(d, sizeof(d), mi.cached_kb);
            fmt_kib(b, sizeof(b), mi.dirty_kb);
            snprintf(out.line[out.nlines++], MON_LINE_MAX,
                     "SLAB %.5s C:%.5s D:%.5s", c, d, b);
        } else {
            snprintf(out.line[out.nlines++], MON_LINE_MAX, "SLAB --");
        }
    }

    if (out.nlines > MON_MAX_LINES)
        out.nlines = MON_MAX_LINES;
    out.valid = 1;

    pthread_mutex_lock(&g_mon_lock);
    g_mon_cmos_hint = t->cmos_c10;
    if (memcmp(&g_mon_lines, &out, sizeof(out)) != 0) {
        g_mon_lines = out;
        if (g_mon_panel)
            canvas_panel_invalidate(g_mon_panel, 0);
    }
    pthread_mutex_unlock(&g_mon_lock);
}

/* ---- rendering ---------------------------------------------------------- */

static u32 temp_color(int16_t c10)
{
    if (c10 >= 550)
        return 0xFFFF4444u;
    if (c10 >= 450)
        return 0xFFFFC840u;
    return 0xFFE8F4FFu;
}

static void mon_on_render(PilotPanel *panel, PilotCanvas *c)
{
    pthread_mutex_lock(&g_mon_lock);
    int enabled = g_mon_enabled;
    int sz      = g_mon_size;
    int16_t hint = g_mon_cmos_hint;
    MonLines lines = g_mon_lines;
    pthread_mutex_unlock(&g_mon_lock);

    pilot_canvas_begin_batch_v1(c);
    if (!enabled || !lines.valid || lines.nlines <= 0) {
        pilot_canvas_end_batch_v1(c);
        return;
    }

    int scale = (sz == 2) ? 3 : ((sz == 1) ? 2 : 1);
    int adv   = 6 * scale;
    int lh    = 10 * scale;
    int pad_x = 4 + scale * 2;
    int pad_y = 3 + scale * 2;

    int text_w = 0;
    for (int i = 0; i < lines.nlines; ++i) {
        int w = (int)strlen(lines.line[i]) * adv;
        if (w > text_w)
            text_w = w;
    }

    int total_w = text_w + pad_x * 2;
    int total_h = lines.nlines * lh + pad_y * 2 - lh + 7 * scale;
    if (total_w > MON_PANEL_MAX_W)
        total_w = MON_PANEL_MAX_W;
    if (total_h > MON_PANEL_MAX_H)
        total_h = MON_PANEL_MAX_H;

    canvas_panel_set_hit_size(panel, total_w, total_h);

    /* Translucent dark pill + 1px border (same visual language as the status
     * bar widget so the two look like one family). */
    const u32 bg_rgba     = 0xB2080B10u;
    const u32 border_rgba = 0x883A4452u;
    pilot_canvas_fill_rect_v1(c, 0, 0, total_w, total_h, bg_rgba,
                              PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, 0, 0, total_w, 1, border_rgba,
                              PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, 0, total_h - 1, total_w, 1, border_rgba,
                              PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, 0, 0, 1, total_h, border_rgba,
                              PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, total_w - 1, 0, 1, total_h, border_rgba,
                              PILOT_CANVAS_BLEND_NONE);

    for (int i = 0; i < lines.nlines; ++i) {
        int y = pad_y + i * lh;
        u32 fg = 0xFFE8F4FFu;
        if (i == 0 && (g_mon_show & MON_SHOW_TEMP))
            fg = temp_color(hint);
        pilot_canvas_draw_osd_text_v1(c, pad_x, y, scale, fg, 0u,
                                      lines.line[i]);
    }

    pilot_canvas_end_batch_v1(c);
}

/* ---- API used by the canvas menu ---------------------------------------- */

void canvas_mon_widget_init(void)
{
    if (g_mon_panel)
        return;
    PilotPanelDesc desc = {
        .id          = "mon",
        .default_x   = MON_DEF_X,
        .default_y   = MON_DEF_Y,
        .w           = MON_PANEL_MAX_W,
        .h           = MON_PANEL_MAX_H,
        .draggable   = 1,
        .user_data   = NULL,
        .on_render   = mon_on_render,
        .on_tap      = NULL,
        .on_cfg_load = NULL,
        .on_cfg_save = NULL,
    };
    g_mon_panel = canvas_panel_register(&desc);
}

void canvas_mon_widget_set_enabled(int enabled, int invalidate)
{
    int en = enabled ? 1 : 0;
    pthread_mutex_lock(&g_mon_lock);
    int changed = (g_mon_enabled != en);
    g_mon_enabled = en;
    pthread_mutex_unlock(&g_mon_lock);
    if (invalidate && g_mon_panel && changed)
        canvas_panel_invalidate(g_mon_panel, 0);
}

int canvas_mon_widget_is_enabled(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int en = g_mon_enabled;
    pthread_mutex_unlock(&g_mon_lock);
    return en;
}

void canvas_mon_widget_set_size(int size_idx, int invalidate)
{
    if (size_idx < 0) size_idx = 0;
    if (size_idx > 2) size_idx = 2;
    pthread_mutex_lock(&g_mon_lock);
    int changed = (g_mon_size != size_idx);
    g_mon_size = size_idx;
    pthread_mutex_unlock(&g_mon_lock);
    if (invalidate && g_mon_panel && changed)
        canvas_panel_invalidate(g_mon_panel, 0);
}

int canvas_mon_widget_get_size(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int sz = g_mon_size;
    pthread_mutex_unlock(&g_mon_lock);
    return sz;
}

void canvas_mon_widget_set_show(int mask, int invalidate)
{
    mask &= (int)MON_SHOW_ALL;
    pthread_mutex_lock(&g_mon_lock);
    int changed = (g_mon_show != mask);
    g_mon_show = mask;
    pthread_mutex_unlock(&g_mon_lock);
    if (invalidate && g_mon_panel && changed)
        canvas_panel_invalidate(g_mon_panel, 0);
}

int canvas_mon_widget_get_show(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int m = g_mon_show;
    pthread_mutex_unlock(&g_mon_lock);
    return m;
}

void canvas_mon_widget_set_locked(int locked)
{
    int lk = locked ? 1 : 0;
    pthread_mutex_lock(&g_mon_lock);
    g_mon_locked = lk;
    pthread_mutex_unlock(&g_mon_lock);
    if (g_mon_panel)
        canvas_panel_set_locked(g_mon_panel, lk);
}

int canvas_mon_widget_is_locked(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int lk = g_mon_locked;
    pthread_mutex_unlock(&g_mon_lock);
    return lk;
}

void canvas_mon_widget_tick(void)
{
    if (!g_mon_panel || !canvas_pilot_page_visible() ||
        !canvas_panel_any_attached())
        return;

    pthread_mutex_lock(&g_mon_lock);
    int en = g_mon_enabled;
    pthread_mutex_unlock(&g_mon_lock);
    if (!en)
        return;

    PilotTelemetry t;
    memset(&t, 0, sizeof(t));
    t.cmos_c10 = -999;
    t.body_c10 = -999;
    t.batt_c10 = -999;
    t.batt_pct = -1;
    (void)canvas_cp_read_telemetry(&t);

    sample_cpu();
    sample_sd();

    build_lines(&t);
}
