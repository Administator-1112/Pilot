#define _GNU_SOURCE
#include "cp_still_image.h"
#include "cp_target_a6700_fw200.h"

#include <assert.h>
#include <stdio.h>

/* a6700-precapture capture-hooks/cp_hooks_a6700.h and controller state layout */
#define PRECAPTURE_CODE_VA 0x00551200u
#define PRECAPTURE_CODE_BYTES 1232u
#define PRECAPTURE_STATE_VA 0x01ABD800u
#define PRECAPTURE_STATE_BYTES 320u

static uint8_t ram[0x01AD0000u];
static uint8_t l1_ram[0x100u];
static uint8_t heap_ram[0x00040000u];
static unsigned write_count;
static int fail_code_write;

static uint8_t *mock_ptr(uint64_t va, size_t length)
{
    if (va <= sizeof(ram) && length <= sizeof(ram) - va)
        return ram + va;
    if (va >= 0x01AD4000u && va + length <= 0x01AD4100u)
        return l1_ram + (va - 0x01AD4000u);
    if (va >= 0x03620000u && va + length <= 0x03660000u)
        return heap_ram + (va - 0x03620000u);
    return NULL;
}

static PilotStatus mock_read(uint64_t va, void *out, size_t length)
{
    uint8_t *p = mock_ptr(va, length);
    assert(p != NULL);
    memcpy(out, p, length);
    return PILOT_STATUS_OK;
}

static PilotStatus mock_write(uint64_t va, const void *data, size_t length)
{
    uint8_t *p = mock_ptr(va, length);
    assert(p != NULL);
    /* Keep both precapture regions sacred even while emulating failure/retry. */
    assert(va + length <= PRECAPTURE_CODE_VA || va >= PRECAPTURE_CODE_VA + PRECAPTURE_CODE_BYTES);
    assert(va + length <= PRECAPTURE_STATE_VA || va >= PRECAPTURE_STATE_VA + PRECAPTURE_STATE_BYTES);
    if (fail_code_write && length > 2048u)
        return PILOT_STATUS_IO;
    memcpy(p, data, length);
    ++write_count;
    return PILOT_STATUS_OK;
}

static PilotStatus mock_patch(uint64_t va, const void *expected, const void *patch, size_t length)
{
    uint8_t *p = mock_ptr(va, length);
    assert(p != NULL);
    if (expected && memcmp(p, expected, length) != 0)
        return PILOT_STATUS_CONFLICT;
    PilotStatus rc = mock_write(va, patch, length);
    if (rc == PILOT_STATUS_OK && va == kPilotCpTarget_a6700_fw200.trigger_site_va &&
        length == 4u && memcmp(p, kPilotCpTarget_a6700_fw200.trigger_orig_bytes, 4u) != 0) {
        uint8_t *scratch = mock_ptr(kPilotCpTarget_a6700_fw200.uipc_scratch_va, 4u);
        if (memcmp(p, kPilotCpTarget_a6700_fw200.trigger_patch_bytes, 4u) != 0 ||
            !scratch || memcmp(scratch, kPilotCpTarget_a6700_fw200.icache_flush_stub_bytes, 4u) != 0) {
            uint32_t st_base = kPilotCpTarget_a6700_fw200.state_caves[0].start_va;
            uint32_t st_end = kPilotCpTarget_a6700_fw200.state_caves[0].end_va;
            for (uint32_t off = st_base; off + 32u <= st_end; off += 4u) {
                if (pilot_cpmem_rd_le32(ram + off) == PILOT_CPMEM_ARENA_MAGIC &&
                    pilot_cpmem_rd_le32(ram + off + 4u) == 0u) {
                    pilot_cpmem_wr_le32(ram + off + 4u, 6u);
                    pilot_cpmem_wr_le32(ram + off + 16u, 0x0361F100u);
                    pilot_cpmem_wr_le32(ram + off + 20u, 0x0361F400u);
                    pilot_cpmem_wr_le32(ram + off + 24u, 0x03620000u);
                    pilot_cpmem_wr_le32(ram + off + 28u, 0x03720000u);
                    pilot_cpmem_wr_le32(l1_ram + kPilotCpTarget_a6700_fw200.alias_l1_index * 4u, 0x0361F401u);
                    break;
                }
            }
        }
    }
    return rc;
}

