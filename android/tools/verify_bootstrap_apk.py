#!/usr/bin/env python3
"""Verify that a bootstrap APK contains the staged tools and only the native host."""
import argparse
from io import BytesIO
import json
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from bootstrap_cache_keys import HOST_CONTRACT, RECIPES, ROOT, validate_cache_keys

HOST_LIBS = {'libgravityport.so', 'libhook_impl.so', 'libmain_hook.so',
             'libfile_redirect_hook.so', 'libgsl_alloc_hook.so'}
PRIVATE_FILE = re.compile(r'(^|/)(keys_private\.h|args\.txt|work\.bin|gen(?:\d+(?:s\d+)?)?/)|\.(psarc|pkg|elf|gxp|spv|grkeys|rif|keystore|jks|p12|apk)$', re.I)
BASELINE_PROFILE = {'assets/dexopt/baseline.prof', 'assets/dexopt/baseline.profm'}


def verify(apk_path, kit, readelf):
    abi = 'lib/arm64-v8a/'
    assets = {'assets/' + p.relative_to(kit / 'assets').as_posix(): p
              for p in (kit / 'assets').rglob('*') if p.is_file()}
    try:
        validate_cache_keys(json.loads(assets['assets/game-build-keys.json'].read_text(encoding='ascii')))
    except (KeyError, OSError, ValueError) as exc:
        raise SystemExit('Missing or incompatible cache keys. Restage the kit with stage_bootstrap.py.') from exc
    tools = {abi + p.name: p for p in (kit / 'jniLibs/arm64-v8a').glob('*.so')}
    if abi + 'libgrimport.so' not in tools:
        raise SystemExit('Missing clean key-free importer in the staged kit. Run stage_bootstrap.py.')
    expected = assets | tools
    with ZipFile(apk_path) as apk:
        names = apk.namelist()
        payload = {n for n in names if n.startswith(('assets/', 'lib/'))} - BASELINE_PROFILE
        if any(PRIVATE_FILE.search(n) for n in names):
            raise SystemExit('Unexpected game or private input in the bootstrap APK')
        if len(names) != len(set(names)) or payload != expected.keys() | {abi + n for n in HOST_LIBS}:
            raise SystemExit('Unexpected or missing assets/native libraries in bootstrap APK')
        for name, path in expected.items():
            with apk.open(name) as a, path.open('rb') as b:
                while (chunk := a.read(1 << 20)) == b.read(1 << 20):
                    if not chunk:
                        break
                else:
                    raise SystemExit(f'APK file differs from the staged tool kit: {name}')
        with ZipFile(BytesIO(apk.read('assets/gr-build.zip'))) as archive:
            embedded = set(archive.namelist())
            sources = {name for recipes in RECIPES.values() for name in recipes}
            if not sources <= embedded or HOST_CONTRACT.as_posix() not in embedded:
                raise SystemExit('Missing build recipes or host ABI contract in the tool archive')
            if archive.read(HOST_CONTRACT.as_posix()) != (ROOT / HOST_CONTRACT).read_bytes():
                raise SystemExit('Host ABI contract in the tool archive differs from the current source')
            for member in archive.namelist():
                if PRIVATE_FILE.search(member):
                    raise SystemExit(f'Unexpected private input in the embedded tool archive: {member}')
        with TemporaryDirectory() as temp:
            runtime = Path(apk.extract(abi + 'libgravityport.so', temp))
            symbols = subprocess.check_output([readelf, '--symbols', '--wide', runtime], text=True)
            if re.search(r'\b(g_func_table|g_data_patches|gr_guest_abi_version|Java_\w+_GameImporter\w*)\b', symbols):
                raise SystemExit('APK runtime contains compiled guest code or the game importer')
    print('Bootstrap APK matches the staged tools and clean key-free importer; no game archive, compiled guest module, or game shaders')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('apk', type=Path)
    parser.add_argument('kit', type=Path)
    parser.add_argument('--readelf', default='readelf')
    args = parser.parse_args()
    verify(args.apk, args.kit, args.readelf)
