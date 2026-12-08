#define _GNU_SOURCE
#include "pilot_compat.h"
#include "pilot_ui.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define DEVICE "wlan0"
#define CONTROL "/tmp_network/run/wpa_supplicant/" DEVICE
#define SDB_PORT 5555

static char g_ssid[64] = "";
static char g_psk[128] = "";

static int load_wifi_conf(const PilotApi *api)
{
    if (g_ssid[0] && g_psk[0]) return 1;
    char buf[512] = "";
    if (!api || !PM_FILE_HAS(api->file, read) ||
        api->file->read(api->file, "wifi.conf", buf, sizeof(buf) - 1) != PILOT_STATUS_OK)
        return 0;
    char *cursor = NULL;
    for (char *line = strtok_r(buf, "\r\n", &cursor); line; line = strtok_r(NULL, "\r\n", &cursor)) {
        if (strncmp(line, "ssid=", 5) == 0) {
            snprintf(g_ssid, sizeof(g_ssid), "%s", line + 5);
        } else if (strncmp(line, "psk=", 4) == 0) {
            snprintf(g_psk, sizeof(g_psk), "%s", line + 4);
        }
    }
    return g_ssid[0] != 0 && g_psk[0] != 0;
}

#define FSYS_OPEN_READ 1
#define FSYS_OPEN_CREATE 0xE
#define FSYS_SEEK_SET 0
#define FSYS_SEEK_END 2

typedef int (*fsys_open_fn)(const char *path, void **handle_out, int flags);
typedef int (*fsys_read_fn)(void *handle, void *buffer, size_t length);
typedef int (*fsys_write_fn)(void *handle, const void *buffer, size_t length);
typedef int (*fsys_seek_fn)(void *handle, int64_t offset, int whence, int64_t *pos_out);
typedef int (*fsys_flush_fn)(void *handle);
typedef int (*fsys_close_fn)(void *handle);

static struct {
    fsys_open_fn open;
    fsys_read_fn read;
    fsys_write_fn write;
    fsys_seek_fn seek;
    fsys_flush_fn flush;
    fsys_close_fn close;
    char drive[4];
    int ready;
} g_fsys;

static void init_fsys(const PilotApi *api)
{
    if (g_fsys.ready) return;
    g_fsys.open = (fsys_open_fn)dlsym(RTLD_DEFAULT, "Fsys_Open");
    g_fsys.read = (fsys_read_fn)dlsym(RTLD_DEFAULT, "Fsys_Read");
    g_fsys.write = (fsys_write_fn)dlsym(RTLD_DEFAULT, "Fsys_Write");
    g_fsys.seek = (fsys_seek_fn)dlsym(RTLD_DEFAULT, "Fsys_Seek");
    g_fsys.flush = (fsys_flush_fn)dlsym(RTLD_DEFAULT, "Fsys_Flush");
    g_fsys.close = (fsys_close_fn)dlsym(RTLD_DEFAULT, "Fsys_Close");

    char dir[128] = "";
    if (api && api->get_module_dir &&
        api->get_module_dir("pilot_sdb", dir, sizeof(dir)) == PILOT_STATUS_OK &&
        isalpha((unsigned char)dir[0]) && dir[1] == ':') {
        g_fsys.drive[0] = dir[0];
        g_fsys.drive[1] = ':';
        g_fsys.drive[2] = 0;
    } else {
        strcpy(g_fsys.drive, "E:");
    }
    if (g_fsys.open && g_fsys.read && g_fsys.write && g_fsys.flush && g_fsys.close)
        g_fsys.ready = 1;
}

static int resolve_sd_path(const char *input, char *out, size_t cap)
{
    if (strncmp(input, "sd:/", 4) == 0) {
        snprintf(out, cap, "%s/%s", g_fsys.drive, input + 4);
        return 1;
    }
    if (isalpha((unsigned char)input[0]) && input[1] == ':' && input[2] == '/') {
        snprintf(out, cap, "%s", input);
        return 1;
    }
    return 0;
}

