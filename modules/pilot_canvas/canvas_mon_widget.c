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

#define MON_MAX_LINES   6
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
    int  rows;                       /* rows actually drawn (1 or nlines)    */
    int  nsegs;                      /* compact style: number of segments    */
    int  seg_start[MON_SEG_MAX];     /* compact style: byte offset of each   */
    u32  seg_color[MON_SEG_MAX];     /* compact style: colour per segment    */
    int  cmos_c10;                   /* for the temperature colour           */
    int  body_c10;
} MonLines;

static pthread_mutex_t g_mon_lock = PTHREAD_MUTEX_INITIALIZER;
static PilotPanel     *g_mon_panel;
static int             g_mon_enabled;
static int             g_mon_show = (int)MON_SHOW_ALL;
static int             g_mon_size;
static int             g_mon_style = MON_STYLE_COMPACT;
static int             g_mon_locked;
static int             g_mon_buf_rate = MON_RATE_FAST; /* see MON_RATE_*     */
static u64             g_mon_last_sample_ms;
static unsigned        g_mon_sample_count;
static u64             g_mon_last_render_ms;
static int             g_mon_frame_hooked;
static MonLines        g_mon_lines;
static int16_t         g_mon_cmos_hint = -999;
static int16_t         g_mon_body_hint = -999;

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

/* ---- burst-buffer pressure ---------------------------------------------- */

/* The SD card sits behind the firmware's FUSE layer, so there is no block
 * device to count writes against and no kernel queue to read.  What does move
 * with shooting is the DMM (display/media memory manager) extent table at
 * /proc/udm/dmm_extents: one row per live allocation.  Measured on ILCE-6700
 * FW 2.00 with an empty card:
 *
 *   idle                        262 rows (265 lines including the header)
 *   one JPEG still              262 by the next tick, peak invisible at 1 Hz
 *   RAW burst, buffer saturated 477 rows, then back to 262 within ~30 s
 *
 * So the row delta is a live *instantaneous* fill.  Two presentation modes are
 * offered because the raw count is only meaningful next to the idle baseline:
 *
 *   MON_BUF_RAW   "BUF 372"   absolute row count (idle baseline is learnt)
 *   MON_BUF_PCT   "BUF 74%"   delta over the idle baseline, scaled to a
 *                             calibratable peak (default: measured 477)
 *
 * The idle baseline is learnt as the minimum row count seen so far, so no
 * manual calibration is required; the "标记水位为零" menu action re-anchors it
 * on demand, and "标定满水位" records the current row count as 100 %. */
#define MON_DMM_IDLE_DEF 262 /* fallback baseline before the first sample   */
#define MON_DMM_PEAK_DEF 477 /* rows at the observed RAW-burst saturation   */
#define MON_DMM_MIN_SPAN 16  /* never divide by a span smaller than this    */

static int g_dmm_mark   = -1; /* idle baseline in rows, -1 until sampled     */
static int g_dmm_peak   = MON_DMM_PEAK_DEF;
static int g_dmm_rows   = -1; /* last sampled row count, -1 = unavailable    */
static int g_dmm_pct    = 0;  /* 0..100 fill, meaningful once g_dmm_mark >=0 */
static int g_dmm_mode;        /* MON_BUF_RAW (0) or MON_BUF_PCT (1)          */

/* Count data rows in /proc/udm/dmm_extents.  A row starts with a four digit hex
 * id followed by whitespace; the header, the ruler line and the blank lines do
 * not, so this is both cheap and exact on a 4 KiB proc read. */
static int read_dmm_rows(void)
{
    FILE *f = fopen("/proc/udm/dmm_extents", "r");
    if (!f)
        return -1;
    int rows = 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        const char *p = line;
        int digits = 0;
        while (digits < 4 && ((p[digits] >= '0' && p[digits] <= '9') ||
                              (p[digits] >= 'a' && p[digits] <= 'f')))
            ++digits;
        if (digits == 4 && (p[4] == ' ' || p[4] == '\t'))
            ++rows;
    }
    fclose(f);
    return rows;
}

static void dmm_update_pct(int rows)
{
    int idle = (g_dmm_mark >= 0) ? g_dmm_mark : MON_DMM_IDLE_DEF;
    int used = rows - idle;
    if (used <= 0) {
        g_dmm_pct = 0;
        return;
    }
    int span = g_dmm_peak - idle;
    if (span < MON_DMM_MIN_SPAN)
        span = MON_DMM_MIN_SPAN;
    int pct = (used * 100 + span / 2) / span;
    g_dmm_pct = pct > 100 ? 100 : pct;
}

