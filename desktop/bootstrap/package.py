#!/usr/bin/env python3
"""Assemble and audit a key-free macOS bootstrap DMG; does not create a GitHub release."""
import argparse
import ast
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
import re
import shutil
import subprocess
import tarfile
import tempfile
from urllib.request import urlopen
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from stage_tools import StageError, stage_tools


ROOT = Path(__file__).resolve().parents[2]
BOOTSTRAP = Path('desktop/bootstrap')
APP = 'Gravity Rush.app'
IMAGE = 'gravity-rush-macos-arm64.dmg'
BUNDLE_ID = 'com.gravityport.macos.bootstrap'
PC_BUILDER = Path('android/tools/build_bootstrap_on_pc.py')
IMPORTER = Path('android/app/src/main/cpp/import/gr_import.c')
AAC_FETCHER = Path('tools/fetch_aac.ps1')
VITA_DOWNLOAD = Path('android/app/src/main/java/com/gravityport/app/VitaKeyDownload.java')
KEY_GENERATOR = Path('android/tools/gen_keys_private.py')
IMPORT_FRONTEND = Path('android/tools/import_test.c')
IMPORT_FILES = {IMPORT_FRONTEND, KEY_GENERATOR, IMPORTER} | {
    IMPORTER.with_name(name) for name in ('gr_import.h', 'gr_crypto.c', 'gr_crypto.h', 'gr_keys.h')
}
META_DOCS = tuple(map(Path, ('LICENSE', 'BUILD.md', 'README.md', 'THIRD_PARTY_NOTICES.md')))
DEPENDENCIES = (
    ('volk.tar.gz', 'https://codeload.github.com/zeux/volk/tar.gz/refs/tags/vulkan-sdk-1.4.328.1',
     '8d6a4092d5de62d0c6290394cf81cf7a99e36875934b1b75d595e76d08fcadd1', 'volk'),
    ('vulkan-headers.tar.gz', 'https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/refs/tags/vulkan-sdk-1.4.328.1',
     'c465aa56757e7746ac707f582b6e2d51546569a4a2488c1172fb543aa5fdfc2c', 'Vulkan-Headers'),
    ('faad2.zip', 'https://codeload.github.com/FreewareAdvancedAudio/faad2/zip/refs/tags/2.11.4',
     None, 'faad2'),
)
MACHO = {bytes.fromhex(n) for n in ('feedface', 'cefaedfe', 'feedfacf', 'cffaedfe',
                                    'cafebabe', 'bebafeca', 'cafebabf', 'bfbafeca')}
MINIMUM = (13, 0)


def command(*args, capture=False):
    return subprocess.run(args, check=True, text=True, stdout=subprocess.PIPE if capture else None).stdout


def digest(path):
    sha = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            sha.update(chunk)
    return sha.hexdigest()


def parsed_version(text):
    if not re.fullmatch(r'(?:0|[1-9][0-9]?)(?:\.(?:0|[1-9][0-9]?)){1,2}', text):
        raise ValueError(f'Invalid version: {text!r}')
    return tuple(map(int, text.split('.')))


def tracked_files():
    # An exported source archive carries the same path allowlist; untracked local
    # dumps, sidecars and generated output are never selected by recursive globbing.
    selection = ROOT / '.macos-source-files'
    if selection.is_file():
        files = selection.read_text().splitlines()
    else:
        files = command('git', '-C', ROOT, 'ls-files', '-z', '--', 'runtime', 'recomp', 'shadertool',
                        'desktop', capture=True).rstrip('\0').split('\0')
    return {Path(name) for name in files if name}


def recipe_files():
    files = {Path('CMakeLists.txt'), *IMPORT_FILES}
    for path in tracked_files():
        if path.is_absolute() or '..' in path.parts:
            raise ValueError(f'Invalid project source path: {path}')
        if path.parts[0] == 'runtime' and (path.suffix in ('.c', '.cpp', '.h', '.inc', '.def')
                                           or path.name in ('CMakeLists.txt', 'LICENSE')):
            files.add(path)
        if len(path.parts) == 2:
            if path.parts[0] in ('recomp', 'shadertool') and path.suffix == '.py':
                files.add(path)
            if path.parts[0] == 'desktop' and path.suffix in ('.c', '.h'):
                files.add(path)
    for path in files:
        if not (ROOT / path).is_file() or (ROOT / path).is_symlink():
            raise ValueError(f'Expected a regular project source file: {path}')
    return files


