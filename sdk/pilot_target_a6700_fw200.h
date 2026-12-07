/* Auto-generated from targets/a6700_fw200.json by gen_target.py - DO NOT EDIT BY HAND */
#ifndef PILOT_TARGET_A6700_FW200_H
#define PILOT_TARGET_A6700_FW200_H

#include <stdint.h>
#include "cp_target_a6700_fw200.h"
#include "pilot_general_hook_blob_a6700_fw200.h"

#define PILOT_ACTIVE_TARGET_ID               "a6700_fw200"
#define PILOT_ACTIVE_TARGET_MODEL            "Sony ILCE-6700"
#define PILOT_ACTIVE_TARGET_FIRMWARE         "2.00"
#define PILOT_ACTIVE_CP_TARGET_CONFIG        kPilotCpTarget_a6700_fw200
#define PILOT_ACTIVE_STILL_HOOK_CODE         kPilotStillHookCode_a6700_fw200
#define PILOT_ACTIVE_STILL_HOOK_ENTRY_OFF    PILOT_STILL_HOOK_ENTRY_OFF_A6700_FW200
#define PILOT_ACTIVE_STILL_STATE_ADDR_OFF    PILOT_STILL_STATE_ADDR_OFF_A6700_FW200

/* CP still capture triple-site hooks */
#define PILOT_STILL_SITE_MAIN_VA             0x004823b0u
#define PILOT_STILL_SITE_SCN_VA              0x004817fau
#define PILOT_STILL_SITE_THM_VA              0x0048207cu
#define PILOT_STILL_STOCK_ENCODER_VA         0x00481aa9u
#define PILOT_STILL_FW_DLY_TSK_VA            0x005e7d7cu

static const uint8_t kPilotStillStockMain[12] = { 0xffu, 0xf7u, 0x7au, 0xfbu, 0x05u, 0x46u, 0x99u, 0xf8u, 0xbbu, 0x00u, 0x01u, 0x28u };
static const uint8_t kPilotStillStockScn[12]  = { 0x00u, 0xf0u, 0x55u, 0xf9u, 0x06u, 0x46u, 0x98u, 0xf8u, 0xbbu, 0x00u, 0x01u, 0x28u };
static const uint8_t kPilotStillStockThm[12]  = { 0xffu, 0xf7u, 0x14u, 0xfdu, 0x05u, 0x46u, 0x96u, 0xf8u, 0xbbu, 0x00u, 0x01u, 0x28u };

/* AP lib_appFw.so DMM offsets & instruction fingerprint */
#define PILOT_STILL_APPFW_THUNK_DMM_ALLOC    0x0349f524ULL
#define PILOT_STILL_APPFW_IMPL_DMM_ALLOC     0x0350d8c8ULL
#define PILOT_STILL_APPFW_INSN_DMM_ALLOC     0xa9be7bfdU
#define PILOT_STILL_APPFW_THUNK_DMM_FREE     0x0349f624ULL
#define PILOT_STILL_DMM_UNIT_JPG_AP          0x00000649U

/* AP lib_appFw.so sidb / mpr::Delete offsets & instruction fingerprint */
#define PILOT_MEDIA_APPFW_SIDB_SET0_BSS      0x1416b7a8ULL
#define PILOT_MEDIA_APPFW_MPR_DEL_LIST_NEW   0x035240bcULL
#define PILOT_MEDIA_APPFW_MPR_DEL_LIST_ADD   0x03528d88ULL
#define PILOT_MEDIA_APPFW_MPR_DEL_LIST_FREE  0x03523fa4ULL
#define PILOT_MEDIA_APPFW_MPR_DELETE         0x03531b94ULL
#define PILOT_MEDIA_APPFW_INSN_MPR_DELETE    0xd11a83ffU

#endif /* PILOT_TARGET_A6700_FW200_H */
