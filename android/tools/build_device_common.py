"""Common helpers for the on-device game and shader builds."""
import json
import os
from pathlib import Path
import signal
import subprocess


class BuildError(Exception):
    pass


def progress(step, message, done=0, total=0):
    print(f'GR_BUILD:\t{step}\t{done}\t{total}\t{message}', flush=True)


def require_executable(path):
    if not path.is_file() or not os.access(path, os.X_OK):
        raise BuildError(f'tool is not executable: {path}')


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
    if child.returncode:
        if output:
            print(output.rstrip(), file=sys.stderr, flush=True)
        raise BuildError(f'{stage}: {Path(command[0]).name}: exit {child.returncode}')
    return output


def read_json(path):
    return json.loads(path.read_text(encoding='utf-8'))