def dump_spec():
    tree = ast.parse((ROOT / PC_BUILDER).read_text())
    statement, = [s for s in tree.body if isinstance(s, ast.Assign)
                  and any(isinstance(t, ast.Name) and t.id == 'DUMP_FILES' for t in s.targets)]
    files = {name: {'size': size, 'sha256': sha} for name, (size, sha) in ast.literal_eval(statement.value).items()}
    elf, = re.findall(r'^#define EXPECTED_ELF_SHA256_HEX "([a-f0-9]{64})"$',
                      (ROOT / IMPORTER).read_text(), re.MULTILINE)
    return {'eboot.bin.elf': {'sha256': elf}, **files}


def vita_sources():
    source = (ROOT / VITA_DOWNLOAD).read_text()
    entries = []
    for repo, path, sha in re.findall(r'source\((VITA|PFS|ZRIF), \w+, "([^"]+)",\s*pinned \? "([a-f0-9]{64})"', source):
        remote, = re.findall(rf'String {repo} = "([A-Za-z0-9_-]+/[A-Za-z0-9_-]+)";', source)
        revision, = re.findall(rf'String PINNED_{repo} = "([a-f0-9]{{40}})";', source)
        local_root = {'VITA': '', 'PFS': 'external/psvpfstools/psvpfsparser/',
                      'ZRIF': 'external/psvpfstools/libzrif/'}[repo]
        entries.append({'url': f'https://raw.githubusercontent.com/{remote}/{revision}/{path}',
                        'path': local_root + path, 'sha256': sha})
    if len(entries) != 5:
        raise ValueError('Could not identify the five checksum-pinned Vita3K source files')
    return entries


def fetch_dependencies(cache):
    aac_sha, = re.findall(r'^\$ExpectedSha256\s*=\s*"([A-F0-9]{64})"$',
                          (ROOT / AAC_FETCHER).read_text(), re.MULTILINE)
    for name, url, sha, directory in DEPENDENCIES:
        expected = sha or aac_sha.lower()
        path = cache / name
        if not path.exists():
            with tempfile.NamedTemporaryFile(dir=cache, delete=False) as tmp:
                pending = Path(tmp.name)
                try:
                    with urlopen(url, timeout=45) as response:
                        shutil.copyfileobj(response, tmp)
                    tmp.flush()
                    if digest(pending) != expected:
                        raise ValueError(f'Downloaded {name} has the wrong checksum')
                    pending.replace(path)
                finally:
                    pending.unlink(missing_ok=True)
        if digest(path) != expected:
            raise ValueError(f'Cached {name} has the wrong checksum')
        yield path, directory


def dependency_entries(archive, directory):
    if directory == 'faad2':
        with ZipFile(archive) as zf:
            for name in zf.namelist():
                _, *parts = PurePosixPath(name).parts
                if parts and not name.endswith('/') and (parts[0] in ('include', 'libfaad') or parts == ['COPYING']):
                    yield PurePosixPath('third_party', directory, *parts), zf.read(name)
        return
    with tarfile.open(archive) as tf:
        for member in tf.getmembers():
            _, *parts = PurePosixPath(member.name).parts
            if not parts or not member.isfile():
                continue
            if directory == 'volk':
                selected = parts in (['volk.c'], ['volk.h'], ['LICENSE.md'])
            else:
                selected = parts[0] == 'include' or parts == ['LICENSE.md']
            if selected:
                with tf.extractfile(member) as stream:
                    yield PurePosixPath('third_party', directory, *parts), stream.read()


def make_recipe(path, files, dependencies):
    with ZipFile(path, 'w', ZIP_DEFLATED) as zf:
        for rel in sorted(files):
            with (ROOT / rel).open('rb') as source, zf.open(recipe_entry(rel), 'w') as dest:
                shutil.copyfileobj(source, dest)
        for archive, directory in dependencies:
            for rel, data in dependency_entries(archive, directory):
                zf.writestr(recipe_entry(rel), data)


def recipe_entry(path):
    entry = ZipInfo(path.as_posix())
    entry.compress_type = ZIP_DEFLATED
    return entry


def inventory(resources):
    result = {}
    for path in sorted(resources.rglob('*')):
        rel = path.relative_to(resources).as_posix()
        if path.is_symlink():
            dest = path.readlink()
            if dest.is_absolute() or not path.resolve().is_relative_to(resources) or not path.exists():
                raise ValueError(f'Symlink outside the bundle or dangling: {rel}')
            result[rel] = {'link': str(dest)}
        elif path.is_file() and rel != 'payload.json':
            result[rel] = {'sha256': digest(path)}
    return result


def is_macho(path):
    with path.open('rb') as stream:
        return stream.read(4) in MACHO


def sign(path, identity):
    options = [] if identity == '-' else ['--timestamp', '--options', 'runtime']
    command('/usr/bin/codesign', '--force', '--sign', identity, *options, path)


