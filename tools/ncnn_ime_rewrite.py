#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Rewrite supported Convolution layers to IME custom layers.

1x1 s1 p0  -> ConvolutionIME
3x3 s1/s2 p0/p1 -> ConvolutionIME3x3
All other lines unchanged. The .bin is unchanged.
"""
import sys

def parse_params(parts, bc, tc):
    start = 4 + bc + tc
    d = {}
    for tok in parts[start:]:
        if '=' in tok:
            k, v = tok.split('=', 1)
            d[k] = v
    return d

def geti(d, k, default):
    try:
        return int(d.get(str(k), default))
    except (TypeError, ValueError):
        return default

def rewrite(line):
    parts = line.split()
    if len(parts) < 4 or parts[0] != 'Convolution':
        return line, None
    try:
        bc = int(parts[2])
        tc = int(parts[3])
    except (ValueError, IndexError):
        return line, 'bad layout'
    d = parse_params(parts, bc, tc)
    kw = geti(d, 1, 0)
    kh = geti(d, 11, kw)
    sw = geti(d, 3, 1)
    sh = geti(d, 13, sw)
    pl = geti(d, 4, 0)
    pr = geti(d, 15, pl)
    pt = geti(d, 14, pl)
    pb = geti(d, 16, pt)
    no = geti(d, 0, 0)
    ws = geti(d, 6, 0)
    if no <= 0 or no % 4 or ws <= 0:
        return line, 'bad num_output/weight_data_size'

    if kw == 1 and kh == 1:
        if sw != 1 or sh != 1 or pl or pr or pt or pb:
            return line, 'not 1x1/s1/p0'
        ni = ws // no
        if ni % 8:
            return line, 'num_input not multiple of 8'
        parts[0] = 'ConvolutionIME'
        return ' '.join(parts), None

    if kw == 3 and kh == 3:
        if sw < 1 or sw > 2 or sh < 1 or sh > 2:
            return line, 'unsupported stride'
        if pl > 1 or pr > 1 or pt > 1 or pb > 1:
            return line, 'unsupported pad'
        if ws % (no * 9):
            return line, 'weight_data_size mismatch'
        parts[0] = 'ConvolutionIME3x3'
        return ' '.join(parts), None

    return line, 'not 1x1/3x3'

def main():
    if len(sys.argv) != 3:
        print('usage: ncnn_ime_rewrite.py in.param out.param')
        return 2
    out = []
    changed = 0
    skipped = 0
    for line in open(sys.argv[1], encoding='utf-8'):
        new, why = rewrite(line.rstrip('\n'))
        out.append(new + '\n')
        if new != line.rstrip('\n'):
            changed += 1
        elif why:
            skipped += 1
    open(sys.argv[2], 'w', encoding='utf-8').writelines(out)
    print('rewrote %d Convolution -> ConvolutionIME, skipped %d' % (changed, skipped))
    return 0

if __name__ == '__main__':
    sys.exit(main())
