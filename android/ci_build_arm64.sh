#!/usr/bin/env bash
set -euo pipefail

fail() { printf '%s\n' "$*" >&2; exit 1; }

# A public Actions log must not contain generated code or importer header contents.
build_step() {
    local label=$1
    shift
    printf '%s\n' "$label"
    if [[ -n ${GR_PRIVATE_BUILD_LOG:-} ]]; then
        "$@" >> "$GR_PRIVATE_BUILD_LOG" 2>&1 || fail "$label failed. Run this script locally to see the diagnostics."
    else
        "$@"
    fi
}

[[ $# == 1 ]] || fail "Usage: bash android/ci_build_arm64.sh INPUT_DIRECTORY"
inputs=$(realpath "$1")
cd "$(dirname "$0")/.."
for file in eboot.bin.elf keys_private.h debug.keystore meta/functions.json meta/jumptables.json; do
    [[ -s "$inputs/$file" ]] || fail "Missing private build input: $file"
done

importer=android/app/src/main/cpp/import
expected=$(awk -F '"' '/^#define EXPECTED_ELF_SHA256_HEX / {print $2}' "$importer/gr_import.c")
actual=$(sha256sum < "$inputs/eboot.bin.elf")
[[ -n "$expected" && "${actual%% *}" == "$expected" ]] || fail 'Wrong eboot: expected the decrypted Gravity Rush PCSA00011 01.01 ELF.'

umask 077
build_step 'Checking the Android debug signing key' keytool -list -keystore "$inputs/debug.keystore" \
    -storepass android -alias androiddebugkey
export ANDROID_USER_HOME
ANDROID_USER_HOME=$(mktemp -d)
trap 'rm -rf -- "$ANDROID_USER_HOME"' EXIT
install -m 600 "$inputs/debug.keystore" "$ANDROID_USER_HOME/debug.keystore"
install -m 600 "$inputs/keys_private.h" "$importer/keys_private.h"
cp "$inputs"/meta/*.json meta/

build_step 'Recompiling stock 30 fps game code' python recomp/main.py --elf "$inputs/eboot.bin.elf"
[[ -s gen/func_table.c ]] || fail 'Recompiler did not generate the game function table.'
(
    cd shadertool
    # The verified PCSA00011 01.01 ELF contains the entire shader corpus.
    build_step 'Scanning the game ELF for shaders' python scan.py "$inputs/eboot.bin.elf"
    build_step 'Translating shaders to SPIR-V' python build_all.py
)
python - <<'PY'
import json
from pathlib import Path

manifest = json.loads(Path('shadertool/out/manifest.json').read_text())
if not manifest['count'] or manifest['translated'] != manifest['count']:
    raise SystemExit('Shader translation incomplete. Build locally to see which shaders failed.')
PY
assets=android/app/src/main/assets
mkdir -p "$assets/shaders" "$assets/meta"
cp shadertool/out/*.spv shadertool/out/*.json "$assets/shaders/"
cp meta/functions.json "$assets/meta/"
(
    cd android
    build_step 'Building arm64-v8a APK' bash ./gradlew --no-daemon assembleDebug -Pabis=arm64-v8a
)

apk=android/app/build/outputs/apk/debug/app-debug.apk
"${ANDROID_HOME:?Set ANDROID_HOME to the Android SDK}/build-tools/35.0.0/apksigner" verify "$apk"
python - "$apk" <<'PY'
import json
import sys
from zipfile import ZipFile

with ZipFile(sys.argv[1]) as apk:
    names = set(apk.namelist())
    required = {'lib/arm64-v8a/libgravityport.so', 'lib/arm64-v8a/libgrimport.so',
                'assets/shaders/manifest.json'}
    missing = required - names
    if missing:
        raise SystemExit(f'APK is missing required files: {", ".join(sorted(missing))}')
    manifest = json.loads(apk.read('assets/shaders/manifest.json'))
    shaders = sum(name.startswith('assets/shaders/') and name.endswith('.spv') for name in names)
    if shaders != manifest['count']:
        raise SystemExit('APK is missing translated shaders.')
PY
