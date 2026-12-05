"""Build-cache identities for the staged Android tool kit."""
import hashlib
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[2]
HOST_CONTRACT = Path('runtime/guest_host_abi.h')
SHADER_CONTRACT = ROOT / 'runtime/gxm/SHADER_ABI.md'
SCHEMA = 1
RECIPES = {
    'common': ('build_game_on_device.py', 'build_device_common.py'),
    'game': ('build_device_game.py',),
    'shaders': ('build_device_shaders.py',),
}
SOURCE_TREES = {
    'common': ('python', 'elf.sha256'),
    'game': ('recomp', 'capstone-python', 'tools', 'meta', 'runtime', 'clang-resource', 'sysroot'),
    'shaders': ('shadertool',),
}
# The refactored recipes with the verified Vita3K-fetch (0.3.2, 4109c94) APK's
# staged tool bytes, shared guest ABI, and shader contract. A change to either
# part disables adoption of unkeyed legacy output, not reuse of keyed output.
LEGACY_GAME = '256615a0b4211b3ecfa67f03d10fccdffb3ae6113e2e495b43fe516b7e3060a5'
LEGACY_SHADERS = 'd06245fc6e8b467c5fd9ca17452b1a4854dd439ff7bd3f9c4f48c61a319f8a90'


def host_abi(path):
    version, = re.findall(r'^#define GR_GUEST_ABI_VERSION ([0-9]+)u$',
                          path.read_text(encoding='ascii'), re.MULTILINE)
    return int(version)


def fingerprint(inputs, digests):
    """Hash named file bytes, never ZIP metadata, local paths, or modification times."""
    digest = hashlib.sha256()
    for name, path in sorted(inputs.items()):
        if path not in digests:
            with path.open('rb') as stream:
                digests[path] = hashlib.file_digest(stream, 'sha256').digest()
        digest.update(name.encode('utf-8') + b'\0')
        digest.update(digests[path])
    return digest.hexdigest()


def cache_keys(tools, native, native_names):
    def inputs(part):
        sources = {'native/' + name: native / name for name in native_names[part]}
        for name in RECIPES[part] + SOURCE_TREES[part]:
            path = tools / name
            if path.is_dir():
                sources.update((p.relative_to(tools).as_posix(), p) for p in path.rglob('*') if p.is_file())
            else:
                sources[name] = path
        return sources

    common = inputs('common')
    digests = {}
    game = fingerprint(common | inputs('game'), digests)
    shaders = fingerprint(common | inputs('shaders') | {'shader-contract': SHADER_CONTRACT}, digests)
    return dict(schema=SCHEMA, hostAbi=host_abi(tools / HOST_CONTRACT), game=game, shaders=shaders,
                legacyCompatible=game == LEGACY_GAME and shaders == LEGACY_SHADERS)


def validate_cache_keys(keys):
    if (not isinstance(keys, dict) or type(keys.get('schema')) is not int or keys['schema'] != SCHEMA
            or type(keys.get('hostAbi')) is not int or keys['hostAbi'] != host_abi(ROOT / HOST_CONTRACT)
            or type(keys.get('legacyCompatible')) is not bool
            or any(not isinstance(keys.get(part), str) or not re.fullmatch(r'[0-9a-f]{64}', keys[part])
                   for part in ('game', 'shaders'))):
        raise ValueError('wrong cache-key schema or host ABI, or missing cache keys')
