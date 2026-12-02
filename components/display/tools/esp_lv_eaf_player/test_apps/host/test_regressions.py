# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
import io
import ctypes as C
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
from test_host_core import ROOT, Player, Config, classic_file, classic_frame, rle, huff, to565, frames
from encoder.eaf4 import encode, decode, _pack, INDEX
from tools.eaf_inspector.parser import parse_bytes, heatshrink_decode

class RegressionTests(unittest.TestCase):
    def test_device_fixture_generators_match_production_readers(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            assets = [root/name for name in ('legacy.eaf', 'lossless.eaf4', 'jpeg.eaf',
                                            'unaligned.eaf', 'direct.eaf')]
            subprocess.run([sys.executable, str(ROOT/'test_apps/generate_test_assets.py'),
                            *map(str, assets)], check=True)
            for asset in assets:
                with Player(asset.read_bytes()) as player:
                    for index in range(player.info.count):
                        self.assertEqual(player.seek(index), 0, asset.name)
            pack = root/'all_modes.bin'
            subprocess.run([sys.executable, str(ROOT/'test_apps/generate_all_modes.py'),
                            str(pack)], check=True, capture_output=True)
            magic, version, cases, size = struct.unpack_from('<4sIII', pack.read_bytes())
            self.assertEqual((magic, version, size), (b'TEST', 1, pack.stat().st_size))
            self.assertEqual(cases, 80)
            record = struct.Struct('<48sIIIIHHHBBBBBBBB2x')
            data = pack.read_bytes()
            for i in range(cases):
                (name, offset, length, reference, frame_bytes, count, width, height,
                 layout, output, error, software_from, reject_from, codec, mode, _) = record.unpack_from(data, 16+i*record.size)
                name = name.rstrip(b'\0').decode()
                blob = data[offset:offset+length]
                if reject_from == 0:
                    with self.assertRaises(ValueError, msg=name):
                        Player(blob, Config(False, -1, output))
                    continue
                with Player(blob, Config(False, -1, output)) as player:
                    for index in range(count):
                        status = player.seek(index)
                        if index >= reject_from:
                            self.assertNotEqual(status, 0, name)
                            continue
                        self.assertEqual(status, 0, name)
                        actual = player.pixels()
                        expected = data[reference+index*frame_bytes:reference+(index+1)*frame_bytes]
                        self.assertEqual(len(actual), len(expected), name)
                        if error == 0:
                            self.assertEqual(actual, expected, name)
                        elif layout == 0:
                            delta = np.frombuffer(actual, np.uint8).astype(int)-np.frombuffer(expected, np.uint8)
                            self.assertLessEqual(int(np.abs(delta).max()), error, name)
                        else:
                            a = np.frombuffer(actual[:width*height*2], '<u2').astype(int)
                            b = np.frombuffer(expected[:width*height*2], '<u2').astype(int)
                            for shift, mask, scale in [(11, 31, 8), (5, 63, 4), (0, 31, 8)]:
                                self.assertLessEqual(int(np.abs(((a >> shift) & mask)-((b >> shift) & mask)).max())*scale, error, name)
                        if layout == 2:
                            self.assertEqual(actual[width*height*2:], expected[width*height*2:], name)

    def test_heatshrink_backreferences_and_initial_window(self):
        # Independent wire vectors: literals, overlap, initial zeros and the
        # maximum 256-byte distance. Tokens are MSB first with zero padding.
        vectors = [
            ('101000001' + '0000000001111', b'A' * 17),
            ('0000000001111', bytes(16)),
            (''.join(f'1{i:08b}' for i in range(256)) + '0111111110010', bytes(range(256)) + bytes(range(3))),
        ]
        for bits, expected in vectors:
            bits += '0' * (-len(bits) % 8)
            payload = bytes(int(bits[i:i+8], 2) for i in range(0, len(bits), 8))
            self.assertEqual(heatshrink_decode(payload, len(expected)), (expected, []))
            # Use a one-row palette stream to compare every output byte.
            palette = b''.join(bytes([i, i, i, 255]) for i in range(256))
            for codec, data in [(4, payload), (5, expected)]:
                blob = classic_file([classic_frame([bytes([codec])+data], 8, palette,
                                                    width=len(expected), height=1, block_height=1)])
                self.assertFalse(any(i.severity == 'error' for i in parse_bytes(blob).all_issues()))
                with Player(blob) as player:
                    bgra = np.array([[v, v, v, 255] for v in expected], np.uint8)
                    self.assertEqual(player.pixels(), to565(bgra).tobytes())
                (ROOT/'build/host_fixtures'/f'heatshrink_vector_{codec}_{len(expected)}.bin').write_bytes(blob)

    def test_raw_and_heatshrink_malformed_payloads(self):
        # One pixel requires exactly three BGR bytes. Cover short/long RAW,
        # incomplete tokens, output overflow, trailing bytes and dirty padding.
        for codec, data in [(5, bytes(2)), (5, bytes(4)),
                            (4, b''), (4, b'\x80'), (4, b'\0\x78'),
                            (4, b'\0\x10\0'), (4, b'\0\x11')]:
            blob = classic_file([classic_frame([bytes([codec])+data], width=1, height=1, block_height=1)])
            with self.subTest(codec=codec, data=data):
                with self.assertRaises(ValueError):
                    Player(blob)
                self.assertTrue(any(i.severity == 'error' for i in parse_bytes(blob).all_issues()))
                (ROOT/'build/host_fixtures'/f'malformed_{codec}_{data.hex()}.bin').write_bytes(blob)

    def test_inspector_truecolor_and_empty_delta(self):
        raw=bytes([20,40,80])*16*8
        for mode in (0,1,3):
            payload=rle(raw) if mode==0 else huff(rle(raw)) if mode==1 else huff(raw)
            blob=classic_file([classic_frame([bytes([mode])+payload],width=16,height=8,block_height=8)])
            report=parse_bytes(blob)
            self.assertFalse(any(i.severity=='error' for i in report.all_issues()))
            self.assertEqual(report.frames[0].blocks_info[0].expected_size,len(raw))
        blank=classic_file([classic_frame([b''],width=16,height=8,block_height=8)])
        self.assertFalse(any(i.severity=='error' for i in parse_bytes(blank).all_issues()))

    def test_inspect_honors_declared_bounded_codec(self):
        frame=np.zeros((4,4,4),np.uint8);raw=frame.tobytes();payload=zlib.compress(raw)
        blob=_pack([(len(payload),len(raw),zlib.crc32(raw),0,zlib.crc32(payload))],[payload],4,4,67,codec_id=5)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'bounded.eaf4';p.write_bytes(blob)
            result=subprocess.run([sys.executable,str(ROOT/'tools/eaf_cli.py'),'inspect',str(p)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            self.assertIn('0x05 EAF Bounded',result.stdout)

    def test_truncated_inspect_reports_error_without_traceback(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'bad.eaf4';p.write_bytes(b'EAF4'+bytes(12))
            result=subprocess.run([sys.executable,str(ROOT/'tools/eaf_cli.py'),'inspect',str(p)],capture_output=True,text=True)
            self.assertEqual(result.returncode,1)
            self.assertIn('error:',result.stderr)
            self.assertNotIn('Traceback',result.stderr)

    def test_parallel_first_decode_in_fresh_process(self):
        result=subprocess.run([sys.executable,str(Path(__file__).resolve()),'--parallel-worker'],capture_output=True,text=True)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_obsolete_modes_rejected_before_io(self):
        from encoder.eaf565 import convert_to_eaf
        for mode in ('jpeg','strip-delta','invalid'):
            with self.assertRaisesRegex(ValueError,'Unknown mode'):
                convert_to_eaf(['/does/not/exist.png'],'/must/not/write.eaf',mode=mode)

def parallel_worker():
    source=frames();clips=[]
    for mode in (5,8):
        if mode==5:
            blob,_=encode(source,forced_mode=5,key_interval=3,clean_alpha=False);expected=[x.tobytes() for x in source]
        else:
            from encoder.eaf4 import encode_565
            blob,_=encode_565(source,with_alpha=True,key_interval=3)
            expected=[to565(x).tobytes()+x[...,3].tobytes() for x in source]
        clips.append((blob,expected))
    barrier=threading.Barrier(8)
    def run(i):
        blob,expected=clips[i%len(clips)];barrier.wait()
        for _ in range(4):
            with Player(blob) as p:
                for j,want in enumerate(expected):
                    assert p.seek(j)==0
                    assert p.pixels()==want
    with ThreadPoolExecutor(max_workers=8) as pool:list(pool.map(run,range(8)))

if __name__=='__main__':
    if '--parallel-worker' in sys.argv:parallel_worker()
    else:unittest.main(verbosity=2)
