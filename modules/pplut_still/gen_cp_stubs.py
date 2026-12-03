#!/usr/bin/env python3
import os
import struct
import subprocess
import tempfile

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
CP_BIN = "/mnt/f/Temp/Downloads/a6700/cpapp-b.bin"
CP_BASE = 0x00108000
TZ_BASE = 0x00550FB4
CC_ROUTE_BASE = 0x00551334
TZ_CAVE_END = 0x00551368

CC = "arm-linux-gnueabihf-gcc"
LD = "arm-linux-gnueabihf-ld"
OBJCOPY = "arm-linux-gnueabihf-objcopy"
NM = "arm-linux-gnueabihf-nm"


def read_cp(va, size):
    with open(CP_BIN, "rb") as f:
        f.seek(va - CP_BASE)
        data = f.read(size)
        assert len(data) == size, f"Short read at {va:#x}"
        return data


def enc_thumb2_bl(src_va, dst_va, link=True):
    """Encode 32-bit Thumb-2 BL (link=True) or B.W (link=False)."""
    offset = dst_va - (src_va + 4)
    assert -(1 << 24) <= offset < (1 << 24) and (offset & 1) == 0, (
        f"Branch out of range: {src_va:#x} -> {dst_va:#x} (off={offset})"
    )
    S = (offset >> 24) & 1
    I1 = (offset >> 23) & 1
    I2 = (offset >> 22) & 1
    J1 = (~(I1 ^ S)) & 1
    J2 = (~(I2 ^ S)) & 1
    imm10 = (offset >> 12) & 0x3FF
    imm11 = (offset >> 1) & 0x7FF
    hw1 = 0xF000 | (S << 10) | imm10
    hw2 = (0xD000 if link else 0x9000) | (J1 << 13) | (J2 << 11) | imm11
    return struct.pack("<HH", hw1, hw2)


def compile_stub(src_name, base_va, max_bytes, workdir):
    src = os.path.join(SCRIPT_DIR, src_name)
    stem = os.path.splitext(src_name)[0]
    obj = os.path.join(workdir, stem + ".o")
    elf = os.path.join(workdir, stem + ".elf")
    binf = os.path.join(workdir, stem + ".bin")
    lds = os.path.join(workdir, stem + ".ld")

    with open(lds, "w") as f:
        f.write(
            f"SECTIONS {{\n"
            f"  . = {base_va:#x};\n"
            f"  .text : {{ *(.text.entry) *(.text*) *(.rodata*) }}\n"
            f"  .data : {{ *(.data*) }}\n"
            f"  .bss  : {{ *(.bss*) *(COMMON) }}\n"
            f"  /DISCARD/ : {{ *(.ARM.*) *(.comment) *(.note*) }}\n"
            f"}}\n"
        )

    cflags = [
        CC, "-mthumb", "-mcpu=cortex-a7", "-mfloat-abi=soft", "-Os",
        "-fno-builtin", "-fno-stack-protector",
        "-ffreestanding", "-nostdlib", "-fno-jump-tables",
        "-fno-tree-loop-distribute-patterns",
        "-Wall", "-Wextra", "-Werror",
        "-c", src, "-o", obj,
    ]
    subprocess.run(cflags, check=True)

    # Reject any external undefined symbol or non-empty data/bss
    nm_out = subprocess.check_output([NM, "-u", obj], text=True).strip()
    assert not nm_out, f"Undefined symbols in {src_name}:\n{nm_out}"

    subprocess.run([LD, "-T", lds, "-o", elf, obj], check=True)
    sec_out = subprocess.check_output(["arm-linux-gnueabihf-size", "-A", elf], text=True)
    for line in sec_out.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] in (".data", ".bss"):
            assert int(parts[1]) == 0, f"Non-zero {parts[0]} in {elf}: {line}"

    subprocess.run([OBJCOPY, "-O", "binary", "-j", ".text", elf, binf], check=True)
    with open(binf, "rb") as f:
        blob = f.read()
    # Pad to 4-byte multiple with Thumb NOP (0xbf00) if needed
    while len(blob) % 4 != 0:
        blob += b"\x00\xbf"
    assert len(blob) <= max_bytes, f"{src_name} size {len(blob)} > max {max_bytes}"

    syms = {}
    nm_all = subprocess.check_output([NM, "--defined-only", elf], text=True)
    for line in nm_all.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms[parts[2]] = int(parts[0], 16) & ~1

    return blob, syms, elf


def fmt_c_bytes(data, indent=4):
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i:i+16]
        lines.append(" " * indent + ", ".join(f"0x{b:02X}u" for b in chunk) + ",")
    return "\n".join(lines)


