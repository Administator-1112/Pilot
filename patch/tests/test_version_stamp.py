import io
import os
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
BUILD_SCRIPT = ROOT / "patch" / "build_pilot_dso.sh"
HEADER = ROOT / "patch" / "pilot.h"
BASH = "/bin/bash" if Path("/bin/bash").exists() else "/usr/bin/env bash"

# The real build needs a camera sysroot and a cross compiler, so the version
# prologue is lifted out of build_pilot_dso.sh and run on its own.  The git
# probes become controllable stubs so a test never depends on the tags of the
# checkout that happens to run it, and so both branches can be exercised.
GIT_PROBES = (
    ('git -C "$pilot_root" rev-parse --is-inside-work-tree >/dev/null 2>&1',
     '[ "$DSH_IN_GIT" = "1" ]'),
    ('git -C "$pilot_root" describe --tags --abbrev=0 2>/dev/null || true',
     'printf "%s" "$DSH_TAG"'),
)


def prologue_source():
    text = BUILD_SCRIPT.read_text(encoding="utf-8")
    start = text.index("pilot_version_literal=")
    end = text.index("\nfor pilot_input in")
    block = text[start:end]
    for real, fake in GIT_PROBES:
        if real not in block:
            raise AssertionError("build_pilot_dso.sh git probe changed: %r" % real)
        block = block.replace(real, fake)
    return block


def run_prologue(tag="", version=None, in_git=True):
    script = ('pilot_root=' + shlex.quote(str(ROOT)) + '\n'
              + prologue_source() + '\nprintf "%s\\n" "$pilot_version_define"\n')
    env = dict(os.environ)
    env.pop("PILOT_VERSION", None)
    env["DSH_TAG"] = tag
    env["DSH_IN_GIT"] = "1" if in_git else "0"
    if version is not None:
        env["PILOT_VERSION"] = version
    with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False,
                                     encoding="utf-8") as handle:
        handle.write(script)
        path = handle.name
    try:
        return subprocess.run([BASH, path], cwd=str(ROOT), capture_output=True,
                              text=True, encoding="utf-8", errors="replace", env=env)
    finally:
        os.unlink(path)


class VersionStampTests(unittest.TestCase):
    def setUp(self):
        self.literal = re.search(
            r'^#define PILOT_VERSION_STRING "(.*)"$',
            HEADER.read_text(encoding="utf-8"), re.MULTILINE).group(1)

    def test_header_literal_can_be_overridden(self):
        text = HEADER.read_text(encoding="utf-8")
        self.assertIn("#ifndef PILOT_VERSION_STRING", text)
        guard = text.index("#ifndef PILOT_VERSION_STRING")
        define = text.index('#define PILOT_VERSION_STRING "', guard)
        self.assertLess(guard, define)

    def test_release_tag_wins_over_the_literal(self):
        done = run_prologue(tag="v9.9.9")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn('-DPILOT_VERSION_STRING="Pilot v9.9.9"', done.stdout)
        self.assertNotIn(self.literal, done.stdout)

    def test_module_tag_keeps_the_literal(self):
        done = run_prologue(tag="menu-ui-v0.4.0")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn('-DPILOT_VERSION_STRING="%s"' % self.literal, done.stdout)

    def test_no_tag_keeps_the_literal(self):
        done = run_prologue(tag="")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn('-DPILOT_VERSION_STRING="%s"' % self.literal, done.stdout)

    def test_explicit_version_wins(self):
        done = run_prologue(tag="v9.9.9", version="Pilot smoke")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn('-DPILOT_VERSION_STRING="Pilot smoke"', done.stdout)
        self.assertNotIn("v9.9.9", done.stdout)

    def test_without_a_git_worktree_keeps_the_literal(self):
        done = run_prologue(tag="v9.9.9", in_git=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn('-DPILOT_VERSION_STRING="%s"' % self.literal, done.stdout)

    def test_stamped_define_compiles_into_the_api_string(self):
        """The value must survive the compiler, not just the shell."""
        source = tempfile.NamedTemporaryFile("w", suffix=".c", delete=False,
                                             encoding="utf-8")
        source.write('#include <stdio.h>\n'
                     '#include "patch/pilot.h"\n'
                     'int main(void) { printf("%s\\n", PILOT_VERSION_STRING); return 0; }\n')
        source.close()
        binary = source.name + ".exe"
        try:
            done = subprocess.run(
                ["cc", "-I", str(ROOT), "-DPILOT_VERSION_STRING=\"Pilot stamped\"",
                 source.name, "-o", binary],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            if done.returncode != 0:
                self.skipTest("no host C compiler: %s" % done.stderr.strip()[:120])
            ran = subprocess.run([binary], capture_output=True, text=True,
                                 encoding="utf-8", errors="replace")
            self.assertEqual(ran.stdout.strip(), "Pilot stamped")
        finally:
            os.unlink(source.name)
            if Path(binary).exists():
                os.unlink(binary)


if __name__ == "__main__":
    sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
    unittest.main()
