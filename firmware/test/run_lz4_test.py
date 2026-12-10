#!/usr/bin/env python3
"""Check the firmware's streaming LZ4 decoder against the reference compressor, then fuzz it."""
import random
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import lz4.block

HERE = Path(__file__).parent


def run(binary, records):
    blob = b''.join(struct.pack('<II', expected, len(data)) + data for expected, data in records)
    result = subprocess.run([binary], input=blob, capture_output=True, check=True).stdout
    out, at = [], 0
    for _ in records:
        ok, length = struct.unpack_from('<BI', result, at)
        out.append((bool(ok), result[at + 5:at + 5 + length]))
        at += 5 + length
    return out


def main():
    rng = random.Random(7)
    with tempfile.TemporaryDirectory() as tmp:
        binary = str(Path(tmp) / 'lz4test')
        subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(HERE / 'lz4_stream_test.cpp'), '-o', binary], check=True)
        samples = [bytes(2400), bytes(range(256)) * 9 + b'\x01' * 96, b'ab' * 1200, b'x', bytes(5), b'abcdefgh' * 3]
        for _ in range(300):
            run_len = rng.choice([1, 3, 20, 400])
            samples.append(b''.join(bytes([rng.randrange(4)]) * rng.randrange(1, run_len + 1) for _ in range(rng.randrange(1, 300)))[:2400])
        samples.append(bytes(rng.randrange(256) for _ in range(2400)))
        records = [(len(s), lz4.block.compress(s, store_size=False)) for s in samples]
        for sample, (ok, data) in zip(samples, run(binary, records)):
            assert ok and data == sample, f'round trip failed for {len(sample)} bytes'
        # Truncated blocks and the wrong expected size must be rejected, never crash.
        bad = [(len(s), c[:-1]) for s, (_, c) in zip(samples, records) if len(c) > 2]
        bad += [(len(s) + 1, c) for s, (_, c) in zip(samples, records)] + [(max(0, len(s) - 1), c) for s, (_, c) in zip(samples, records)]
        assert not any(ok for ok, _ in run(binary, bad)), 'accepted a malformed block'
        fuzz = [(rng.randrange(1, 2401), bytes(rng.randrange(256) for _ in range(rng.randrange(0, 80)))) for _ in range(4000)]
        mutated = []
        for _ in range(3000):
            sample = rng.choice(samples)
            block = bytearray(lz4.block.compress(sample, store_size=False))
            for _ in range(rng.randrange(1, 4)):
                block[rng.randrange(len(block))] = rng.randrange(256)
            mutated.append((len(sample), bytes(block)))
        accepted = sum(ok for ok, _ in run(binary, fuzz + mutated))
        print(f'ok: {len(samples)} round trips, {len(bad)} rejections, {len(fuzz) + len(mutated)} fuzz blocks ({accepted} happened to be valid)')


if __name__ == '__main__':
    sys.exit(main())
