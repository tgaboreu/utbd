#!/usr/bin/env python3
# test_render.py - check the utbd signal by rendering and decoding it
#
#   python3 tests/test_render.py ./utbd
#
# Renders known minutes with --render and checks ticks, protected zones,
# markers, tones, the 100 Hz time code (including the DST bits on an EU
# changeover day), UT1 doubled ticks and the voice file checks.  Python
# standard library only.
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later

import datetime
import math
import os
import struct
import subprocess
import sys
import tempfile
import wave

RATE = 8000
SEC = RATE

failures = 0


def check(cond, what):
    global failures
    if cond:
        print("ok   " + what)
    else:
        failures += 1
        print("FAIL " + what)


def run_utbd(utbd, workdir, args, config=""):
    conf = os.path.join(workdir, "utbd.conf")
    with open(conf, "w") as f:
        f.write(config)
    return subprocess.run([utbd, "-c", conf] + args, capture_output=True, text=True,
                          check=True).stdout


def read_wav(path):
    with wave.open(path) as w:
        n = w.getnframes()
        return [v / 32768 for v in struct.unpack("<%dh" % n, w.readframes(n))], w.getframerate()


def render(utbd, workdir, start, seconds, config="", station="wwv", voice_dir=None):
    conf = os.path.join(workdir, "utbd.conf")
    with open(conf, "w") as f:
        f.write(config)
    out = os.path.join(workdir, "out.wav")
    cmd = [utbd, "-c", conf, "--render", out, "--start", start,
           "--duration", str(seconds), "--station", station,
           "--voice-dir", voice_dir or os.path.join(workdir, "no-voice")]
    log = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout
    with wave.open(out) as w:
        assert w.getframerate() == RATE and w.getnchannels() == 1
        n = w.getnframes()
        x = [v / 32768 for v in struct.unpack("<%dh" % n, w.readframes(n))]
    return x, log


def amp(x, start, n, freq):
    """Amplitude of one frequency in x[start:start+n] (Goertzel)."""
    k = 2 * math.cos(2 * math.pi * freq / RATE)
    s1 = s2 = 0.0
    for v in x[start:start + n]:
        s1, s2 = v + k * s1 - s2, s1
    power = s1 * s1 + s2 * s2 - k * s1 * s2
    return 2 * math.sqrt(max(power, 0)) / n


def rms(x, start, n):
    return math.sqrt(sum(v * v for v in x[start:start + n]) / n)


def peak(x, start, n):
    return max(abs(v) for v in x[start:start + n])


def ms(m):
    return int(m * RATE / 1000)


def decode_minute(x, base):
    """Pulse class per second: 'H' hole, '0', '1' or 'P'."""
    kinds = []
    for s in range(60):
        o = base + s * SEC
        # 20 ms windows from 40 to 960 ms; 2 cycles of 100 Hz each, so
        # the ticks and the 500/600 Hz tones (whole cycles) do not leak in
        high = sum(1 for t in range(40, 961, 10) if amp(x, o + ms(t), ms(20), 100) > 0.16)
        width = 40 + 10 * high
        kinds.append("H" if high == 0 else "0" if width < 350 else "1" if width < 650 else "P")
    return kinds


def bcd(bits, first, n):
    return sum(bits[first + i] << i for i in range(n))


def check_minute(x, base, minute_start, label, dst_bits, dut1=0):
    kinds = decode_minute(x, base)
    check(kinds[0] == "H", label + ": no pulse in second 0 (frame reference)")
    check(all(kinds[s] == "P" for s in (9, 19, 29, 39, 49, 59)),
          label + ": position markers at 9, 19 ... 59")
    bits = [1 if k == "1" else 0 for k in kinds]
    t = minute_start
    got = {
        "minute": bcd(bits, 10, 4) + 10 * bcd(bits, 15, 3),
        "hour": bcd(bits, 20, 4) + 10 * bcd(bits, 25, 2),
        "doy": bcd(bits, 30, 4) + 10 * bcd(bits, 35, 4) + 100 * bcd(bits, 40, 2),
        "year": bcd(bits, 4, 4) + 10 * bcd(bits, 51, 4),
        "dst": (bits[2], bits[55]),
        "dut1": (1 if bits[50] else -1) * bcd(bits, 56, 3),
    }
    want = {
        "minute": t.minute, "hour": t.hour, "doy": t.timetuple().tm_yday,
        "year": t.year % 100, "dst": dst_bits, "dut1": dut1,
    }
    check(got == want, label + ": time code %s" % got if got == want
          else label + ": time code %s, expected %s" % (got, want))


