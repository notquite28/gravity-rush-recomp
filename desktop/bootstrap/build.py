#!/usr/bin/env python3
"""Build and play from a locally supplied decrypted dump. Runs inside the macOS app."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
from zipfile import ZipFile


RESOURCES = Path(__file__).resolve().parent
TOOLS = RESOURCES / 'tools'
CANCELLED = False
CHILD = None


class Cancelled(Exception):
    pass


IMPORT_DIR = Path('android/app/src/main/cpp/import')
IMPORT_FRONTEND = Path('android/tools/import_test.c')
KEY_GENERATOR = Path('android/tools/gen_keys_private.py')
IMPORT_FILES = (IMPORT_FRONTEND, KEY_GENERATOR, *(IMPORT_DIR / name for name in
                ('gr_import.c', 'gr_import.h', 'gr_crypto.c', 'gr_crypto.h', 'gr_keys.h')))
MAX_VITA_SOURCE_BYTES = 256 * 1024


def cancel(_signum, _frame):
    global CANCELLED
    CANCELLED = True
    if CHILD is not None and CHILD.returncode is None:
        try:
            os.killpg(CHILD.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass


def check_cancelled():
    if CANCELLED:
        raise Cancelled


def status(text, progress=None):
    if progress is not None:
        done, total = progress
        print(f'{done}\t{total}\t{text}', flush=True)
    else:
        print(text, flush=True)


def read_json(path):
    return json.loads(path.read_bytes())


def write_json_atomic(path, value):
    tmp = path.with_suffix('.tmp')
    tmp.write_text(json.dumps(value))
    check_cancelled()
    tmp.replace(path)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def stamp(path):
    st = path.stat()
    return [st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns]


def verify_dump(dump, expected, archive_receipt):
    status('Checking decrypted game files…')
    try:
        archive = read_json(archive_receipt)
    except (FileNotFoundError, ValueError):
        archive = None
    for name, spec in expected.items():
        path = dump / name
        if not path.is_file():
            raise ValueError(f'Select the folder containing the decrypted {name}.')
        before = stamp(path)
        if 'size' in spec and before[2] != spec['size']:
            raise ValueError(f'{name} does not match Gravity Rush PCSA00011 v01.01.')
        record = {'path': str(path), 'stamp': before, 'sha256': spec['sha256']}
        if name == 'Gravite.psarc' and archive == record:
            continue
        sha256 = digest(path)
        check_cancelled()
        if before != stamp(path):
            raise ValueError(f'{name} changed during verification. Try again when the copy is complete.')
        if sha256 != spec['sha256']:
            raise ValueError(f'{name} does not match Gravity Rush PCSA00011 v01.01.')
        if name == 'Gravite.psarc':
            write_json_atomic(archive_receipt, record)


def run(stage, cmd, *, cwd, env, log, capture=False, progress=None):
    global CHILD
    check_cancelled()
    print(f'\n== {stage} ==', file=log, flush=True)
    child = CHILD = subprocess.Popen(cmd, cwd=cwd, env=env, text=True, start_new_session=True,
                                     stdout=subprocess.PIPE if capture or progress else log,
                                     stderr=subprocess.STDOUT if progress else log)
    try:
        if CANCELLED:
            cancel(None, None)
        if progress:
            for line in child.stdout:
                log.write(line)
                progress(line)
            child.wait()
        else:
            stdout, _ = child.communicate()
        check_cancelled()
        if child.returncode:
            raise ValueError(f'{stage} failed (exit {child.returncode}). See the build log.')
        if capture:
            print(stdout, file=log, flush=True)
            return stdout.strip()
    finally:
        try:
            if child.returncode is None:
                # Do not let an interrupted stream leave writers in the staging directory.
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                child.wait()
        finally:
            CHILD = None
            if child.stdout is not None:
                child.stdout.close()


def import_progress(line):
    match = re.match(r'^\[\s*\d+s\] phase ([0-3])\s+(?:(\d+)%|--)(?:\s|$)', line)
    if match:
        phase, percent = match.groups()
        label = ('Checking the license…', 'Extracting the package…', 'Decrypting game files…',
                 'Finishing the import…')[int(phase)]
        if percent is None:
            status('Verifying the game executable…' if phase == '2' else label)
        else:
            status(label, (int(percent), 100))


def compile_progress(line):
    match = re.match(r'^\[(\d+)/(\d+)\] (?:Building|Linking) ', line)
    if match:
        status('Compiling the native game for Apple Silicon…', tuple(map(int, match.groups())))


def shader_outputs(directory):
    manifest = read_json(directory / 'manifest.json')
    shaders = manifest['shaders']
    if not shaders or len(shaders) != manifest['count'] or len(shaders) != manifest['translated']:
        raise ValueError('Not all game shaders translated. See the build log.')
    for shader in shaders:
        shader_hash = shader['hash']
        if len(shader_hash) != 16 or any(ch not in '0123456789abcdef' for ch in shader_hash):
            raise ValueError('Invalid translated shader identifier.')
        spv = directory / f'{shader_hash}.spv'
        reflection = spv.with_suffix('.json')
        if not (spv.is_file() and reflection.is_file()):
            raise ValueError(f'Translated shader {spv.name} is incomplete.')
        yield spv, reflection


def cache_valid(path):
    exe = path / 'grport'
    if not exe.is_file() or not os.access(exe, os.X_OK):
        return False
    try:
        for _ in shader_outputs(path / 'shaders'):
            pass
    except (OSError, ValueError, KeyError, TypeError):
        return False
    return True


def sdk_info(state, env, log):
    try:
        options = dict(cwd=state, env=env, log=log, capture=True)
        sdk = run('Find the macOS SDK', ['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], **options)
        sdk_build = run('Identify the macOS SDK', ['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-build-version'], **options)
        compiler = run('Identify the Apple compiler', ['/usr/bin/xcrun', 'clang', '--version'], **options)
        if not (Path(sdk) / 'SDKSettings.json').is_file():
            raise ValueError('macOS SDK not found')
        return sdk, sdk_build, compiler
    except (OSError, ValueError) as exc:
        raise ValueError('Install Apple’s Command Line Tools (xcode-select --install) and try again.') from exc


def checked_recipe(payload):
    recipe = RESOURCES / 'recipe.zip'
    if digest(recipe) != payload['recipe_sha256']:
        raise ValueError('The bootstrap build recipe is damaged. Replace the app with a fresh download.')
    return ZipFile(recipe)


def fetch_vita_sources(files, dest, *, env, log):
    title = 'Downloading and verifying Vita3K sources…'
    status(title, (0, len(files)))
    for done, entry in enumerate(files, 1):
        path = dest / entry['path']
        path.parent.mkdir(parents=True, exist_ok=True)
        run('Download pinned Vita3K source', ['/usr/bin/curl', '--disable', '--fail', '--silent', '--show-error',
            '--proto', '=https', '--connect-timeout', '5', '--max-time', '15',
            '--max-filesize', str(MAX_VITA_SOURCE_BYTES), '--output', path, entry['url']],
            cwd=dest, env=env, log=log)
        if path.stat().st_size > MAX_VITA_SOURCE_BYTES or digest(path) != entry['sha256']:
            raise ValueError('Downloaded Vita3K sources failed verification. No game files were sent.')
        status(title, (done, len(files)))


def import_package(args, state, payload, sdk, env, log):
    installed = state / 'imported'
    if installed.exists():
        raise ValueError('A package is already imported. Use Play to run it.')
    pkg = args.pkg.resolve()
    license_path = args.license.resolve()
    if not pkg.is_file() or not license_path.is_file() or license_path.stat().st_size != 512:
        raise ValueError('Choose your Gravity Rush PKG and its matching 512-byte work.bin or RIF license.')
    cached_keys = state / 'vita-import.grkeys'
    keys = args.keys.resolve() if args.keys else cached_keys if cached_keys.is_file() else None
    if keys is None and not args.download_vita3k:
        raise ValueError('Choose Download Vita3K sources and import, or supply a private .grkeys bundle.')
    with tempfile.TemporaryDirectory(dir=state, prefix='.import-') as temp:
        work = Path(temp)
        with checked_recipe(payload) as zf:
            for path in IMPORT_FILES:
                zf.extract(path.as_posix(), work)
        if keys is None:
            vita_ref = work / 'vita3k'
            fetch_vita_sources(payload['vita_sources'], vita_ref, env=env, log=log)
            keys = work / 'vita-import.grkeys'
            run('Prepare private Vita3K keys', [sys.executable, KEY_GENERATOR, vita_ref, '--runtime-bundle', keys],
                cwd=work, env=env, log=log)
            shutil.rmtree(vita_ref)
        importer = work / 'importer'
        run('Compile the key-free importer', ['/usr/bin/xcrun', '--sdk', 'macosx', 'clang', '-arch', 'arm64',
            '-isysroot', sdk, '-O2', '-DGR_IMPORT_USER_KEYS=1', '-I', IMPORT_DIR, '-o', importer,
            IMPORT_FRONTEND, IMPORT_DIR / 'gr_import.c', IMPORT_DIR / 'gr_crypto.c'], cwd=work, env=env, log=log)
        status('Decrypting your game locally…')
        stage = work / 'game'
        stage.mkdir()
        run('Decrypt and verify the package', [importer, pkg, license_path, stage, keys],
            cwd=work, env=env, log=log, progress=import_progress)
        game = stage / 'ux0/app/PCSA00011'
        (stage / 'eboot.bin.elf').rename(game / 'eboot.bin.elf')
        candidate_receipt = work / 'verified-archive.json'
        verify_dump(game, payload['dump'], candidate_receipt)
        if keys != cached_keys:
            shutil.copyfile(keys, work / 'verified.grkeys')
        check_cancelled()
        game.rename(installed)
        archive = read_json(candidate_receipt)
        archive['path'] = str(installed / 'Gravite.psarc')
        write_json_atomic(state / 'verified-archive.json', archive)
        if keys != cached_keys:
            (work / 'verified.grkeys').replace(cached_keys)
    return installed


def build(dump, cache, payload, sdk, env, log):
    with tempfile.TemporaryDirectory(dir=cache.parent, prefix='.build-') as temp:
        work = Path(temp)
        source = work / 'source'
        with checked_recipe(payload) as zf:
            zf.extractall(source)
        build_dir = work / 'build'
        meta = work / 'meta'
        meta.mkdir()
        elf = dump / 'eboot.bin.elf'
        python = sys.executable
        options = dict(cwd=source, env=env, log=log)
        status('Recompiling game code…')
        run('Recompile game code', [python, 'recomp/main.py', '--elf', elf, '--out', work / 'gen',
                                    '--meta-dir', meta, '--low-memory'], **options)
        status('Translating game shaders…')
        shadertool = source / 'shadertool'
        run('Extract game shaders', [python, 'scan.py', elf], cwd=shadertool, env=env, log=log)
        run('Translate game shaders', [python, 'build_all.py'], cwd=shadertool, env=env, log=log)
        shaders = shadertool / 'out'
        ready = work / 'ready'
        target_shaders = ready / 'shaders'
        target_shaders.mkdir(parents=True)
        for spv, reflection in shader_outputs(shaders):
            spv.rename(target_shaders / spv.name)
            reflection.rename(target_shaders / reflection.name)
        (shaders / 'manifest.json').rename(target_shaders / 'manifest.json')
        status('Compiling the native game for Apple Silicon…')
        cmake = TOOLS / 'bin/cmake'
        run('Configure the native game', [cmake, '-S', source, '-B', build_dir, '-G', 'Ninja',
            '-DCMAKE_BUILD_TYPE=Release', f'-DCMAKE_MAKE_PROGRAM={TOOLS / "bin/ninja"}',
            '-DCMAKE_C_COMPILER=/usr/bin/clang', '-DCMAKE_CXX_COMPILER=/usr/bin/clang++',
            f'-DCMAKE_OSX_SYSROOT={sdk}', '-DCMAKE_OSX_ARCHITECTURES=arm64',
            f'-DCMAKE_OSX_DEPLOYMENT_TARGET={payload["minimum_macos"]}',
            f'-DSDL2_DIR={TOOLS / "sdl2"}', '-DGR_BUILD_DESKTOP=ON', f'-DGR_GEN_DIR={work / "gen"}',
            '-DGR_MAX_GEN_JOBS=2', '-DCMAKE_BUILD_WITH_INSTALL_RPATH=ON',
            '-DCMAKE_INSTALL_RPATH=@executable_path/lib'], **options)
        run('Compile the native game', [cmake, '--build', build_dir, '--target', 'grport', '--parallel',
                                       str(min(8, os.cpu_count() or 2))], progress=compile_progress, **options)
        exe = ready / 'grport'
        (build_dir / 'grport').rename(exe)
        arch = run('Verify the native game architecture', ['/usr/bin/lipo', '-archs', exe], capture=True, **options)
        if arch != 'arm64' or not cache_valid(ready):
            raise ValueError('The native build is incomplete or is not arm64. See the build log.')
        check_cancelled()
        if cache.exists():
            shutil.rmtree(cache)
        ready.rename(cache)


def play(args, state, log):
    payload = read_json(RESOURCES / 'payload.json')
    dump = args.dump.resolve() if args.dump else state / 'imported'
    if not args.pkg:
        if not args.dump and not dump.is_dir():
            raise ValueError('Import a game package or choose a decrypted game folder first.')
        verify_dump(dump, payload['dump'], state / 'verified-archive.json')
    env = {key: os.environ[key] for key in ('HOME', 'USER', 'LOGNAME', 'TMPDIR') if key in os.environ}
    env['PATH'] = f'{TOOLS / "bin"}:/usr/bin:/bin:/usr/sbin:/sbin'
    env['GLSLANG'] = str(TOOLS / 'bin/glslangValidator')
    env['PYTHONDONTWRITEBYTECODE'] = '1'  # do not write into the signed app's Python installation
    sdk, sdk_build, compiler = sdk_info(state, env, log)
    if args.pkg:
        dump = import_package(args, state, payload, sdk, env, log)
    ident = hashlib.sha256(json.dumps([payload['build_key'], sdk_build, compiler]).encode()).hexdigest()
    cache = state / 'builds' / ident
    cache.parent.mkdir(exist_ok=True)
    if not cache_valid(cache):
        build(dump, cache, payload, sdk, env, log)
    check_cancelled()
    lib = cache / 'lib'
    if not lib.is_symlink() or lib.readlink() != TOOLS / 'lib':
        link = cache / 'lib.next'
        link.unlink(missing_ok=True)
        link.symlink_to(TOOLS / 'lib')
        link.replace(lib)
    data = state / 'data'
    meta = state / 'meta'
    data.mkdir(exist_ok=True)
    meta.mkdir(exist_ok=True)
    env.update(SDL_VULKAN_LIBRARY=str(TOOLS / 'lib/libvulkan.1.dylib'),
               VK_DRIVER_FILES=str(TOOLS / 'lib/MoltenVK_icd.json'), GR_SHADER_DIR=str(cache / 'shaders'))
    status('Running Gravity Rush…', (1, 1))
    run('Run Gravity Rush', [cache / 'grport', '--app', dump, '--eboot', dump / 'eboot.bin.elf',
                             '--data', data, '--meta', meta, '--scale', '1'], cwd=data, env=env, log=log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument('--dump', type=Path)
    source.add_argument('--pkg', type=Path)
    parser.add_argument('--license', type=Path)
    keys = parser.add_mutually_exclusive_group()
    keys.add_argument('--keys', type=Path)
    keys.add_argument('--download-vita3k', action='store_true')
    parser.add_argument('--state', type=Path, required=True)
    args = parser.parse_args()
    if (args.pkg is None) != (args.license is None) or (not args.pkg and (args.keys or args.download_vita3k)):
        parser.error('--pkg requires --license; Vita3K options are only used for a package import')
    signal.signal(signal.SIGTERM, cancel)
    signal.signal(signal.SIGINT, cancel)
    os.umask(0o077)
    try:
        state = args.state.resolve()
        state.mkdir(parents=True, exist_ok=True)
        with (state / 'lock').open('a') as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as exc:
                raise ValueError('Gravity Rush is already building or running.') from exc
            with (state / 'build.log').open('w', buffering=1) as log:
                play(args, state, log)
    except Cancelled:
        return 130
    except (OSError, ValueError, KeyError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
