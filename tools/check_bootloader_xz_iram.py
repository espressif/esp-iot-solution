#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""
Verify bootloader_support_plus linker placement and cross-region invariants.

Across ESP-IDF v5.x and v6.x (all supported targets):
  - L-group (bootloader_custom_loader.*) is injected into .iram_loader.text
    between [_bsp_loader_start, _bsp_loader_end) inside iram_loader_seg.
  - O-group (the rest of bootloader_support_plus and libxz) is placed in
    .iram.text inside iram_seg (expanded downward by 16 KB on non-ESP32
    targets; ESP32 uses its native 63 KB iram_seg).

Invariants verified directly from bootloader.map (no external toolchain needed):
  Layout: no legacy iram_loader1_seg or .xz section; L-group only in
          iram_loader_seg, O-group only in iram_seg.
  I1:     O-group symbols defined in .iram.text are never referenced by any
          object contributing code to .iram_loader.text.
  I2:     Every symbol transitively reachable from L-group
          (bootloader_custom_loader.*) via --cref resolves outside .iram.text
          (iram_loader_seg, dram_seg, or ROM), including post-load Secure Boot
          V2 verification helpers (esp_rom_ecdsa.*, bootloader_ecdsa.*).
  I3:     iram_seg does not overlap iram_loader_seg, non-ESP32 iram_seg is
          expanded (>= 0x6000), and the resulting XZ heap span below
          bootloader_iram_seg_start is at least --min-heap-span bytes.
  I4:     iram_loader_seg, iram_seg, and dram_seg each retain at least
          --min-headroom free bytes.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path


MEM_REGION_RE = re.compile(
    r'^(iram_loader_seg|iram_seg|dram_seg)\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)\b',
    re.MULTILINE,
)
LEGACY_MEM_RE = re.compile(r'^iram_loader1_seg\b', re.MULTILINE)
LEGACY_XZ_SEC_RE = re.compile(r'^\.xz\s+0x[0-9a-fA-F]+\s+0x[0-9a-fA-F]+\b', re.MULTILINE)

TOP_SECTION_RE = re.compile(r'^(\.[A-Za-z0-9_.$]+|/DISCARD/)\b')
INPUT_SEC_SINGLE_RE = re.compile(
    r'^\s(\.[A-Za-z0-9_.$*+-]+)\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)\s+(\S.*)$'
)
INPUT_SEC_NAME_ONLY_RE = re.compile(r'^\s(\.[A-Za-z0-9_.$*+-]+)\s*$')
INPUT_SEC_CONT_RE = re.compile(
    r'^\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)\s+(\S.*)$'
)
SYM_DEF_RE = re.compile(r'^\s+(0x[0-9a-fA-F]+)\s+([A-Za-z_][A-Za-z0-9_.$]*)\s*$')
ASSIGN_SYM_RE = re.compile(
    r'^\s+(0x[0-9a-fA-F]+)\s+([A-Za-z_][A-Za-z0-9_]*)\s*='
)

# Longest names first so 'esp32' does not match inside 'esp32c3'.
_TARGETS = (
    'esp32s31',
    'esp32c61',
    'esp32c6',
    'esp32c5',
    'esp32c3',
    'esp32c2',
    'esp32h21',
    'esp32h2',
    'esp32h4',
    'esp32p4',
    'esp32s3',
    'esp32s2',
    'esp32',
)

# Fixed XZ heap window on ESP32 (matches bootloader_custom_malloc.c).
_ESP32_HEAP_START = 0x3FFB0000
_ESP32_HEAP_END = 0x3FFE0000