static void sample_dmm(void)
{
    int rows = read_dmm_rows();
    if (rows <= 0)
        return;

    pthread_mutex_lock(&g_mon_lock);
    g_dmm_rows = rows;
    /* Learn the idle baseline from the quietest sample seen so far.  A first
     * sample taken mid-burst is therefore corrected by the first quiet tick,
     * which also handles cards whose idle row count differs from the measured
     * 262 (the menu action can force it immediately). */
    if (g_dmm_mark < 0 || rows < g_dmm_mark)
        g_dmm_mark = rows;
    dmm_update_pct(rows);
    pthread_mutex_unlock(&g_mon_lock);
}

/* Menu action: treat the current row count as an empty buffer. */
void canvas_mon_widget_mark_idle(void)
{
    int rows = read_dmm_rows();
    if (rows <= 0)
        return;
    pthread_mutex_lock(&g_mon_lock);
    g_dmm_mark = rows;
    g_dmm_rows = rows;
    if (g_dmm_peak <= rows + MON_DMM_MIN_SPAN)
        g_dmm_peak = rows + MON_DMM_PEAK_DEF - MON_DMM_IDLE_DEF;
    dmm_update_pct(rows);
    pthread_mutex_unlock(&g_mon_lock);
    if (g_mon_panel)
        canvas_panel_invalidate(g_mon_panel, 0);
}

/* Menu action: treat the current row count as a saturated buffer. */
void canvas_mon_widget_mark_full(void)
{
    int rows = read_dmm_rows();
    if (rows <= 0)
        return;
    pthread_mutex_lock(&g_mon_lock);
    if (g_dmm_mark < 0)
        g_dmm_mark = MON_DMM_IDLE_DEF;
    if (rows > g_dmm_mark + MON_DMM_MIN_SPAN)
        g_dmm_peak = rows;
    g_dmm_rows = rows;
    dmm_update_pct(rows);
    pthread_mutex_unlock(&g_mon_lock);
    if (g_mon_panel)
        canvas_panel_invalidate(g_mon_panel, 0);
}

void canvas_mon_widget_set_buf_mode(int mode, int invalidate)
{
    int m = (mode == MON_BUF_PCT) ? MON_BUF_PCT : MON_BUF_RAW;
    pthread_mutex_lock(&g_mon_lock);
    int changed = (g_dmm_mode != m);
    g_dmm_mode = m;
    pthread_mutex_unlock(&g_mon_lock);
    if (invalidate && g_mon_panel && changed)
        canvas_panel_invalidate(g_mon_panel, 0);
}

int canvas_mon_widget_get_buf_mode(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int m = g_dmm_mode;
    pthread_mutex_unlock(&g_mon_lock);
    return m;
}

/* ---- sample cadence ------------------------------------------------------ */

static u32 rate_period_ms(int idx)
{
    switch (idx) {
    case MON_RATE_SLOW:
        return 1000u;
    case MON_RATE_MED:
        return 250u;
    default:
        return 100u;
    }
}

void canvas_mon_widget_set_rate(int rate_idx, int invalidate)
{
    int r = rate_idx;
    if (r < 0)
        r = MON_RATE_FAST;
    if (r >= MON_MENU_RATE_COUNT)
        r = MON_MENU_RATE_COUNT - 1;
    pthread_mutex_lock(&g_mon_lock);
    int changed = (g_mon_buf_rate != r);
    g_mon_buf_rate = r;
    pthread_mutex_unlock(&g_mon_lock);
    if (invalidate && changed)
        (void)canvas_mon_widget_run_once();
}

int canvas_mon_widget_get_rate(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int r = g_mon_buf_rate;
    pthread_mutex_unlock(&g_mon_lock);
    return r;
}

/* Colour the readout by pressure: green while there is plenty of room, amber
 * past 45 %, red past 75 %.  The raw-count mode uses the same scale. */
static u32 buf_color(int pct)
{
    if (pct >= 75)
        return 0xFFFF4444u;
    if (pct >= 45)
        return 0xFFFFC840u;
    return 0xFF7DE07Du;
}

