#!/usr/bin/env python3
"""Stage an ARM64 Android compiler kit without using a game dump.

Requires Python 3.12+, ar, patchelf, CMake 3.31.6, Ninja, the project's NDK, and Capstone's Python bindings.
Pass --cache to reuse downloaded, checksum-verified Debian packages.
"""
import argparse
import hashlib
import json
import io
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path

from bootstrap_cache_keys import HOST_CONTRACT, RECIPES, cache_keys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
REPOSITORY = 'https://packages.termux.dev/apt/termux-main/'
TERMUX_PREFIX = Path('data/data/com.termux/files/usr')
SYSTEM_LIBS = {'libc.so', 'libdl.so', 'libm.so', 'liblog.so', 'libz.so', 'libandroid.so'}
# These optional CPython modules are not used by the offline builder.
UNUSED_EXTENSIONS = {'_dbm', '_gdbm', '_lzma', 'readline'}
EXECUTABLES = {
    'clang': ('clang-21', 'libgr_clang.so'),
    'lld': ('lld', 'libgr_lld.so'),
    'python': ('python3.14', 'libgr_python.so'),
    'glslang': ('glslang', 'libgr_glslang.so'),
}


def packages(cache, unpack):
    roots = {}
    for line in (HERE / 'bootstrap-termux.lock').read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        sha256, url = line.split()
        name = Path(url).name.split('_', 1)[0]
        archive = cache / f'{name}.deb'
        if not archive.is_file():
            with urllib.request.urlopen(REPOSITORY + urllib.parse.quote(url, safe='/~'), timeout=60) as src, \
                    tempfile.NamedTemporaryFile(dir=cache) as dst:
                shutil.copyfileobj(src, dst)
                dst.flush()
                with open(dst.name, 'rb') as file:
                    if hashlib.file_digest(file, 'sha256').hexdigest() != sha256:
                        raise ValueError(f'{name}: downloaded package SHA-256 mismatch')
                shutil.copyfile(dst.name, archive)
        with archive.open('rb') as file:
            if hashlib.file_digest(file, 'sha256').hexdigest() != sha256:
                raise ValueError(f'{name}: cached package SHA-256 mismatch')
        members = subprocess.check_output(['ar', 't', archive], text=True).splitlines()
        payload, = [m for m in members if m.startswith('data.tar.')]
        raw = subprocess.check_output(['ar', 'p', archive, payload])
        with tarfile.open(fileobj=io.BytesIO(raw), mode='r:*') as tf:
            tf.extractall(unpack / name, filter='data')
        roots[name] = unpack / name / TERMUX_PREFIX
    return roots


def dependency_closure(roots, dependencies):
    names = set(roots)
    pending = list(names)
    while pending:
        new = dependencies[pending.pop()] - names
        names.update(new)
        pending.extend(new)
    return names


def native_libs(roots, native, python, patchelf):
    candidates = {p.name: p for root in roots.values() for p in sorted((root / 'lib').glob('lib*.so*')) if p.is_file()}
    installed = {}
    dependencies = {}

    def stage(source, target, soname=None):
        subprocess.run(['cp', '--reflink=auto', source, target], check=True)
        target.chmod(0o755)
        args = [patchelf, '--remove-rpath']
        if soname:
            args += ['--set-soname', soname]
        needed = set()
        for dep in subprocess.check_output([patchelf, '--print-needed', source], text=True).splitlines():
            if dep not in SYSTEM_LIBS:
                mapped = library(dep)
                needed.add(mapped)
                if mapped != dep:
                    args += ['--replace-needed', dep, mapped]
        subprocess.run([*args, target], check=True)
        return needed

    def library(name):
        source = candidates[name].resolve(strict=True)
        if source in installed:
            return installed[source]
        mapped = re.sub(r'[^A-Za-z0-9_+.-]', '_', name.split('.so', 1)[0]) + '.so'
        if mapped in SYSTEM_LIBS:
            mapped = 'libgr_' + mapped[3:]
        if mapped in installed.values():
            raise ValueError(f'Native name collision for {name}')
        installed[source] = mapped
        dependencies[mapped] = stage(source, native / mapped, mapped)
        return mapped

    for name, (binary, target) in EXECUTABLES.items():
        dependencies[target] = stage(roots[name] / 'bin' / binary, native / target)
    capstone = library('libcapstone.so')
    python_roots = {EXECUTABLES['python'][1]}
    ext_modules = python / 'lib/python3.14/lib-dynload'
    for p in sorted(ext_modules.glob('*.so')):
        if p.name.split('.', 1)[0] in UNUSED_EXTENSIONS:
            p.unlink()
            continue
        # The Python import name must not change. Rewrite only dependency names.
        python_roots.update(stage(p, p.with_suffix('.staged')))
        p.with_suffix('.staged').replace(p)
    return {
        'common': dependency_closure(python_roots, dependencies),
        'game': dependency_closure((EXECUTABLES['clang'][1], EXECUTABLES['lld'][1], capstone), dependencies),
        'shaders': dependency_closure((EXECUTABLES['glslang'][1],), dependencies),
    }


