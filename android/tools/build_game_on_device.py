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
EXPORTS = ('gr_guest_abi_version', 'gr_guest_select_fps', 'g_func_table',
           'g_func_count', 'g_data_patches', 'g_data_patch_count')
FUNCTIONS_PER_SHARD = 250


class BuildError(Exception):
    pass


def progress(step, message, done=0, total=0):
    print(f'GR_BUILD:\t{step}\t{done}\t{total}\t{message}', flush=True)


def stop_build(signum, frame):
    raise KeyboardInterrupt


def run(stage, command, cwd, env, *, capture=False, on_line=None):
    try:
        with subprocess.Popen(command, cwd=cwd, env=env, start_new_session=True,
                              stdout=subprocess.PIPE if capture or on_line else None,
                              stderr=subprocess.STDOUT if capture or on_line else None,
                              encoding='utf-8', errors='replace') as child:
            try:
                if on_line:
                    for line in child.stdout:
                        print(line, end='', flush=True)
                        on_line(line)
                    child.wait()
                    output = None
                else:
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


FUNCTION_BODY = re.compile(r'^void (f_[a-f0-9]{8})\(GuestCtx \*c\) \{', re.MULTILINE)


def merge_shard(stock, patched):
    """Compare whole generated bodies; all guest calls keep their canonical name."""
    if stock == patched:
        return stock, 0
    a = FUNCTION_BODY.split(stock)
    b = FUNCTION_BODY.split(patched)
    if len(a) == 1 or a[0] != b[0] or a[1::2] != b[1::2]:
        raise BuildError('Stock and 60 fps generated function layouts differ')
    out = [a[0], 'extern int gr_guest_fps;\n\n']
    changed = 0
    for i in range(1, len(a), 2):
        name, old, new = a[i], a[i + 1], b[i + 1]
        decl = '(GuestCtx *c) {'
        if old == new:
            out.extend(('void ', name, decl, old))
            continue
        changed += 1
        out.extend(('static void ', name, '_30', decl, old, '\n',
                    'static void ', name, '_60', decl, new, '\n',
                    f'void {name}{decl}\n'
                    f'    if (gr_guest_fps == 60) {name}_60(c);\n'
                    f'    else {name}_30(c);\n'
                    '}\n\n'))
    return ''.join(out), changed


def recompile(step, rate, command, cwd, env):
    progress(step, f'Finding game functions for {rate} fps')

    def report(line):
        count = re.match(r'  (\d+)/(\d+)  ', line)
        if count:
            index, total = map(int, count.groups())
            done = index + 1
            progress(step, f'Translating {rate} fps game functions ({done:,} of {total:,} complete)', done, total)

    run(f'Recompile {rate} fps guest', command, cwd, env, on_line=report)


def generate(args, env):
    meta = args.work / 'meta'
    meta.mkdir()
    scripts = args.work / 'tools'
    scripts.mkdir()
    recipe = shutil.copyfile(args.tools / 'tools/patches60.py', scripts / 'patches60.py')
    shutil.copyfile(args.tools / 'meta/timing.md', meta / 'timing.md')
    progress(2, 'Verifying 60 fps timing patches')
    run('Verify 60 fps patches', [sys.executable, '-B', '-u', recipe,
                                  '--only-60', '--elf', args.elf], args.work, env)
    patches = meta / 'patches_60fps.json'
    doc = read_json(patches)
    if doc['rejected'] or not any(p['stage'] == 2 for p in doc['patches']):
        raise BuildError('Verify 60 fps patches: incomplete stage-2 patch set')

    command = [sys.executable, '-B', '-u', args.tools / 'recomp/main.py',
               '--elf', args.elf, '--meta-dir', meta, '--low-memory',
               '--per-file', str(FUNCTIONS_PER_SHARD)]
    gen = args.work / 'gen'
    patched = args.work / 'gen60'
    recompile(3, 30, command + ['--out', gen], args.work, env)
    recompile(4, 60, command + ['--out', patched, '--patches', patches, '--stage', '2'], args.work, env)
    progress(5, 'Combining shared 30 and 60 fps code')
    shards = sorted(gen.glob('gen_*.c'))
    stats = read_json(gen / 'recomp_stats.json')['stats']
    if not stats['functions'] or not shards or len(shards) != stats['files']:
        raise BuildError('Recompile guest: no functions or incomplete C shards')
    if ([p.name for p in shards] != sorted(p.name for p in patched.glob('gen_*.c')) or
            any((gen / name).read_bytes() != (patched / name).read_bytes()
                for name in ('gen.h', 'funcs.h', 'func_table.c', 'imports.h'))):
        raise BuildError('Stock and 60 fps guest tables or headers differ')
    changed = 0
    for shard in shards:
        merged, count = merge_shard(shard.read_text(encoding='utf-8'),
                                    (patched / shard.name).read_text(encoding='utf-8'))
        if count:
            shard.write_text(merged, encoding='utf-8')
            changed += count
    if not changed:
        raise BuildError('No mode-dependent guest functions were generated')
    print(f'Shared guest: {stats["functions"] - changed} common, {changed} mode-dependent functions', flush=True)
    shutil.move(patched / 'data_patches.c', gen / 'data_patches.c')
    shutil.rmtree(patched)
    abi = gen / 'guest_abi.c'
    abi.write_text('#include <stdint.h>\nconst uint32_t gr_guest_abi_version = 2;\n'
                   'int gr_guest_fps = 30;\n'
                   'void gr_guest_select_fps(int fps) { gr_guest_fps = fps; }\n', encoding='utf-8')
    return shards + [gen / 'func_table.c', gen / 'data_patches.c', abi]


def compile_game(args, env, sources):
    clang = args.native_dir / 'libgr_clang.so'
    resource = args.tools / 'clang-resource'
    sysroot = args.tools / 'sysroot'
    command = [clang, '--no-default-config', '--target=' + TARGET, '--sysroot=' + str(sysroot),
               '-resource-dir', resource, '-std=gnu11', '-O1', '-g0', '-w', '-fPIC', '-fwrapv',
               '-fno-strict-aliasing', '-DGUEST_HAVE_FP=1', '-I', args.tools / 'runtime']
    objects = []
    total = len(sources)
    progress(6, f'Compiling native game code (0 of {total} files complete)', 0, total)
    for i, source in enumerate(sources, 1):
        # Relative object names keep the linker response file independent of path quoting.
        obj = source.stem + '.o'
        run(f'Compile {source.name}', command + ['-c', source, '-o', obj], args.work, env)
        objects.append(obj)
        progress(6, f'Compiling native game code ({i} of {total} files complete)', i, total)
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
    progress(7, 'Finding game shaders')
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
    total = len(index)
    progress(7, f'Translating and validating shaders (0 of {total} complete)', 0, total)
    for i, rec in enumerate(index, 1):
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
        if i % 8 == 0 or i == total:
            progress(7, f'Translating and validating shaders ({i} of {total} complete)', i, total)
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
        sources = generate(args, env)
        stage = 'Compile game code'
        objects = compile_game(args, env, sources)
        stage = 'Link game code'
        progress(6, 'Linking the native game library')
        game = link_game(args, env, objects)
        stage = 'Translate shaders'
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
    print('GR_BUILD: Build complete', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