static int request(const char *command, char *reply, size_t capacity)
{
    struct sockaddr_un local = {.sun_family = AF_UNIX};
    struct sockaddr_un remote = {.sun_family = AF_UNIX, .sun_path = CONTROL};
    struct timeval timeout = {.tv_sec = 1};
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    ssize_t n = -1;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
        bind(fd, (struct sockaddr *)&local, offsetof(struct sockaddr_un, sun_path)) == 0 &&
        connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0 &&
        send(fd, command, strlen(command), 0) == (ssize_t)strlen(command))
        n = recv(fd, reply, capacity - 1, MSG_TRUNC);
    int failure = n < 0 ? errno : n == 0 ? EPROTO : EMSGSIZE;
    close(fd);
    if (n < 1 || (size_t)n >= capacity) {
        errno = failure;
        return 0;
    }
    reply[n] = 0;
    return 1;
}

/* ----------------------------------------------------------------- CP RAM
 *
 * CPMEM READ/WRITE/PATCH expose PilotCpMemApi over the same socket, so CP
 * (BIONZ XR) state can be inspected without writing a module: no AP /proc
 * counter sees the CP side, and the interesting blocks (UPM telemetry, DRAM
 * pool levels) live only in CP address space.
 *
 * Access rules are the framework's, not ours: 0x00128000..0x011D7FFF excluding
 * 0x00C12D68..0x00C12FBF goes through the UIPC DACR patcher, other data above
 * 0x01000000 goes through /dev/pcidma. Anything else returns a status code.
 * One transfer is capped at PILOT_CP_MEM_TRANSFER_MAX bytes and needs the CP v4
 * patch installed; both surface as ordinary ERR lines.
 *
 * The cp_mem pointer is resolved once at module load: PilotApi instances are
 * per-module contexts, and the table they point into stays alive.
 */

static const PilotCpMemApi *g_cp_mem;
static pthread_mutex_t g_cp_lock = PTHREAD_MUTEX_INITIALIZER;

static int send_all(int fd, const void *buf, size_t len);
static void send_err(int fd, const char *msg);
static int recv_exact(int fd, void *buf, size_t len);

/* g_cp_mem is written once during module init, before the server thread accepts
 * its first client. Requests read it through here rather than dereferencing the
 * global, so a future re-read after a CP route change stays a one-line edit. The
 * lock is not held across the CP transfer itself: cp_read/write/patch_bytes call
 * this once and then talk to the api, and taking the lock around both would
 * self-deadlock (it is a plain, non-recursive mutex). */
static const PilotCpMemApi *cp_mem_api(void)
{
    const PilotCpMemApi *api;
    pthread_mutex_lock(&g_cp_lock);
    api = g_cp_mem;
    pthread_mutex_unlock(&g_cp_lock);
    return api;
}

#define CP_CHUNK_MAX 512

/* parse_u64 accepts "0x" hex or plain decimal and rejects anything it does not
 * consume end to end, so a typo like 0x011C696G cannot be silently truncated to
 * a valid-looking address. */
static int parse_u64(const char *text, unsigned long long *out)
{
    unsigned long long value = 0;
    int digits = 0;
    if (!text || !*text) return 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
        for (; isxdigit((unsigned char)*text); ++text) {
            unsigned char ch = (unsigned char)*text;
            if (digits >= 16) return 0;
            value = value * 16u + (unsigned long long)(ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10);
            ++digits;
        }
        if (*text != 0 || digits == 0) return 0;
        *out = value;
        return 1;
    }
    for (; *text >= '0' && *text <= '9'; ++text) {
        unsigned long long digit = (unsigned long long)(*text - '0');
        if (value > (UINT64_MAX - digit) / 10u) return 0;
        value = value * 10u + digit;
        ++digits;
    }
    if (*text != 0 || digits == 0) return 0;
    *out = value;
    return 1;
}

static PilotStatus cp_read_bytes(unsigned long long address, void *buffer, size_t length)
{
    const PilotCpMemApi *mem = cp_mem_api();
    unsigned char *out = buffer;
    size_t done = 0;
    if (!PM_CP_HAS(mem, read)) return PILOT_STATUS_UNSUPPORTED;
    while (done < length) {
        size_t want = length - done;
        if (want > CP_CHUNK_MAX) want = CP_CHUNK_MAX;
        PilotStatus status = mem->read(address + done, out + done, want);
        if (status != PILOT_STATUS_OK) return status;
        done += want;
    }
    return PILOT_STATUS_OK;
}