def add_sources(tools):
    importer = ROOT / 'android/app/src/main/cpp/import/gr_import.c'
    expected, = re.findall(r'^#define EXPECTED_ELF_SHA256_HEX "([a-f0-9]{64})"$', importer.read_text(), re.MULTILINE)
    (tools / 'elf.sha256').write_text(expected + '\n')
    for dirname in ('recomp', 'shadertool'):
        dest = tools / dirname
        dest.mkdir()
        for source in sorted((ROOT / dirname).glob('*.py')):
            shutil.copyfile(source, dest / source.name)
    for relative in ('tools/patches60.py', 'meta/timing.md', 'runtime/guest.h', 'runtime/guest_fp.h', HOST_CONTRACT):
        target = tools / relative
        target.parent.mkdir(exist_ok=True)
        shutil.copyfile(ROOT / relative, target)
    for recipes in RECIPES.values():
        for name in recipes:
            shutil.copyfile(HERE / name, tools / name)


def stage_ndk(ndk, tools, manifest):
    host, = (ndk.resolve() / 'toolchains/llvm/prebuilt').glob('linux-*')
    resource, = (host / 'lib/clang').iterdir()
    sysroot = host / 'sysroot'
    copied = {}

    def copy(source, relative):
        dest = tools / relative
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, dest)
        with dest.open('rb') as stream:
            copied[relative] = hashlib.file_digest(stream, 'sha256').hexdigest()

    # All generated C includes the guest ABI or <stdint.h>. Keep only its
    # ARM64/API 29 C include closure, not the NDK's other SDK headers.
    runtime = tools.resolve() / 'runtime'
    deps = subprocess.check_output(
        [host / 'bin/clang', '--no-default-config', '--target=aarch64-linux-android29',
         '--sysroot=' + str(sysroot), '-resource-dir', resource, '-std=gnu11', '-O1',
         '-DGUEST_HAVE_FP=1', '-I', runtime, '-x', 'c', '-M', '-MT', 'headers', '-'],
        input='#include "guest.h"\n', text=True)
    for name in shlex.split(deps.removeprefix('headers:').replace('\\\n', '')):
        path = Path(name)
        if path.is_relative_to(sysroot / 'usr/include'):
            copy(path, Path('sysroot') / path.relative_to(sysroot))
        elif path.is_relative_to(resource / 'include'):
            copy(path, Path('clang-resource') / path.relative_to(resource))
        elif not path.is_relative_to(runtime):
            raise ValueError(f'Unexpected guest compiler include: {path}')

    lib = Path('usr/lib/aarch64-linux-android/29')
    for f in ('crtbegin_so.o', 'crtend_so.o', 'libc.so', 'libm.so', 'libdl.so'):
        copy(sysroot / lib / f, Path('sysroot') / lib / f)
    builtins = Path('lib/linux/libclang_rt.builtins-aarch64-android.a')
    copy(resource / builtins, Path('clang-resource') / builtins)
    manifest.write_text(''.join(f'{copied[path]}  {path.as_posix()}\n' for path in sorted(copied)),
                        encoding='ascii')


