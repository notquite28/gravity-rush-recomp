#!/usr/bin/env python3
"""Build a guest module and shader cache from an imported PCSA00011 ELF.

The caller owns the empty work and unpublished output directories, and may
publish output only after exit status 0. No build products go into --tools.
"""
import argparse
import hashlib
import os
from pathlib import Path
import signal
import sys


def stop_build(signum, frame):
    raise KeyboardInterrupt


def absolute_path(value):
    path = Path(value)
    if not path.is_absolute():
        raise argparse.ArgumentTypeError('expected an absolute path')
    return path.resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('elf', 'work', 'output', 'tools', 'native-dir'):
        parser.add_argument('--' + name, type=absolute_path, required=True)
    parser.add_argument('--parts', choices=('both', 'game', 'shaders'), default='both')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, stop_build)

    # Imports from the extracted tool tree must not write bytecode into it.
    sys.dont_write_bytecode = True
    from build_device_common import BuildError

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
        env = dict(os.environ)
        if args.parts != 'shaders':
            stage = 'Build game code'
            from build_device_game import build
            build(args, env)
        if args.parts != 'game':
            stage = 'Translate shaders'
            from build_device_shaders import build
            build(args, env)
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
