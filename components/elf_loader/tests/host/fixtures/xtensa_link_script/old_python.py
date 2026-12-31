# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

"""Run a script with the standard-library interfaces of an older Python.

usage: old_python.py <3.6|3.7> <script> [argument ...]

The component's build helper runs on the Python that runs idf.py. ESP-IDF 4.4.3 accepts
Python 3.6, 5.0 and 5.1 from 3.7. Such interpreters are rarely installed next to the one
that runs this suite, so the interfaces they lack are taken away from the current one
before the script runs:
  3.6  subprocess.run() has no capture_output or text, Path.unlink() no missing_ok
       and shlex no join()
  3.7  subprocess.run() has both keywords, the rest is as above
"""

import runpy
import shlex
import subprocess
import sys
from pathlib import Path


def restrict(release):
    """Remove the interfaces that CPython `release` does not have."""
    if release < (3, 7):
        # run() of 3.6 hands its keywords on to Popen, which rejects these two.
        run = subprocess.run

        def run_3_6(*popenargs, **kwargs):
            for keyword in ('capture_output', 'text'):
                if keyword in kwargs:
                    raise TypeError(f"__init__() got an unexpected keyword argument '{keyword}'")
            return run(*popenargs, **kwargs)

        subprocess.run = run_3_6

    if release < (3, 8):
        unlink = Path.unlink

        def unlink_3_7(self, **kwargs):
            if kwargs:
                raise TypeError(f"unlink() got an unexpected keyword argument '{next(iter(kwargs))}'")
            return unlink(self)

        Path.unlink = unlink_3_7
        del shlex.join


def main():
    release = tuple(int(part) for part in sys.argv[1].split('.'))
    script = sys.argv[2]
    restrict(release)
    sys.argv = sys.argv[2:]
    runpy.run_path(script, run_name='__main__')


if __name__ == '__main__':
    main()