static PilotStatus mock_log(const char *msg)
{
    fprintf(stderr, "LOG: %s\n", msg);
    return PILOT_STATUS_OK;
}
static const PilotLogApi log_api = {.print = mock_log};
static const PilotCpMemApi cp = {.read = mock_read, .write = mock_write, .patch = mock_patch};
static const PilotApi api = {.cp_mem = &cp, .log = &log_api};

static uint32_t branch_destination(uint32_t site, const uint8_t branch[4], int with_link)
{
    const uint32_t raw = pilot_cpmem_rd_le32(branch);
    const uint32_t s = (raw >> 10) & 1u;
    const uint32_t i1 = 1u ^ s ^ ((raw >> 29) & 1u);
    const uint32_t i2 = 1u ^ s ^ ((raw >> 27) & 1u);
    uint32_t displacement = (s << 24) | (i1 << 23) | (i2 << 22) |
                            ((raw & 0x3FFu) << 12) | (((raw >> 16) & 0x7FFu) << 1);
    assert(((raw >> 30) & 1u) == (unsigned)with_link);
    if (s)
        displacement |= 0xFE000000u;
    return site + 4u + displacement;
}

static void install_mock_hooks(const struct cp_still_hook *hooks, size_t count,
                               const uint8_t branches[][4], uint32_t tramp_base, uint32_t entry)
{
    for (size_t i = 0; i < count; ++i) {
        const struct cp_still_hook *h = &hooks[i];
        uint32_t tramp_va = tramp_base + (uint32_t)(i * 8u);
        assert(branch_destination(h->site, branches[i], h->with_link) == tramp_va);
        assert(ram[tramp_va] == 0xDFu && ram[tramp_va + 1u] == 0xF8u &&
               ram[tramp_va + 2u] == 0x00u && ram[tramp_va + 3u] == 0xF0u);
        assert(pilot_cpmem_rd_le32(ram + tramp_va + 4u) == ((entry + h->entry_offset) | 1u));
        assert(mock_patch(h->site, h->stock, branches[i], 4u) == PILOT_STATUS_OK);
    }
}

static void check_stub(const struct cp_still_image *image, uint32_t stub_rw_va,
                       uint32_t stub_exec_va, const uint8_t *code,
                       const struct cp_still_reloc *relocs, size_t count)
{
    uint8_t *p = mock_ptr(stub_rw_va, 4u);
    assert(p != NULL);
    for (size_t i = 0; i < count; ++i) {
        uint32_t addend = pilot_cpmem_rd_le32(code + relocs[i].offset);
        uint32_t actual = pilot_cpmem_rd_le32(p + relocs[i].offset);
        switch (relocs[i].base) {
        case CP_STILL_RELOC_CODE:
            assert((addend & 1u) && actual == stub_exec_va + addend);
            break;
        case CP_STILL_RELOC_TZ_STATE:
            assert(actual == image->tz_state_va + addend);
            break;
        case CP_STILL_RELOC_LV_STATE:
            assert(actual == image->lv_state_va + addend);
            break;
        case CP_STILL_RELOC_CTRL:
            assert(actual == image->ctrl_va + addend);
            break;
        }
    }
}

