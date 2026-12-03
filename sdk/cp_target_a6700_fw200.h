/* Auto-generated from a6700_fw200.json by gen_cp_target.py - DO NOT EDIT BY HAND */
#ifndef PILOT_CP_TARGET_A6700_FW200_H
#define PILOT_CP_TARGET_A6700_FW200_H

#include "pilot_cpmem_alloc.h"

#define PILOT_CP_TARGET_A6700_FW200_ID "a6700_fw200"
#define PILOT_CP_TARGET_A6700_FW200_SHA256 "61b7fe5c0ce227ea865d799b81fe77ae359b7c5dcd39d13c9c2241d9cad23559"
#define PILOT_CP_TARGET_A6700_FW200_CODE_CAVE_COUNT 2u
#define PILOT_CP_TARGET_A6700_FW200_STATE_CAVE_COUNT 1u

static const PilotCpCaveRange kPilotCpCodeCaves_a6700_fw200[] = {
    { 0x005965E4u, 0x0059743Cu, 0u, "dmm_test_and_cli" }, /* 3672 B */
    { 0x00FC9860u, 0x00FC9A70u, 1u, "rodata_dmm_cli_strings" }, /* 528 B */
};

static const PilotCpCaveRange kPilotCpStateCaves_a6700_fw200[] = {
    { 0x01AC1000u, 0x01ACD700u, 0u, "bss_tail_pool" }, /* 50944 B */
};

static const uint8_t kPilotCpUnlockStub_a6700_fw200[64] = {
        0x1Fu, 0xB5u, 0xEFu, 0xF3u, 0x00u, 0x84u, 0x72u, 0xB6u, 0x0Cu, 0x48u, 0x03u, 0x21u,
        0x03u, 0x68u, 0x23u, 0xF0u, 0x10u, 0x03u, 0x03u, 0x60u, 0x04u, 0x30u, 0x01u, 0x39u,
        0xF8u, 0xD1u, 0xBFu, 0xF3u, 0x4Fu, 0x8Fu, 0x08u, 0xEEu, 0x13u, 0x1Fu, 0xBFu, 0xF3u,
        0x4Fu, 0x8Fu, 0xBFu, 0xF3u, 0x6Fu, 0x8Fu, 0x84u, 0xF3u, 0x00u, 0x89u, 0x9Du, 0xE8u,
        0x1Fu, 0x00u, 0xC2u, 0xF5u, 0xCEu, 0xE5u, 0x05u, 0xB0u, 0x00u, 0xBDu, 0x00u, 0xBFu,
        0x34u, 0x40u, 0xADu, 0x01u
};

static const PilotCpTargetConfig kPilotCpTarget_a6700_fw200 = {
    .target_id = "a6700_fw200",
    .model = "Sony ILCE-6700",
    .firmware = "2.00",
    .cp_base_va = 0x00108000u,
    .uipc_hook_site_va = 0x004A7E52u,
    .uipc_handler_va = 0x00C12D68u,
    .uipc_status_slot_va = 0x00C12FA0u,
    .uipc_scratch_va = 0x00C12FC0u,
    .uipc_scratch_size = 64u,
    .trigger_site_va = 0x004A7E7Au,
    .trigger_orig_bytes = { 0x2Du, 0xF1u, 0x8Au, 0xEEu },
    .trigger_patch_bytes = { 0x6Bu, 0xF3u, 0xA1u, 0xF0u },
    .rodata_unlock_enabled = 1u,
    .rodata_stub_va = 0x00C12FC0u,
    .rodata_stub_len = 64u,
    .rodata_stub_bytes = kPilotCpUnlockStub_a6700_fw200,
    .rodata_l1_start_va = 0x01AD4034u,
    .rodata_l1_count = 3u,
    .rodata_clear_mask = 0x00000010u,
    .code_caves = kPilotCpCodeCaves_a6700_fw200,
    .code_cave_count = 2u,
    .state_caves = kPilotCpStateCaves_a6700_fw200,
    .state_cave_count = 1u,
};

#endif