static PilotStatus cp_write_bytes(unsigned long long address, const void *buffer, size_t length)
{
    const PilotCpMemApi *mem = cp_mem_api();
    const unsigned char *in = buffer;
    size_t done = 0;
    if (!PM_CP_HAS(mem, write)) return PILOT_STATUS_UNSUPPORTED;
    while (done < length) {
        size_t want = length - done;
        if (want > CP_CHUNK_MAX) want = CP_CHUNK_MAX;
        PilotStatus status = mem->write(address + done, in + done, want);
        if (status != PILOT_STATUS_OK) return status;
        done += want;
    }
    return PILOT_STATUS_OK;
}

static PilotStatus cp_patch_bytes(unsigned long long address,
                                  const void *expected,
                                  const void *replacement,
                                  size_t length)
{
    const PilotCpMemApi *mem = cp_mem_api();
    const unsigned char *want = expected;
    const unsigned char *have = replacement;
    size_t done = 0;
    if (!PM_CP_HAS(mem, patch)) return PILOT_STATUS_UNSUPPORTED;
    while (done < length) {
        size_t chunk = length - done;
        if (chunk > CP_CHUNK_MAX) chunk = CP_CHUNK_MAX;
        PilotStatus status = mem->patch(address + done, want + done, have + done, chunk);
        if (status != PILOT_STATUS_OK) return status;
        done += chunk;
    }
    return PILOT_STATUS_OK;
}

