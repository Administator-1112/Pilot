#!/usr/bin/env python3
"""Assemble pilot/sdk/cp_still_hook.S into a header-only byte array."""
import os
import subprocess
import sys
import tempfile

SDK_DIR = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(SDK_DIR, "cp_still_hook.S")
OUT = os.path.join(SDK_DIR, "pilot_general_hook_blob_a6700_fw200.h")
THUMB = os.environ.get("PILOT_THUMB_PREFIX", "arm-linux-gnueabihf-")


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="pilot-still-hook-") as tmp:
        obj = os.path.join(tmp, "hook.o")
        elf = os.path.join(tmp, "hook.elf")
        raw = os.path.join(tmp, "hook.bin")

        subprocess.check_call([f"{THUMB}as", "-march=armv7-a", "-mthumb", SRC, "-o", obj])
        subprocess.check_call([f"{THUMB}ld", "-Ttext=0", "-e", "pilot_still_hook_entry", obj, "-o", elf])
        subprocess.check_call([f"{THUMB}objcopy", "-O", "binary", "-j", ".text", elf, raw])
        nm_out = subprocess.check_output([f"{THUMB}nm", "--defined-only", elf], text=True)

        syms = {}
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) >= 3:
                syms[parts[2]] = int(parts[0], 16)

        blob = open(raw, "rb").read()
        entry_off = syms["pilot_still_hook_entry"] & ~1
        state_off = syms["pilot_still_state_addr"] & ~1

        lines = [
            "/* Auto-generated from cp_still_hook.S by gen_still_hook_blob.py - DO NOT EDIT BY HAND */",
            "#ifndef PILOT_GENERAL_HOOK_BLOB_A6700_FW200_H",
            "#define PILOT_GENERAL_HOOK_BLOB_A6700_FW200_H",
            "",
            "#include <stdint.h>",
            "",
            f"#define PILOT_STILL_HOOK_ENTRY_OFF_A6700_FW200 0x{entry_off:x}u",
            f"#define PILOT_STILL_STATE_ADDR_OFF_A6700_FW200 0x{state_off:x}u",
            "",
            f"static const uint8_t kPilotStillHookCode_a6700_fw200[{len(blob)}] = {{",
        ]
        for i in range(0, len(blob), 12):
            chunk = ", ".join(f"0x{b:02x}u" for b in blob[i : i + 12])
            lines.append(f"    {chunk},")
        lines.extend([
            "};",
            "",
            "#endif /* PILOT_GENERAL_HOOK_BLOB_A6700_FW200_H */",
            "",
        ])
        with open(OUT, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(lines))
        print(f"Generated {OUT} ({len(blob)} bytes, entry=0x{entry_off:x}, state=0x{state_off:x})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
