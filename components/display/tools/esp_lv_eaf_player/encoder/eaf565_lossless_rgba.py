# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Classic EAF Lossless RGB565+A8 encoding helpers.

Encode pre-quantized RGB565 color and A8 planes with 4x4 tile changes and
joint temporal deltas. Host tests and device fixture generation use this module.
For file conversion and batch packaging, use tools/eaf_cli.py.
"""
import struct
import sys
import zlib

import numpy as np

from .names import CODEC_LOSSLESS

FLAGS_KEYFRAME = 0
FLAGS_JOINT_INTER = 3
SYM_ESCAPE = 255


class Deflater:
    def __init__(self, fast: bool, iterations: int):
        self.fast = fast
        self.iterations = iterations
        if not fast:
            try:
                import zopfli.zlib  # noqa: F401
            except ImportError:
                sys.exit('zopfli is not installed: pip install zopfli (or use Deflater with fast=True)')

    def __call__(self, raw: bytes) -> bytes:
        """Raw deflate stream without zlib header/trailer."""
        if self.fast:
            co = zlib.compressobj(level=9, wbits=-15)
            return co.compress(raw) + co.flush()
        import zopfli.zlib
        return zopfli.zlib.compress(raw, numiterations=self.iterations)[2:-4]


def to_tiles(plane: np.ndarray) -> np.ndarray:
    """(rows, width) -> (n_tiles, 16): 4x4 tiles in raster order, pixels row-major inside a tile."""
    h, w = plane.shape
    return plane.reshape(h // 4, 4, w // 4, 4).transpose(0, 2, 1, 3).reshape(-1, 16)


def joint_symbols(cur_c, cur_a, prev_c, prev_a):
    x = cur_c.astype(np.int16)
    y = prev_c.astype(np.int16)
    dr = ((x >> 11) & 31) - ((y >> 11) & 31)
    dg = ((x >> 5) & 63) - ((y >> 5) & 63)
    db = (x & 31) - (y & 31)
    da = cur_a.astype(np.int16) - prev_a.astype(np.int16)
    small = (np.abs(dr) <= 1) & (np.abs(dg) <= 1) & (np.abs(db) <= 1) & (np.abs(da) <= 1)
    sym = np.where(small, (dr + 1) * 27 + (dg + 1) * 9 + (db + 1) * 3 + (da + 1), SYM_ESCAPE).astype(np.uint8)
    esc_c = cur_c[~small]
    esc_a = cur_a[~small]
    esc = ((esc_c & 0xFF).astype(np.uint8).tobytes() + (esc_c >> 8).astype(np.uint8).tobytes() +
           esc_a.astype(np.uint8).tobytes())
    return sym.tobytes(), esc, int(esc_c.size)


def encode_block(cb, ab, pcb, pab, keyframe: bool, deflate: Deflater) -> bytes:
    if keyframe:
        chg = (np.max(cb, axis=1) != 0) | (np.max(ab, axis=1) != 0)
    else:
        chg = ~(np.all(cb == pcb, axis=1) & np.all(ab == pab, axis=1))
    n_changed = int(np.sum(chg))
    if n_changed == 0:
        return b''
    mask = np.packbits(chg.astype(np.uint8), bitorder='little').tobytes()
    if keyframe:
        dc, da = cb[chg], ab[chg]
        raw = (mask + (dc & 0xFF).astype(np.uint8).tobytes() + (dc >> 8).astype(np.uint8).tobytes() +
               da.astype(np.uint8).tobytes())
        return bytes([CODEC_LOSSLESS]) + struct.pack('<BIH', FLAGS_KEYFRAME, len(raw), n_changed) + deflate(raw)
    sym, esc, n_esc = joint_symbols(cb[chg], ab[chg], pcb[chg], pab[chg])
    sym_raw = mask + sym
    sym_comp = deflate(sym_raw)
    esc_comp = deflate(esc) if n_esc else b''
    return (bytes([CODEC_LOSSLESS]) +
            struct.pack('<BIHII', FLAGS_JOINT_INTER, len(sym_raw), n_changed, n_esc, len(sym_comp)) +
            sym_comp + esc_comp)


def frame_bytes(width: int, height: int, block_height: int, blocks: list) -> bytes:
    """Frame header `_S`, version, 24-bit depth, geometry, block length table, blocks."""
    return (b'_S\x0000V1.0' + bytes([24]) +
            struct.pack('<HHHH', width, height, len(blocks), block_height) +
            b''.join(struct.pack('<I', len(b)) for b in blocks) + b''.join(blocks))


def eaf_file_bytes(frames: list) -> bytes:
    """File header (magic, frame count, byte-sum checksum, length) + frame table + frames."""
    table = bytearray()
    payload = bytearray()
    for fb in frames:
        framed = b'\x5A\x5A' + fb
        table += struct.pack('<II', len(framed), len(payload))
        payload += framed
    body = bytes(table + payload)
    return b'\x89EAF' + struct.pack('<III', len(frames), sum(body) & 0xFFFFFFFF, len(body)) + body


def encode_scene(colors, alphas, block_height: int, deflate: Deflater) -> bytes:
    h, w = alphas[0].shape
    prev_c = np.zeros((h, w), dtype=np.uint16)
    prev_a = np.zeros((h, w), dtype=np.uint8)
    frames = []
    for idx, (cur_c, cur_a) in enumerate(zip(colors, alphas)):
        blocks = []
        for y0 in range(0, h, block_height):
            rows = slice(y0, y0 + block_height)
            blocks.append(encode_block(to_tiles(cur_c[rows]), to_tiles(cur_a[rows]),
                                       to_tiles(prev_c[rows]), to_tiles(prev_a[rows]), idx == 0, deflate))
        frames.append(frame_bytes(w, h, block_height, blocks))
        prev_c, prev_a = cur_c, cur_a
        print(f'\r  frame {idx + 1}/{len(colors)}', end='', flush=True)
    print()
    return eaf_file_bytes(frames)