static int hex_value(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Parses exactly 2*length hex characters and requires the string to end right
 * there, so a field can never absorb trailing junk. The length is checked up
 * front: callers hand in a NUL-terminated slice of the request line, and reading
 * text[length * 2] before knowing the slice is that long would walk past it. */
static int parse_hex_bytes(const char *text, unsigned char *out, size_t length)
{
    size_t i;
    if (!text || strlen(text) != length * 2) return 0;
    for (i = 0; i < length; ++i) {
        int hi = hex_value((unsigned char)text[i * 2]);
        int lo = hex_value((unsigned char)text[i * 2 + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 1;
}

static void cp_send_failure(int fd, const char *what, PilotStatus status)
{
    char line[96];
    snprintf(line, sizeof(line), "%s failed status=%d", what, (int)status);
    send_err(fd, line);
}

static void handle_cpmem_dump(int fd, char *args)
{
    unsigned long long address = 0, length = 0;
    unsigned char buffer[512];
    char *sp;
    PilotStatus status;

    sp = strchr(args, ' ');
    if (!sp) {
        send_err(fd, "usage: CPMEM READ <hex-address> <length>");
        return;
    }
    *sp = 0;
    if (!parse_u64(args, &address) || !parse_u64(sp + 1, &length)) {
        send_err(fd, "usage: CPMEM READ <hex-address> <length>");
        return;
    }
    if (length == 0 || length > sizeof(buffer)) {
        send_err(fd, "length must be 1..512");
        return;
    }
    /* PILOT_STATUS_UNSUPPORTED here almost always means the CP v4 patch is not
     * installed, so say that instead of making the caller guess. */
    status = cp_read_bytes(address, buffer, (size_t)length);
    if (status != PILOT_STATUS_OK) {
        char line[128];
        snprintf(line, sizeof(line),
                 "cpmem read status=%d (UNSUPPORTED means no CP patch or no v4 route)",
                 (int)status);
        send_err(fd, line);
        return;
    }

    /* Raw bytes after the same "OK <length>" header SHELL and GET use; the
     * client renders rows so a 512-byte dump is not sent as 2 KB of text. */
    char hdr[64];
    int hn = snprintf(hdr, sizeof(hdr), "OK %llu\n", length);
    if (hn <= 0 || send_all(fd, hdr, (size_t)hn) != 0) return;
    send_all(fd, buffer, (size_t)length);
}

static void handle_cpmem_write(int fd, char *args)
{
    unsigned long long address = 0, length = 0;
    unsigned char buffer[512];
    char *sp;
    PilotStatus status;

    sp = strchr(args, ' ');
    if (!sp) {
        send_err(fd, "usage: CPMEM WRITE <hex-address> <length>");
        return;
    }
    *sp = 0;
    if (!parse_u64(args, &address) || !parse_u64(sp + 1, &length)) {
        send_err(fd, "usage: CPMEM WRITE <hex-address> <length>");
        return;
    }
    if (length == 0 || length > sizeof(buffer)) {
        send_err(fd, "length must be 1..512");
        return;
    }
    if (recv_exact(fd, buffer, (size_t)length) != 0) {
        send_err(fd, "short payload");
        return;
    }
    status = cp_write_bytes(address, buffer, (size_t)length);
    if (status != PILOT_STATUS_OK) { cp_send_failure(fd, "cpmem write", status); return; }
    send_all(fd, "OK\n", 3);
}

/* CPMEM PATCH <hex-address> <length> <expected-hex> <replacement-hex>
 * The expected bytes travel in the command line so the write only lands when
 * the current CP bytes still match, which is what makes re-applying a probe
 * patch safe. */
static void handle_cpmem_patch(int fd, char *args)
{
    unsigned long long address = 0, length = 0;
    unsigned char expected[512], replacement[512];
    char *cursor = args;
    char *sp;
    PilotStatus status;

    sp = strchr(cursor, ' ');
    if (!sp) { send_err(fd, "usage: CPMEM PATCH <hex-address> <length> <hex> <hex>"); return; }
    *sp = 0;
    if (!parse_u64(cursor, &address)) { send_err(fd, "bad address"); return; }
    cursor = sp + 1;
    sp = strchr(cursor, ' ');
    if (!sp) { send_err(fd, "usage: CPMEM PATCH <hex-address> <length> <hex> <hex>"); return; }
    *sp = 0;
    if (!parse_u64(cursor, &length)) { send_err(fd, "bad length"); return; }
    if (length == 0 || length > sizeof(expected)) {
        send_err(fd, "length must be 1..512");
        return;
    }
    cursor = sp + 1;
    sp = strchr(cursor, ' ');
    if (!sp) { send_err(fd, "missing replacement bytes (fields are separated by one space)"); return; }
    *sp = 0;
    if (!parse_hex_bytes(cursor, expected, (size_t)length) ||
        !parse_hex_bytes(sp + 1, replacement, (size_t)length)) {
        send_err(fd, "bad hex payload");
        return;
    }
    status = cp_patch_bytes(address, expected, replacement, (size_t)length);
    if (status != PILOT_STATUS_OK) { cp_send_failure(fd, "cpmem patch", status); return; }
    send_all(fd, "OK\n", 3);
}

static void handle_cpmem(int fd, char *args)
{
    if (!cp_mem_api()) { send_err(fd, "cp_mem unavailable"); return; }
    if (strncmp(args, "READ ", 5) == 0) { handle_cpmem_dump(fd, args + 5); return; }
    if (strncmp(args, "WRITE ", 6) == 0) { handle_cpmem_write(fd, args + 6); return; }
    if (strncmp(args, "PATCH ", 6) == 0) { handle_cpmem_patch(fd, args + 6); return; }
    send_err(fd, "usage: CPMEM READ|WRITE|PATCH <hex-address> ...");
}

static void wlan_address(char *text, size_t capacity)
{
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces) != 0) {
        snprintf(text, capacity, "IPv4 query error %d", errno);
        return;
    }
    const char *state = DEVICE " absent";
    char ip[INET_ADDRSTRLEN];
    for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
        if (strcmp(i->ifa_name, DEVICE) != 0) continue;
        state = i->ifa_flags & IFF_UP ? DEVICE " no IPv4" : DEVICE " down";
        if (!(i->ifa_flags & IFF_UP) || !i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
            continue;
        const struct sockaddr_in *addr = (const struct sockaddr_in *)i->ifa_addr;
        if (addr->sin_addr.s_addr && inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip))) {
            state = ip;
            break;
        }
    }
    snprintf(text, capacity, "%s", state);
    freeifaddrs(interfaces);
}