# (SOC_DRAM_LOW, SOC_DIRAM_IRAM_LOW - SOC_DIRAM_DRAM_LOW, XZ_BOOT_HEAP_TOP_GAP)
# for non-ESP32 targets (matches bootloader_custom_malloc.c).
_HEAP_PARAMS: dict[str, tuple[int, int, int]] = {
    'esp32s3': (0x3FC88000, 0x6F0000, 0),
    'esp32c2': (0x3FCA0000, 0x6E0000, 0),
    'esp32c3': (0x3FC80000, 0x700000, 0),
    'esp32c5': (0x40800000, 0, 0),
    'esp32c6': (0x40800000, 0, 0),
    'esp32c61': (0x40800000, 0, 0),
    'esp32h2': (0x40800000, 0, 0),
    'esp32p4': (0x4FF00000, 0, 4096),
    'esp32s31': (0x2F000000, 0, 0),
}


def _parse_int(value: str) -> int:
    return int(value, 0)


def _infer_target(map_path: Path, text: str) -> str | None:
    path_str = map_path.as_posix().lower()
    m = re.search(r'(?:^|/)build_([a-z0-9]+)(?:_|/)', path_str)
    if m and m.group(1) in _TARGETS:
        return m.group(1)
    for target in _TARGETS:
        if re.search(rf'(?:^|/){re.escape(target)}(?:/|$)', path_str):
            return target
    # Fallback: check target-specific objects, ROM ld scripts, or linker defs in map text.
    for pat in (
        r'project_elf_src_([a-z0-9]+)\.c\.obj',
        r'bootloader_(esp32[a-z0-9]*)\.c\.obj',
        r'\b(esp32[a-z0-9]*)\.rom(?:\.[a-z0-9_]+)?\.ld\b',
        r'\bIDF_TARGET_(ESP32[A-Z0-9]*)\b',
    ):
        m = re.search(pat, text)
        if m:
            cand = m.group(1).lower()
            if cand in _TARGETS:
                return cand
    return None


def _is_plus_archive(obj_ref: str) -> bool:
    return (
        'libbootloader_support_plus.a(' in obj_ref
        or 'libespressif__bootloader_support_plus.a(' in obj_ref
    )


def _is_xz_archive(obj_ref: str) -> bool:
    return 'libespressif__xz.a(' in obj_ref or 'libxz.a(' in obj_ref


def _is_l_group_obj(obj_ref: str) -> bool:
    return _is_plus_archive(obj_ref) and 'bootloader_custom_loader.' in obj_ref


def _is_o_group_obj(obj_ref: str) -> bool:
    return (_is_plus_archive(obj_ref) and not _is_l_group_obj(obj_ref)) or _is_xz_archive(obj_ref)


def _is_code_input_section(sec_name: str) -> bool:
    return (
        sec_name == '.text'
        or sec_name.startswith('.text.')
        or sec_name == '.literal'
        or sec_name.startswith('.literal.')
        or sec_name == '.iram1'
        or sec_name.startswith('.iram1.')
    )


def _parse_memory_regions(map_path: Path, text: str) -> dict[str, tuple[int, int]]:
    regions: dict[str, tuple[int, int]] = {}
    for m in MEM_REGION_RE.finditer(text):
        regions[m.group(1)] = (_parse_int(m.group(2)), _parse_int(m.group(3)))
    for req in ('iram_loader_seg', 'iram_seg', 'dram_seg'):
        if req not in regions:
            raise AssertionError(f'{map_path}: {req} not found in MEMORY CONFIGURATION')
    return regions