def audit_app(app, payload, recipe_names, version):
    contents = app / 'Contents'
    if {p.name for p in contents.iterdir()} != {'Info.plist', 'Resources', 'MacOS', '_CodeSignature'}:
        raise ValueError('Unexpected files in app bundle')
    if {p.name for p in (contents / 'MacOS').iterdir()} != {'Gravity Rush'}:
        raise ValueError('Unexpected executable in app bundle')
    plist = plistlib.loads((contents / 'Info.plist').read_bytes())
    if (plist.get('CFBundleIdentifier'), plist.get('CFBundleShortVersionString'), plist.get('LSMinimumSystemVersion')) != (
            BUNDLE_ID, version, payload['minimum_macos']):
        raise ValueError('Incorrect macOS package identity, version or OS minimum')
    resources = contents / 'Resources'
    expected_resources = {p.name for p in META_DOCS} | {'build.py', 'recipe.zip', 'payload.json', 'tools'}
    actual_resources = {p.name for p in resources.iterdir()}
    if actual_resources != expected_resources:
        raise ValueError(f'Resource mismatch: missing {sorted(expected_resources - actual_resources)}, '
                         f'extra {sorted(actual_resources - expected_resources)}')
    if json.loads((resources / 'payload.json').read_bytes()) != payload or inventory(resources) != payload['files']:
        raise ValueError('macOS payload does not match the staged bootstrap')
    with ZipFile(resources / 'recipe.zip') as zf:
        if len(zf.namelist()) != len(recipe_names) or set(zf.namelist()) != recipe_names or zf.testzip():
            raise ValueError('Unexpected or damaged build recipe entries')
    command('/usr/bin/codesign', '--verify', '--deep', '--strict', app)


def make_sources(out, source_set, dependencies):
    others = {*META_DOCS, PC_BUILDER, VITA_DOWNLOAD, AAC_FETCHER}
    others.update(p.relative_to(ROOT) for p in (ROOT / BOOTSTRAP).glob('*')
                  if p.suffix in ('.swift', '.py') and p.is_file())
    others.update(p.relative_to(ROOT) for p in (ROOT / BOOTSTRAP / 'test').glob('*')
                  if p.suffix in ('.swift', '.py') and p.is_file())
    prefix = 'gravity-rush-macos-source'
    with tempfile.TemporaryDirectory() as temp:
        manifest = Path(temp) / '.macos-source-files'
        manifest.write_text(''.join(f'{p.as_posix()}\n' for p in sorted(source_set)))
        with tarfile.open(out / f'{prefix}.tar.gz', 'w:gz') as tf:
            for path in sorted(source_set | others):
                if (ROOT / path).is_symlink():
                    raise ValueError(f'Unexpected source symlink: {path}')
                tf.add(ROOT / path, f'{prefix}/{path.as_posix()}', recursive=False)
            tf.add(manifest, f'{prefix}/{manifest.name}')
            for archive, _ in dependencies:
                tf.add(archive, f'{prefix}/dependency-archives/{archive.name}')