int main(void)
{
    struct cp_still_image image = {0};
    struct cp_still_image reload = {0};
    uint32_t occupied_code = 0, occupied_state = 0;
    const uint32_t tramp_off = (sizeof(kCpCcRoutePatch) + 15u) & ~15u;
    const uint32_t lv_heap_off = (CP_TZ_STUB_LEN + 15u) & ~15u;

    memcpy(ram + kPilotCpTarget_a6700_fw200.trigger_site_va,
           kPilotCpTarget_a6700_fw200.trigger_orig_bytes, 4u);
    pilot_cpmem_wr_le32(l1_ram + kPilotCpTarget_a6700_fw200.heap_l1_index * 4u,
                        kPilotCpTarget_a6700_fw200.heap_l1_expected);
    pilot_cpmem_wr_le32(l1_ram + kPilotCpTarget_a6700_fw200.alias_l1_index * 4u, 0u);
    memcpy(ram + CP_CC_ENTRY_VA, kCpCcEntryStock, 4u);
    for (size_t i = 0; i < CP_TZ_HOOK_COUNT; ++i)
        memcpy(ram + kCpTzHooks[i].site, kCpTzHooks[i].stock, 4u);
    for (size_t i = 0; i < CP_LV_HOOK_COUNT; ++i)
        memcpy(ram + kCpLvHooks[i].site, kCpLvHooks[i].stock, 4u);

    assert(pilot_cpmem_alloc_code(&api, &kPilotCpTarget_a6700_fw200, 1u, 128u,
                                 &occupied_code) == PILOT_STATUS_OK);
    assert(pilot_cpmem_alloc_state(&api, &kPilotCpTarget_a6700_fw200, 2u, 256u,
                                  &occupied_state) == PILOT_STATUS_OK);

    fail_code_write = 1;
    assert(pplut_cp_still_prepare(&api, &image) == PILOT_STATUS_IO);
    assert(image.cc_va == 0 && memcmp(ram + CP_CC_ENTRY_VA, kCpCcEntryStock, 4u) == 0);
    fail_code_write = 0;
    assert(pplut_cp_still_prepare(&api, &image) == PILOT_STATUS_OK);
    assert(image.cc_va >= occupied_code + 128u && image.tz_state_va >= occupied_state + 256u);
    assert(image.heap_rw_va >= 0x03620000u && image.heap_exec_va >= 0x03720000u);
    assert(branch_destination(CP_CC_ENTRY_VA, image.cc_branch, 0) == image.cc_va);
    assert(branch_destination(image.cc_va + CP_CC_RESUME_OFF,
                              ram + image.cc_va + CP_CC_RESUME_OFF, 0) == CP_CC_RESUME_VA);
    assert(branch_destination(image.cc_va + CP_CC_REDIRECT_OFF,
                              ram + image.cc_va + CP_CC_REDIRECT_OFF, 0) == CP_CC_REDIRECT_VA);
    check_stub(&image, image.heap_rw_va, image.heap_exec_va, kCpTzStubPatch, kCpTzRelocs,
               sizeof(kCpTzRelocs) / sizeof(kCpTzRelocs[0]));
    check_stub(&image, image.heap_rw_va + lv_heap_off, image.heap_exec_va + lv_heap_off,
               kCpLvStubPatch, kCpLvRelocs,
               sizeof(kCpLvRelocs) / sizeof(kCpLvRelocs[0]));
    install_mock_hooks(kCpTzHooks, CP_TZ_HOOK_COUNT, image.tz_branch,
                       image.cc_va + tramp_off, image.heap_exec_va);
    install_mock_hooks(kCpLvHooks, CP_LV_HOOK_COUNT, image.lv_branch,
                       image.cc_va + tramp_off + CP_TZ_HOOK_COUNT * 8u,
                       image.heap_exec_va + lv_heap_off);
    assert(pplut_cp_still_write_control(&api, &image, CP_STILL_LV_MODE_OFF, 2u) == PILOT_STATUS_OK);
    assert(pilot_cpmem_rd_le32(mock_ptr(image.ctrl_va, 4u)) == 2u);

    unsigned writes = write_count;
    assert(pplut_cp_still_prepare(&api, &reload) == PILOT_STATUS_OK);
    assert(reload.cc_va == image.cc_va && reload.heap_rw_va == image.heap_rw_va &&
           reload.tz_state_va == image.tz_state_va);
    assert(write_count == writes && pilot_cpmem_rd_le32(mock_ptr(image.ctrl_va, 4u)) == 2u);

    ram[image.cc_va] ^= 1u;
    assert(pplut_cp_still_prepare(&api, &reload) == PILOT_STATUS_CONFLICT);
    ram[kCpLvHooks[1].site] ^= 1u;
    assert(pplut_cp_still_prepare(&api, &reload) == PILOT_STATUS_CONFLICT);
    *mock_ptr(image.heap_rw_va - PILOT_CPMEM_HDR_BYTES, 1u) = 0u;
    assert(pplut_cp_still_write_control(&api, &image, CP_STILL_LV_MODE_OFF, 0u) == PILOT_STATUS_NOT_FOUND);
    assert(write_count == writes);

    puts("TEST_PPLUT_CP_IMAGE_ALL_PASS");
    return 0;
}
