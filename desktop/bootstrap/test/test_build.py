import contextlib
import errno
import io
import os
from pathlib import Path
import select
import signal
import sys
from textwrap import dedent
import unittest

from desktop.bootstrap import build


class BuildTest(unittest.TestCase):
    def test_log_write_failure_stops_and_reaps_process_group(self):
        program = dedent('''\
            import os, signal, time

            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            if os.fork() == 0:
                print('writing', flush=True)
            time.sleep(10)
        ''')
        child = pipe = None

        class FullLog(io.StringIO):
            def write(self, text):
                nonlocal child, pipe
                if text == 'writing\n':
                    child = build.CHILD
                    pipe = os.dup(child.stdout.fileno())
                    raise OSError(errno.ENOSPC, 'No space left on device')
                return super().write(text)

        try:
            with self.assertRaises(OSError) as error:
                build.run('Compile', [sys.executable, '-c', program], cwd=Path.cwd(),
                          env=os.environ, log=FullLog(), progress=build.compile_progress)
            self.assertEqual(error.exception.errno, errno.ENOSPC)
            with self.assertRaises(ChildProcessError):
                os.waitpid(child.pid, os.WNOHANG)
            self.assertTrue(select.select([pipe], [], [], 2)[0], 'descendant kept the output pipe open')
            self.assertEqual(os.read(pipe, 1), b'')
        except BaseException:
            if child is not None:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(child.pid, signal.SIGKILL)
                child.wait()
            raise
        finally:
            if pipe is not None:
                os.close(pipe)

    def test_executable_verification_is_indeterminate_until_real_totals(self):
        with contextlib.redirect_stdout(io.StringIO()) as output:
            for line in ('[   1s] phase 1    0%  eboot.bin', '[   2s] phase 2    --  eboot.bin',
                         '[   3s] phase 1   20%  Gravite.psarc', '[   4s] phase 2   50%  Gravite.psarc',
                         '[   5s] phase 2  100%  Gravite.psarc'):
                build.import_progress(line)
        self.assertEqual(output.getvalue().splitlines(), [
            '0\t100\tExtracting the package…',
            'Verifying the game executable…',
            '20\t100\tExtracting the package…',
            '50\t100\tDecrypting game files…',
            '100\t100\tDecrypting game files…',
        ])
