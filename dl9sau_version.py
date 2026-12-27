"""
PlatformIO pre-build script: stamp the companion_radio firmware with the
current git short-hash and today's build date.

  FIRMWARE_VERSION       -> "<base>-DL9SAU.gXXX"        (fits 20-byte wire field)
  FIRMWARE_BUILD_DATE    -> "DD Mon YYYY"               (fits 12-byte wire field)
  FIRMWARE_BUILD_TIME    -> "HH:MM"                     (CLI-only display)

<base> comes from examples/companion_radio/MyMesh.h (same single source of
truth as build.sh), so an upstream version bump does not require editing
this file again.

If the build is run outside a git checkout the hash falls back to "nogit"
so the firmware still has a deterministic version string.

The defines are passed via -D so the #ifndef FIRMWARE_VERSION block in
MyMesh.h keeps the source-default as a fallback for builds that do not
include this script.
"""
Import("env")
import os
import re
import subprocess
from datetime import datetime


def _base_version(repo_dir):
    """Read FIRMWARE_VERSION default from MyMesh.h (like build.sh does)."""
    try:
        path = os.path.join(repo_dir, "examples", "companion_radio", "MyMesh.h")
        with open(path, "r") as f:
            m = re.search(r'#define\s+FIRMWARE_VERSION\s+"([^"]+)"', f.read())
        if m:
            return m.group(1)
    except Exception:
        pass
    return "v1.19.0-DL9SAU"


def _git_short_hash(repo_dir):
    try:
        out = subprocess.check_output(
            ["git", "-C", repo_dir, "rev-parse", "--short=8", "HEAD"],
            stderr=subprocess.DEVNULL,
        )
        return out.decode().strip()
    except Exception:
        return "nogit"


git_hash = _git_short_hash(env["PROJECT_DIR"])
build_date = datetime.now().strftime("%d %b %Y")              # 11 chars
build_time = datetime.now().strftime("%H:%M")                 # 5 chars (CLI only)
# Format: "v1.17.1-DL9SAU.gXXX" (19 chars). 'g'-Prefix folgt der
# 'git describe'-Konvention; Punkt-Separator statt SemVer '+' weil
# jede Build-Variante materielle Aenderungen mitbringt (Features /
# Bugfixes), nicht nur Metadata. XXX = ERSTE 3 hex chars (= 12 Bit)
# vom 8-char git short hash. Mehr Eindeutigkeit als der frueher
# 2-char-Hash, ohne im 20-byte Wire-Feld zu wachsen.
# Aenderung 2026-06-14 (User-Wunsch): Lesbarkeit + Kollisions-Margin.
# Aenderung 2026-06-20 (User-Wunsch): Prefix statt Suffix. Frueher
# git_hash[-3:] = letzten 3 vom 8-char short hash = Midfix vom Vollhash.
# Mit git_hash[:3] (Prefix) sehen wir die gleichen 3 Chars auch wenn
# wir das full hash sehen (24e52ef1... -> 24e). Direkt vergleichbar
# mit 'git log --oneline'.
base_version = _base_version(env["PROJECT_DIR"])
firmware_version = "{}.g{}".format(base_version, git_hash[:3] if git_hash != "nogit" else "000")

# Use CPPDEFINES with the value already quoted so SCons/gcc see it as a
# proper string literal. Plain BUILD_FLAGS '-DFOO=\\"bar\\"' gets the
# backslashes stripped before gcc parses it.
env.Append(CPPDEFINES=[
    ("FIRMWARE_VERSION", env.StringifyMacro(firmware_version)),
    ("FIRMWARE_BUILD_DATE", env.StringifyMacro(build_date)),
    ("FIRMWARE_BUILD_TIME", env.StringifyMacro(build_time)),
])

print("[DL9SAU] FIRMWARE_VERSION    = {}".format(firmware_version))
print("[DL9SAU] FIRMWARE_BUILD_DATE = {}".format(build_date))
print("[DL9SAU] FIRMWARE_BUILD_TIME = {}".format(build_time))
