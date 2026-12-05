"""Generate, compile and link the on-device guest library."""
import re
import shutil
import sys

from build_device_common import BuildError, progress, read_json, require_executable, run


TARGET = 'aarch64-linux-android29'
EXPORTS = ('gr_guest_abi_version', 'gr_guest_select_fps', 'g_func_table',
           'g_func_count', 'g_data_patches', 'g_data_patch_count')
FUNCTIONS_PER_SHARD = 250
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
    abi.write_text('#include <stdint.h>\n#include "guest_host_abi.h"\n'
                   'const uint32_t gr_guest_abi_version = GR_GUEST_ABI_VERSION;\n'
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


def build(args, env):
    require_executable(args.native_dir / 'libgr_clang.so')
    require_executable(args.native_dir / 'libgr_lld.so')
    if not (args.native_dir / 'libgravityport.so').is_file():
        raise BuildError('missing libgravityport.so in --native-dir')
    objects = compile_game(args, env, generate(args, env))
    progress(6, 'Linking the native game library')
    shutil.move(link_game(args, env, objects), args.output / 'game.so')