def _parse_memory_map(text: str) -> tuple[
    dict[str, int],
    dict[str, list[tuple[str, int, int, str]]],
    dict[str, dict[str, tuple[int, str]]],
]:
    """Parse Linker script and memory map section.

    Returns:
      assignments: symbol -> address from linker assignments (e.g. _loader_text_end)
      contribs:    output_section -> [(input_sec, addr, size, obj_ref), ...]
      sym_defs:    output_section -> {symbol: (addr, obj_ref)}
    """
    mm_idx = text.find('Linker script and memory map')
    if mm_idx == -1:
        raise AssertionError('Linker script and memory map section not found')
    cref_idx = text.find('Cross Reference Table', mm_idx)
    body = text[mm_idx:cref_idx] if cref_idx != -1 else text[mm_idx:]

    assignments: dict[str, int] = {}
    contribs: dict[str, list[tuple[str, int, int, str]]] = {}
    sym_defs: dict[str, dict[str, tuple[int, str]]] = {}

    cur_out_sec: str | None = None
    pending_in_sec: str | None = None
    cur_obj: str = ''

    for line in body.splitlines():
        if not line:
            pending_in_sec = None
            continue

        if not line[0].isspace():
            pending_in_sec = None
            cur_obj = ''
            m_top = TOP_SECTION_RE.match(line)
            cur_out_sec = m_top.group(1) if m_top else None
            continue

        if cur_out_sec is None:
            continue

        m_assign = ASSIGN_SYM_RE.match(line)
        if m_assign:
            assignments[m_assign.group(2)] = _parse_int(m_assign.group(1))
            pending_in_sec = None
            continue

        m_single = INPUT_SEC_SINGLE_RE.match(line)
        if m_single:
            in_sec = m_single.group(1)
            addr = _parse_int(m_single.group(2))
            size = _parse_int(m_single.group(3))
            obj_ref = m_single.group(4).strip()
            contribs.setdefault(cur_out_sec, []).append((in_sec, addr, size, obj_ref))
            cur_obj = obj_ref
            pending_in_sec = None
            continue

        m_name = INPUT_SEC_NAME_ONLY_RE.match(line)
        if m_name:
            pending_in_sec = m_name.group(1)
            continue

        if pending_in_sec is not None:
            m_cont = INPUT_SEC_CONT_RE.match(line)
            if m_cont:
                addr = _parse_int(m_cont.group(1))
                size = _parse_int(m_cont.group(2))
                obj_ref = m_cont.group(3).strip()
                contribs.setdefault(cur_out_sec, []).append((pending_in_sec, addr, size, obj_ref))
                cur_obj = obj_ref
                pending_in_sec = None
                continue
            pending_in_sec = None

        m_sym = SYM_DEF_RE.match(line)
        if m_sym and cur_obj:
            addr = _parse_int(m_sym.group(1))
            sym = m_sym.group(2)
            sym_defs.setdefault(cur_out_sec, {})[sym] = (addr, cur_obj)

    return assignments, contribs, sym_defs


def _parse_cref(map_path: Path, text: str) -> dict[str, list[str]]:
    """Parse GNU ld --cref Cross Reference Table: symbol -> [file1, file2, ...]."""
    cref_idx = text.find('Cross Reference Table')
    if cref_idx == -1:
        raise AssertionError(
            f'{map_path}: Cross Reference Table (--cref) missing; '
            f'cannot verify I1/I2 cross-region invariants'
        )
    refs: dict[str, list[str]] = {}
    cur_sym: str | None = None
    lines = text[cref_idx:].splitlines()
    started = False
    for line in lines[1:]:
        stripped = line.strip()
        if not stripped:
            continue
        if not started:
            if stripped.startswith('Symbol') and 'File' in stripped:
                started = True
            continue
        if not line[0].isspace():
            parts = line.split()
            cur_sym = parts[0]
            refs[cur_sym] = [parts[1]] if len(parts) > 1 else []
        elif cur_sym is not None:
            refs[cur_sym].append(stripped)
    return refs


