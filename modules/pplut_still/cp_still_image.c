#define _GNU_SOURCE
#include "cp_still_image.h"

#include "cp_target_a6700_fw200.h"
#include "pilot_mod_util.h"
#include "pilot_sdk.h"

#define CP_STILL_CODE_TAG 0x504C4331u
#define CP_STILL_HEAP_TAG 0x504C4831u
#define CP_STILL_STATE_TAG 0x504C5331u
#define CP_STILL_ALIGN16(n) (((n) + 15u) & ~15u)
#define CP_STILL_TRAMP_BYTES ((CP_TZ_HOOK_COUNT + CP_LV_HOOK_COUNT) * 8u)
#define CP_STILL_TRAMP_OFF CP_STILL_ALIGN16(sizeof(kCpCcRoutePatch))
#define CP_STILL_CAVE_BYTES (CP_STILL_TRAMP_OFF + CP_STILL_TRAMP_BYTES)
#define CP_STILL_HEAP_LV_OFF CP_STILL_ALIGN16(CP_TZ_STUB_LEN)
#define CP_STILL_HEAP_CTRL_OFF CP_STILL_ALIGN16(CP_STILL_HEAP_LV_OFF + CP_LV_STUB_LEN)

_Static_assert(CP_STILL_CAVE_BYTES <= PILOT_CP_MEM_TRANSFER_MAX,
               "CP cave image must fit in one read");
_Static_assert(CP_STILL_HEAP_CTRL_OFF + CP_STILL_CTRL_BYTES <= PILOT_CP_MEM_TRANSFER_MAX,
               "CP heap image must fit in one read");

static void relocate_stub(uint8_t *stub, uint32_t code_va,
                          const struct cp_still_image *image,
                          const struct cp_still_reloc *relocs, size_t count)
{
    const uint32_t bases[] = {code_va, image->tz_state_va, image->lv_state_va, image->ctrl_va};
    for (size_t i = 0; i < count; ++i) {
        uint8_t *slot = stub + relocs[i].offset;
        pilot_cpmem_wr_le32(slot, pilot_cpmem_rd_le32(slot) + bases[relocs[i].base]);
    }
}

static PilotStatus check_hook(const PilotApi *api, uint32_t site, const uint8_t stock[4],
                              const uint8_t branch[4], int *resident)
{
    uint8_t current[4];
    PilotStatus rc = api->cp_mem->read(site, current, sizeof(current));
    if (rc == PILOT_STATUS_OK && memcmp(current, stock, sizeof(current)) != 0) {
        if (memcmp(current, branch, sizeof(current)) == 0) {
            *resident = 1;
        } else {
            char message[96];
            snprintf(message, sizeof(message), "PPLUT_CP_IMAGE hook_conflict site=0x%08x word=0x%08x",
                     site, pilot_cpmem_rd_le32(current));
            pm_emit_log(api, message);
            rc = PILOT_STATUS_CONFLICT;
        }
    }
    return rc;
}

static PilotStatus prepare_hooks(const PilotApi *api, uint32_t exec_base,
                                 uint32_t tramp_base, uint8_t *tramp_buf,
                                 const struct cp_still_hook *hooks, size_t count,
                                 uint8_t branches[][4], int *resident)
{
    for (size_t i = 0; i < count; ++i) {
        const struct cp_still_hook *hook = &hooks[i];
        uint32_t tramp_va = tramp_base + (uint32_t)(i * 8u);
        uint8_t *tramp = tramp_buf + i * 8u;
        /* ldr.w pc, [pc, #0]; .word (target | 1) */
        tramp[0] = 0xDFu;
        tramp[1] = 0xF8u;
        tramp[2] = 0x00u;
        tramp[3] = 0xF0u;
        pilot_cpmem_wr_le32(tramp + 4u, (exec_base + hook->entry_offset) | 1u);

        if (pilot_cpmem_encode_thumb2_branch(hook->site, tramp_va,
                                             hook->with_link, branches[i]) != 0)
            return PILOT_STATUS_RANGE;

        PilotStatus rc = check_hook(api, hook->site, hook->stock, branches[i], resident);
        if (rc != PILOT_STATUS_OK)
            return rc;
    }
    return PILOT_STATUS_OK;
}

