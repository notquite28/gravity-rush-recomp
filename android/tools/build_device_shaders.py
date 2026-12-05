"""Extract and translate the on-device shader cache."""
import hashlib
import json
import re
import shutil
import sys

from build_device_common import BuildError, progress, read_json, require_executable, run


def write_json(path, value):
    with path.open('w', encoding='utf-8') as stream:
        json.dump(value, stream, indent=1, sort_keys=True)


def build_shaders(args, env, glslang):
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
            output = run(f'Compile shader {h}', [glslang, '-V', '--target-env', 'vulkan1.1',
                                               '--spirv-val', '-O', '-S', stage_flag, '-o', spv, glsl],
                         work, env, capture=True)
            if 'SPIRV-Tools Validation Errors' in output:
                print(output.rstrip(), file=sys.stderr, flush=True)
                raise BuildError('SPIR-V validation failed')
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


def build(args, env):
    glslang = args.native_dir / 'libgr_glslang.so'
    require_executable(glslang)
    shutil.move(build_shaders(args, env, glslang), args.output / 'shaders')