def check_map(
    map_path: Path,
    *,
    idf_version: str | None = None,
    expected_injection: bool = False,
    min_headroom: int = 512,
    min_heap_span: int = 128 * 1024,
) -> None:
    del idf_version, expected_injection  # Kept for CLI backwards compatibility.
    text = map_path.read_text(encoding='utf-8', errors='replace')
    target = _infer_target(map_path, text)

    if LEGACY_MEM_RE.search(text):
        raise AssertionError(
            f'{map_path}: legacy iram_loader1_seg must not be present'
        )
    if LEGACY_XZ_SEC_RE.search(text):
        raise AssertionError(
            f'{map_path}: legacy .xz output section must not be present; '
            f'use unified iram_seg expansion + L-group injection'
        )

    regions = _parse_memory_regions(map_path, text)
    assignments, contribs, sym_defs = _parse_memory_map(text)
    cref = _parse_cref(map_path, text)

    loader_org, loader_len = regions['iram_loader_seg']
    loader_end = loader_org + loader_len
    iram_org, iram_len = regions['iram_seg']
    iram_end = iram_org + iram_len
    dram_org, dram_len = regions['dram_seg']

    # Required linker symbols.
    for sym in (
        '_loader_text_start',
        '_loader_text_end',
        '_bsp_loader_start',
        '_bsp_loader_end',
        '_text_start',
        '_text_end',
        '_dram_end',
    ):
        if sym not in assignments:
            raise AssertionError(
                f'{map_path}: required linker symbol {sym} missing '
                f'(missing PRE_LINK patch_bootloader_ld.cmake?)'
            )

    bsp_l_start = assignments['_bsp_loader_start']
    bsp_l_end = assignments['_bsp_loader_end']
    loader_text_start = assignments['_loader_text_start']
    loader_text_end = assignments['_loader_text_end']
    text_end = assignments['_text_end']
    dram_end = assignments['_dram_end']

    # Layout check: L-group inside [_loader_text_start, _loader_text_end) in iram_loader_seg.
    if bsp_l_end <= bsp_l_start:
        raise AssertionError(
            f'{map_path}: _bsp_loader range is empty ({bsp_l_start:#x}..{bsp_l_end:#x})'
        )
    if not (
        loader_org <= loader_text_start <= bsp_l_start < bsp_l_end <= loader_text_end <= loader_end
    ):
        raise AssertionError(
            f'{map_path}: _bsp_loader [{bsp_l_start:#x}, {bsp_l_end:#x}) is not strictly '
            f'inside _loader_text [{loader_text_start:#x}, {loader_text_end:#x}) / '
            f'iram_loader_seg [{loader_org:#x}, {loader_end:#x})'
        )

    loader_contribs = contribs.get('.iram_loader.text', [])
    iram_contribs = contribs.get('.iram.text', [])

    # Check exact placement of L-group and O-group code sections.
    l_in_loader = 0
    o_in_loader: list[str] = []
    for in_sec, _addr, size, obj_ref in loader_contribs:
        if size == 0 or not _is_code_input_section(in_sec):
            continue
        if _is_l_group_obj(obj_ref):
            l_in_loader += size
        elif _is_o_group_obj(obj_ref):
            o_in_loader.append(f'{obj_ref}:{in_sec} ({size} B)')

    if l_in_loader == 0:
        raise AssertionError(
            f'{map_path}: no L-group (bootloader_custom_loader.*) code found in .iram_loader.text'
        )
    if o_in_loader:
        raise AssertionError(
            f'{map_path}: O-group code leaked into .iram_loader.text: '
            + ', '.join(o_in_loader[:5])
        )

    o_plus_in_iram = 0
    o_xz_in_iram = 0
    l_in_iram: list[str] = []
    for in_sec, _addr, size, obj_ref in iram_contribs:
        if size == 0 or not _is_code_input_section(in_sec):
            continue
        if _is_l_group_obj(obj_ref):
            l_in_iram.append(f'{obj_ref}:{in_sec} ({size} B)')
        elif _is_plus_archive(obj_ref):
            o_plus_in_iram += size
        elif _is_xz_archive(obj_ref):
            o_xz_in_iram += size

    if l_in_iram:
        raise AssertionError(
            f'{map_path}: L-group code leaked into .iram.text: ' + ', '.join(l_in_iram[:5])
        )
    if o_plus_in_iram == 0 or o_xz_in_iram == 0:
        raise AssertionError(
            f'{map_path}: expected non-empty O-group code in .iram.text '
            f'(plus={o_plus_in_iram} B, xz={o_xz_in_iram} B)'
        )

    # I1: O-group symbols in .iram.text MUST NOT be referenced by any object in .iram_loader.text.
    loader_objs = {
        obj_ref
        for in_sec, _addr, size, obj_ref in loader_contribs
        if size > 0 and _is_code_input_section(in_sec)
    }
    iram_syms = sym_defs.get('.iram.text', {})
    i1_violations: list[str] = []
    for sym, (addr, def_obj) in iram_syms.items():
        if not _is_o_group_obj(def_obj):
            continue
        files = cref.get(sym, [])
        for ref_obj in files:
            if ref_obj == def_obj:
                continue
            if ref_obj in loader_objs:
                i1_violations.append(f'{sym} ({addr:#x}, {def_obj}) <- {ref_obj}')
    if i1_violations:
        raise AssertionError(
            f'{map_path}: I1 violation (loader object references O-group symbol in iram_seg): '
            + '; '.join(i1_violations)
        )

    # I2: Every symbol transitively reachable from L-group via --cref MUST NOT
    # reside in .iram.text (catches both direct L-group mistakes and SDK
    # post-load verification helpers such as esp_rom_ecdsa / bootloader_ecdsa).
    code_sym_defs: dict[str, tuple[str, int, str]] = {}
    for out_sec in ('.iram_loader.text', '.iram.text'):
        for sym, (addr, def_obj) in sym_defs.get(out_sec, {}).items():
            code_sym_defs[sym] = (out_sec, addr, def_obj)

    obj_edges: dict[str, list[tuple[str, str, int, str]]] = {}
    for sym, files in cref.items():
        if sym not in code_sym_defs:
            continue
        out_sec, addr, def_obj = code_sym_defs[sym]
        for ref_obj in files:
            if ref_obj == def_obj:
                continue
            obj_edges.setdefault(ref_obj, []).append((sym, out_sec, addr, def_obj))

    l_group_objs = sorted(obj for obj in loader_objs if _is_l_group_obj(obj))
    visited_objs: set[str] = set(l_group_objs)
    bfs_queue: list[tuple[str, list[str]]] = [(obj, [obj]) for obj in l_group_objs]
    i2_violations: list[str] = []
    seen_i2_targets: set[tuple[str, str]] = set()

    while bfs_queue:
        cur_obj, chain = bfs_queue.pop(0)
        for sym, out_sec, addr, def_obj in sorted(obj_edges.get(cur_obj, [])):
            if out_sec == '.iram.text':
                target_key = (sym, def_obj)
                if target_key not in seen_i2_targets:
                    seen_i2_targets.add(target_key)
                    chain_str = ' -> '.join(chain)
                    i2_violations.append(
                        f'{chain_str} -> {sym} ({addr:#x}, {def_obj})'
                    )
            elif out_sec == '.iram_loader.text' and def_obj not in visited_objs:
                visited_objs.add(def_obj)
                bfs_queue.append((def_obj, chain + [f'{sym}@{def_obj}']))

    if i2_violations:
        raise AssertionError(
            f'{map_path}: I2 violation (L-group transitively reaches symbol in iram_seg): '
            + '; '.join(i2_violations)
        )

    # I3: Geometry and XZ heap bounds.
    heap_info = ''
    if target == 'esp32':
        if iram_len < 0xF000:
            raise AssertionError(
                f'{map_path}: unexpected ESP32 iram_seg length {iram_len:#x}'
            )
        if iram_org < loader_end and loader_org < iram_end:
            raise AssertionError(
                f'{map_path}: ESP32 iram_seg [{iram_org:#x}, {iram_end:#x}) overlaps '
                f'iram_loader_seg [{loader_org:#x}, {loader_end:#x})'
            )
        heap_span = _ESP32_HEAP_END - _ESP32_HEAP_START
        if heap_span < min_heap_span:
            raise AssertionError(
                f'{map_path}: I3 violation: XZ heap span {heap_span} B '
                f'[{_ESP32_HEAP_START:#x}, {_ESP32_HEAP_END:#x}) < minimum {min_heap_span} B'
            )
        heap_info = f'heap={heap_span / 1024:.1f}KB'
    else:
        if iram_end > loader_org:
            raise AssertionError(
                f'{map_path}: I3 violation: iram_seg end {iram_end:#x} > '
                f'iram_loader_seg start {loader_org:#x}'
            )
        if iram_len < 0x6000:
            raise AssertionError(
                f'{map_path}: I3 violation: iram_seg len {iram_len:#x} < 0x6000 '
                f'(iram_seg expansion did not apply)'
            )
        if target not in _HEAP_PARAMS:
            raise AssertionError(
                f'{map_path}: I3 violation: cannot verify XZ heap span for unknown/unsupported '
                f'target {target!r} (known non-ESP32 targets: {", ".join(sorted(_HEAP_PARAMS))})'
            )
        dram_low, i_d_offset, top_gap = _HEAP_PARAMS[target]
        heap_end = iram_org - i_d_offset - top_gap
        heap_span = heap_end - dram_low
        if heap_span < min_heap_span:
            raise AssertionError(
                f'{map_path}: I3 violation: XZ heap span {heap_span} B '
                f'[{dram_low:#x}, {heap_end:#x}) < minimum {min_heap_span} B'
            )
        heap_info = f'heap={heap_span / 1024:.1f}KB'

    # I4: Headroom check for iram_loader_seg, iram_seg, and dram_seg.
    loader_used = loader_text_end - loader_org
    loader_free = loader_len - loader_used
    iram_used = text_end - iram_org
    iram_free = iram_len - iram_used
    dram_used = dram_end - dram_org
    dram_free = dram_len - dram_used

    for name, used, total, free in (
        ('iram_loader_seg', loader_used, loader_len, loader_free),
        ('iram_seg', iram_used, iram_len, iram_free),
        ('dram_seg', dram_used, dram_len, dram_free),
    ):
        if free < min_headroom:
            raise AssertionError(
                f'{map_path}: I4 violation: {name} headroom {free} B < {min_headroom} B '
                f'(used {used} / {total} B)'
            )

    print(
        f'{map_path}: OK ({target or "unknown"}) '
        f'loader={loader_used}/{loader_len}B (L={bsp_l_end - bsp_l_start}B, free={loader_free}B) '
        f'iram={iram_used}/{iram_len}B (O={o_plus_in_iram + o_xz_in_iram}B, free={iram_free}B) '
        f'dram={dram_used}/{dram_len}B (free={dram_free}B) {heap_info}'.strip()
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        'example_dir',
        type=Path,
        help='Example directory that contains build*/bootloader/bootloader.map',
    )
    parser.add_argument(
        '--idf-version',
        default=None,
        help='Accepted for CLI compatibility; unified layout applies to all IDF versions.',
    )
    parser.add_argument(
        '--expected-injection',
        action='store_true',
        help='Accepted for CLI compatibility; unified L-group injection is always required.',
    )
    parser.add_argument(
        '--min-headroom',
        type=int,
        default=512,
        help='Minimum free bytes required in iram_loader_seg, iram_seg, and dram_seg (default: 512).',
    )
    parser.add_argument(
        '--min-heap-span',
        type=int,
        default=128 * 1024,
        help='Minimum XZ heap span in bytes (default: 131072).',
    )
    args = parser.parse_args()
    example_dir = args.example_dir.resolve()
    if not example_dir.is_dir():
        print(f'example directory not found: {example_dir}', file=sys.stderr)
        return 2

    maps = sorted(example_dir.glob('**/bootloader/bootloader.map'))
    if not maps:
        print(
            f'no bootloader/bootloader.map found under {example_dir}',
            file=sys.stderr,
        )
        return 1

    failures = 0
    for map_path in maps:
        try:
            check_map(
                map_path,
                idf_version=args.idf_version,
                expected_injection=args.expected_injection,
                min_headroom=args.min_headroom,
                min_heap_span=args.min_heap_span,
            )
        except AssertionError as exc:
            print(str(exc), file=sys.stderr)
            failures += 1

    if failures:
        print(f'{failures} bootloader map check(s) failed', file=sys.stderr)
        return 1
    print(f'checked {len(maps)} bootloader map(s)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