PilotStatus pplut_cp_still_prepare(const PilotApi *api, struct cp_still_image *out)
{
    PilotSdk sdk_storage;
    const PilotSdk *sdk = pilot_sdk_bind_cp(&sdk_storage, api, &kPilotCpTarget_a6700_fw200);
    struct cp_still_image image = {0};
    uint8_t cave_code[CP_STILL_CAVE_BYTES] = {0};
    uint8_t heap_code[CP_STILL_HEAP_CTRL_OFF] = {0};
    uint8_t cur_cave[sizeof(cave_code)];
    uint8_t cur_heap[sizeof(heap_code)];
    uint8_t state_marker[4];
    PilotCpAlloc heap_blk = {0};
    uint32_t code_va = 0, state_va = 0;
    uint32_t marker = 0;
    int resident = 0;
    int installed = 0;
    const char *stage = "alloc_cave";
    PilotStatus rc = sdk->cpmem->cave->alloc(sdk->cpmem->cave, CP_STILL_CODE_TAG,
                                             sizeof(cave_code), &code_va);
    if (rc != PILOT_STATUS_OK)
        goto report;

    stage = "alloc_heap";
    rc = sdk->cpmem->malloc(sdk->cpmem, CP_STILL_HEAP_TAG,
                            sizeof(heap_code) + CP_STILL_CTRL_BYTES, &heap_blk);
    if (rc != PILOT_STATUS_OK)
        goto report;

    stage = "alloc_state";
    rc = sdk->cpmem->cave->alloc_state(sdk->cpmem->cave, CP_STILL_STATE_TAG,
                                       CP_STILL_STATE_BYTES + sizeof(state_marker), &state_va);
    if (rc != PILOT_STATUS_OK)
        goto report;

    image.cc_va = code_va;
    image.heap_rw_va = heap_blk.rw_va;
    image.heap_exec_va = heap_blk.exec_va;
    image.tz_state_va = state_va;
    image.lv_state_va = state_va + CP_STILL_LV_STATE_OFF;
    image.ctrl_va = heap_blk.rw_va + CP_STILL_HEAP_CTRL_OFF;
    memcpy(cave_code, kCpCcRoutePatch, sizeof(kCpCcRoutePatch));
    memcpy(heap_code, kCpTzStubPatch, sizeof(kCpTzStubPatch));
    memcpy(heap_code + CP_STILL_HEAP_LV_OFF, kCpLvStubPatch, sizeof(kCpLvStubPatch));
    relocate_stub(heap_code, heap_blk.exec_va, &image,
                  kCpTzRelocs, sizeof(kCpTzRelocs) / sizeof(kCpTzRelocs[0]));
    relocate_stub(heap_code + CP_STILL_HEAP_LV_OFF, heap_blk.exec_va + CP_STILL_HEAP_LV_OFF, &image,
                  kCpLvRelocs, sizeof(kCpLvRelocs) / sizeof(kCpLvRelocs[0]));

    stage = "cc_branch";
    if (pilot_cpmem_encode_thumb2_branch(CP_CC_ENTRY_VA, code_va, 0, image.cc_branch) != 0 ||
        pilot_cpmem_encode_thumb2_branch(code_va + CP_CC_RESUME_OFF, CP_CC_RESUME_VA, 0,
                                         cave_code + CP_CC_RESUME_OFF) != 0 ||
        pilot_cpmem_encode_thumb2_branch(code_va + CP_CC_REDIRECT_OFF, CP_CC_REDIRECT_VA, 0,
                                         cave_code + CP_CC_REDIRECT_OFF) != 0) {
        rc = PILOT_STATUS_RANGE;
        goto report;
    }

    stage = "check_hooks";
    rc = check_hook(api, CP_CC_ENTRY_VA, kCpCcEntryStock, image.cc_branch, &resident);
    if (rc == PILOT_STATUS_OK)
        rc = prepare_hooks(api, heap_blk.exec_va, code_va + CP_STILL_TRAMP_OFF,
                           cave_code + CP_STILL_TRAMP_OFF,
                           kCpTzHooks, CP_TZ_HOOK_COUNT, image.tz_branch, &resident);
    if (rc == PILOT_STATUS_OK)
        rc = prepare_hooks(api, heap_blk.exec_va + CP_STILL_HEAP_LV_OFF,
                           code_va + CP_STILL_TRAMP_OFF + CP_TZ_HOOK_COUNT * 8u,
                           cave_code + CP_STILL_TRAMP_OFF + CP_TZ_HOOK_COUNT * 8u,
                           kCpLvHooks, CP_LV_HOOK_COUNT, image.lv_branch, &resident);
    if (rc != PILOT_STATUS_OK)
        goto report;

    stage = "read_image";
    rc = api->cp_mem->read(code_va, cur_cave, sizeof(cur_cave));
    if (rc == PILOT_STATUS_OK)
        rc = api->cp_mem->read(heap_blk.rw_va, cur_heap, sizeof(cur_heap));
    if (rc == PILOT_STATUS_OK)
        rc = api->cp_mem->read(state_va + CP_STILL_STATE_BYTES, state_marker, sizeof(state_marker));
    if (rc != PILOT_STATUS_OK)
        goto report;

    marker = CP_STILL_STATE_TAG ^ code_va ^ heap_blk.exec_va;
    if (memcmp(cur_cave, cave_code, sizeof(cave_code)) != 0 ||
        memcmp(cur_heap, heap_code, sizeof(heap_code)) != 0 ||
        pilot_cpmem_rd_le32(state_marker) != marker) {
        if (resident) {
            stage = "resident_image_conflict";
            rc = PILOT_STATUS_CONFLICT;
            goto report;
        }
        uint8_t state[CP_STILL_STATE_BYTES + sizeof(state_marker)] = {0};
        uint8_t control[CP_STILL_CTRL_BYTES] = {0};
        pilot_cpmem_wr_le32(state + CP_STILL_STATE_BYTES, marker);

        stage = "init_controls";
        rc = pilot_cpmem_write_blob(api, image.ctrl_va, control, sizeof(control));
        if (rc != PILOT_STATUS_OK)
            goto report;
        stage = "init_state";
        rc = pilot_cpmem_write_blob(api, state_va, state, sizeof(state));
        if (rc != PILOT_STATUS_OK)
            goto report;
        stage = "write_cave";
        rc = pilot_cpmem_write_blob(api, code_va, cave_code, sizeof(cave_code));
        if (rc != PILOT_STATUS_OK)
            goto report;
        stage = "write_heap";
        rc = sdk->cpmem->write_code(sdk->cpmem, &heap_blk, 0u, heap_code, sizeof(heap_code));
        if (rc != PILOT_STATUS_OK)
            goto report;
        installed = 1;
    }

    if (!installed && out->cc_va == code_va && out->heap_rw_va == heap_blk.rw_va &&
        out->tz_state_va == state_va)
        return PILOT_STATUS_OK;
    *out = image;
    stage = "ready";

report:
    {
        char message[192];
        snprintf(message, sizeof(message),
                 "PPLUT_CP_IMAGE stage=%s rc=%d cave=0x%08x cave_bytes=%u heap_rw=0x%08x heap_exec=0x%08x heap_bytes=%u state=0x%08x state_bytes=%u",
                 stage, (int)rc, code_va, (unsigned)sizeof(cave_code),
                 heap_blk.rw_va, heap_blk.exec_va, (unsigned)(sizeof(heap_code) + CP_STILL_CTRL_BYTES),
                 state_va, (unsigned)(CP_STILL_STATE_BYTES + sizeof(state_marker)));
        pm_emit_log(api, message);
    }
    return rc;
}

