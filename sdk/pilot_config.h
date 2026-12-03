#ifndef PILOT_SDK_CONFIG_H
#define PILOT_SDK_CONFIG_H
#include "pilot_compat.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
/* Read into caller-owned storage; reject missing terminators or truncation. */
static inline PilotStatus pm_config_read(const PilotApi *api, const char *name, char *buf, size_t cap) {
    const PilotFileApi *file = pm_file_api(api);
    PilotStatus rc;
    if (!buf || cap < 2 || !name) return PILOT_STATUS_INVALID_ARGUMENT;
    if (!PM_FILE_HAS(file, read)) { buf[0] = 0; return PILOT_STATUS_UNSUPPORTED; }
    memset(buf, 0xff, cap);
    rc = file->read(file, name, buf, cap);
    if (rc != PILOT_STATUS_OK) { buf[0] = 0; return rc; }
    if (!memchr(buf, 0, cap)) { buf[0] = 0; return PILOT_STATUS_RANGE; }
    return PILOT_STATUS_OK;
}
/* Exact line key; allow trailing horizontal whitespace and CRLF, not junk. */
static inline int pm_config_int(const char *buf, const char *key, int def, int min, int max) {
    size_t n = strlen(key);
    const char *p = buf;
    while (p && *p) {
        const char *end = strchr(p, '\n');
        const char *limit = end ? end : p + strlen(p);
        if ((size_t)(limit - p) > n && !memcmp(p, key, n) && p[n] == '=') {
            char *tail; long v;
            if (p + n + 1 == limit || ((p[n + 1] < '0' || p[n + 1] > '9') && p[n + 1] != '-' && p[n + 1] != '+')) return def;
            errno = 0; v = strtol(p + n + 1, &tail, 10);
            if (tail == p + n + 1 || errno == ERANGE || v < INT_MIN || v > INT_MAX ||
                v < min || v > max)
                return def;
            while (tail < limit && (*tail == ' ' || *tail == '\t')) ++tail;
            if (tail < limit && *tail == '\r') ++tail;
            if (tail != limit) return def;
            return (int)v;
        }
        p = end ? end + 1 : NULL;
    }
    return def;
}
static inline PilotStatus pm_config_write(const PilotApi *api, const char *name, const char *buf, size_t cap) {
    const PilotFileApi *file = pm_file_api(api);
    if (!name || !buf || !cap || !memchr(buf, 0, cap)) return PILOT_STATUS_INVALID_ARGUMENT;
    if (!PM_FILE_HAS(file, write)) return PILOT_STATUS_UNSUPPORTED;
    return file->write(file, name, buf);
}
#endif