def write_cc_route_header():
    entry = 0x0023D2C4
    stock = bytes.fromhex(
        "00 f0 a8 81 43 f2 94 01 c0 f2 6f 11 49 78 49 07 40 f1 a0 81 "
        "d0 f8 dc 11 00 29 00 f0 9b 81 90 f8 66 30 02 2b 40 f0 96 81"
    )
    assert read_cp(entry, len(stock)) == stock
    resume = entry + len(stock)
    reject = CC_ROUTE_BASE + len(stock) + 4
    code = bytearray(stock)
    for off, condition in ((0, 0), (16, 5), (26, 0), (36, 1)):
        displacement = reject - (CC_ROUTE_BASE + off + 4)
        assert 0 <= displacement <= 254 and displacement % 2 == 0
        code[off:off + 4] = struct.pack("<HH", 0xD000 | condition << 8 | displacement // 2, 0xBF00)
    code += enc_thumb2_bl(CC_ROUTE_BASE + len(code), resume, False)
    # The stock path still restores r4 from ip. Only a redirected call needs sp+0.
    code += struct.pack("<H", 0x9400)
    code += enc_thumb2_bl(CC_ROUTE_BASE + len(code), 0x0023D578, False)
    assert CC_ROUTE_BASE + len(code) <= TZ_CAVE_END
    route_stock = read_cp(CC_ROUTE_BASE, len(code))
    dispatch = enc_thumb2_bl(entry, CC_ROUTE_BASE, False)
    header = f"""/* Generated still color route. The main function's register saves stay stock. */
#ifndef CP_CC_ROUTE_H
#define CP_CC_ROUTE_H

#include <stdint.h>

#define CP_CC_ROUTE_VA  {CC_ROUTE_BASE:#010x}ULL
#define CP_CC_ENTRY_VA  {entry:#010x}ULL

static const uint8_t kCpCcRouteStock[] = {{
{fmt_c_bytes(route_stock)}
}};
static const uint8_t kCpCcRoutePatch[] = {{
{fmt_c_bytes(code)}
}};
static const uint8_t kCpCcEntryStock[] = {{
{fmt_c_bytes(stock[:4])}
}};
static const uint8_t kCpCcEntryPatch[] = {{
{fmt_c_bytes(dispatch)}
}};

#endif
"""
    with open(os.path.join(SCRIPT_DIR, "cp_cc_route.h"), "w") as file:
        file.write(header)


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tz_blob, tz_syms, _ = compile_stub("cp_tanzaku_stub.c", TZ_BASE, CC_ROUTE_BASE - TZ_BASE, tmp)
        lv_blob, lv_syms, lv_elf = compile_stub("cp_lv_stub.c", 0x005513AC, 2208, tmp)
        write_cc_route_header()

        print(f"TZ stub: len={len(tz_blob)} / {CC_ROUTE_BASE - TZ_BASE}, syms={{xfer:{tz_syms['tz_xfer_hook']:#x}, rel0:{tz_syms['tz_rel0_hook']:#x}, rel1:{tz_syms['tz_rel1_hook']:#x}}}")
        print(f"LV stub: len={len(lv_blob)} / 2208, syms={{start:{lv_syms['lv_start_dst_hook']:#x}, end:{lv_syms['lv_rc_end_hook']:#x}, guard:{lv_syms['lv_vfx_acq_guard']:#x}, pool:{lv_syms['lv_pool_sel_hook']:#x}}}")
        assert tz_syms["tz_xfer_hook"] == 0x00550FB4
        assert lv_syms["lv_start_dst_hook"] == 0x005513AC

        # Verify TZ hook stock bytes and build patches
        tz_hooks = [
            ("XFER", 0x004758C0, b"\xCC\xF0\x58\xF8", tz_syms["tz_xfer_hook"], True),
            ("REL0", 0x00475CE4, b"\x20\xF3\xE9\xF0", tz_syms["tz_rel0_hook"], True),
            ("REL1", 0x00475CEC, b"\x21\xF3\xC4\xF0", tz_syms["tz_rel1_hook"], True),
        ]
        for name, hva, exp_stock, dst, is_bl in tz_hooks:
            actual = read_cp(hva, 4)
            assert actual == exp_stock, f"TZ {name} stock mismatch at {hva:#x}: {actual.hex()} != {exp_stock.hex()}"

        tz_stub_stock = read_cp(0x00550FB4, len(tz_blob))
        tz_ctrl_stock = read_cp(0x00551398, 8)
        assert tz_ctrl_stock == bytes([0x0A, 0x00, 0x00, 0x00, 0x09, 0x6E, 0x75, 0x6D])

        tz_hdr = f"""/* Auto-generated Thumb-2 Tanzaku VFX MLUT trampoline for ILCE-6700 FW 2.00 (v12n)
 * Cave:  {TZ_BASE:#x}..{TZ_BASE + len(tz_blob):#x} ({len(tz_blob)} / {CC_ROUTE_BASE - TZ_BASE} bytes)
 * State: 0x01ABD800 (29 x u32 = 116 bytes)
 * Ctrl:  0x00551398 (8 bytes, UIPC-coherent CP read-only: +0 mode, +4 enable)
 * Entry points:
 *   tz_xfer_hook = {tz_syms['tz_xfer_hook']:#010x} (hooked from 0x004758C0)
 *   tz_rel0_hook = {tz_syms['tz_rel0_hook']:#010x} (hooked from 0x00475CE4)
 *   tz_rel1_hook = {tz_syms['tz_rel1_hook']:#010x} (hooked from 0x00475CEC)
 */
#ifndef CP_TANZAKU_STUB_H
#define CP_TANZAKU_STUB_H

#include <stdint.h>

#define CP_TZ_STUB_VA      0x00550FB4ULL
#define CP_TZ_STUB_LEN     {len(tz_blob)}u
#define CP_TZ_STATE_VA     0x01ABD800ULL
#define CP_TZ_CTRL_VA      0x00551398ULL
#define CP_TZ_MODE_VA      0x00551398ULL
#define CP_TZ_ENABLE_VA    0x0055139CULL
#define CP_TZ_STATE_WORDS  29u

#define CP_TZ_HOOK_XFER_VA 0x004758C0ULL
#define CP_TZ_HOOK_REL0_VA 0x00475CE4ULL
#define CP_TZ_HOOK_REL1_VA 0x00475CECULL

static const uint8_t kCpTzCtrlStock[8] = {{
    {", ".join(f"0x{b:02X}u" for b in tz_ctrl_stock)}
}};

static const uint8_t kCpTzHookStock[3][4] = {{
    {{ {", ".join(f"0x{b:02X}u" for b in tz_hooks[0][2])} }}, /* 0x004758C0: bl 0x00541974 */
    {{ {", ".join(f"0x{b:02X}u" for b in tz_hooks[1][2])} }}, /* 0x00475CE4: bl 0x00B95EBA */
    {{ {", ".join(f"0x{b:02X}u" for b in tz_hooks[2][2])} }}, /* 0x00475CEC: bl 0x00B96E78 */
}};

static const uint8_t kCpTzHookPatch[3][4] = {{
    {{ {", ".join(f"0x{b:02X}u" for b in enc_thumb2_bl(tz_hooks[0][1], tz_hooks[0][3], True))} }}, /* bl tz_xfer_hook */
    {{ {", ".join(f"0x{b:02X}u" for b in enc_thumb2_bl(tz_hooks[1][1], tz_hooks[1][3], True))} }}, /* bl tz_rel0_hook */
    {{ {", ".join(f"0x{b:02X}u" for b in enc_thumb2_bl(tz_hooks[2][1], tz_hooks[2][3], True))} }}, /* bl tz_rel1_hook */
}};

static const uint8_t kCpTzStubStock[CP_TZ_STUB_LEN] = {{
{fmt_c_bytes(tz_blob_stock := tz_stub_stock)}
}};

static const uint8_t kCpTzStubPatch[CP_TZ_STUB_LEN] = {{
{fmt_c_bytes(tz_blob)}
}};

#endif
"""
        with open(os.path.join(SCRIPT_DIR, "cp_tanzaku_stub.h"), "w") as f:
            f.write(tz_hdr)

        # Verify LV hook stock bytes
        lv_hooks = [
            ("START",   0x004C4FF2, b"\x14\xF0\x23\xFD", lv_syms["lv_start_dst_hook"], True),
            ("END",     0x004C4C44, b"\xED\xF7\x14\xB8", lv_syms["lv_rc_end_hook"],    False),
            ("GUARD0",  0x00541034, b"\x00\xF0\x6E\xF8", lv_syms["lv_vfx_acq_guard"],  True),
            ("GUARD1",  0x0054152A, b"\xFF\xF7\xF3\xFD", lv_syms["lv_vfx_acq_guard"],  True),
            ("GUARD2",  0x0054164C, b"\xFF\xF7\x62\xFD", lv_syms["lv_vfx_acq_guard"],  True),
            ("GUARD3",  0x00B9673C, b"\xAA\xF5\xEA\xF4", lv_syms["lv_vfx_acq_guard"],  True),
            ("GUARD4",  0x00B967E6, b"\xAA\xF5\x95\xF4", lv_syms["lv_vfx_acq_guard"],  True),
            ("VDF",     0x001F6D18, b"\xD5\xF0\x2E\xF6", lv_syms["lv_vdf_update_hook"], True),
            ("POOLSEL", 0x00B03340, b"\x47\xF2\x84\x70", lv_syms["lv_pool_sel_hook"],  False),
        ]
        for name, hva, exp_stock, dst, is_bl in lv_hooks:
            actual = read_cp(hva, 4)
            assert actual == exp_stock, f"LV {name} stock mismatch at {hva:#x}: {actual.hex()} != {exp_stock.hex()}"

        lv_stub_stock = read_cp(0x005513AC, len(lv_blob))
        lv_ctrl_stock = read_cp(0x00551390, 8)
        assert lv_ctrl_stock == bytes([0x75, 0x70, 0x49, 0x44, 0x00, 0x00, 0x00, 0x00])

        lv_hook_vas_str = "\n".join(
            f"    {hva:#010x}ULL, /* {name} */" for name, hva, _, _, _ in lv_hooks
        )
        lv_hook_stock_str = "\n".join(
            f"    {{ {', '.join(f'0x{b:02X}u' for b in stk)} }}, /* {hva:#010x} {name} */"
            for name, hva, stk, _, _ in lv_hooks
        )
        lv_hook_patch_str = "\n".join(
            f"    {{ {', '.join(f'0x{b:02X}u' for b in enc_thumb2_bl(hva, dst, is_bl))} }}, /* {hva:#010x} -> {dst:#010x} */"
            for name, hva, _, dst, is_bl in lv_hooks
        )

        lv_hdr = f"""/* Auto-generated Thumb-2 Still LiveView VFX0+MLUT 3D LUT stub (v12t, ILCE-6700 FW 2.00)
 * Cave:  0x5513ac..0x{0x5513ac + len(lv_blob):x} ({len(lv_blob)} / 2208 bytes, dead bk z/g/help/r UART shell)
 * State: 0x01ABD900 (212 bytes = 53 u32), ch0 @ 0x01ABDA00 (800 B), arg0 @ 0x01ABDD20 (16 B)
 * Ctrl:  0x00551390 (8 bytes, UIPC-coherent CP read-only: +0 lv_mode, +4 ap_lutgen)
 * Entry points:
 *   lv_start_dst_hook = {lv_syms['lv_start_dst_hook']:#010x} (bl hook from 0x004C4FF2)
 *   lv_rc_end_hook    = {lv_syms['lv_rc_end_hook']:#010x} (b.w hook from 0x004C4C44)
 *   lv_vfx_acq_guard  = {lv_syms['lv_vfx_acq_guard']:#010x} (bl hooks from 5x ddl_VfxAcquire* -> 0x00541114)
 *   lv_vdf_update_hook = {lv_syms['lv_vdf_update_hook']:#010x} (bl hook from 0x001F6D18)
 *   lv_pool_sel_hook  = {lv_syms['lv_pool_sel_hook']:#010x} (b.w hook from 0x00B03340)
 */
#ifndef CP_LV_STUB_H
#define CP_LV_STUB_H

#include <stdint.h>

#define CP_LV_STUB_VA         0x005513ACULL
#define CP_LV_STUB_LEN        {len(lv_blob)}u
#define CP_LV_STATE_VA        0x01ABD900ULL
#define CP_LV_CTRL_VA         0x00551390ULL
#define CP_LV_MODE_VA         0x00551390ULL
#define CP_LV_LUTGEN_VA       0x00551394ULL
#define CP_LV_STATE_WORDS     53u
#define CP_LV_MAGIC           0x4C564D4Cu

#define CP_LV_HOOK_COUNT      {len(lv_hooks)}u
#define CP_LV_HOOK_START_VA   0x004C4FF2ULL
#define CP_LV_HOOK_END_VA     0x004C4C44ULL
#define CP_LV_HOOK_POOL_VA    0x00B03340ULL

static const uint8_t kCpLvCtrlStock[8] = {{
    {", ".join(f"0x{b:02X}u" for b in lv_ctrl_stock)}
}};

static const uint64_t kCpLvHookVas[CP_LV_HOOK_COUNT] = {{
{lv_hook_vas_str}
}};

static const uint8_t kCpLvHookStock[CP_LV_HOOK_COUNT][4] = {{
{lv_hook_stock_str}
}};

static const uint8_t kCpLvHookPatch[CP_LV_HOOK_COUNT][4] = {{
{lv_hook_patch_str}
}};

static const uint8_t kCpLvStubStock[CP_LV_STUB_LEN] = {{
{fmt_c_bytes(lv_stub_stock)}
}};

static const uint8_t kCpLvStubPatch[CP_LV_STUB_LEN] = {{
{fmt_c_bytes(lv_blob)}
}};

#endif
"""
        with open(os.path.join(SCRIPT_DIR, "cp_lv_stub.h"), "w") as f:
            f.write(lv_hdr)


if __name__ == "__main__":
    main()
