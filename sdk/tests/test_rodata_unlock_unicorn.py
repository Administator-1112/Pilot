#!/usr/bin/env python3
"""Unicorn verification of the generated Thumb-2 .rodata L1 XN=0 unlock stub."""

from __future__ import annotations

import json
import struct
import sys
from pathlib import Path

import capstone
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_MODE_THUMB
from unicorn.arm_const import (
    UC_ARM_REG_CPSR,
    UC_ARM_REG_LR,
    UC_ARM_REG_PC,
    UC_ARM_REG_R0,
    UC_ARM_REG_R1,
    UC_ARM_REG_R2,
    UC_ARM_REG_R3,
    UC_ARM_REG_R4,
    UC_ARM_REG_SP,
)

HERE = Path(__file__).resolve().parent
SDK_DIR = HERE.parent
TARGETS_DIR = SDK_DIR / "cp_targets"
sys.path.insert(0, str(TARGETS_DIR))
import gen_cp_target as gen  # noqa: E402


def main() -> None:
    cfg = json.loads((TARGETS_DIR / "a6700_fw200.json").read_text(encoding="utf-8"))
    stub_bytes, trig_bl = gen.build_rodata_unlock_stub(cfg)
    assert len(stub_bytes) == 64, f"Expected 64B stub, got {len(stub_bytes)}"

    uipc = cfg["uipc_v4"]
    ro = cfg["rodata_unlock"]
    stub_va = gen.parse_u32(ro["stub_va"])
    trig_site = gen.parse_u32(uipc["trigger_site_va"])
    trig_resume = gen.parse_u32(uipc["trigger_resume_va"])
    callee = gen.parse_u32(uipc["trigger_callee_va"])
    l1_start = gen.parse_u32(ro["l1_start_va"])

    print("Disassembly of unlock stub:")
    md_t = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
    for ins in md_t.disasm(stub_bytes[:-4], stub_va):
        print(f"  0x{ins.address:08x}: {ins.bytes.hex():8s}  {ins.mnemonic:8s} {ins.op_str}")
    print(f"  0x{stub_va + len(stub_bytes) - 4:08x}: literal=0x{struct.unpack_from('<I', stub_bytes, len(stub_bytes)-4)[0]:08x}")

    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    # Map code pages around trigger_site (0x004A7000), callee (0x005D5000), scratch (0x00C12000), L1 (0x01AD4000), stack
    for page_va in (0x004A7000, 0x005D5000, 0x00C12000, 0x01AD4000, 0x02200000):
        mu.mem_map(page_va, 0x2000)

    # 0x004A7E78: movs r0, #0x24; 0x004A7E7A: bl stub_va; 0x004A7E7E: nop (halt target)
    mu.mem_write(0x004A7E78, bytes.fromhex("2420") + trig_bl + bytes.fromhex("00bf"))
    mu.mem_write(stub_va, stub_bytes)

    # Fake ARM callee at 0x005D5B90:
    #   Check sp 8-byte aligned & r0 == 0x24; return 0x12345678
    #   Wait: test in Python via hook or simple ARM instructions:
    #   movw r0, #0x5678; movt r0, #0x1234; bx lr
    arm_callee = struct.pack("<III", 0xE3050678, 0xE3410234, 0xE12FFF1E)
    mu.mem_write(callee, arm_callee)

    # Stock L1[13..15]
    exp_before = [gen.parse_u32(x) for x in ro["expected_before"]]
    exp_after = [gen.parse_u32(x) for x in ro["expected_after"]]
    for i, val in enumerate(exp_before):
        mu.mem_write(l1_start + i * 4, struct.pack("<I", val))

    # Supervisor mode with IRQ enabled (0x13)
    mu.reg_write(UC_ARM_REG_CPSR, 0x13)
    mu.reg_write(UC_ARM_REG_SP, 0x02201000)
    mu.reg_write(UC_ARM_REG_R1, 0x11111111)
    mu.reg_write(UC_ARM_REG_R2, 0x22222222)
    mu.reg_write(UC_ARM_REG_R3, 0x33333333)
    mu.reg_write(UC_ARM_REG_R4, 0x44444444)
    mu.reg_write(UC_ARM_REG_LR, 0xCAFEBABE)

    observed_at_callee = {}
    def on_code(uc, addr, size, user_data):
        if addr == callee:
            observed_at_callee["r0"] = uc.reg_read(UC_ARM_REG_R0)
            observed_at_callee["r4"] = uc.reg_read(UC_ARM_REG_R4)
            observed_at_callee["sp"] = uc.reg_read(UC_ARM_REG_SP)
            observed_at_callee["cpsr"] = uc.reg_read(UC_ARM_REG_CPSR)

    from unicorn import UC_HOOK_CODE
    mu.hook_add(UC_HOOK_CODE, on_code, begin=callee, end=callee + 4)

    # Start at 0x004A7E78 in Thumb mode, stop at trig_resume (0x004A7E7E)
    mu.emu_start(0x004A7E78 | 1, trig_resume, count=1000)

    assert observed_at_callee.get("r0") == 0x24, observed_at_callee
    assert observed_at_callee.get("r4") == 0x44444444, observed_at_callee
    assert (observed_at_callee.get("sp", 1) & 7) == 0, observed_at_callee
    assert (observed_at_callee.get("cpsr", 0x80) & 0x80) == 0, observed_at_callee

    assert mu.reg_read(UC_ARM_REG_PC) == trig_resume
    assert mu.reg_read(UC_ARM_REG_R0) == 0x12345678
    assert mu.reg_read(UC_ARM_REG_R4) == 0x44444444
    assert mu.reg_read(UC_ARM_REG_SP) == 0x02201000
    assert (mu.reg_read(UC_ARM_REG_CPSR) & 0x80) == 0

    for i, want in enumerate(exp_after):
        got = struct.unpack("<I", mu.mem_read(l1_start + i * 4, 4))[0]
        assert got == want, f"L1[{i}] mismatch: got {got:#x} != {want:#x}"

    print("UNICORN_RODATA_UNLOCK_PASS: L1[13..15] XN=1->0, r0/r4/sp/cpsr/callee preserved!")


if __name__ == "__main__":
    main()