PilotStatus pplut_cp_still_write_control(const PilotApi *api, const struct cp_still_image *image,
                                         uint32_t offset, uint32_t value)
{
    uint8_t raw[PILOT_CPMEM_HDR_BYTES];
    PilotCpAllocHdr header;

    if (offset >= CP_STILL_CTRL_BYTES || (offset & 3u) != 0u)
        return PILOT_STATUS_INVALID_ARGUMENT;
    if (!image->heap_rw_va || !image->ctrl_va)
        return PILOT_STATUS_NOT_FOUND;
    PilotStatus rc = api->cp_mem->read(image->heap_rw_va - PILOT_CPMEM_HDR_BYTES, raw, sizeof(raw));
    if (rc != PILOT_STATUS_OK)
        return rc;

    pilot_cpmem_decode_hdr(raw, &header);
    if (header.magic != PILOT_CPMEM_ALLOC_MAGIC || header.tag != CP_STILL_HEAP_TAG ||
        header.state != PILOT_CPMEM_STATE_IN_USE ||
        header.total_size < PILOT_CPMEM_HDR_BYTES + CP_STILL_HEAP_CTRL_OFF + CP_STILL_CTRL_BYTES)
        return PILOT_STATUS_NOT_FOUND;

    return api->cp_mem->write(image->ctrl_va + offset, &value, sizeof(value));
}