static void bring_up_wifi(const PilotApi *api)
{
    if (!load_wifi_conf(api)) return;
    void *h = dlopen("libWlanResource.so", RTLD_NOLOAD | RTLD_NOW);
    if (!h) h = dlopen("libWlanResource.so", RTLD_NOW);
    if (!h) return;

    int (*start_wlan)(int, int, int) = dlsym(h, "_Z9startWlanbhh");
    if (!start_wlan || start_wlan(0, 0, 0) != 0) return;

    if (system("mkdir -p /tmp_network/run") != 0) {}
    FILE *wf = fopen("/tmp_network/sdb_wpa.conf", "w");
    if (wf) {
        fprintf(wf,
                "ctrl_interface=/tmp_network/run/wpa_supplicant\n"
                "ap_scan=1\n"
                "network={\n"
                "    ssid=\"%s\"\n"
                "    psk=\"%s\"\n"
                "}\n",
                g_ssid, g_psk);
        fclose(wf);
    }
    if (system("/usr/bin/wpa_supplicant -Dnl80211 -i wlan0 -c /tmp_network/sdb_wpa.conf -B >/tmp_network/wpa.log 2>&1") != 0) {}
}

static void describe(char *text, size_t capacity, const PilotApi *api)
{
    if (!load_wifi_conf(api)) {
        snprintf(text, capacity, "Missing wifi.conf (ssid=/psk=)");
        return;
    }
    static int tried_bringup = 0;
    char status[4096];
    if (!request("STATUS", status, sizeof(status))) {
        if (!tried_bringup) {
            tried_bringup = 1;
            bring_up_wifi(api);
        }
        char address[64];
        wlan_address(address, sizeof(address));
        snprintf(text, capacity, "%.40s | Wi-Fi starting", address);
        return;
    }

    const char *state = NULL;
    char *cursor = NULL;
    for (char *line = strtok_r(status, "\n", &cursor); line; line = strtok_r(NULL, "\n", &cursor)) {
        if (strncmp(line, "wpa_state=", 10) == 0) state = line + 10;
    }
    if (!state || strcmp(state, "COMPLETED") != 0) {
        snprintf(text, capacity, "%s | %s", g_ssid, state ? state : "unknown");
        return;
    }

    char address[64];
    wlan_address(address, sizeof(address));
    static int started_dhcp = 0;
    if (!started_dhcp && strcmp(address, DEVICE " no IPv4") == 0) {
        started_dhcp = 1;
        if (system("/usr/sbin/dhcpcd -4 -b wlan0 >/tmp_network/dhcpcd.log 2>&1") != 0) {}
    }
    snprintf(text, capacity, "%.40s | %.40s:%d", g_ssid, address, SDB_PORT);
}

static void *monitor(void *arg)
{
    const PilotApi *api = arg;
    sleep(5);
    char previous[128] = "", text[128];
    for (;;) {
        describe(text, sizeof(text), api);
        if (strcmp(previous, text) != 0 &&
            pilot_ui_set_module_desc("pilot_sdb.so", text) == PILOT_STATUS_OK) {
            snprintf(previous, sizeof(previous), "%s", text);
        }
        sleep(3);
    }
    return NULL;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_exact(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_line(int fd, char *buf, size_t cap)
{
    size_t i = 0;
    while (i + 1 < cap) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) return -1;
        if (c == '\n') {
            if (i > 0 && buf[i - 1] == '\r') --i;
            buf[i] = 0;
            return (int)i;
        }
        buf[i++] = c;
    }
    buf[i] = 0;
    return -1;
}

static void send_err(int fd, const char *msg)
{
    char line[256];
    int n = snprintf(line, sizeof(line), "ERR %s\n", msg);
    if (n > 0) send_all(fd, line, (size_t)n);
}

static int is_dangerous_cmd(const char *cmd)
{
    static const char *const blocked[] = {
        "rm", "rmdir", "unlink", "dd", "mkfs", "fdisk", "parted", "format", "halt", "poweroff"
    };
    const char *p = cmd;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || strchr(";|&`()$<>", *p))) ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && !strchr(";|&`()$<>", *p)) ++p;
        size_t len = (size_t)(p - start);
        const char *base = start;
        for (size_t i = 0; i < len; ++i) {
            if (start[i] == '/') base = start + i + 1;
        }
        size_t blen = (size_t)(p - base);
        for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); ++i) {
            if (strlen(blocked[i]) == blen && strncmp(base, blocked[i], blen) == 0)
                return 1;
        }
    }
    return 0;
}

