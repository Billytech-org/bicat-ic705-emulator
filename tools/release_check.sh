#!/bin/sh
# SPDX-License-Identifier: MIT
# Privacy, size and firmware check for this repository. Exit 0 = no findings.
#
#   tools/release_check.sh [--history]
#
# Checks every file git would ship (tracked plus untracked-but-not-ignored) for:
#   * private network addresses (10.x, 192.168.x, 172.16-31.x, 100.64-127.x), development-host paths
#     and local user home paths;
#   * any file larger than 2 MB;
#   * firmware-like files (*.bin *.dat *.img *.elf *.hex *.exe *.dump *.raw *.zip *.7z) and pictures (they would
#     show the radio's screens);
#   * binary files, and files that start like an Icom update container;
#   * Ghidra exports (pseudo-C of a firmware);
#   * the maintainers' private identity strings (call signs, account names, host names, e-mail addresses). That
#     list is NOT in this repository, since it would publish what it looks for: it is read from the file named by
#     $RELEASE_CHECK_PRIVATE, or from the $RELEASE_CHECK_PATTERNS variable (one case-insensitive literal per line;
#     CI passes it as a secret). Without either the identity check is skipped with a warning, and fails if
#     $RELEASE_CHECK_REQUIRE_PRIVATE=1.
# --history also searches every blob in git history for the text patterns.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
HISTORY=0
[ "${1:-}" = --history ] && HISTORY=1
PRIV=
if [ -n "${RELEASE_CHECK_PRIVATE:-}" ]; then
    [ -f "$RELEASE_CHECK_PRIVATE" ] || { echo "release_check: $RELEASE_CHECK_PRIVATE not found" >&2; exit 2; }
    PRIV=$(cat "$RELEASE_CHECK_PRIVATE")
elif [ -n "${RELEASE_CHECK_PATTERNS:-}" ]; then
    PRIV=$RELEASE_CHECK_PATTERNS
fi
export PRIV HISTORY
exec python3 -I - <<'EOF'
import os, re, subprocess, sys

findings = []
def find(path, why):
    findings.append(f"{path}: {why}")

# Patterns are assembled from pieces so this script does not match itself.
TEXT = [
    (re.compile(r"(?<![\d.])10\.\d{1,3}\.\d{1,3}\.\d{1,3}(?![\d.])"), "private address 10.x"),
    (re.compile(r"(?<![\d.])192\.168\.\d{1,3}\.\d{1,3}(?![\d.])"), "private address 192.168.x"),
    (re.compile(r"(?<![\d.])172\.(1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3}(?![\d.])"), "private address 172.16-31.x"),
    (re.compile(r"(?<![\d.])100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.\d{1,3}\.\d{1,3}(?![\d.])"),
     "overlay-network address 100.64-127.x"),
    (re.compile("/" + "work" + "space" + r"\b"), "development-host path"),
    (re.compile("/" + "home" + r"/[a-z_][a-z0-9_-]*"), "local home path"),
    (re.compile(r"[A-Za-z]:\\\\?Users\\\\?[A-Za-z0-9._-]+", re.I), "Windows user profile path"),
    (re.compile(r"/\* ==== (?:FUN|LAB)" + r"_[0-9a-fA-F]{6,8} @"), "Ghidra export (decompiled firmware)"),
]
priv = [p.strip() for p in os.environ.get("PRIV", "").splitlines() if p.strip() and not p.startswith("#")]
for i, p in enumerate(priv):
    TEXT.append((re.compile(re.escape(p), re.I), "private identity string (pattern %d)" % (i + 1)))

FIRMWARE = re.compile(r"\.(bin|dat|img|elf|hex|exe|dump|raw|zip|7z|png|jpe?g|bmp|gif|webp|ppm)$", re.I)
CONTAINER = bytes([0x44, 0x00, 0x77, 0x55])          # first bytes of an Icom update container
LIMIT = 2 * 1024 * 1024

inside_git = subprocess.run(["git", "rev-parse"], capture_output=True).returncode == 0
if inside_git:
    files = subprocess.run(["git", "ls-files", "-z", "-co", "--exclude-standard"],
                           capture_output=True, check=True).stdout.decode().split("\0")
else:
    files = [os.path.relpath(os.path.join(d, f)) for d, ds, fs in os.walk(".") for f in fs
             if "/qemu-src" not in d and "/.git" not in d]
files = sorted(f for f in files if f and os.path.isfile(f))

for f in files:
    size = os.path.getsize(f)
    if size > LIMIT:
        find(f, f"larger than 2 MB ({size} bytes)")
    if FIRMWARE.search(f):
        find(f, "firmware-like file type or picture")
    data = open(f, "rb").read()
    if data[:4] == CONTAINER:
        find(f, "starts like an Icom update container")
    try:
        text = data.decode("utf-8")
        binary = "\0" in text
    except UnicodeDecodeError:
        text, binary = data.decode("latin-1"), True
    if binary:
        find(f, "binary file (nothing binary ships)")
    for n, line in enumerate(text.splitlines(), 1):
        for rx, why in TEXT:
            if rx.search(line):
                find(f"{f}:{n}", why)

if os.environ.get("HISTORY") == "1" and inside_git:
    log = subprocess.run(["git", "log", "-p", "--all", "--format=commit %H %an <%ae> %cn <%ce>%n%B"],
                         capture_output=True, check=True).stdout.decode("utf-8", "replace")
    for n, line in enumerate(log.splitlines(), 1):
        for rx, why in TEXT:
            if rx.search(line):
                find(f"history line {n}", why)

if not priv:
    print("release_check: WARNING: no private identity list supplied "
          "(RELEASE_CHECK_PRIVATE / RELEASE_CHECK_PATTERNS); identity check skipped", file=sys.stderr)
    if os.environ.get("RELEASE_CHECK_REQUIRE_PRIVATE") == "1":
        find("(config)", "private identity list required but not supplied")

for x in findings:
    print("FINDING", x)
print(f"release_check: {len(files)} files, {len(priv)} private patterns, "
      f"history={'yes' if os.environ.get('HISTORY') == '1' else 'no'}: {len(findings)} findings")
sys.exit(1 if findings else 0)
EOF