def check_ticks(x, base, label, tick_hz, doubled=()):
    bad_tick, bad_quiet = [], []
    for s in range(1, 60):
        o = base + s * SEC
        level = amp(x, o, ms(5), tick_hz)
        if (s in (29, 59)) != (level < 0.01):
            bad_tick.append(s)
        quiet_end = 130 if s in doubled else 30
        zone = peak(x, o + ms(5), ms(95 if s in doubled else 25))
        if s in doubled:
            zone = max(zone, peak(x, o + ms(105), ms(quiet_end - 105)))
        zone = max(zone, peak(x, o + ms(990), ms(10)))
        if zone > 0.001:
            bad_quiet.append(s)
    check(not bad_tick, label + ": %d Hz ticks, omitted at 29 and 59%s"
          % (tick_hz, "" if not bad_tick else " (wrong in seconds %s)" % bad_tick))
    check(not bad_quiet, label + ": protected zones silent%s"
          % ("" if not bad_quiet else " (not in seconds %s)" % bad_quiet))


def write_wav(path, seconds, freq=300, amp=12000, pad=0.0, freq2=None):
    n, p = int(seconds * 16000), int(pad * 16000)
    def v(i):
        if i < p or i >= p + n:
            return 0
        x = math.sin(2 * math.pi * freq * i / 16000)
        if freq2:
            x = (x + math.sin(2 * math.pi * freq2 * i / 16000)) / 2
        return int(amp * x)
    data = b"".join(struct.pack("<h", v(i)) for i in range(n + 2 * p))
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(data)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: test_render.py PATH_TO_UTBD")
    utbd = os.path.abspath(sys.argv[1])
    utc = datetime.timezone.utc

    with tempfile.TemporaryDirectory() as tmp:
        # --- WWV around 01:00 UTC on the EU DST changeover day 2026-03-29 ---
        x, _ = render(utbd, tmp, "2026-03-29 00:58", 180)
        check(len(x) == 180 * SEC, "render length 180 s")
        check(peak(x, 0, len(x)) < 0.95, "no clipping (peak %.2f)" % peak(x, 0, len(x)))
        starts = [datetime.datetime(2026, 3, 29, 0, 58, tzinfo=utc) + datetime.timedelta(minutes=i)
                  for i in range(3)]
        for i, t in enumerate(starts):
            label = "WWV %s" % t.strftime("%H:%M")
            # DST in effect at 00:00 UTC today: no; at 24:00 UTC today: yes
            check_minute(x, i * 60 * SEC, t, label, (0, 1))
            check_ticks(x, i * 60 * SEC, label, 1000)

        def tone(i, f):
            return amp(x, i * 60 * SEC + 10 * SEC + ms(100), ms(800), f)
        check(tone(0, 500) > 0.3, "WWV 00:58: 500 Hz tone in an even minute")
        check(tone(1, 500) < 0.01 and tone(1, 600) < 0.01, "WWV 00:59: silent minute")
        check(amp(x, 2 * 60 * SEC + ms(100), ms(600), 1500) > 0.6,
              "WWV 01:00: 1500 Hz hour marker")
        check(amp(x, 1 * 60 * SEC + ms(100), ms(600), 1000) > 0.6,
              "WWV 00:59: 1000 Hz minute marker")

        # --- UT1 correction +0.3 s: doubled ticks in seconds 1-3 ---
        x, _ = render(utbd, tmp, "2026-06-15 12:59", 60, config="dut1 = 3\n")
        t = datetime.datetime(2026, 6, 15, 12, 59, tzinfo=utc)
        check_minute(x, 0, t, "WWV DUT1 +0.3", (1, 1), dut1=3)
        check_ticks(x, 0, "WWV DUT1 +0.3", 1000, doubled=(1, 2, 3))
        second = [rms(x, s * SEC + ms(100), ms(5)) for s in range(1, 6)]
        check(all(v > 0.35 for v in second[:3]) and all(v < 0.35 for v in second[3:]),
              "WWV DUT1 +0.3: second tick 100 ms later in seconds 1-3 only")

        # --- WWVH ---
        x, _ = render(utbd, tmp, "2026-12-01 07:30", 60, station="wwvh")
        t = datetime.datetime(2026, 12, 1, 7, 30, tzinfo=utc)
        check_minute(x, 0, t, "WWVH 07:30", (0, 0))
        check_ticks(x, 0, "WWVH 07:30", 1200)

        # --- Voice files: a single word that is far too long is reported ---
        vdir = os.path.join(tmp, "voice")
        os.mkdir(vdir)
        words = ["at_the_tone", "hour", "hours", "minute", "minutes", "utc", "station_id"]
        words += [str(i) for i in range(20)] + ["20", "30", "40", "50"]
        for w in words:
            write_wav(os.path.join(vdir, w + ".wav"), 2.0 if w in ("12", "utc") else 0.4)
        _, log = render(utbd, tmp, "2026-12-01 07:30", 1, voice_dir=vdir)
        warned = [line for line in log.splitlines() if "WARN" in line]
        check(len(warned) == 1 and "12.wav" in warned[0],
              "voice: an overlong single word (12.wav) is reported, phrases are not")

        # --- Voice processing, seen through --export-voice ---
        # "hour": 100 Hz + 1000 Hz with 0.3 s of silence around it;
        # "hours": the same, 20 dB quieter
        write_wav(os.path.join(vdir, "hour.wav"), 0.4, 100, 12000, 0.3, 1000)
        write_wav(os.path.join(vdir, "hours.wav"), 0.4, 100, 1200, 0.3, 1000)
        # "minute": a quiet 1000 Hz tone with a loud click every 50 ms
        # (peaky, like plosives): the limiter must not turn it all down
        n = 16000 * 4 // 10
        data = [int(1500 * math.sin(2 * math.pi * 1000 * i / 16000)) +
                (30000 if i % 800 == 0 else 0) for i in range(n)]
        with wave.open(os.path.join(vdir, "minute.wav"), "wb") as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000)
            w.writeframes(struct.pack("<%dh" % n, *[max(-32768, min(32767, v)) for v in data]))
        edir = os.path.join(tmp, "export")
        os.mkdir(edir)
        run_utbd(utbd, tmp, ["--voice-dir", vdir, "--export-voice", edir])
        a, _ = read_wav(os.path.join(edir, "hour.wav"))
        b, _ = read_wav(os.path.join(edir, "hours.wav"))
        mid = len(a) // 2
        lo, hi = amp(a, mid - 400, 800, 100), amp(a, mid - 400, 800, 1000)
        check(lo < 0.25 * hi, "voice: high-pass, 100 Hz %.1f dB below 1000 Hz"
              % (20 * math.log10(lo / hi)))
        check(abs(len(a) / RATE - 0.49) < 0.03,
              "voice: silence trimmed with 30/60 ms margins (%.3f s)" % (len(a) / RATE))
        la, lb = rms(a, mid - 800, 1600), rms(b, mid - 800, 1600)
        check(abs(20 * math.log10(la / lb)) < 1,
              "voice: loudness levelled (%.1f dB apart, was 20 dB)" % (20 * math.log10(la / lb)))
        check(max(abs(v) for v in a[:40]) < 0.01 and max(abs(v) for v in a[-40:]) < 0.01,
              "voice: clip starts and ends silent")
        c, _ = read_wav(os.path.join(edir, "minute.wav"))
        lc = rms(c, len(c) // 2 - 800, 1600)
        check(abs(20 * math.log10(la / lc)) < 1.5 and max(abs(v) for v in c) <= 1.0,
              "voice: a peaky clip is limited, not turned down (%.1f dB from the others, peak %.2f)"
              % (20 * math.log10(la / lc), max(abs(v) for v in c)))

        # --- No clicks: the 440 Hz minute fades at the protected zones ---
        x, _ = render(utbd, tmp, "2026-06-15 13:02", 60)
        jump = max(abs(x[i] - x[i - 1]) for s in range(2, 44)
                   for i in list(range(s * SEC + ms(26), s * SEC + ms(40))) +
                   list(range(s * SEC + ms(980), s * SEC + ms(995))))
        check(amp(x, 10 * SEC + ms(100), ms(800), 440) > 0.3,
              "WWV 13:02: 440 Hz tone")
        check(jump < 0.16, "WWV 13:02: no clicks at the protected zones (largest step %.3f)" % jump)

        # --- time_code = no ---
        x, _ = render(utbd, tmp, "2026-06-15 13:03", 2, config="time_code = no\n")
        check(amp(x, SEC + ms(40), ms(140), 100) < 0.005, "time_code = no: no 100 Hz code")

    print("\n%s" % ("all tests passed" if not failures else "%d test(s) FAILED" % failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