def stage_notices(roots, ndk, notices):
    notices.mkdir()
    shared = roots['termux-licenses'] / 'share/LICENSES'
    for name, root in roots.items():
        for p in sorted((root / 'share/doc' / name).glob('*')):
            if not any(tag in p.name.lower() for tag in ('license', 'copyright', 'copying')):
                continue
            source = p
            if p.is_symlink():
                target = p.resolve().relative_to((root / 'share/LICENSES').resolve())
                source = shared / target
            shutil.copyfile(source, notices / f'{name}-{p.name}')
    for name in ('NOTICE', 'NOTICE.toolchain'):
        shutil.copyfile(ndk / name, notices / f'android-ndk-{name}')
    for license_file in sorted((HERE / 'licenses').glob('*.txt')):
        shutil.copyfile(license_file, notices / license_file.name)
    shutil.copyfile(ROOT / 'THIRD_PARTY_NOTICES.md', notices / 'THIRD_PARTY_NOTICES.md')


def stage_importer(ndk, work, native):
    # Copy only build inputs for the user-key importer, never a local keys_private.h.
    source = work / 'import-src'
    source.mkdir()
    importer = ROOT / 'android/app/src/main/cpp/import'
    for name in ('CMakeLists.txt', 'jni_import.c', 'jni_save.c', 'gr_import.c', 'gr_import.h',
                 'gr_crypto.c', 'gr_crypto.h', 'gr_keys.h', 'gr_save.c', 'gr_save.h'):
        shutil.copyfile(importer / name, source / name)
    build = work / 'import-build'
    subprocess.run(['cmake', '-S', source, '-B', build, '-G', 'Ninja',
                    f'-DCMAKE_TOOLCHAIN_FILE={ndk.resolve() / "build/cmake/android.toolchain.cmake"}',
                    '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-29',
                    '-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON', '-DCMAKE_BUILD_TYPE=Release',
                    '-DGR_ANDROID_BOOTSTRAP=ON'], check=True, stdout=sys.stderr)
    subprocess.run(['cmake', '--build', build, '--target', 'grimport'], check=True, stdout=sys.stderr)
    shutil.copyfile(build / 'libgrimport.so', native / 'libgrimport.so')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--ndk', required=True, type=Path)
    ap.add_argument('--capstone-python', required=True, type=Path, help='directory containing the Capstone Python package')
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--cache', required=True, type=Path)
    ap.add_argument('--patchelf', default='patchelf')
    args = ap.parse_args()
    args.cache.mkdir(parents=True, exist_ok=True)
    args.out.mkdir(parents=True, exist_ok=True)
    if any(args.out.iterdir()):
        ap.error('--out must be empty')
    native = args.out / 'jniLibs/arm64-v8a'
    assets = args.out / 'assets'
    native.mkdir(parents=True)
    assets.mkdir()
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        tools = temp / 'tools'
        tools.mkdir()
        roots = packages(args.cache, temp / 'packages')
        python = tools / 'python'
        shutil.copytree(roots['python'] / 'lib/python3.14', python / 'lib/python3.14',
                        ignore=shutil.ignore_patterns('__pycache__', '*.pyc', 'test', 'tests', 'site-packages', 'config-*'))
        shutil.copytree(args.capstone_python / 'capstone', tools / 'capstone-python/capstone',
                        ignore=shutil.ignore_patterns('__pycache__', '*.pyc', 'lib', 'include'))
        native_names = native_libs(roots, native, python, args.patchelf)
        stage_importer(args.ndk, temp, native)
        add_sources(tools)
        stage_ndk(args.ndk, tools, assets / 'bootstrap-ndk.sha256')
        stage_notices(roots, args.ndk, assets / 'build-tool-licenses')
        shutil.copyfile(HERE / 'bootstrap-termux.lock', assets / 'bootstrap-termux.lock')
        shutil.copyfile(ROOT / 'android/app/src/main/assets/adrenotools-LICENSE.txt', assets / 'adrenotools-LICENSE.txt')
        shutil.copyfile(tools / 'elf.sha256', assets / 'elf.sha256')
        keys = cache_keys(tools, native, native_names)
        (assets / 'game-build-keys.json').write_text(json.dumps(keys, sort_keys=True) + '\n', encoding='ascii')
        with zipfile.ZipFile(assets / 'gr-build.zip', 'w', zipfile.ZIP_DEFLATED) as zf:
            for p in sorted(tools.rglob('*')):
                if p.is_file():
                    zf.write(p, p.relative_to(tools))
    print(args.out.resolve())


if __name__ == '__main__':
    main()
