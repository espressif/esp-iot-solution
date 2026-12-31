# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

"""Check the Xtensa shared linker and select its script at link time.

Runs on the Python that runs idf.py. ESP-IDF 4.4.3 accepts Python 3.6 and 5.0 and 5.1
accept from 3.7, so keep to their interfaces: run() with stdout and stderr instead of
capture_output and text, shlex.quote() instead of shlex.join(), and unlink() without
missing_ok.

Tools name their files in bytes. In the C locale of an image without LANG, Python 3.6
reads and prints text as ASCII, and so does a later release without its UTF-8 modes:
a toolchain or build directory outside it stopped the check before the link. Read
what the tools print through tool_text, and write log lines through keep_bytes, which
keeps such a path.
"""

import codecs
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def keep_bytes(error):
    """Error handler for writing: a byte that came in through a surrogate escape goes
    out as that byte, a character that the encoding lacks as an escape, so that no
    path stops a log line."""
    char = error.object[error.start]
    if '\udc80' <= char <= '\udcff':
        return bytes([ord(char) - 0xDC00]), error.start + 1
    return codecs.backslashreplace_errors(error)


codecs.register_error('elf_loader.keep_bytes', keep_bytes)


def tool_text(data):
    """What a tool printed, which names files as the operating system does: in the
    bytes of the file name, except that Windows tools print them in the ANSI code
    page instead of the UTF-8 that os.fsdecode() assumes there."""
    if os.name == 'nt':
        return data.decode('mbcs', 'surrogateescape')
    return os.fsdecode(data)


def emit(stream, message):
    """Print `message` although the encoding of `stream` cannot represent all of it:
    see keep_bytes."""
    stream.flush()
    stream.buffer.write(message.encode(stream.encoding, 'elf_loader.keep_bytes') + b'\n')


def remove(path):
    """Delete a file that need not exist, as unlink(missing_ok=True) does since 3.8."""
    try:
        path.unlink()
    except FileNotFoundError:
        pass


def file_identity(path):
    try:
        resolved = Path(path).resolve(strict=True)
        info = resolved.stat()
    except (OSError, RuntimeError):
        return None
    return [str(resolved), info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns]


