# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

"""Scriptable stand-in for the Xtensa GCC driver, selected through the environment.

FAKE_GCC_LOG      file receiving one line per invocation, arguments separated by tabs
FAKE_GCC_CC_FAIL  text for stderr; invocations with -c fail
FAKE_GCC_LD_FAIL  text for stderr; link invocations fail
FAKE_GCC_STDERR   text for stderr; link invocations still succeed
FAKE_GCC_VERBOSE  file copied to stdout by link invocations that pass -Wl,--verbose
FAKE_GCC_LD_NAME  override for the linker path reported by the driver
"""

import os
from pathlib import Path
import sys


def write(stream, text):
    """Write like the driver does, in the bytes of its paths rather than in characters
    that the locale can represent."""
    stream.flush()
    stream.buffer.write(os.fsencode(text))


def main(driver, argv):
    log = os.environ.get('FAKE_GCC_LOG')
    if log:
        with open(log, 'ab') as stream:
            stream.write(b'\t'.join(os.fsencode(arg) for arg in argv) + b'\n')

    if '-print-prog-name=ld' in argv:
        write(sys.stdout, os.environ.get('FAKE_GCC_LD_NAME', str(Path(driver).parent.parent / 'ld')) + '\n')
        return 0

    if '-c' in argv:
        if os.environ.get('FAKE_GCC_CC_FAIL'):
            write(sys.stderr, os.environ['FAKE_GCC_CC_FAIL'])
            return 1
        with open(argv[argv.index('-o') + 1], 'wb') as stream:
            stream.write(b'\x7fELF')
        return 0

    # GCC splits -Wl arguments at commas, even inside the script path.
    scripts = [arg.split(',')[2] for arg in argv if arg.startswith('-Wl,-T,')]
    for index in range(len(argv) - 3):
        if argv[index:index + 3] == ['-Xlinker', '-T', '-Xlinker']:
            scripts.append(argv[index + 3])
    for script in scripts:
        if not Path(script).is_file():
            write(sys.stderr, f'ld: cannot open linker script file {script}\n')
            return 1
    if scripts or '-Wl,--verbose' not in argv:
        Path(argv[argv.index('-o') + 1]).write_bytes(b'\x7fELF')
        if scripts:
            return 0

    write(sys.stderr, os.environ.get('FAKE_GCC_LD_FAIL') or os.environ.get('FAKE_GCC_STDERR', ''))
    if os.environ.get('FAKE_GCC_LD_FAIL'):
        return 1
    listing = os.environ.get('FAKE_GCC_VERBOSE')
    if listing and '-Wl,--verbose' in argv:
        with open(listing, 'rb') as stream:
            sys.stdout.buffer.write(stream.read())
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1], sys.argv[2:]))