static void handle_get_fsys(int fd, const char *sd_path)
{
    if (!g_fsys.ready || !g_fsys.seek) { send_err(fd, "fsys unavailable"); return; }
    void *handle = NULL;
    if (g_fsys.open(sd_path, &handle, FSYS_OPEN_READ) != 0 || !handle) {
        send_err(fd, "fsys open failed");
        return;
    }
    int64_t size = 0;
    if (g_fsys.seek(handle, 0, FSYS_SEEK_END, &size) != 0 || size < 0 ||
        g_fsys.seek(handle, 0, FSYS_SEEK_SET, NULL) != 0) {
        g_fsys.close(handle);
        send_err(fd, "fsys seek failed");
        return;
    }
    char hdr[64];
    int hn = snprintf(hdr, sizeof(hdr), "OK %lld\n", (long long)size);
    if (hn <= 0 || send_all(fd, hdr, (size_t)hn) != 0) {
        g_fsys.close(handle);
        return;
    }
    char buf[8192];
    int64_t rem = size;
    while (rem > 0) {
        size_t want = rem > (int64_t)sizeof(buf) ? sizeof(buf) : (size_t)rem;
        int n = g_fsys.read(handle, buf, want);
        if (n <= 0 || send_all(fd, buf, (size_t)n) != 0) break;
        rem -= n;
    }
    g_fsys.close(handle);
}

static void handle_put_fsys(int fd, const char *sd_path, long long size)
{
    if (!g_fsys.ready) { send_err(fd, "fsys unavailable"); return; }
    void *handle = NULL;
    if (g_fsys.open(sd_path, &handle, FSYS_OPEN_CREATE) != 0 || !handle) {
        send_err(fd, "fsys create failed");
        return;
    }
    char buf[8192];
    long long rem = size;
    int ok_flag = 1;
    while (rem > 0) {
        size_t want = rem > (long long)sizeof(buf) ? sizeof(buf) : (size_t)rem;
        ssize_t n = recv(fd, buf, want, 0);
        if (n <= 0) { ok_flag = 0; break; }
        size_t off = 0;
        while (off < (size_t)n) {
            int w = g_fsys.write(handle, buf + off, (size_t)n - off);
            if (w <= 0) { ok_flag = 0; break; }
            off += (size_t)w;
        }
        if (!ok_flag) break;
        rem -= n;
    }
    if (ok_flag && g_fsys.flush(handle) != 0) ok_flag = 0;
    if (g_fsys.close(handle) != 0) ok_flag = 0;
    if (!ok_flag) { send_err(fd, "fsys write failed"); return; }
    send_all(fd, "OK\n", 3);
}