def linker_identity(compiler, flags):
    try:
        result = subprocess.run([compiler, *flags, '-print-prog-name=ld'], check=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None

    name = tool_text(result.stdout).strip()
    # A bare name does not identify the linker GCC will invoke. An unrelated
    # executable with that name may be present on PATH.
    if not os.path.dirname(name) or len(name.splitlines()) != 1:
        return None
    return file_identity(name)


def probe(cmake, generator, state, script, compiler, flags):
    work = state.with_suffix('.probe')
    result_file = work / 'result'
    remove(result_file)
    # One quoted string; the generator splits it back into the flags of the link command.
    link_flags = ' '.join(shlex.quote(flag) for flag in flags)
    result = subprocess.run([cmake, f'-DCC={compiler}', f'-DLINK_FLAGS={link_flags}',
                             f'-DOUTPUT={script}', f'-DWORK_DIR={work}', f'-DRESULT={result_file}',
                             '-P', str(generator)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode == 0 and result_file.is_file():
        mode, _, detail = tool_text(result_file.read_bytes()).partition('\n')
        mode, detail = mode.strip(), detail.strip()
        if mode == 'applied' and script.is_file():
            emit(sys.stdout, f'elf_loader: using {script} without KEEP() on {detail.replace(";", ", ")}')
            return mode
        if mode == 'original':
            emit(sys.stdout, f'elf_loader: using the built-in Xtensa linker script ({detail})')
        else:
            emit(sys.stderr, f'warning: elf_loader: using the built-in Xtensa linker script: {mode}, {detail}')
    else:
        emit(sys.stderr, f'warning: elf_loader: Xtensa linker probe did not run ({result.returncode}): '
                         f'{tool_text(result.stderr).strip()}')
        mode = 'probe-failed'
    remove(script)
    return 'original' if mode == 'original' else 'probe-failed'


def uses_custom_script(args):
    # GCC accepts -T itself, or passes options through -Wl or -Xlinker.
    # Response files can also supply a script, so leave their link command alone.
    gcc_addresses = ('-Tbss', '-Tdata', '-Ttext')
    ld_addresses = (*gcc_addresses, '-Ttext-segment', '-Trodata-segment', '-Tldata-segment')
    args = iter(args)
    for arg in args:
        if arg.startswith('-Wl,'):
            options = arg[4:].split(',')
        elif arg == '-Xlinker':
            options = (next(args, ''),)
        else:
            # GCC treats a joined -T argument as a filename apart from its
            # three section-address options.
            if arg.startswith(('-T', '@')) and arg.partition('=')[0] not in gcc_addresses:
                return True
            continue
        for option in options:
            name = option.partition('=')[0]
            # GNU ld accepts one or two dashes and unambiguous prefixes for
            # long options. A bare -T always selects a script.
            if name.startswith('--'):
                name = name[1:]
            if name.startswith('-T'):
                if name == '-T' or not any(full.startswith(name) for full in ld_addresses):
                    return True
            elif name.startswith(('-dT', '@')) or (
                    name.startswith('-') and len(name) > 2
                    and any(full.startswith(name) for full in ('-script', '-default-script'))):
                return True
    return False


def read_state(state):
    try:
        previous = json.loads(state.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return {}
    return previous if isinstance(previous, dict) else {}


def check(state, cmake, generator, compiler, flags, link_inputs):
    script = state.with_suffix('.ld')
    previous = read_state(state)
    inputs = {'flags': flags, 'link_inputs': link_inputs, 'cwd': os.getcwd()}
    if uses_custom_script(flags + link_inputs):
        mode = 'original'
        remove(script)
    else:
        tools = [file_identity(compiler), linker_identity(compiler, flags)]
        inputs.update(tools=tools, probe=[file_identity(generator), file_identity(__file__)])
        mode = previous.get('mode')
        script_changed = mode == 'applied' and (
            not script.is_file() or file_identity(script) != previous.get('script'))
        if (not all(tools) or previous.get('inputs') != inputs
                or mode not in ('original', 'applied') or script_changed):
            mode = probe(cmake, generator, state, script, compiler, flags)

    # Record the replacement so Ninja and Make relink the affected image.
    current = {'inputs': inputs, 'mode': mode,
               'script': file_identity(script) if mode == 'applied' else None}
    if current == previous:
        return

    state.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode='w', encoding='utf-8', dir=state.parent,
                                     prefix=state.name + '.', delete=False) as stream:
        temporary = Path(stream.name)
        try:
            json.dump(current, stream)
            stream.close()
            temporary.replace(state)
        finally:
            remove(temporary)


def link(state, compiler, args):
    mode = read_state(state).get('mode')
    if mode not in ('applied', 'original', 'probe-failed'):
        emit(sys.stderr, f'error: elf_loader: missing or invalid linker state {state}; rerun the build')
        return 1
    script_args = ['-Xlinker', '-T', '-Xlinker', str(state.with_suffix('.ld'))] if mode == 'applied' else []
    # Let ld see the user's options before it parses the script, as when it
    # reads the built-in script after processing the command line.
    return subprocess.call([compiler, *args, *script_args])


if __name__ == '__main__':
    action, state_file, *arguments = sys.argv[1:]
    state_file = Path(state_file)
    if action == 'check':
        cmake, generator, compiler, *flags = arguments
        # Arguments after -- are inspected for a script but are not used by the probe.
        end = flags.index('--') if '--' in flags else len(flags)
        check(state_file, cmake, Path(generator), compiler, flags[:end], flags[end + 1:])
    elif action == 'link':
        compiler, *flags = arguments
        sys.exit(link(state_file, compiler, flags))
    else:
        sys.exit(f'Unknown action: {action}')
