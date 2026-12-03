#ifndef PILOT_SDK_COMPAT_H
#define PILOT_SDK_COMPAT_H
#include "pilot.h"
#include <stddef.h>
/* The caller must provide an ABI header containing abi_version and struct_size. */
#define PM_HAS_FIELD(p, type, field) ((p) && (p)->struct_size >= offsetof(type, field) + sizeof(((type *)0)->field))
static inline int pm_api_compatible(const PilotApi *api, size_t required_size) {
    return api && api->struct_size >= offsetof(PilotApi, struct_size) + sizeof(api->struct_size) &&
           api->abi_version >= PILOT_ABI_VERSION && api->struct_size >= required_size;
}
static inline const PilotFileApi *pm_file_api(const PilotApi *api) {
    return pm_api_compatible(api, offsetof(PilotApi, file) + sizeof(api->file)) ? api->file : NULL;
}
#define PM_FILE_HAS(file, field) (PM_HAS_FIELD((file), PilotFileApi, field) && (file)->field)
#define PM_CP_HAS(cp, field) (PM_HAS_FIELD((cp), PilotCpMemApi, field) && (cp)->field)
#endif
