#!/usr/bin/env bash
set -euo pipefail

pilot_root=$(cd "$(dirname "$0")/.." && pwd)
pilot_sysroot=${PILOT_SYSROOT:?set PILOT_SYSROOT to a target sysroot}
pilot_cc=${PILOT_CC:-aarch64-linux-gnu-gcc-11}
pilot_python=${PILOT_PYTHON:-python3}
pilot_model=${PILOT_MODEL:-a6700}
pilot_models="$pilot_root/tools/pilot_tool/models.py"

"$pilot_python" "$pilot_models" --check >/dev/null
pilot_value() { "$pilot_python" "$pilot_models" "$pilot_model" "$1"; }
pilot_build_macro="$(pilot_value build_macro)"
pilot_soname="$(pilot_value dso_soname)"
pilot_output=${PILOT_OUT:-$pilot_root/build/$pilot_soname}
pilot_build=$(mktemp -d /tmp/pilot-dso-build.XXXXXX)
trap 'rm -rf "$pilot_build"' EXIT

# The menu shows PilotApi.version_string, which used to be a literal in pilot.h.
# A release binary therefore reported whatever the literal said when it was
# built: the v0.2.2 asset announced "Pilot v0.2.0" for three days and only a
# hand-edited literal fixed it.  Stamp the string from the release tag instead so
# it cannot drift from the tarball it ships in.  A tree without a tag (a fork, a
# CI checkout, a patch-version checkout) keeps the literal in pilot.h, which is
# always editable on the branch that ships the release.
pilot_version_literal=$(sed -n 's/^#define PILOT_VERSION_STRING "\(.*\)"$/\1/p' "$pilot_root/patch/pilot.h")
pilot_version_string=$pilot_version_literal
pilot_version_source="patch/pilot.h literal"
if [ "${PILOT_VERSION:-}" != "" ]; then
    pilot_version_string=$PILOT_VERSION
    pilot_version_source="PILOT_VERSION"
elif git -C "$pilot_root" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    pilot_tag=$(git -C "$pilot_root" describe --tags --abbrev=0 2>/dev/null || true)
    if [[ "$pilot_tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        pilot_version_string="Pilot $pilot_tag"
        pilot_version_source="tag $pilot_tag"
    elif [ "$pilot_tag" != "" ]; then
        echo "Pilot version: latest tag $pilot_tag is not a core vN.N.N release; keeping the pilot.h literal" >&2
    fi
fi
pilot_version_define="-DPILOT_VERSION_STRING=\"$pilot_version_string\""

for pilot_input in \
    "$pilot_root/patch/pilot_entry.c" \
    "$pilot_root/patch/pilot_fsys.c" \
    "$pilot_root/patch/pilot_time.c" \
    "$pilot_root/patch/pilot_api.c" \
    "$pilot_root/patch/pilot_memory.c" \
    "$pilot_root/patch/pilot_cp_mem.c" \
    "$pilot_root/patch/pilot_module_dir.c" \
    "$pilot_root/patch/pilot_module_files.c" \
    "$pilot_root/patch/pilot_modules.c"; do
    pilot_object="$pilot_build/$(basename "${pilot_input%.c}").o"
    "$pilot_cc" --sysroot="$pilot_sysroot" \
        -std=c11 -O2 -march=armv8-a -mno-outline-atomics \
        -fno-stack-protector -fPIC -fvisibility=hidden \
        -Wall -Wextra -Werror -D"$pilot_build_macro" "$pilot_version_define" \
        -c "$pilot_input" -o "$pilot_object"
done

mkdir -p "$(dirname "$pilot_output")"
"$pilot_cc" --sysroot="$pilot_sysroot" -shared -nostdlib \
    -Wl,-soname,"$pilot_soname" -Wl,--no-undefined -Wl,--no-as-needed \
    -L"$pilot_sysroot/lib" -o "$pilot_output" "$pilot_build"/*.o \
    -lgcc -l:libdl.so.2 -l:libpthread.so.0 -l:libc.so.6

if command -v readelf >/dev/null 2>&1; then
    pilot_symbols="$(readelf -sW "$pilot_output")"
    for pilot_symbol in "$(pilot_value mount_callback_symbol)" \
                        "$(pilot_value marker_symbol)" \
                        "$(pilot_value get_api_symbol)"; do
        grep -qF "$pilot_symbol" <<<"$pilot_symbols"
    done
    for pilot_other in $("$pilot_python" "$pilot_models" --ids); do
        if [ "$pilot_other" = "$pilot_model" ]; then continue; fi
        if grep -qF "pilot_${pilot_other}_v1_marker" <<<"$pilot_symbols"; then
            echo "Pilot DSO built for $pilot_model exports a marker belonging to $pilot_other" >&2
            exit 1
        fi
    done
fi

echo "Pilot model=$pilot_model soname=$pilot_soname"
echo "Pilot version: $pilot_version_string (from $pilot_version_source)"
sha256sum "$pilot_output"
stat -c 'size_bytes=%s' "$pilot_output"
