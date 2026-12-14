# ELF loader host security regression tests

Run from the repository root:

```sh
python3 -m unittest discover -s components/elf_loader/tests/host -p 'test_elf_validate.py' -v
```

The suite builds the ELF structure validator with the host C compiler for both
RISC-V (segment loader) and Xtensa (section loader). It validates the ELF
fixtures shipped in this repository and rejects malformed ELF headers, offsets,
section names, linked string-table boundaries, dynamic symbol exports and
relocation destinations. It also compiles and executes architecture relocation
range checks, RISC-V `RELATIVE` relocation values and real segment/section
loader tests. The tests cover multiple PT_LOAD segments beginning at a nonzero
base and confirm that zero-address ET_EXEC entry points remain valid, while
entry-less ET_DYN libraries are only recognized when dynamic loading is enabled.
The suite also verifies bounded relocation, exported-function lookup and
symbol-name validation with large ELF tables, and checks that the component's
CMake generator preserves aligned embedded ELF symbols even when preceded by
an odd-sized object. It covers cleanup after a partially populated dynamic
symbol table allocation fails.
The PSRAM export case additionally checks that dlsym() function addresses use
the executable alias rather than the data-bus alias.

Issue regressions additionally verify module-defined weak-symbol relocation
with `CONFIG_ELF_DYNAMIC_LOAD_SHARED_OBJECT` both on and off (#789); Xtensa
`.got.loc` allocation and PLT literal relocation without remapping intervening
`.rodata` (#686), including an optional test which cross-builds a real
four-import Xtensa shared library, validates it and runs the actual ELF loader
and relocation loop without executing target code; C++ callback ordering,
legacy `.ctors`/`.dtors`, one-time initialization, and validation of malformed
callback arrays (#796); and one-past-the-end section addresses in
`R_XTENSA_RELATIVE` relocations (#854). The #854 checks run the real Xtensa
section loader, relocation loop and Xtensa handler through both
`esp_elf_relocate()` and `esp_elf_relocate_source()`, with and without the
cache-offset alias, and cover empty and adjacent sections, `.text` alignment
padding, true `.text` ends, non-text ends that coincide with the physical
`.text` base, and unmappable values that must fail without overwriting the
relocation word. They also check that a non-empty section with
`addr == 0` is treated as not loaded, that a `.text`-defined `_etext`
relocated by GLOB_DAT/JMP_SLOT keeps the instruction-bus alias at the section
end for both a gap and an exactly adjacent next section, and that a `.got.loc`
immediately after `.text` keeps its first byte on the data bus for
GLOB_DAT/JMP_SLOT even though that byte shares `.text`'s one-past-end address.
The RISC-V host configuration
separately covers the segment mapper's one-past-the-end address. The host Python runner
selects the appropriate GNU or macOS linker option for dead-section removal.
ESP32-S2 MMU span arithmetic is also tested for unaligned allocation bases and
multi-page executable pools.

Lifecycle tests cover explicit finalization, idempotence, legacy sentinels, never-executed images, finalized-image rejection and reentrancy. Allocation and MMU checks verify retention until deinitialization. `idf_runtime` covers the two-phase lifecycle on ESP32-S3 and ESP32-P4 hardware.

Compiled symbol registry tests cover all 16 combinations of libc, ESP-IDF,
customer exports and dynamic shared-object lookup. They verify registry table
contents, NULL termination, duplicate-name precedence and reuse of registered
symbol-table slots.

On Linux, a CMake integration test includes the actual component link rules,
builds an application that never references the compiled symbol registry, and
verifies that the registry is retained with `-u` and dropped without it under
LTO and `--gc-sections`.

For ESP-IDF cross-compilation, build the freestanding ELF fixture in
`components/elf_loader/tests/idf_cpp_lifecycle` with `idf.py set-target
<target> build`; then inspect the resulting `elf_cpp_lifecycle.app.elf` for
allocated `.init_array` / `.fini_array` sections and any required relocations.
The module provides local `__dso_handle`/`__cxa_atexit` hooks, so its global
object can link without adding C++ runtime symbols to the host. Check the
compiled module's callback sections and relocation entries using:

```sh
python3 components/elf_loader/tests/idf_cpp_lifecycle/check_elf_arrays.py \
    /path/to/build/elf_cpp_lifecycle.app.elf
```

Hardware verification of actual constructor/destructor execution is still required.

Additional regression coverage for ELF issues:

- #497: compile and resolve the actual default `vprintf`/`printf`/`vfprintf`
  table entries, including a negative lookup for private IDF functions.
- #560: compile and execute the new named/overloaded C++ export macros,
  verify the older C macro remains compatible, and (when cross compilers
  are installed) compare registered names with real Xtensa/RISC-V mangled
  names in their object files.
- #561: test runtime-to-ELF PC conversion for Xtensa and RISC-V, reject
  addresses outside executable sections, and verify addr2line invocation.
  The tool and `ELF_LOADER_KEEP_DEBUG_ELF=ON` CMake path are additionally
  integration-tested with actual IDF-generated `.app.elf.debug` and
  `.so.debug` binaries. `readelf -SW` should show `.debug_line` and `.symtab`
  only in the debug companion; `addr2line` must resolve to the test source.
  Verify `ELF_LOADER_KEEP_DEBUG_ELF=OFF` in a clean build directory to ensure
  no additional debug file is shipped by default.

Run with Python 3, a C compiler, CMake, and binutils (ld and nm). The
GitLab CI check_elf_loader_host job executes the same suite. The ELF loader
example build jobs also run check_embedded_alignment.py to check the actual
_binary_*_start addresses in every linked firmware ELF, across IDF versions
and target configurations.

For an optional sanitizer-backed mutation smoke test, compile the standalone
`fuzz_elf_validate.c` harness together with `src/esp_elf_validate.c` using
`-fsanitize=address,undefined -fno-omit-frame-pointer` and the architecture
macros used by the Python suite. It tests 4096 reproducible byte mutations
per supplied ELF fixture, without executing embedded code.

CI runs the Host suite in `check_elf_loader_host` and a separate
`check_elf_loader_ubsan` job that mutates both checked-in Xtensa and RISC-V
ELF images 4096 times with UBSan instrumentation and abort-on-error enabled.

`components/elf_loader/tests/idf_runtime` is a separate flashable Unity test
that embeds the actual `idf_cpp_lifecycle` ELF. The ESP32-S3 and ESP32-P4
`components_test_elf_loader_runtime` jobs run it on physical boards using
`pytest-embedded`, checking constructor ordering, one-time initialization, and
C++ destructor execution at unload. No hardware-dependent result is inferred
from either the Host suite or a successful firmware build.

Xtensa linker-script tests cover `tool/xtensa_linker_script.cmake` with a scripted
compiler driver (`fixtures/xtensa_link_script/fake_gcc.py`, selected through
`FAKE_GCC_*` environment variables) and a trimmed `ld --verbose` listing of a linker
that reports `KEEP should not be used for Xtensa property section`. They verify that only
`.xt.insn`, `.xt.lit` and `.xt.prop` lose `KEEP()`, that silent linkers, fixed scripts,
unrelated diagnostics, failed probes and unusable listings keep the original link
command, and that deriving identical contents preserves the file timestamp. The fixture
project runs the actual `project_elf()` and `project_so()` macros with stand-ins for the ESP-IDF build
functions. It covers comma-containing paths, independent linker changes, and toolchain
symlink switches to older files under Ninja and Unix Makefiles. It checks that each
switch probes and relinks both images. With a known linker path, idle builds query
the driver and reuse the probe result. A bare linker name triggers a fresh probe
even when an executable of that name is on `PATH`. Identical results keep the
images up to date.
Changed and deleted scripts are restored before relinking only the affected image.
The link wrapper reports invalid state files, and the next check rebuilds the state.
RISC-V links and ELF links with an explicit script or response file skip the probe.
With an ESP Xtensa toolchain in
`PATH` (or named by `XTENSA_ESP_ELF_GCC`), optional tests compare images linked with
the built-in and derived scripts and verify the entry address selected by a custom script.

The fixture project hands the build helper, `tool/xtensa_linker.py`, to the interpreter
named by its `HOST_PYTHON` cache entry, which defaults to the one running the suite. Two
tests run it with the standard-library interfaces of Python 3.6 and 3.7, the Python of
ESP-IDF 4.4.3 and of 5.0 and 5.1: 3.6 predates
`subprocess.run(capture_output=..., text=...)`, and both predate
`Path.unlink(missing_ok=True)` and `shlex.join()`.
`fixtures/xtensa_link_script/old_python.py` takes these away from the current interpreter
and raises the errors of the older releases. To check the helper on another interpreter,
name it in the `HOST_PYTHON` environment variable; the suite itself keeps its own Python:

```sh
HOST_PYTHON=/path/to/python3.6 python3 -m unittest discover -s components/elf_loader/tests/host \
    -p 'test_elf_validate.py' -k XtensaLinkScriptCMakeTests
```

Three tests run the build helper in the C locale with `PYTHONUTF8` and
`PYTHONCOERCECLOCALE` off, so that every release handles paths as Python 3.6 does in an
image without `LANG`, that is as ASCII. Through the fixture project: with the toolchain
below a path outside ASCII, the silent linker keeps the built-in script and an idle
build does not probe again; with the build directory outside ASCII, the derived script
is used, its log line is written, and the diagnostic of a later failed probe reaches
the log. The third calls the helper with a probe process that prints such a path and
fails: its diagnostic reaches the log and the image links with the built-in script.
The tests skip when the C locale of the helper's Python is not ASCII. The scripted
driver prints the linker path and its diagnostics in bytes, as the real one does.

The fixture project configures from CMake 3.15, the oldest release that supports the
macros. To run these tests with another release, put its `bin` directory first in `PATH`.

The multi-import Xtensa relocation remains covered by the real-toolchain Host
test. The simulated ESP32-S2 MMU-register test compiles the real S2 allocator
and verifies that fragmented I-bus pages return -EIO with unchanged mapping
state, that the final legal two-page window maps and unmaps safely, that an
unaligned allocation requires the extra page, and that invalid page spans do
not disable caches. ESP32-S2 PSRAM/MMU hardware validation still requires an
S2 board and is not claimed by these Host tests.
