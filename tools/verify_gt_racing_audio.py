#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

"""Compare an isolated GT Racing audio capture with an original IPA asset.

Requires FFmpeg and NumPy.
"""

import argparse
import shutil
import subprocess
import tempfile
from pathlib import Path, PurePosixPath
from zipfile import ZipFile

import numpy as np


RATE = 6_000


def decode_audio(path, start=None, duration=None):
    command = ['ffmpeg', '-nostdin', '-v', 'error']
    if start is not None:
        command += ['-ss', str(start)]
    command += ['-i', str(path)]
    if duration is not None:
        command += ['-t', str(duration)]
    command += ['-map', '0:a:0', '-af', 'highpass=f=120,lowpass=f=2500',
                '-ac', '1', '-ar', str(RATE), '-f', 'f32le', 'pipe:1']
    audio = subprocess.check_output(command)
    return np.frombuffer(audio, dtype='<f4').astype(np.float64)


def match(clip, reference, start, window, step, minimum):
    length = round(window * RATE)
    if min(len(clip), len(reference)) < length:
        return 0
    transform_size = 1 << (len(reference) + length - 1).bit_length()
    reference_transform = np.fft.rfft(reference, transform_size)
    prefix = np.concatenate(([0.0], np.cumsum(reference)))
    squared = np.concatenate(([0.0], np.cumsum(reference ** 2)))
    energy = squared[length:] - squared[:-length]
    energy -= (prefix[length:] - prefix[:-length]) ** 2 / length
    norm = np.sqrt(np.maximum(energy, length * 1e-6))

    count = 0
    for position in range(0, len(clip) - length + 1, round(step * RATE)):
        excerpt = clip[position:position + length].copy()
        excerpt -= excerpt.mean()
        excerpt_norm = np.linalg.norm(excerpt)
        if excerpt_norm < np.sqrt(length) * 1e-3:
            continue
        excerpt_transform = np.fft.rfft(excerpt / excerpt_norm, transform_size)
        correlation = np.fft.irfft(
            reference_transform * np.conj(excerpt_transform), transform_size)
        scores = correlation[:len(norm)] / norm
        offset = np.argmax(scores)
        score = scores[offset]
        if score >= minimum:
            print(f'capture {start + position / RATE:.3f}s  '
                  f'asset {offset / RATE:.3f}s  correlation {score:.3f}')
            count += 1
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ipa', type=Path)
    parser.add_argument('capture', type=Path)
    parser.add_argument('asset', help='exact filename or zip member path')
    parser.add_argument('--start', type=float, default=0)
    parser.add_argument('--duration', type=float, default=30)
    parser.add_argument('--window', type=float, default=0.75)
    parser.add_argument('--step', type=float, default=2)
    parser.add_argument('--minimum', type=float, default=0.60)
    args = parser.parse_args()
    if (args.start < 0 or min(args.duration, args.window, args.step) < 0.01
            or not 0 < args.minimum <= 1):
        parser.error('enter a nonnegative start, positive durations and a '
                     'correlation between 0 and 1')

    with ZipFile(args.ipa) as package, tempfile.TemporaryDirectory() as directory:
        candidates = [name for name in package.namelist()
                      if name == args.asset or PurePosixPath(name).name == args.asset]
        if len(candidates) != 1:
            parser.error(f'expected one asset match for {args.asset!r}, '
                         f'found {len(candidates)}')
        member = candidates[0]
        reference_path = Path(directory) / PurePosixPath(member).name
        with package.open(member) as source, reference_path.open('wb') as target:
            shutil.copyfileobj(source, target)
        reference = decode_audio(reference_path)

    clip = decode_audio(args.capture, args.start, args.duration)
    print(member)
    if not match(clip, reference, args.start, args.window, args.step, args.minimum):
        raise SystemExit(f'No excerpt reached correlation {args.minimum:.2f}.')


if __name__ == '__main__':
    main()
