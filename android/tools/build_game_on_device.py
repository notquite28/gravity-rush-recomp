#!/usr/bin/env python3
"""Build a guest module and shader cache from an imported PCSA00011 ELF.

The caller owns the empty work and unpublished output directories, and may
publish output only after exit status 0. No build products go into --tools.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys


TARGET = 'aarch64-linux-android29'
EXPORTS = ('gr_guest_abi_version', 'g_func_table', 'g_func_count',
           'g_data_patches', 'g_data_patch_count')
FUNCTIONS_PER_SHARD = 250


class BuildError(Exception):
    pass


def progress(message):
    print(f'GR_BUILD: {message}', flush=True)


def stop_build(signum, frame):
    raise KeyboardInterrupt


def run(stage, command, cwd, env, *, capture=False):
    try:
        with subprocess.Popen(command, cwd=cwd, env=env, start_new_session=True,
                              stdout=subprocess.PIPE if capture else None,
                              stderr=subprocess.STDOUT if capture else None,
                              encoding='utf-8', errors='replace') as child:
            try:
                output, _ = child.communicate()
            except BaseException:
                # Kill tool descendants as well as the direct child on cancellation.
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                raise
    except OSError as exc:
        raise BuildError(f'{stage}: {exc}') from exc
    if child.returncode or (output and 'SPIRV-Tools Validation Errors' in output):
        if output:
            print(output.rstrip(), file=sys.stderr, flush=True)
        detail = f'exit {child.returncode}' if child.returncode else 'SPIR-V validation failed'
        raise BuildError(f'{stage}: {Path(command[0]).name}: {detail}')


def read_json(path):
    return json.loads(path.read_text(encoding='utf-8'))


def write_json(path, value):
    with path.open('w', encoding='utf-8') as stream:
        json.dump(value, stream, indent=1, sort_keys=True)


def generate(args, env):
    meta = args.work / 'meta'
    meta.mkdir()
    gen = args.work / 'gen'
    command = [sys.executable, '-B', '-u', args.tools / 'recomp/main.py',
               '--elf', args.elf, '--meta-dir', meta, '--out', gen,
               '--low-memory', '--per-file', str(FUNCTIONS_PER_SHARD)]
    if args.fps == 60:
        # The recipe resolves both input and output paths relative to its own copy.
        scripts = args.work / 'tools'
        scripts.mkdir()
        recipe = shutil.copyfile(args.tools / 'tools/patches60.py', scripts / 'patches60.py')
        shutil.copyfile(args.tools / 'meta/timing.md', meta / 'timing.md')
        run('Verify 60 fps patches', [sys.executable, '-B', '-u', recipe,
                                      '--only-60', '--elf', args.elf], args.work, env)
        patches = meta / 'patches_60fps.json'
        doc = read_json(patches)
        if doc['rejected'] or not any(p['stage'] == 2 for p in doc['patches']):
            raise BuildError('Verify 60 fps patches: incomplete stage-2 patch set')
        command.extend(('--patches', patches, '--stage', '2'))
    run(f'Recompile guest ({args.fps} fps)', command, args.work, env)

    stats = read_json(gen / 'recomp_stats.json')['stats']
    shards = sorted(gen.glob('gen_*.c'))
    if not stats['functions'] or not shards or len(shards) != stats['files']:
        raise BuildError('Recompile guest: no functions or incomplete C shards')
    abi = gen / 'guest_abi.c'
    abi.write_text('#include <stdint.h>\nconst uint32_t gr_guest_abi_version = 1;\n',
                   encoding='utf-8')
    return shards + [gen / 'func_table.c', gen / 'data_patches.c', abi]


def compile_game(args, env, sources):
    clang = args.native_dir / 'libgr_clang.so'
    resource = args.tools / 'clang-resource'
    sysroot = args.tools / 'sysroot'
    command = [clang, '--no-default-config', '--target=' + TARGET, '--sysroot=' + str(sysroot),
               '-resource-dir', resource, '-std=gnu11', '-O1', '-g0', '-w', '-fPIC', '-fwrapv',
               '-fno-strict-aliasing', '-DGUEST_HAVE_FP=1', '-I', args.tools / 'runtime']
    objects = []
    for i, source in enumerate(sources, 1):
        progress(f'Compiling game code ({i}/{len(sources)})')
        # Relative object names keep the linker response file independent of path quoting.
        obj = source.stem + '.o'
        run(f'Compile {source.name}', command + ['-c', source, '-o', obj], args.work, env)
        objects.append(obj)
    return objects


def link_game(args, env, objects):
    sysroot = args.tools / 'sysroot'
    api_lib = sysroot / 'usr/lib/aarch64-linux-android/29'
    builtins = args.tools / 'clang-resource/lib/linux/libclang_rt.builtins-aarch64-android.a'
    lld = args.native_dir / 'libgr_lld.so'
    export_map = args.work / 'guest.exports'
    export_map.write_text('{ global: ' + '; '.join(EXPORTS) + '; local: *; };\n', encoding='utf-8')
    (args.work / 'guest.objects').write_text('\n'.join(objects) + '\n', encoding='utf-8')
    game = args.work / 'game.so'
    run('Link guest module', [lld, '-flavor', 'gnu', '-m', 'aarch64linux', '-shared',
                              '--threads=1', '--sysroot=' + str(sysroot), '-z', 'max-page-size=16384',
                              '-z', 'text', '-z', 'defs', '--no-undefined-version',
                              '--version-script=' + str(export_map), '-soname', 'game.so',
                              '-o', game, api_lib / 'crtbegin_so.o', '@guest.objects',
                              '-L', args.native_dir, '--no-as-needed', '-l:libgravityport.so',
                              '--as-needed', builtins, api_lib / 'libc.so', api_lib / 'libm.so',
                              api_lib / 'libdl.so', api_lib / 'crtend_so.o'], args.work, env)
    if not game.stat().st_size:
        raise BuildError('Link guest module: empty game.so')
    game.chmod(0o444)
    return game


def build_shaders(args, env):
    source = args.tools / 'shadertool'
    work = args.work / 'shaders'
    work.mkdir()
    run('Extract shaders', [sys.executable, '-B', '-u', source / 'scan.py', args.elf], work, env)
    corpus = work / 'corpus'
    index = read_json(corpus / 'index.json')
    hashes = {rec['hash'] for rec in index}
    if (not index or len(hashes) != len(index)
            or any(not re.fullmatch(r'[0-9a-f]{16}', h) for h in hashes)
            or hashes != {file.stem for file in corpus.glob('*.gxp')}):
        raise BuildError('Extract shaders: empty or inconsistent shader inventory')

    # The recompiler runs in a different interpreter: both tools have translate.py.
    sys.path.insert(0, str(source))
    import program
    import ubextent

    out = work / 'out'
    out.mkdir()
    glsl = work / 'shader.glsl'
    records = []
    for rec in index:
        h = rec['hash']
        binary = (corpus / (h + '.gxp')).read_bytes()
        try:
            glsl_text, reflection = program.translate(binary)
            stage = reflection['stage']
            stage_flag = {'vertex': 'vert', 'fragment': 'frag'}[stage]
            glsl.write_text(glsl_text, encoding='utf-8')
            spv = out / (h + '.spv')
            run(f'Compile shader {h}', [env['GLSLANG'], '-V', '--target-env', 'vulkan1.1',
                                       '--spirv-val', '-O', '-S', stage_flag, '-o', spv, glsl],
                work, env, capture=True)
            spirv = spv.read_bytes()
            if len(spirv) <= 20 or len(spirv) % 4 or spirv[:4] != b'\x03\x02\x23\x07':
                raise BuildError('invalid SPIR-V output')
            reflection.pop('smp_log', None)
            reflection.update(format_version=1, hash=h, gxp_size=len(binary), entry='main',
                              spirv_file=spv.name, spirv_sha1=hashlib.sha1(spirv).hexdigest()[:16],
                              spirv_size=len(spirv))
            metadata = out / (h + '.json')
            write_json(metadata, reflection)
            ubextent.patch_json(metadata, spv)
        except Exception as exc:
            raise BuildError(f'Translate shader {h}: {exc}') from exc
        records.append(dict(rec, ok=True, stage=stage, spirv_size=len(spirv)))
    write_json(out / 'manifest.json', dict(format_version=1, count=len(index),
                                          translated=len(records), shaders=records))
    return out


def absolute_path(value):
    path = Path(value)
    if not path.is_absolute():
        raise argparse.ArgumentTypeError('expected an absolute path')
    return path.resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fps', type=int, choices=(30, 60), required=True)
    for name in ('elf', 'work', 'output', 'tools', 'native-dir'):
        parser.add_argument('--' + name, type=absolute_path, required=True)
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, stop_build)

    stage = 'Check build inputs'
    try:
        for path in (args.work, args.output):
            if not path.is_dir() or any(path.iterdir()):
                raise BuildError(f'expected an existing empty directory: {path}')
        if args.work == args.output or args.tools in args.work.parents or args.tools in args.output.parents:
            raise BuildError('work and output must be separate directories outside --tools')
        if not args.elf.is_file():
            raise BuildError(f'ELF not found: {args.elf}')
        with args.elf.open('rb') as elf:
            actual = hashlib.file_digest(elf, 'sha256').hexdigest()
        if actual != (args.tools / 'elf.sha256').read_text(encoding='ascii').strip():
            raise BuildError('wrong game executable: import Gravity Rush PCSA00011 version 01.01')
        for key in ('PYTHONHOME', 'PYTHONPATH', 'LIBCAPSTONE_PATH'):
            if key in os.environ and not os.environ[key]:
                raise BuildError(f'empty toolchain path: {key}')
        if not Path(sys.executable).is_absolute() or not os.access(sys.executable, os.X_OK):
            raise BuildError('the embedded Python executable is not available via sys.executable')
        for name in ('libgr_clang.so', 'libgr_lld.so', 'libgr_glslang.so'):
            executable = args.native_dir / name
            if not executable.is_file() or not os.access(executable, os.X_OK):
                raise BuildError(f'tool is not executable: {executable}')
        if not (args.native_dir / 'libgravityport.so').is_file():
            raise BuildError('missing libgravityport.so in --native-dir')
        env = dict(os.environ, GLSLANG=str(args.native_dir / 'libgr_glslang.so'))
        # Avoid writing bytecode into the extracted (shared between builds) tool tree.
        sys.dont_write_bytecode = True

        stage = 'Prepare game code'
        progress('Preparing game code')
        sources = generate(args, env)
        stage = 'Compile game code'
        objects = compile_game(args, env, sources)
        stage = 'Link game code'
        progress('Linking game code')
        game = link_game(args, env, objects)
        stage = 'Translate shaders'
        progress('Translating shaders')
        shaders = build_shaders(args, env)
        stage = 'Stage game outputs'
        shutil.move(shaders, args.output / 'shaders')
        shutil.move(game, args.output / 'game.so')
    except KeyboardInterrupt:
        print(f'{stage}: cancelled', file=sys.stderr, flush=True)
        return 130
    except (BuildError, OSError, ValueError, KeyError, ImportError) as exc:
        print(f'{stage}: {exc}', file=sys.stderr, flush=True)
        return 1
    progress('Build complete')
    return 0


if __name__ == '__main__':
    sys.exit(main())