/* One-line summary used by the menu action and the log. */
void canvas_mon_widget_describe_buf(char *buf, size_t cap)
{
    pthread_mutex_lock(&g_mon_lock);
    int rows = g_dmm_rows, mark = g_dmm_mark, pct = g_dmm_pct;
    pthread_mutex_unlock(&g_mon_lock);
    if (rows < 0)
        snprintf(buf, cap, "/proc/udm/dmm_extents unavailable");
    else
        snprintf(buf, cap, "%d rows (idle %d, peak %d) = %d%%", rows, mark,
                 g_dmm_peak, pct);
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

static u32 temp_color(int16_t c10);

static void build_lines(const PilotTelemetry *t)
{
    MonLines out;
    memset(&out, 0, sizeof(out));

    if (g_mon_style == MON_STYLE_EXPANDED) {
        /* Expanded: one readout per row, same information the "mon" panel
         * used before the merge with the legacy status bar. */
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
        if (g_mon_show & MON_SHOW_BUF) {
            if (g_dmm_rows >= 0) {
                if (g_dmm_mode == MON_BUF_PCT)
                    snprintf(out.line[out.nlines++], MON_LINE_MAX,
                             "BUFFER %d%% (DMM %d rows)", g_dmm_pct, g_dmm_rows);
                else
                    snprintf(out.line[out.nlines++], MON_LINE_MAX,
                             "BUFFER DMM %d rows (%d%%)", g_dmm_rows, g_dmm_pct);
            } else {
                snprintf(out.line[out.nlines++], MON_LINE_MAX, "BUFFER --");
            }
        }
        if (g_mon_show & MON_SHOW_CARD) {
            /* Kernel object memory.  The SD card is mounted behind the
             * firmware's own FUSE layer, so no block-device counters exist for
             * it and photo data barely touches the page cache.  Slab is the
             * counter that does move with sustained activity (buffer
             * allocations inside the AP kernel), so it is the closest usable
             * stand-in.  Cached/Dirty are kept alongside as context. */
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
        out.rows = out.nlines;
    } else {
        /* Compact: the legacy status-bar shape, a single horizontal row of
         * short segments.  Segments are built into line[0] separated by a
         * space; mon_on_render draws each one with its own colour. */
        char seg[8][24];
        int nseg = 0;
        if (g_mon_show & MON_SHOW_TEMP) {
            char a[16], b[16];
            fmt_c10(a, sizeof(a), t->cmos_c10);
            fmt_c10(b, sizeof(b), t->body_c10);
            if (a[0])
                snprintf(seg[nseg++], sizeof(seg[0]), "C:%sC", a);
            if (b[0])
                snprintf(seg[nseg++], sizeof(seg[0]), "B:%sC", b);
        }
        if ((g_mon_show & MON_SHOW_BATT) && t->batt_pct >= 0)
            snprintf(seg[nseg++], sizeof(seg[0]), "%d%%", (int)t->batt_pct);
        if (g_mon_show & MON_SHOW_CPU) {
            if (g_cpu_pct >= 0)
                snprintf(seg[nseg++], sizeof(seg[0]), "CPU%d%%", g_cpu_pct);
        }
        if (g_mon_show & MON_SHOW_MEM) {
            MemInfo mi;
            if (read_meminfo(&mi)) {
                char b[16];
                fmt_kib(b, sizeof(b), mi.used_kb);
                snprintf(seg[nseg++], sizeof(seg[0]), "R%s", b);
            }
        }
        if (g_mon_show & MON_SHOW_BUF) {
            char b[24];
            if (g_dmm_rows < 0) {
                snprintf(b, sizeof(b), "BUF --");
            } else if (g_dmm_mode == MON_BUF_PCT) {
                snprintf(b, sizeof(b), "BUF %d%%", g_dmm_pct);
            } else {
                snprintf(b, sizeof(b), "BUF %d", g_dmm_rows);
            }
            snprintf(seg[nseg++], sizeof(seg[0]), "%s", b);
        }
        if (g_mon_show & MON_SHOW_CARD) {
            MemInfo mi;
            if (read_meminfo(&mi)) {
                char b[16];
                fmt_kib(b, sizeof(b), mi.slab_kb);
                snprintf(seg[nseg++], sizeof(seg[0]), "S%s", b);
            }
        }

        out.nlines = 1;
        out.rows = 1;
        out.nsegs = 0;
        int temp_segs = 0;
        for (int i = 0; i < nseg; ++i) {
            int used = (int)strlen(out.line[0]);
            int need = (int)strlen(seg[i]) + (out.nsegs ? 1 : 0);
            if (used + need >= MON_LINE_MAX)
                break;
            if (out.nsegs) {
                strncat(out.line[0], " ", MON_LINE_MAX - strlen(out.line[0]) - 1);
                ++used;
            }
            out.seg_start[out.nsegs] = used;
            strncat(out.line[0], seg[i], MON_LINE_MAX - strlen(out.line[0]) - 1);
            /* Colour the first two segments like the legacy bar: CMOS and body
             * temperature each get their own threshold colour. */
            u32 col = 0xFFE8F4FFu;
            if (i < 2 && (g_mon_show & MON_SHOW_TEMP)) {
                col = (temp_segs == 0) ? temp_color(t->cmos_c10)
                                       : temp_color(t->body_c10);
                ++temp_segs;
            } else if ((g_mon_show & MON_SHOW_BUF) &&
                       (int)strncmp(seg[i], "BUF", 3) == 0) {
                /* The BUF segment carries the pressure colour. */
                col = buf_color(g_dmm_pct);
            }
            out.seg_color[out.nsegs] = col;
            ++out.nsegs;
        }
        out.cmos_c10 = t->cmos_c10;
        out.body_c10 = t->body_c10;
    }

    if (out.nlines > MON_MAX_LINES)
        out.nlines = MON_MAX_LINES;
    out.valid = 1;

    pthread_mutex_lock(&g_mon_lock);
    g_mon_cmos_hint = t->cmos_c10;
    g_mon_body_hint = t->body_c10;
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
    int style   = g_mon_style;
    int show    = g_mon_show;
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
    int total_h;
    if (style == MON_STYLE_COMPACT) {
        /* Single row, vertically centred like the legacy status bar. */
        total_h = 7 * scale + pad_y * 2;
        if (total_h > 36)
            total_h = 36;
    } else {
        total_h = lines.nlines * lh + pad_y * 2 - lh + 7 * scale;
    }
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

    if (style == MON_STYLE_COMPACT) {
        /* Draw the single row segment by segment so temperature segments keep
         * the legacy threshold colours. */
        char work[MON_LINE_MAX];
        memcpy(work, lines.line[0], sizeof(work));
        work[sizeof(work) - 1] = '\0';
        int y = (total_h - 7 * scale) / 2;
        int x = pad_x;
        int start = 0;
        for (int s = 0; s <= lines.nsegs; ++s) {
            int end = (s < lines.nsegs) ? lines.seg_start[s] : (int)strlen(work);
            if (end <= start)
                continue;
            int seg_len = end - start;
            if (x + seg_len * adv > total_w - pad_x)
                break;
            char keep = work[end];
            work[end] = '\0';
            u32 fg = (s < lines.nsegs && lines.seg_color[s])
                         ? lines.seg_color[s]
                         : 0xFFE8F4FFu;
            pilot_canvas_draw_osd_text_v1(c, x, y, scale, fg, 0u, work + start);
            work[end] = keep;
            x += seg_len * adv;
            start = end;
        }
    } else {
        for (int i = 0; i < lines.nlines; ++i) {
            int y = pad_y + i * lh;
            u32 fg = 0xFFE8F4FFu;
            if (i == 0 && (show & MON_SHOW_TEMP))
                fg = temp_color((int16_t)hint);
            pilot_canvas_draw_osd_text_v1(c, pad_x, y, scale, fg, 0u,
                                          lines.line[i]);
        }
    }

    pilot_canvas_end_batch_v1(c);
}

/* ---- API used by the canvas menu ---------------------------------------- */

static int mon_install_frame_hook(void);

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
    /* Arm the per-frame sampler last: it may fire immediately on Sony's render
     * thread, so the panel has to exist first.  Failure is not fatal - the
     * worker loop still calls canvas_mon_widget_tick() as a fallback. */
    (void)mon_install_frame_hook();
}

void canvas_mon_widget_set_style(int style, int invalidate)
{
    int st = (style == MON_STYLE_EXPANDED) ? MON_STYLE_EXPANDED
                                           : MON_STYLE_COMPACT;
    pthread_mutex_lock(&g_mon_lock);
    int changed = (g_mon_style != st);
    g_mon_style = st;
    pthread_mutex_unlock(&g_mon_lock);
    if (invalidate && g_mon_panel && changed)
        canvas_panel_invalidate(g_mon_panel, 0);
}

int canvas_mon_widget_get_style(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int st = g_mon_style;
    pthread_mutex_unlock(&g_mon_lock);
    return st;
}

int canvas_mon_widget_last_cmos_c10(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int16_t v = g_mon_cmos_hint;
    pthread_mutex_unlock(&g_mon_lock);
    return v;
}

int canvas_mon_widget_last_body_c10(void)
{
    pthread_mutex_lock(&g_mon_lock);
    int16_t v = g_mon_body_hint;
    pthread_mutex_unlock(&g_mon_lock);
    return v;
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

/* Take one fresh sample and repaint, if the readout is live and the current
 * cadence allows.  Called from the drawFramebuffer hook (once per displayed
 * frame) and from the worker loop as a fallback, so the cadence - not the
 * caller - decides how often the /proc files are actually read.
 *
 * Sampling is deliberately NOT gated on the Pilot page being visible or on a
 * panel being attached.  Those two are rendering conditions: they decide
 * whether the lines get drawn, not whether the numbers are current.  Gating
 * the sampler on them made the readout freeze for the entire time the
 * photographer stayed on the stock screen - which is precisely when the
 * numbers matter, and it failed silently because the last built lines stay on
 * screen and keep being redrawn by mon_on_render(). */
int canvas_mon_widget_run_once(void)
{
    if (!g_mon_panel)
        return 0;

    pthread_mutex_lock(&g_mon_lock);
    int en = g_mon_enabled;
    u32 period = rate_period_ms(g_mon_buf_rate);
    pthread_mutex_unlock(&g_mon_lock);
    if (!en)
        return 0;

    u64 now = canvas_now_ms();
    if (g_mon_last_sample_ms != 0 && now - g_mon_last_sample_ms < period)
        return 0;
    g_mon_last_sample_ms = now;
    g_mon_sample_count++;
    if (g_mon_sample_count <= 3u)
        mlogf("MON_TICK n=%u rate=%d period=%u now=%llu",
              (unsigned)g_mon_sample_count, (int)g_mon_buf_rate,
              (unsigned)period, (unsigned long long)now);

    PilotTelemetry t;
    memset(&t, 0, sizeof(t));
    t.cmos_c10 = -999;
    t.body_c10 = -999;
    t.batt_c10 = -999;
    t.batt_pct = -1;
    (void)canvas_cp_read_telemetry(&t);

    sample_cpu();
    sample_sd();
    /* Pass the real instant so a short-lived peak is not sampled and stamped
     * with a time that is already behind the frame being drawn. */
    sample_dmm();

    build_lines(&t);
    g_mon_last_render_ms = now;
    return 1;
}

void canvas_mon_widget_tick(void)
{
    /* Fallback path when the frame hook is unavailable: the worker loop is
     * far too slow for the 100 ms cadence, so run_once() still gates it. */
    (void)canvas_mon_widget_run_once();
}

/* ---- per-frame hook ----------------------------------------------------- */

#define APPFW_GOT_DRAW_FB 0x4F20228ull /* GraphicsEngine::drawFramebuffer() */

typedef void (*fn_void_self)(void *self);
static fn_void_self g_orig_draw_fb;

static void mon_draw_fb_hook(void *ge)
{
    /* Sample before Sony draws, so the value on screen belongs to the frame
     * that is being presented now rather than to the previous one. */
    (void)canvas_mon_widget_run_once();
    if (g_orig_draw_fb)
        g_orig_draw_fb(ge);
}

/* Chain onto the drawFramebuffer GOT slot that canvas_text.c already patches.
 * canvas_text.c saves the original inside its own hook, so the slot holds
 * pilot_draw_fb_hook by the time we get here and we can only chain to it, not
 * to the Sony function. */
static int mon_install_frame_hook(void)
{
    if (g_mon_frame_hooked)
        return 1;
    void *cur = NULL;
    if (!canvas_patch_appfw_got_read(APPFW_GOT_DRAW_FB, &cur) || !cur)
        return 0;
    g_orig_draw_fb = (fn_void_self)cur;
    if (!canvas_patch_appfw_got(APPFW_GOT_DRAW_FB, (void *)mon_draw_fb_hook))
        return 0;
    g_mon_frame_hooked = 1;
    mlogf("MON_FRAME_GOT draw=1");
    return 1;
}