static void handle_sdb_client(int fd)
{
    /* CPMEM PATCH carries two 1024-char hex strings for a 512-byte patch, so
     * the request line has to hold well over 2 KiB. */
    char line[4096];
    if (recv_line(fd, line, sizeof(line)) < 0) return;

    if (strcmp(line, "PING") == 0) {
        send_all(fd, "OK\n", 3);
        return;
    }

    if (strncmp(line, "SHELL ", 6) == 0) {
        if (is_dangerous_cmd(line + 6)) {
            send_err(fd, "dangerous command blocked");
            return;
        }
        char cmd[4100];   /* line is 4096, plus " 2>&1" */
        snprintf(cmd, sizeof(cmd), "%s 2>&1", line + 6);
        FILE *fp = popen(cmd, "r");
        if (!fp) { send_err(fd, strerror(errno)); return; }
        size_t cap = 4096, len = 0;
        char *out = malloc(cap);
        if (!out) { pclose(fp); send_err(fd, "oom"); return; }
        for (;;) {
            if (len + 1024 > cap) {
                if (cap >= 1024 * 1024) break;
                cap *= 2;
                char *tmp = realloc(out, cap);
                if (!tmp) break;
                out = tmp;
            }
            size_t n = fread(out + len, 1, cap - len, fp);
            if (n == 0) break;
            len += n;
        }
        pclose(fp);
        char hdr[64];
        int hn = snprintf(hdr, sizeof(hdr), "OK %zu\n", len);
        if (hn > 0 && send_all(fd, hdr, (size_t)hn) == 0 && len > 0)
            send_all(fd, out, len);
        free(out);
        return;
    }

    if (strncmp(line, "GET ", 4) == 0) {
        char sd_path[1024];
        if (resolve_sd_path(line + 4, sd_path, sizeof(sd_path))) {
            handle_get_fsys(fd, sd_path);
            return;
        }
        FILE *fp = fopen(line + 4, "rb");
        if (!fp) { send_err(fd, strerror(errno)); return; }
        if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); send_err(fd, strerror(errno)); return; }
        long sz = ftell(fp);
        if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); send_err(fd, strerror(errno)); return; }
        char hdr[64];
        int hn = snprintf(hdr, sizeof(hdr), "OK %ld\n", sz);
        if (hn <= 0 || send_all(fd, hdr, (size_t)hn) != 0) { fclose(fp); return; }
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            if (send_all(fd, buf, n) != 0) break;
        }
        fclose(fp);
        return;
    }

    if (strncmp(line, "PUT ", 4) == 0) {
        char *sp = strrchr(line + 4, ' ');
        if (!sp) { send_err(fd, "bad args"); return; }
        *sp = 0;
        const char *path = line + 4;
        long long size = strtoll(sp + 1, NULL, 10);
        if (size < 0) { send_err(fd, "bad size"); return; }

        char sd_path[1024];
        if (resolve_sd_path(path, sd_path, sizeof(sd_path))) {
            handle_put_fsys(fd, sd_path, size);
            return;
        }

        char tmp_path[4110];   /* line is 4096, plus ".sdbtmp" */
        snprintf(tmp_path, sizeof(tmp_path), "%s.sdbtmp", path);
        FILE *fp = fopen(tmp_path, "wb");
        if (!fp) { send_err(fd, strerror(errno)); return; }

        char buf[8192];
        long long rem = size;
        int ok_flag = 1;
        while (rem > 0) {
            size_t want = rem > (long long)sizeof(buf) ? sizeof(buf) : (size_t)rem;
            ssize_t n = recv(fd, buf, want, 0);
            if (n <= 0 || fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
                ok_flag = 0;
                break;
            }
            rem -= n;
        }
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);

        if (!ok_flag) {
            unlink(tmp_path);
            send_err(fd, "write failed");
            return;
        }
        if (rename(tmp_path, path) != 0) {
            int err = errno;
            unlink(tmp_path);
            send_err(fd, strerror(err));
            return;
        }
        send_all(fd, "OK\n", 3);
        return;
    }

    if (strncmp(line, "CPMEM ", 6) == 0) {
        handle_cpmem(fd, line + 6);
        return;
    }

    send_err(fd, "unknown cmd");
}

static void *sdb_server(void *arg)
{
    init_fsys((const PilotApi *)arg);
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return NULL;
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(SDB_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return NULL;
    }
    for (;;) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) {
            if (errno == EINTR) continue;
            sleep(1);
            continue;
        }
        handle_sdb_client(cli);
        close(cli);
    }
    return NULL;
}

__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static int started;
    const PilotFileApi *file = pm_file_api(api);
    if (!PM_FILE_HAS(file, read)) return PILOT_STATUS_UNSUPPORTED;
    if (pm_api_compatible(api, offsetof(PilotApi, cp_mem) + sizeof(api->cp_mem)) &&
        PM_CP_HAS(api->cp_mem, read)) {
        pthread_mutex_lock(&g_cp_lock);
        g_cp_mem = api->cp_mem;
        pthread_mutex_unlock(&g_cp_lock);
    }
    pthread_mutex_lock(&lock);
    if (!started) {
        pthread_t thread, sdb_thread;
        if (pthread_create(&thread, NULL, monitor, (void *)api) == 0) {
            pthread_detach(thread);
            started = 1;
        }
        if (pthread_create(&sdb_thread, NULL, sdb_server, (void *)api) == 0) {
            pthread_detach(sdb_thread);
        }
    }
    PilotStatus result = started ? PILOT_STATUS_OK : PILOT_STATUS_SYSTEM;
    pthread_mutex_unlock(&lock);
    return result;
}