def package(work, output, version, identity, notary, dependency_cache):
    dependencies = list(fetch_dependencies(dependency_cache))
    source_set = recipe_files()
    volume = work / 'volume'
    app = volume / APP
    macos = app / 'Contents/MacOS'
    resources = app / 'Contents/Resources'
    macos.mkdir(parents=True)
    resources.mkdir()
    stage_tools(resources / 'tools')
    built_min = parsed_version(json.loads((resources / 'tools/provenance.json').read_bytes())['minimum_macos'])
    minimum = '.'.join(map(str, max(MINIMUM, built_min)))
    tool_key = hashlib.sha256(json.dumps(inventory(resources), sort_keys=True).encode()).hexdigest()
    for path in sorted((resources / 'tools').rglob('*')):
        if path.is_file() and not path.is_symlink() and is_macho(path):
            sign(path, identity)
    recipe = resources / 'recipe.zip'
    make_recipe(recipe, source_set, dependencies)
    with ZipFile(recipe) as zf:
        recipe_names = set(zf.namelist())
    for doc in META_DOCS:
        shutil.copyfile(ROOT / doc, resources / doc)
    shutil.copyfile(ROOT / BOOTSTRAP / 'build.py', resources / 'build.py')
    recipe_sha = digest(recipe)
    dump = dump_spec()
    build_inputs = [recipe_sha, tool_key, digest(resources / 'build.py'), minimum, dump]
    build_key = hashlib.sha256(json.dumps(build_inputs, sort_keys=True).encode()).hexdigest()
    payload = {'recipe_sha256': recipe_sha, 'dump': dump, 'vita_sources': vita_sources(), 'build_key': build_key,
               'minimum_macos': minimum, 'files': inventory(resources)}
    (resources / 'payload.json').write_text(json.dumps(payload, sort_keys=True) + '\n')
    exe = macos / 'Gravity Rush'
    command('/usr/bin/xcrun', 'swiftc', '-O', '-target', f'arm64-apple-macosx{minimum}',
            ROOT / BOOTSTRAP / 'ReleaseCheck.swift', ROOT / BOOTSTRAP / 'Launcher.swift', '-o', exe)
    if command('/usr/bin/lipo', '-archs', exe, capture=True).strip() != 'arm64':
        raise ValueError('Launcher is not arm64')
    major, minor, patch = parsed_version(version)
    (app / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleDisplayName': 'Gravity Rush', 'CFBundleName': 'Gravity Rush',
        'CFBundleExecutable': exe.name, 'CFBundleIdentifier': BUNDLE_ID,
        'CFBundleShortVersionString': version, 'CFBundleVersion': f'{major + 1}.{minor}.{patch}',
        'CFBundlePackageType': 'APPL', 'CFBundleInfoDictionaryVersion': '6.0',
        'LSMinimumSystemVersion': minimum, 'NSHighResolutionCapable': True,
    }))
    sign(app, identity)
    (volume / 'Applications').symlink_to('/Applications')
    dmg = output / IMAGE
    command('/usr/bin/hdiutil', 'create', '-fs', 'HFS+', '-format', 'UDZO', '-srcfolder', volume,
            '-volname', 'Gravity Rush', dmg)
    if notary:
        sign(dmg, identity)
        result = command('/usr/bin/xcrun', 'notarytool', 'submit', dmg, '--keychain-profile', notary,
                         '--wait', '--output-format', 'json', capture=True)
        if json.loads(result).get('status') != 'Accepted':
            raise ValueError(f'Apple notarization did not accept the DMG: {result}')
        command('/usr/bin/xcrun', 'stapler', 'staple', dmg)
        command('/usr/bin/xcrun', 'stapler', 'validate', dmg)
    mount = work / 'mount'
    mount.mkdir()
    command('/usr/bin/hdiutil', 'attach', '-readonly', '-nobrowse', '-mountpoint', mount, dmg)
    try:
        if (mount / 'Applications').readlink() != Path('/Applications'):
            raise ValueError('Missing Applications shortcut in the disk image')
        audit_app(mount / APP, payload, recipe_names, version)
    finally:
        command('/usr/bin/hdiutil', 'detach', mount)
    make_sources(output, source_set, dependencies)
    assets = sorted(output.iterdir())
    (output / 'SHA256SUMS').write_text(''.join(f'{digest(p)}  {p.name}\n' for p in assets))
    print(f'Payload audit passed (Apple Silicon, macOS {minimum}+).')
    if not notary:
        print('Local test candidate only: not Developer ID signed and notarized.')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--version', required=True, help='Stable macOS version, X.Y.Z')
    ap.add_argument('--out', required=True, type=Path, help='New output directory outside the source checkout')
    ap.add_argument('--dependency-cache', type=Path, help='Optional cache for the three checked source archives')
    ap.add_argument('--sign', help='Developer ID Application identity (omit for an ad-hoc test candidate)')
    ap.add_argument('--notary-profile', help='Stored notarytool keychain profile for a distribution candidate')
    args = ap.parse_args()
    if len(parsed_version(args.version)) != 3:
        ap.error('--version must have the form X.Y.Z')
    out = args.out.resolve()
    if args.out.is_symlink() or out.exists() or out.is_relative_to(ROOT):
        ap.error('--out must not exist and must be outside the source checkout')
    if bool(args.sign) != bool(args.notary_profile) or (args.sign and not args.sign.startswith('Developer ID Application:')):
        ap.error('provide both a Developer ID Application identity and --notary-profile, or neither')
    if args.sign and args.sign not in command('/usr/bin/security', 'find-identity', '-v', '-p', 'codesigning', capture=True):
        ap.error('Developer ID Application identity is not in the current keychain')
    out.parent.mkdir(parents=True, exist_ok=True)
    os.umask(0o022)
    with tempfile.TemporaryDirectory(dir=out.parent, prefix='.gravity-rush-macos-') as temp:
        work = Path(temp)
        cache = args.dependency_cache or work / 'deps'
        cache.mkdir(parents=True, exist_ok=True)
        output = work / 'release'
        output.mkdir()
        package(work, output, args.version, args.sign or '-', args.notary_profile, cache)
        output.rename(out)
    print(f'Artifacts: {out}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, StageError, subprocess.CalledProcessError) as exc:
        raise SystemExit(str(exc)) from exc
