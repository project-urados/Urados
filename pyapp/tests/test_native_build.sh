#!/bin/sh
# Test pyappc's Appconfig-driven native shared-library build without Makefile.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT HUP INT TERM
PROJECT="$T/project"
mkdir -p "$PROJECT/py" "$PROJECT/native" "$PROJECT/include"

cat > "$PROJECT/Appconfig" <<'EOF'
Probe.pyz=py/*
native-lib=libprobe.so:native/probe.c
native-include=include
native-cflags=-std=c11 -Wall -Wextra -Werror
EOF
cat > "$PROJECT/py/main.py" <<'EOF'
print("pyappc-native-ok")
EOF
cat > "$PROJECT/include/probe.h" <<'EOF'
int probe_value(void);
EOF
cat > "$PROJECT/native/probe.c" <<'EOF'
#include "probe.h"
int probe_value(void) { return 42; }
EOF
cat > "$T/key" <<'EOF'
test-only placeholder signing key
EOF
cat > "$T/cert" <<'EOF'
test-only placeholder signing certificate
EOF
cat > "$T/fake-urdev" <<'PYEOF'
#!/usr/bin/env python3
import sys
import zipfile
from pathlib import Path

if len(sys.argv) < 4 or sys.argv[1] != "pack":
    raise SystemExit("fake urdev only supports pack")
root = Path(sys.argv[2])
with zipfile.ZipFile(sys.argv[3], "w", zipfile.ZIP_DEFLATED) as archive:
    for item in root.rglob("*"):
        if item.is_file():
            archive.write(item, item.relative_to(root).as_posix())
PYEOF
chmod +x "$T/fake-urdev"

"$HERE/build/pyappc" build "$PROJECT" "$T/probe.zip" \
    --name probe-app --version 1.0.0 \
    --key "$T/key" --cert "$T/cert" --urdev "$T/fake-urdev"

mkdir "$T/unpacked"
python3 - "$T/probe.zip" "$T/unpacked" <<'PYEOF'
import sys
import zipfile
with zipfile.ZipFile(sys.argv[1]) as archive:
    archive.extractall(sys.argv[2])
PYEOF

python3 - "$T/unpacked/app/lib/libprobe.so" <<'PYEOF'
import ctypes
import sys
library = ctypes.CDLL(sys.argv[1])
library.probe_value.argtypes = []
library.probe_value.restype = ctypes.c_int
if library.probe_value() != 42:
    raise SystemExit("native library returned the wrong value")
PYEOF

python3 -I -B "$T/unpacked/app/Probe.pyz" | grep -qx 'pyappc-native-ok'
echo 'pyappc native build test passed'
