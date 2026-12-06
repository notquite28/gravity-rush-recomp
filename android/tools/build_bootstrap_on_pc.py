#!/usr/bin/env python3
# /// script
# requires-python = ">=3.12"
# dependencies = ["capstone==5.0.9"]
# ///
"""Build private Android bootstrap import ZIPs on Linux using a trusted bootstrap APK."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile

DUMP_FILES = {
    'Gravite.psarc': (1478434880, '0aa2d2cfa44853a10553b2bf47bd3e43f1685de480adf3fa4eb8299d9bda0bcf'),
    'args.txt': (12, '339bfd40348ea38ec0c0d3450b6f37dbd260b2251c28024162485ea2677d1fa2'),
}
SAVE_ICONS = ('icon', 'icon_autosave', 'icon_empty', 'screenshot_overlay')
TOOLS = {'clang': 'libgr_clang.so', 'lld': 'libgr_lld.so', 'glslang': 'libgr_glslang.so'}
ANDROID = Path(__file__).resolve().parents[1]


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def required_tool(name):
    path = shutil.which(name)
    if not path:
        raise ValueError(f'Host tool not found or not executable: {name}')
    return Path(path).absolute()


def extract(apk_path, tools, native):
    with ZipFile(apk_path) as apk:
        keys = json.loads(apk.read('assets/game-build-keys.json'))
        if (keys.get('schema') != 1 or type(keys.get('hostAbi')) is not int or keys['hostAbi'] <= 0
                or not all(re.fullmatch('[0-9a-f]{64}', keys.get(k, '')) for k in ('game', 'shaders'))):
            raise ValueError('Unsupported bootstrap cache identities')
        keys = {name: keys[name] for name in ('schema', 'hostAbi', 'game', 'shaders')}
        elf_hash = apk.read('assets/elf.sha256').strip().decode('ascii')
        if not re.fullmatch('[0-9a-f]{64}', elf_hash):
            raise ValueError('Invalid bootstrap ELF identity')
        with apk.open('assets/gr-build.zip') as data, tempfile.TemporaryFile() as payload:
            shutil.copyfileobj(data, payload)
            with ZipFile(payload) as recipe:
                recipe.extractall(tools)
        with (native / 'libgravityport.so').open('wb') as host, \
                apk.open('lib/arm64-v8a/libgravityport.so') as data:
            shutil.copyfileobj(data, host)
    return keys, elf_hash


def dump_files(args, scratch, elf_hash):
    if args.pkg:
        if args.work_bin.stat().st_size != 512:
            raise ValueError('work.bin must be a 512-byte license file')
        package_root = scratch / 'package'
        package_root.mkdir()
        importer = scratch / 'import-package'
        source = ANDROID / 'app/src/main/cpp/import'
        subprocess.run([required_tool('cc'), '-O2', '-DGR_IMPORT_USER_KEYS', '-I', source, '-o', importer,
                        ANDROID / 'tools/import_test.c', source / 'gr_import.c', source / 'gr_crypto.c'], check=True)
        subprocess.run([importer, args.pkg, args.work_bin, package_root, args.keys], check=True)
        dump = package_root / 'ux0/app/PCSA00011'
        elf = package_root / 'eboot.bin.elf'
    else:
        dump = args.dump
        elf = dump / 'eboot.bin.elf'
    if digest(elf) != elf_hash:
        raise ValueError('eboot.bin.elf does not match the APK’s supported game build')
    for name, (size, expected) in DUMP_FILES.items():
        path = dump / name
        if path.stat().st_size != size or digest(path) != expected:
            raise ValueError(f'{name} does not match the supported PCSA00011 01.01 dump')
    files = {name: dump / name for name in DUMP_FILES}
    files['eboot.bin.elf'] = elf
    for stem in SAVE_ICONS:
        name = f'sysdata/{stem}.png'
        if (dump / name).is_file():
            files[name] = dump / name
    return files


def pack(output, files, compiled, keys):
    with ZipFile(output / 'decrypted-dump.zip', 'w') as zip_file:
        for name, path in files.items():
            zip_file.write(path, name)
    shaders = compiled / 'shaders'
    manifest = json.loads((shaders / 'manifest.json').read_text())
    if not manifest['count'] or manifest['count'] != manifest['translated']:
        raise ValueError('Shader translation did not finish')
    with ZipFile(output / 'compiled-build.zip', 'w', ZIP_DEFLATED, compresslevel=1) as zip_file:
        receipts = []
        for path in [compiled / 'game.so', *sorted(shaders.iterdir())]:
            name = path.relative_to(compiled).as_posix()
            size = path.stat().st_size
            with path.open('rb') as stream, zip_file.open(name, 'w') as entry:
                sha256 = hashlib.sha256()
                while chunk := stream.read(1024 * 1024):
                    sha256.update(chunk)
                    entry.write(chunk)
            receipts.append(dict(path=name, size=size, sha256=sha256.hexdigest()))
        zip_file.writestr('transfer.json', json.dumps(dict(format_version=1, keys=keys, files=receipts)))


def build(args):
    start = time.monotonic()
    output = args.out
    if output.exists() or output.is_symlink():
        raise ValueError(f'Output already exists: {output}')
    env = dict(os.environ)
    for key in ('PYTHONHOME', 'PYTHONPATH', 'LIBCAPSTONE_PATH'):
        env.pop(key, None)
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    subprocess.run([sys.executable, '-c', 'import capstone'], env=env, check=True)
    with tempfile.TemporaryDirectory(prefix='.gr-pc-build-', dir=output.parent) as tmp:
        scratch = Path(tmp)
        work, native, tools, compiled, publish = [scratch / p for p in ('work', 'native', 'tools', 'compiled', 'publish')]
        for path in (work, native, tools, compiled, publish):
            path.mkdir()
        for tool, name in TOOLS.items():
            (native / name).symlink_to(required_tool(getattr(args, tool)))
        keys, elf_hash = extract(args.apk, tools, native)
        if (tools / 'elf.sha256').read_text().strip() != elf_hash:
            raise ValueError('APK and recipe ELF identities do not agree')
        files = dump_files(args, scratch, elf_hash)
        start_build = time.monotonic()
        print(f'Prepare inputs: {start_build - start:.1f}s', flush=True)
        subprocess.run([sys.executable, '-B', tools / 'build_game_on_device.py', '--elf', files['eboot.bin.elf'],
                        '--tools', tools, '--work', work, '--output', compiled, '--native-dir', native],
                       env=env, check=True)
        start_zip = time.monotonic()
        print(f'Build game code and shaders: {start_zip - start_build:.1f}s', flush=True)
        pack(publish, files, compiled, keys)
        publish.rename(output)
        end = time.monotonic()
        print(f'Package ZIPs: {end - start_zip:.1f}s\nTotal: {end - start:.1f}s\n{output}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--apk', type=Path, required=True, help='Trusted ARM64 bootstrap APK matching the phone')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--dump', type=Path, help='Directory with the original decrypted dump files')
    source.add_argument('--pkg', type=Path, help='Owned PCSA00011 01.01 package')
    parser.add_argument('--work-bin', type=Path, help='Matching work.bin for --pkg')
    parser.add_argument('--keys', type=Path, help='Private Vita import .grkeys bundle for --pkg')
    parser.add_argument('--out', type=Path, required=True, help='New private output directory')
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--lld', default='ld.lld')
    parser.add_argument('--glslang', default='glslangValidator')
    args = parser.parse_args()
    if args.pkg and not (args.work_bin and args.keys):
        parser.error('--pkg requires both --work-bin and --keys')
    if args.dump and (args.work_bin or args.keys):
        parser.error('--work-bin and --keys can only be used with --pkg')
    if sys.platform != 'linux':
        parser.error('This tool requires a Linux host')
    for name in ('apk', 'out', 'pkg', 'dump', 'work_bin', 'keys'):
        path = getattr(args, name)
        if path is not None:
            setattr(args, name, path.absolute())
    try:
        build(args)
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as exc:
        parser.exit(1, f'PC build failed: {exc}\n')


if __name__ == '__main__':
    main()
