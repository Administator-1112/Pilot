#ifndef PPLUT_CP_STILL_IMAGE_H
#define PPLUT_CP_STILL_IMAGE_H

#include "pilot.h"
#include "cp_still_layout.h"

struct cp_still_hook {
    uint32_t site;
    uint16_t entry_offset;
    uint8_t with_link;
    uint8_t stock[4];
};

enum cp_still_reloc_base {
    CP_STILL_RELOC_CODE,
    CP_STILL_RELOC_TZ_STATE,
    CP_STILL_RELOC_LV_STATE,
    CP_STILL_RELOC_CTRL,
};

struct cp_still_reloc {
    uint16_t offset;
    enum cp_still_reloc_base base;
};

#include "cp_cc_route.h"
#include "cp_lv_stub.h"
#include "cp_tanzaku_stub.h"

struct cp_still_image {
    uint32_t cc_va;
    uint32_t heap_rw_va;
    uint32_t heap_exec_va;
    uint32_t tz_state_va;
    uint32_t lv_state_va;
    uint32_t ctrl_va;
    uint8_t cc_branch[4];
    uint8_t tz_branch[CP_TZ_HOOK_COUNT][4];
    uint8_t lv_branch[CP_LV_HOOK_COUNT][4];
};

PilotStatus pplut_cp_still_prepare(const PilotApi *api, struct cp_still_image *out);
PilotStatus pplut_cp_still_write_control(const PilotApi *api, const struct cp_still_image *image,
                                         uint32_t offset, uint32_t value);

#endif
