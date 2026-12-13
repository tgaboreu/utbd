#!/usr/bin/env python3
# ticks.py - where do the second ticks of a recorded call fall?
#
#   ticks.py REC.wav FROM-TO [FROM-TO ...]
#
# REC.wav and REC.wav.times come from 'sipsim.py call'.  For every tick
# whose arrival lies FROM..TO seconds into the recording, the error is
# the arrival time minus the nearest whole UTC second (the ticks start
# on the second).  Prints the median and the largest error per window.
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later

import math
import statistics
import struct
import sys
import wave

with wave.open(sys.argv[1]) as w:
    n = w.getnframes()
    x = [v / 32768 for v in struct.unpack("<%dh" % n, w.readframes(n))]
packets = [tuple(map(float, line.split())) for line in open(sys.argv[1] + ".times") if line.strip()]


def when(index):
    """UTC arrival time of a sample: its packet's arrival + offset."""
    lo, hi = 0, len(packets) - 1
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if packets[mid][1] <= index:
            lo = mid
        else:
            hi = mid - 1
    arrival, first = packets[lo]
    return arrival + (index - first) / 8000


# A tick: sound after at least 8 ms of silence that reaches 0.3 within
# 4 samples.  It is a sine starting at phase 0 with amplitude 0.7, so the
# first sample gives the time since the tick started.
ticks, quiet = [], 0
for i, v in enumerate(x):
    if abs(v) < 0.005:
        quiet += 1
        continue
    if quiet >= 64 and max(abs(u) for u in x[i:i + 4]) > 0.3:
        delta = math.asin(min(abs(v) / 0.7, 1)) / (2 * math.pi * 1000)
        ticks.append((i, delta))
    quiet = 0

start = packets[0][0]
for window in sys.argv[2:]:
    a, b = map(float, window.split("-"))
    err = []
    for i, delta in ticks:
        t = when(i) - delta
        if a <= t - start <= b:
            err.append((t - round(t)) * 1000)
    if not err:
        print("%s s: no ticks" % window)
        continue
    print("%s s: %d ticks, median %+.2f ms, largest %+.2f ms"
          % (window, len(err), statistics.median(err), max(err, key=abs)))
