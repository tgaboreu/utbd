/*
 * utbd.c - UTC Time Broadcast Daemon
 *
 * A SIP user agent that answers incoming calls (registered with a SIP
 * PBX or provider, or directly from allowed addresses) and plays a time signal in the format of the NIST shortwave
 * stations WWV and WWVH (NIST Special Publication 250-67):
 *
 *   - 5 ms second ticks (1000 Hz WWV / 1200 Hz WWVH) in a 40 ms
 *     protected zone; the 29th and 59th ticks are omitted
 *   - 800 ms minute marker (1000 / 1200 Hz) and hour marker (1500 Hz)
 *   - 500 / 600 Hz tones on alternating minutes and a 440 Hz tone once
 *     an hour (not in hour 0), seconds 1-45, with the stations' silent
 *     minutes
 *   - the 100 Hz BCD time code (modified IRIG-H)
 *   - UT1 correction as doubled ticks
 *   - voice time announcement ("At the tone, ...") and station ID
 *
 * The signal is generated sample by sample from UTC, so every caller
 * hears the same broadcast.  Several calls can be served at once.
 *
 * Voice announcements are assembled from WAV files (see gen-voice.sh).
 *
 * Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <getopt.h>
#include <limits.h>
#include <sys/time.h>
#include <sys/select.h>
#include <spandsp.h>

#include "sip.h"
#include "sdnotify.h"

/* ------------------------------------------------------------------ */
/*  Version and defaults                                                */
/* ------------------------------------------------------------------ */
#define UTBD_VERSION            "2.2.1"
#define DEFAULT_CONFIG_FILE     "/etc/utbd/utbd.conf"
#define DEFAULT_VOICE_DIR       "/usr/local/share/utbd/voice"
#define DEFAULT_CALL_LOG        "/var/log/utbd/calls"
#define DEFAULT_SIP_PORT        5060
#define DEFAULT_RTP_MIN         10200
#define DEFAULT_RTP_MAX         10399
#define DEFAULT_MAX_CALLS       8
#define DEFAULT_MAX_CALL_SEC    180

#define MAX_CALLS_LIMIT         SIP_MAX_CALLS

/* ------------------------------------------------------------------ */
/*  Audio                                                               */
/* ------------------------------------------------------------------ */
#define SAMPLE_RATE             8000
#define FRAME_SAMPLES           160
#define FRAME_MS                20

/*
 * Levels as a fraction of full scale.  SP 250-67: ticks and markers
 * 100 %, voice 75 %, tones and time code 50 % modulation; time code
 * high:low amplitude ratio 3.3:1.  Scaled so the worst-case sum stays
 * below full scale.
 */
#define LEVEL_TICK              0.70
#define LEVEL_VOICE             0.52
#define LEVEL_TONE              0.35
#define LEVEL_CODE_HIGH         0.25
#define LEVEL_CODE_LOW          (LEVEL_CODE_HIGH / 3.3)

#define VOICE_MAX_SAMPLES       (SAMPLE_RATE * 45)

/* Speech RMS of every voice clip after loudness normalisation */
#define VOICE_RMS               0.18

/* Everything outside the protected zones fades in and out this fast */
#define RAMP_MS                 2.0

/* ------------------------------------------------------------------ */
/*  Configuration                                                       */
/* ------------------------------------------------------------------ */
typedef enum { STATION_WWV, STATION_WWVH } station_t;
typedef enum { DST_EU, DST_US, DST_NONE } dst_rules_t;

typedef struct {
    char        registrar[256];
    char        username[64];
    char        password[64];
    char        allow[256];
    char        local_ip[64];
    char        public_ip[64];
    int         sip_port;
    int         rtp_min, rtp_max;
    station_t   station;
    char        voice_dir[PATH_MAX];
    int         dut1;           /* UT1 - UTC in 0.1 s, -7..+7 */
    dst_rules_t dst;
    int         advance_ms;
    int         max_calls;
    int         max_call_sec;
    int         time_code;      /* 1 = send the 100 Hz time code */
    char        call_log[PATH_MAX]; /* caller IDs, or "" for none */
    char        config_file[PATH_MAX];
    int         config_file_required;
} utbd_config_t;

static utbd_config_t g_cfg;

/* ------------------------------------------------------------------ */
/*  Logging — stdout, captured by the journal under systemd             */
/* ------------------------------------------------------------------ */
#define LOG(fmt, ...) \
do { \
    time_t _t = time(NULL); \
    struct tm _tm; \
    gmtime_r(&_t, &_tm); \
    fprintf(stdout, "[%04d-%02d-%02d %02d:%02d:%02dZ] " fmt "\n", \
            _tm.tm_year+1900, _tm.tm_mon+1, _tm.tm_mday, \
            _tm.tm_hour, _tm.tm_min, _tm.tm_sec, ##__VA_ARGS__); \
    fflush(stdout); \
} while(0)

/* ------------------------------------------------------------------ */
/*  Voice clips                                                         */
/* ------------------------------------------------------------------ */
typedef struct {
    float *s;           /* 8 kHz samples, peak-normalised to 1.0 */
    int    n;
} clip_t;

enum {
    W_AT_THE_TONE, W_HOUR, W_HOURS, W_MINUTE, W_MINUTES, W_UTC, W_STATION_ID,
    W_N0,                       /* W_N0 + 0..19 */
    W_N20 = W_N0 + 20, W_N30, W_N40, W_N50,
    W_COUNT
};

static const char *word_file[W_COUNT] = {
    [W_AT_THE_TONE] = "at_the_tone", [W_HOUR] = "hour", [W_HOURS] = "hours",
    [W_MINUTE] = "minute", [W_MINUTES] = "minutes", [W_UTC] = "utc",
    [W_STATION_ID] = "station_id",
    [W_N0 +  0] = "0",  [W_N0 +  1] = "1",  [W_N0 +  2] = "2",
    [W_N0 +  3] = "3",  [W_N0 +  4] = "4",  [W_N0 +  5] = "5",
    [W_N0 +  6] = "6",  [W_N0 +  7] = "7",  [W_N0 +  8] = "8",
    [W_N0 +  9] = "9",  [W_N0 + 10] = "10", [W_N0 + 11] = "11",
    [W_N0 + 12] = "12", [W_N0 + 13] = "13", [W_N0 + 14] = "14",
    [W_N0 + 15] = "15", [W_N0 + 16] = "16", [W_N0 + 17] = "17",
    [W_N0 + 18] = "18", [W_N0 + 19] = "19",
    [W_N20] = "20", [W_N30] = "30", [W_N40] = "40", [W_N50] = "50",
};

static clip_t g_words[W_COUNT];

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

/*
 * Prepare a voice clip for the telephone band:
 *
 *   - high-pass at 250 Hz: the band starts at 300 Hz, and the energy
 *     below it (most of a voice's energy) only costs headroom;
 *   - trim the silence around the speech (TTS engines pad their output),
 *     keeping 30 ms before and 60 ms after it so that soft sounds such
 *     as a final "s" stay, with 5 ms fades at both ends;
 *   - normalise the loudness: every clip gets the same speech RMS,
 *     so words recorded separately sound equally loud when they are put
 *     together; a look-ahead limiter keeps the peaks (plosives) within
 *     full scale instead of turning the whole word down.
 */
#define WIN             (SAMPLE_RATE / 100)         /* 10 ms windows */

/*
 * Look-ahead limiter: the gain each sample may have (its peak at 0.98),
 * the minimum of that over +-2 ms, averaged over +-1 ms so that the gain
 * falls smoothly before a peak, then a 30 ms release.  lim[] gets the
 * gain (<= 1) to apply on top of 'gain' to x[0..n).
 */
static void limiter(const float *x, long n, double gain, float *lim, float *tmp)
{
    long   L   = SAMPLE_RATE * 2 / 1000;
    double rel = 1 - exp(-1.0 / (0.030 * SAMPLE_RATE));

    for (long i = 0; i < n; i++) {
        double y = fabs(x[i] * gain);
        tmp[i] = y > 0.98 ? (float)(0.98 / y) : 1.0f;
    }
    for (long i = 0; i < n; i++) {
        float m = 1;
        for (long j = i - L; j <= i + L; j++)
            if (j >= 0 && j < n && tmp[j] < m) m = tmp[j];
        lim[i] = m;
    }
    double g = 1;
    for (long i = 0; i < n; i++) {
        double avg = 0;
        long   cnt = 0;
        for (long j = i - L / 2; j <= i + L / 2; j++)
            if (j >= 0 && j < n) { avg += lim[j]; cnt++; }
        avg /= cnt;
        g = avg < g ? avg : g + (1 - g) * rel;
        if (g > lim[i]) g = lim[i];
        tmp[i] = (float)g;
    }
    memcpy(lim, tmp, sizeof(float) * n);
}

/* RMS of x[0..n) * gain * lim over the windows marked active */
static double active_rms(const float *x, const float *lim, long n, double gain,
                         const char *active)
{
    double sum = 0;
    long   cnt = 0;
    for (long i = 0; i + WIN <= n; i += WIN) {
        if (!active[i / WIN]) continue;
        for (long k = i; k < i + WIN; k++) {
            double y = x[k] * gain * (lim ? lim[k] : 1);
            sum += y * y;
        }
        cnt += WIN;
    }
    return cnt ? sqrt(sum / cnt) : 0;
}

static void voice_process(clip_t *c)
{
    float *x = c->s;
    long   n = c->n;

    double w  = tan(M_PI * 250.0 / SAMPLE_RATE);
    double k  = 1 / (1 + M_SQRT2 * w + w * w);
    double b0 = k, b1 = -2 * k, b2 = k;
    double a1 = 2 * (w * w - 1) * k, a2 = (1 - M_SQRT2 * w + w * w) * k;
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (long i = 0; i < n; i++) {
        double y = b0 * x[i] + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = x[i]; y2 = y1; y1 = y;
        x[i] = (float)y;
    }

    long nw = n / WIN;
    if (nw == 0) return;
    double *rms = malloc(sizeof(double) * nw), top = 0;
    if (!rms) return;
    for (long j = 0; j < nw; j++) {
        double sum = 0;
        for (long i = j * WIN; i < (j + 1) * WIN; i++) sum += (double)x[i] * x[i];
        rms[j] = sqrt(sum / WIN);
        if (rms[j] > top) top = rms[j];
    }
    long first = 0, last = nw - 1;
    while (first < last && rms[first] < top * 0.01) first++;     /* -40 dB */
    while (last > first && rms[last]  < top * 0.01) last--;

    long a = first * WIN - SAMPLE_RATE * 30 / 1000;
    long b = (last + 1) * WIN + SAMPLE_RATE * 60 / 1000;
    if (a < 0) a = 0;
    if (b > n) b = n;
    long len = b - a;

    /* speech: the windows within 30 dB of the loudest, counted from a */
    char  *active = calloc(len / WIN + 1, 1);
    float *lim    = malloc(sizeof(float) * len * 2);
    if (!active || !lim) {
        free(rms); free(active); free(lim);
        return;
    }
    for (long i = 0; i + WIN <= len; i += WIN) {
        double sum = 0;
        for (long q = a + i; q < a + i + WIN; q++) sum += (double)x[q] * x[q];
        active[i / WIN] = sqrt(sum / WIN) >= top * 0.0316;
    }
    free(rms);

    /* gain to the target speech RMS; the limiter takes some of it back
       on peaky words, so make it up (a few rounds converge) */
    double gain = 1;
    double r = active_rms(x + a, NULL, len, 1, active);
    if (r > 0) gain = VOICE_RMS / r;
    for (int round = 0; round < 4; round++) {
        limiter(x + a, len, gain, lim, lim + len);
        r = active_rms(x + a, lim, len, gain, active);
        if (r <= 0 || fabs(20 * log10(VOICE_RMS / r)) < 0.2) break;
        gain *= VOICE_RMS / r;
        if (gain > 100) break;
    }
    free(active);

    long fade = SAMPLE_RATE * 5 / 1000;
    for (long i = 0; i < len; i++) {
        double g = gain * lim[i], end = len - 1 - i;
        if (i < fade)   g *= 0.5 - 0.5 * cos(M_PI * i / fade);
        if (end < fade) g *= 0.5 - 0.5 * cos(M_PI * end / fade);
        double y = x[a + i] * g;
        x[i] = (float)(y > 1 ? 1 : y < -1 ? -1 : y);
    }
    free(lim);
    c->n = (int)len;
}

/*
 * Load a 16-bit PCM WAV file (any rate, first channel), resample it
 * to 8 kHz and prepare it (voice_process).
 */
static int load_wav(const char *path, clip_t *c)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 44 || size > 64L * 1024 * 1024) { fclose(f); return -1; }

    uint8_t *buf = malloc(size);
    if (!buf || fread(buf, 1, size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);

    int rate = 0, channels = 0, bits = 0;
    const uint8_t *data = NULL;
    long data_len = 0;

    if (memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WAVE", 4) == 0) {
        long pos = 12;
        while (pos + 8 <= size) {
            uint32_t len = rd32(buf + pos + 4);
            if (len > (uint32_t)(size - pos - 8)) len = size - pos - 8;
            if (memcmp(buf + pos, "fmt ", 4) == 0 && len >= 16) {
                if (rd16(buf + pos + 8) != 1) break;        /* PCM only */
                channels = rd16(buf + pos + 10);
                rate     = rd32(buf + pos + 12);
                bits     = rd16(buf + pos + 22);
            } else if (memcmp(buf + pos, "data", 4) == 0) {
                data     = buf + pos + 8;
                data_len = len;
            }
            pos += 8 + len + (len & 1);
        }
    }

    if (!data || bits != 16 || channels < 1 || rate < 4000 || rate > 192000) {
        free(buf);
        return -1;
    }

    long in_n = data_len / (2 * channels);
    float *in = malloc(sizeof(float) * (in_n + 1));
    if (!in) { free(buf); return -1; }
    for (long i = 0; i < in_n; i++)
        in[i] = (int16_t)rd16(data + i * 2 * channels) / 32768.0f;
    free(buf);

    /*
     * Band-limited resampling: Blackman-windowed sinc interpolation with
     * the cut-off below the lower of the two Nyquist frequencies.  TTS
     * output has a lot of energy above 4 kHz; a cruder low-pass lets it
     * alias into the telephone band and the voice sounds metallic.
     */
    double ratio = (double)SAMPLE_RATE / rate;
    double fc    = 0.45 * (ratio < 1 ? ratio : 1);  /* cycles per input sample */
    double half  = 16 / (2 * fc);                   /* 16 zero crossings each side */
    long out_n = (long)(in_n * ratio);
    c->s = malloc(sizeof(float) * (out_n + 1));
    if (!c->s) { free(in); return -1; }

    for (long i = 0; i < out_n; i++) {
        double x  = i / ratio;
        long   k0 = (long)ceil(x - half), k1 = (long)floor(x + half);
        double v  = 0;
        if (k0 < 0) k0 = 0;
        if (k1 > in_n - 1) k1 = in_n - 1;
        for (long k = k0; k <= k1; k++) {
            double d = x - k;
            double z = 2 * fc * d;
            double sinc = z == 0 ? 1 : sin(M_PI * z) / (M_PI * z);
            double u = d / half;
            double w = 0.42 + 0.5 * cos(M_PI * u) + 0.08 * cos(2 * M_PI * u);
            v += in[k] * 2 * fc * sinc * w;
        }
        c->s[i] = (float)v;
    }
    free(in);

    c->n = (int)out_n;
    voice_process(c);
    return 0;
}

/*
 * A single spoken word lasts well under a second.  Neural TTS sometimes
 * adds stray syllables or noise to a bare word; such a clip makes the
 * announcement garbled, so report it.
 */
#define WORD_MAX_SAMPLES        (SAMPLE_RATE * 1)

static int load_voice(void)
{
    int missing = 0;
    for (int i = 0; i < W_COUNT; i++) {
        char path[PATH_MAX + 32];
        snprintf(path, sizeof(path), "%s/%s.wav", g_cfg.voice_dir, word_file[i]);
        if (load_wav(path, &g_words[i]) < 0) {
            LOG("WARN: cannot load voice file %s", path);
            missing++;
            continue;
        }
        int single_word = i != W_AT_THE_TONE && i != W_UTC && i != W_STATION_ID;
        if (single_word && g_words[i].n > WORD_MAX_SAMPLES)
            LOG("WARN: voice file %s is %.2f s long for a single word - "
                "it probably contains extra sounds; listen to it and "
                "regenerate it", path, (double)g_words[i].n / SAMPLE_RATE);
    }
    return missing;
}

/* ------------------------------------------------------------------ */
/*  Broadcast schedule (SP 250-67, figures 2.5 and 2.23)                */
/* ------------------------------------------------------------------ */
static int is_id_minute(int m)
{
    /* WWV: minute after the top / half hour; WWVH: minute before it */
    return g_cfg.station == STATION_WWV ? (m == 0 || m == 30)
                                        : (m == 29 || m == 59);
}

static int tone_freq(int h, int m)
{
    if (g_cfg.station == STATION_WWV) {
        if (m == 0 || m == 30 || m == 29 || m == 59 || (m >= 43 && m <= 51))
            return 0;
        if (m == 2 && h != 0) return 440;
        return (m % 2 == 0) ? 500 : 600;
    }
    if (m == 0 || m == 30 || m == 29 || m == 59 ||
        (m >= 8 && m <= 10) || (m >= 14 && m <= 19))
        return 0;
    if (m == 1 && h != 0) return 440;
    return (m % 2 == 0) ? 600 : 500;
}

/* ------------------------------------------------------------------ */
/*  Daylight saving time                                                */
/* ------------------------------------------------------------------ */
static time_t nth_sunday_utc(int year, int mon, int nth, int hour)
{
    struct tm tm = { 0 };
    tm.tm_year = year - 1900;
    tm.tm_mon  = mon;
    tm.tm_mday = 1;
    time_t t = timegm(&tm);
    struct tm d;
    gmtime_r(&t, &d);
    int first_sunday = 1 + (7 - d.tm_wday) % 7;
    int mday;
    if (nth > 0) {
        mday = first_sunday + 7 * (nth - 1);
    } else {                                    /* last Sunday */
        int days_in_month = 31;
        tm.tm_mon  = mon + 1;
        tm.tm_mday = 0;
        time_t last = timegm(&tm);
        gmtime_r(&last, &d);
        days_in_month = d.tm_mday;
        mday = first_sunday + 7 * ((days_in_month - first_sunday) / 7);
    }
    tm.tm_mon  = mon;
    tm.tm_mday = mday;
    tm.tm_hour = hour;
    return timegm(&tm);
}

static int dst_in_effect(time_t t)
{
    struct tm u;
    gmtime_r(&t, &u);
    int y = u.tm_year + 1900;

    switch (g_cfg.dst) {
        case DST_EU:    /* last Sunday of March / October, 01:00 UTC */
            return t >= nth_sunday_utc(y, 2, -1, 1) &&
                   t <  nth_sunday_utc(y, 9, -1, 1);
        case DST_US:    /* 2nd Sunday of March / 1st of November, 02:00 Eastern */
            return t >= nth_sunday_utc(y, 2, 2, 7) &&
                   t <  nth_sunday_utc(y, 10, 1, 6);
        default:
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/*  Per-minute broadcast content                                        */
/* ------------------------------------------------------------------ */
static struct {
    time_t minute_start;
    int    width_ms[60];        /* 100 Hz pulse end per second, 0 = hole */
    int    tone;
    int    marker_hz;
    int    tick_hz;
    float  voice[VOICE_MAX_SAMPLES];
    int    voice_n;
    double voice_start;         /* seconds into the minute */
    int    id_n;                /* station ID length, from 1.0 s */
} gen;

static void set_bcd(int *bits, int first, int value, int nbits)
{
    for (int i = 0; i < nbits; i++)
        bits[first + i] = (value >> i) & 1;
}

static void build_time_code(time_t t, const struct tm *u)
{
    int bits[60] = { 0 };
    time_t day0 = t - (t % 86400);
    int doy = u->tm_yday + 1;
    int yr  = u->tm_year % 100;

    bits[2] = dst_in_effect(day0);              /* DST at 00:00 UTC today */
    bits[55] = dst_in_effect(day0 + 86400);     /* DST at 24:00 UTC today */
    /* bit 3: leap second warning — no source, left at 0 */
    set_bcd(bits,  4, yr % 10, 4);
    set_bcd(bits, 10, u->tm_min % 10, 4);
    set_bcd(bits, 15, u->tm_min / 10, 3);
    set_bcd(bits, 20, u->tm_hour % 10, 4);
    set_bcd(bits, 25, u->tm_hour / 10, 2);
    set_bcd(bits, 30, doy % 10, 4);
    set_bcd(bits, 35, (doy / 10) % 10, 4);
    set_bcd(bits, 40, doy / 100, 2);
    bits[50] = g_cfg.dut1 >= 0;
    set_bcd(bits, 51, yr / 10, 4);
    set_bcd(bits, 56, abs(g_cfg.dut1), 3);

    for (int s = 0; s < 60; s++)
        gen.width_ms[s] = (s % 10 == 9) ? 800 : bits[s] ? 500 : 200;
    gen.width_ms[0] = 0;                        /* frame reference "hole" */
}

static void voice_add(int w, double gap_after)
{
    const clip_t *c = &g_words[w];
    for (int i = 0; i < c->n && gen.voice_n < VOICE_MAX_SAMPLES; i++)
        gen.voice[gen.voice_n++] = c->s[i];
    for (int i = 0; i < gap_after * SAMPLE_RATE && gen.voice_n < VOICE_MAX_SAMPLES; i++)
        gen.voice[gen.voice_n++] = 0;
}

static void voice_number(int n, double gap_after)
{
    if (n < 20) {
        voice_add(W_N0 + n, gap_after);
    } else if (n % 10 == 0) {
        voice_add(W_N20 + n / 10 - 2, gap_after);
    } else {
        voice_add(W_N20 + n / 10 - 2, 0.03);
        voice_add(W_N0 + n % 10, gap_after);
    }
}

/* "At the tone, H hours, M minutes, Coordinated Universal Time." */
static void build_announcement(time_t next_minute)
{
    struct tm u;
    gmtime_r(&next_minute, &u);

    gen.voice_n = 0;
    for (int i = 0; i < W_COUNT; i++)
        if (i != W_STATION_ID && !g_words[i].n) return;

    voice_add(W_AT_THE_TONE, 0.20);
    voice_number(u.tm_hour, 0.06);
    voice_add(u.tm_hour == 1 ? W_HOUR : W_HOURS, 0.20);
    voice_number(u.tm_min, 0.06);
    voice_add(u.tm_min == 1 ? W_MINUTE : W_MINUTES, 0.20);
    voice_add(W_UTC, 0);
}

static void new_minute(time_t minute_start)
{
    struct tm u;
    gmtime_r(&minute_start, &u);

    gen.minute_start = minute_start;
    build_time_code(minute_start, &u);
    gen.tick_hz   = g_cfg.station == STATION_WWV ? 1000 : 1200;
    gen.marker_hz = u.tm_min == 0 ? 1500 : gen.tick_hz;
    gen.tone      = tone_freq(u.tm_hour, u.tm_min);
    gen.id_n      = is_id_minute(u.tm_min) ? g_words[W_STATION_ID].n : 0;
    if (gen.id_n > 43 * SAMPLE_RATE) gen.id_n = 43 * SAMPLE_RATE;

    /* WWV speaks about 7.5 s, WWVH about 15 s before the minute */
    gen.voice_start = g_cfg.station == STATION_WWV ? 52.5 : 45.0;
    build_announcement(minute_start + 60);
    int room = (int)((59.9 - gen.voice_start) * SAMPLE_RATE);
    if (gen.voice_n > room) gen.voice_n = room;
}

/* ------------------------------------------------------------------ */
/*  Signal at one instant (t_ns: UTC in nanoseconds)                    */
/* ------------------------------------------------------------------ */
static double synth(int64_t t_ns)
{
    time_t sec = (time_t)(t_ns / 1000000000LL);
    long   ns  = (long)(t_ns % 1000000000LL);
    time_t mstart = sec - sec % 60;
    if (mstart != gen.minute_start) new_minute(mstart);

    int    s  = (int)(sec % 60);
    double ms = ns / 1e6;
    double t  = s + ns / 1e9;           /* seconds into the minute */
    double v  = 0;

    /* UT1 correction: doubled ticks on seconds 1..8 (+) or 9..16 (-) */
    int doubled = (g_cfg.dut1 > 0 && s >= 1 && s <= g_cfg.dut1) ||
                  (g_cfg.dut1 < 0 && s >= 9 && s <= 8 - g_cfg.dut1);

    /*
     * Protected zone: 10 ms before to 25 ms after each 5 ms tick (after
     * the marker in second 0).  Code, tones and voice fade out and in at
     * its edges; a hard switch would click whenever a tone is not at a
     * zero crossing there (440 Hz is not).
     */
    double open = s == 0 ? 800 : doubled ? 130 : 30;
    double gate = 0;
    if (ms >= open && ms < 990) {
        gate = 1;
        if (ms < open + RAMP_MS) gate = 0.5 - 0.5 * cos(M_PI * (ms - open) / RAMP_MS);
        if (ms > 990 - RAMP_MS)  gate = 0.5 - 0.5 * cos(M_PI * (990 - ms) / RAMP_MS);
    }

    if (s == 0) {
        if (ms < 800) v += LEVEL_TICK * sin(2 * M_PI * gen.marker_hz * t);
    } else if (s != 29 && s != 59) {
        if (ms < 5)
            v += LEVEL_TICK * sin(2 * M_PI * gen.tick_hz * ms / 1000);
        if (doubled && ms >= 100 && ms < 105)
            v += LEVEL_TICK * sin(2 * M_PI * gen.tick_hz * (ms - 100) / 1000);
    }

    if (gate > 0) {
        double u = 0;
        if (g_cfg.time_code) {
            double code = ms < gen.width_ms[s] ? LEVEL_CODE_HIGH : LEVEL_CODE_LOW;
            u += code * sin(2 * M_PI * 100 * t);
        }

        if (gen.tone && t >= 1.0 && t < 45.0)
            u += LEVEL_TONE * sin(2 * M_PI * gen.tone * t);

        long i = (long)((t - 1.0) * SAMPLE_RATE);
        if (gen.id_n && i >= 0 && i < gen.id_n)
            u += LEVEL_VOICE * g_words[W_STATION_ID].s[i];

        i = (long)((t - gen.voice_start) * SAMPLE_RATE);
        if (i >= 0 && i < gen.voice_n)
            u += LEVEL_VOICE * gen.voice[i];
        v += gate * u;
    }
    return v;
}

static void synth_frame(int64_t t_ns, int16_t *pcm, int n)
{
    for (int i = 0; i < n; i++) {
        double v = synth(t_ns + (int64_t)i * (1000000000LL / SAMPLE_RATE)) * 32767.0;
        if (v >  32767) v =  32767;
        if (v < -32768) v = -32768;
        pcm[i] = (int16_t)lrint(v);
    }
}

/* ------------------------------------------------------------------ */
/*  --render: write the signal to a WAV file (no SIP needed)            */
/* ------------------------------------------------------------------ */
static void wr32(FILE *f, uint32_t v) { uint8_t b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite(b, 1, 4, f); }
static void wr16(FILE *f, uint16_t v) { uint8_t b[2] = { v, v >> 8 }; fwrite(b, 1, 2, f); }

static int write_clip(const char *path, const clip_t *c)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t n = (uint32_t)c->n;
    fwrite("RIFF", 1, 4, f); wr32(f, 36 + n * 2); fwrite("WAVEfmt ", 1, 8, f);
    wr32(f, 16); wr16(f, 1); wr16(f, 1); wr32(f, SAMPLE_RATE);
    wr32(f, SAMPLE_RATE * 2); wr16(f, 2); wr16(f, 16);
    fwrite("data", 1, 4, f); wr32(f, n * 2);
    for (uint32_t i = 0; i < n; i++)
        wr16(f, (uint16_t)(int16_t)lrintf(c->s[i] * 32767.0f));
    return fclose(f);
}

/* --export-voice: the clips as utbd plays them, e.g. for a web page */
static int export_voice(const char *dir)
{
    for (int i = 0; i < W_COUNT; i++) {
        char path[PATH_MAX + 32];
        if (!g_words[i].n) continue;
        snprintf(path, sizeof(path), "%s/%s.wav", dir, word_file[i]);
        if (write_clip(path, &g_words[i]) != 0) {
            fprintf(stderr, "ERROR: cannot write %s: %s\n", path, strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int render_wav(const char *path, int seconds, time_t start)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "ERROR: cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    uint32_t n = (uint32_t)seconds * SAMPLE_RATE;
    fwrite("RIFF", 1, 4, f); wr32(f, 36 + n * 2); fwrite("WAVEfmt ", 1, 8, f);
    wr32(f, 16); wr16(f, 1); wr16(f, 1); wr32(f, SAMPLE_RATE);
    wr32(f, SAMPLE_RATE * 2); wr16(f, 2); wr16(f, 16);
    fwrite("data", 1, 4, f); wr32(f, n * 2);

    int64_t t0 = (int64_t)start * 1000000000LL;
    int16_t pcm[FRAME_SAMPLES];
    for (uint32_t done = 0; done < n; done += FRAME_SAMPLES) {
        synth_frame(t0 + (int64_t)done * (1000000000LL / SAMPLE_RATE), pcm, FRAME_SAMPLES);
        for (int i = 0; i < FRAME_SAMPLES && done + i < n; i++)
            wr16(f, (uint16_t)pcm[i]);
    }
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Config file and command line                                        */
/* ------------------------------------------------------------------ */
/* A whole decimal number, or -1 */
static int parse_int(const char *val, int *out)
{
    char *end;
    errno = 0;
    long v = strtol(val, &end, 10);
    if (end == val || *end || errno || v < INT_MIN || v > INT_MAX) return -1;
    *out = (int)v;
    return 0;
}

static int parse_bool(const char *val, int *out)
{
    if (!strcmp(val, "yes") || !strcmp(val, "true") || !strcmp(val, "1")) *out = 1;
    else if (!strcmp(val, "no") || !strcmp(val, "false") || !strcmp(val, "0")) *out = 0;
    else return -1;
    return 0;
}

static int set_option(utbd_config_t *cfg, const char *key, const char *val)
{
    if      (!strcmp(key, "registrar")) snprintf(cfg->registrar, sizeof(cfg->registrar), "%s", val);
    else if (!strcmp(key, "username"))  snprintf(cfg->username, sizeof(cfg->username), "%s", val);
    else if (!strcmp(key, "password"))  snprintf(cfg->password, sizeof(cfg->password), "%s", val);
    else if (!strcmp(key, "allow"))     snprintf(cfg->allow, sizeof(cfg->allow), "%s", val);
    else if (!strcmp(key, "local_ip"))  snprintf(cfg->local_ip, sizeof(cfg->local_ip), "%s", val);
    else if (!strcmp(key, "public_ip")) snprintf(cfg->public_ip, sizeof(cfg->public_ip), "%s", val);
    else if (!strcmp(key, "sip_port"))  return parse_int(val, &cfg->sip_port);
    else if (!strcmp(key, "rtp_ports")) {
        char dash;
        if (sscanf(val, "%d-%d%c", &cfg->rtp_min, &cfg->rtp_max, &dash) != 2) return -1;
    } else if (!strcmp(key, "host") || !strcmp(key, "port") ||
               !strcmp(key, "peername") || !strcmp(key, "secret"))
        return -3;      /* IAX2 setting from 1.x */
    else if (!strcmp(key, "voice_dir")) snprintf(cfg->voice_dir, sizeof(cfg->voice_dir), "%s", val);
    else if (!strcmp(key, "dut1"))         return parse_int(val, &cfg->dut1);
    else if (!strcmp(key, "advance_ms"))   return parse_int(val, &cfg->advance_ms);
    else if (!strcmp(key, "max_calls"))    return parse_int(val, &cfg->max_calls);
    else if (!strcmp(key, "max_call_sec")) return parse_int(val, &cfg->max_call_sec);
    else if (!strcmp(key, "time_code"))    return parse_bool(val, &cfg->time_code);
    else if (!strcmp(key, "call_log"))
        snprintf(cfg->call_log, sizeof(cfg->call_log), "%s", strcmp(val, "none") ? val : "");
    else if (!strcmp(key, "station")) {
        if      (!strcmp(val, "wwv"))  cfg->station = STATION_WWV;
        else if (!strcmp(val, "wwvh")) cfg->station = STATION_WWVH;
        else return -1;
    } else if (!strcmp(key, "dst")) {
        if      (!strcmp(val, "eu"))   cfg->dst = DST_EU;
        else if (!strcmp(val, "us"))   cfg->dst = DST_US;
        else if (!strcmp(val, "none")) cfg->dst = DST_NONE;
        else return -1;
    } else {
        return -2;
    }
    return 0;
}

static int config_parse(utbd_config_t *cfg)
{
    FILE *f = fopen(cfg->config_file, "r");
    if (!f) {
        if (cfg->config_file_required) {
            fprintf(stderr, "ERROR: Cannot open config file %s: %s\n",
                    cfg->config_file, strerror(errno));
            return -1;
        }
        return 0;
    }

    char line[512];
    int  lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        if (!strchr(line, '\n') && !feof(f)) {
            fprintf(stderr, "ERROR: %s:%d: line longer than %d characters\n",
                    cfg->config_file, lineno, (int)sizeof(line) - 2);
            fclose(f);
            return -1;
        }
        line[strcspn(line, "\r\n")] = '\0';

        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\0') continue;

        char *eq = strchr(p, '=');
        if (!eq) {
            fprintf(stderr, "WARNING: %s:%d: malformed line\n", cfg->config_file, lineno);
            continue;
        }
        *eq = '\0';
        char *k = p, *v = eq + 1;
        char *e = eq - 1;
        while (e >= k && (*e == ' ' || *e == '\t')) *e-- = '\0';
        while (*v == ' ' || *v == '\t') v++;
        e = v + strlen(v) - 1;
        while (e >= v && (*e == ' ' || *e == '\t')) *e-- = '\0';

        int rc = set_option(cfg, k, v);
        if (rc == -1)
            fprintf(stderr, "WARNING: %s:%d: invalid value for %s: %s\n",
                    cfg->config_file, lineno, k, v);
        else if (rc == -2)
            fprintf(stderr, "WARNING: %s:%d: unknown key: %s\n",
                    cfg->config_file, lineno, k);
        else if (rc == -3) {
            fprintf(stderr, "ERROR: %s:%d: '%s' is an IAX2 setting; utbd 2.x "
                    "uses SIP (see README.md, 'Upgrading from 1.x')\n",
                    cfg->config_file, lineno, k);
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    return 0;
}

static void print_help(const char *prog)
{
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "UTC Time Broadcast Daemon — answers SIP calls and plays a\n"
        "WWV / WWVH format time signal.\n"
        "\n"
        "Options:\n"
        "  -c, --config=FILE        Configuration file (default: %s)\n"
        "  -R, --registrar=HOST     SIP PBX or provider to register with\n"
        "  -u, --username=USER      SIP user name\n"
        "  -w, --password=PASS      SIP password\n"
        "  -a, --allow=LIST         Addresses allowed to call: 'any' or\n"
        "                           IPs / CIDRs (default: the registrar)\n"
        "  -p, --sip-port=PORT      Local SIP port (default: %d)\n"
        "  -S, --station=STATION    wwv or wwvh (default: wwv)\n"
        "  -v, --voice-dir=DIR      Voice WAV files (default: %s)\n"
        "  -r, --render=FILE        Write the signal to a WAV file and exit\n"
        "  -d, --duration=SECS      Length of --render output (default: 120)\n"
        "  -t, --start=TIME         --render start, \"YYYY-MM-DD HH:MM\" UTC\n"
        "                           (default: the current minute)\n"
        "  -E, --export-voice=DIR   Write the voice clips as utbd plays them\n"
        "                           (band-limited, trimmed, levelled) and exit\n"
        "  -h, --help               This help\n"
        "  -V, --version            Version\n"
        "\n"
        "All configuration file keys: registrar, username, password, allow,\n"
        "local_ip, public_ip, sip_port, rtp_ports, station, voice_dir, dut1,\n"
        "dst (eu|us|none), advance_ms, max_calls, max_call_sec,\n"
        "time_code (yes|no), call_log (file, or none).\n"
        "\n",
        prog, DEFAULT_CONFIG_FILE, DEFAULT_SIP_PORT, DEFAULT_VOICE_DIR);
}

static char g_render_file[PATH_MAX];
static char g_export_dir[PATH_MAX];
static int  g_render_seconds = 120;
static time_t g_render_start;

static int cli_parse(int argc, char *argv[], utbd_config_t *cfg)
{
    static const struct option opts[] = {
        { "config",    required_argument, NULL, 'c' },
        { "registrar", required_argument, NULL, 'R' },
        { "username",  required_argument, NULL, 'u' },
        { "password",  required_argument, NULL, 'w' },
        { "allow",     required_argument, NULL, 'a' },
        { "sip-port",  required_argument, NULL, 'p' },
        { "station",   required_argument, NULL, 'S' },
        { "voice-dir", required_argument, NULL, 'v' },
        { "render",    required_argument, NULL, 'r' },
        { "duration",  required_argument, NULL, 'd' },
        { "start",     required_argument, NULL, 't' },
        { "export-voice", required_argument, NULL, 'E' },
        { "help",      no_argument,       NULL, 'h' },
        { "version",   no_argument,       NULL, 'V' },
        { NULL, 0, NULL, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "c:R:u:w:a:p:S:v:r:d:t:E:hV", opts, NULL)) != -1) {
        int rc = 0;
        switch (opt) {
            case 'c':
                snprintf(cfg->config_file, sizeof(cfg->config_file), "%s", optarg);
                cfg->config_file_required = 1;
                break;
            case 'R': rc = set_option(cfg, "registrar", optarg); break;
            case 'u': rc = set_option(cfg, "username",  optarg); break;
            case 'w': {
                static int warned;
                if (!warned++)
                    fprintf(stderr, "WARNING: a password on the command line is visible "
                            "to other users (ps); put it in the configuration file\n");
                rc = set_option(cfg, "password", optarg);
                break;
            }
            case 'E': snprintf(g_export_dir, sizeof(g_export_dir), "%s", optarg); break;
            case 'a': rc = set_option(cfg, "allow",     optarg); break;
            case 'p': rc = set_option(cfg, "sip_port",  optarg); break;
            case 'S': rc = set_option(cfg, "station",   optarg); break;
            case 'v': rc = set_option(cfg, "voice_dir", optarg); break;
            case 'r': snprintf(g_render_file, sizeof(g_render_file), "%s", optarg); break;
            case 'd': rc = parse_int(optarg, &g_render_seconds) < 0 || g_render_seconds < 1 ? -1 : 0; break;
            case 't': {
                struct tm tm = { 0 };
                if (sscanf(optarg, "%d-%d-%d %d:%d", &tm.tm_year, &tm.tm_mon,
                           &tm.tm_mday, &tm.tm_hour, &tm.tm_min) != 5) {
                    rc = -1;
                    break;
                }
                tm.tm_year -= 1900;
                tm.tm_mon  -= 1;
                g_render_start = timegm(&tm);
                break;
            }
            case 'h': print_help(argv[0]); exit(EXIT_SUCCESS);
            case 'V':
                printf("utbd %s\n"
                       "Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>\n"
                       "License GPLv3+: GNU GPL version 3 or later <https://gnu.org/licenses/gpl.html>\n"
                       "This is free software: you are free to change and redistribute it.\n"
                       "There is NO WARRANTY, to the extent permitted by law.\n"
                       "\n"
                       "Libraries:\n"
                       "  spandsp    (LGPL-2.1)          https://github.com/freeswitch/spandsp\n"
                       "  Sofia-SIP  (LGPL-2.1-or-later) https://github.com/freeswitch/sofia-sip\n",
                       UTBD_VERSION);
                exit(EXIT_SUCCESS);
            default:
                fprintf(stderr, "Try '%s --help'.\n", argv[0]);
                return -1;
        }
        if (rc < 0) {
            fprintf(stderr, "ERROR: invalid value: %s\n", optarg);
            return -1;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "ERROR: Unexpected argument: %s\n", argv[optind]);
        return -1;
    }
    return 0;
}

static int config_validate(const utbd_config_t *cfg, int need_sip)
{
    int ok = 1;
    if (need_sip) {
        if (!cfg->registrar[0] && !cfg->allow[0])
            { fprintf(stderr, "ERROR: set 'registrar' (register with a PBX) and/or "
                              "'allow' (accept calls from these addresses).\n"); ok = 0; }
        if (cfg->registrar[0] && !cfg->username[0])
            { fprintf(stderr, "ERROR: 'username' is required with a registrar.\n"); ok = 0; }
    }
    if (cfg->sip_port < 1 || cfg->sip_port > 65535)
        { fprintf(stderr, "ERROR: 'sip_port' must be 1..65535.\n");            ok = 0; }
    if (cfg->rtp_min < 1024 || cfg->rtp_max > 65535 || cfg->rtp_max <= cfg->rtp_min)
        { fprintf(stderr, "ERROR: 'rtp_ports' must be a range within 1024-65535.\n"); ok = 0; }
    if (cfg->dut1 < -7 || cfg->dut1 > 7)
        { fprintf(stderr, "ERROR: 'dut1' must be -7..7 (tenths of a second).\n"); ok = 0; }
    if (cfg->advance_ms < 0 || cfg->advance_ms > 1000)
        { fprintf(stderr, "ERROR: 'advance_ms' must be 0..1000.\n");           ok = 0; }
    if (cfg->max_calls < 1 || cfg->max_calls > MAX_CALLS_LIMIT)
        { fprintf(stderr, "ERROR: 'max_calls' must be 1..%d.\n", MAX_CALLS_LIMIT); ok = 0; }
    if (cfg->max_call_sec < 10)
        { fprintf(stderr, "ERROR: 'max_call_sec' must be >= 10.\n");           ok = 0; }
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/*  SIP                                                                 */
/* ------------------------------------------------------------------ */
typedef struct {
    sip_call_t *call;
    time_t      start;
    unsigned long id;
} call_t;

static struct {
    call_t              calls[MAX_CALLS_LIMIT];
    int                 ncalls;
    struct timespec     next_tx;        /* CLOCK_MONOTONIC */
    int64_t             next_tx_utc_ns; /* audio time of the next frame */
    unsigned long       calls_served;
} g;

static int64_t ts_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec;
}

/*
 * Keep the audio time on UTC while calls are active.  The frames are
 * paced by CLOCK_MONOTONIC; if CLOCK_REALTIME is stepped (NTP, a leap
 * second) the two part.  A difference of up to 50 ms is taken out in
 * the protected zone after a tick, where the signal is silent, so it is
 * inaudible: at the frame boundary that falls 5-30 ms into a second the
 * audio time jumps as far as it can while staying in that zone (each
 * jump moves the boundaries, so a few seconds take out any difference).
 * A larger difference is corrected at once.
 */
static void track_utc(void)
{
    struct timespec mono, rt;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    clock_gettime(CLOCK_REALTIME, &rt);

    /* the time this frame should carry, from its scheduled send time */
    int64_t late = ts_ns(&mono) - ts_ns(&g.next_tx);
    int64_t want = ts_ns(&rt) - late + (int64_t)g_cfg.advance_ms * 1000000LL;
    int64_t err  = g.next_tx_utc_ns - want;
    if (llabs(err) < 1000000LL) return;

    if (llabs(err) > 50000000LL) {
        LOG("Clock step of %+lld ms: audio realigned with UTC", (long long)(-err / 1000000));
        g.next_tx_utc_ns = want;
        return;
    }

    /* frame boundary within 5-30 ms of a second (not :00) before and after */
    int64_t pos = g.next_tx_utc_ns % 1000000000LL;
    time_t  sec = (time_t)(g.next_tx_utc_ns / 1000000000LL);
    if (sec % 60 == 0 || pos < 5000000LL || pos >= 30000000LL)
        return;
    int64_t to = pos - err;
    if (to < 5000000LL)   to = 5000000LL;
    if (to >= 30000000LL) to = 30000000LL - 1;
    g.next_tx_utc_ns -= pos - to;
}

static void update_status(void)
{
    char st[200];
    int reg = sip_registration_state();
    snprintf(st, sizeof(st), "%s; %d call%s active, %lu served",
             reg == 1 ? "registered" : reg == 0 ? "NOT registered (retrying)" :
             g_cfg.registrar[0] ? "registering" : "direct calls only",
             g.ncalls, g.ncalls == 1 ? "" : "s", g.calls_served);
    sdn_status(st);
}

static volatile sig_atomic_t g_running = 1;

static void sig_handler(int sig) { (void)sig; g_running = 0; }

static void ts_add_ms(struct timespec *ts, long ms)
{
    ts->tv_nsec += ms * 1000000L;
    while (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static long ms_until(const struct timespec *deadline)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (deadline->tv_sec  - now.tv_sec)  * 1000L
         + (deadline->tv_nsec - now.tv_nsec) / 1000000L;
}

static int find_call(sip_call_t *c)
{
    for (int i = 0; i < g.ncalls; i++)
        if (g.calls[i].call == c) return i;
    return -1;
}

/*
 * Caller IDs and caller addresses are personal data: they go only to
 * this file (kept 12 weeks by contrib/utbd.logrotate), never to stdout,
 * which ends up in the journal with its own retention.  The journal
 * names a call by its number (#id).  The file is opened per line, so
 * logrotate needs no signal.
 */
static void call_log(const char *fmt, ...)
{
    if (!g_cfg.call_log[0]) return;

    FILE *f = fopen(g_cfg.call_log, "a");
    if (!f) {
        const char *err = strerror(errno);
        static time_t warned;
        if (time(NULL) - warned >= 3600) {
            warned = time(NULL);
            LOG("WARNING: cannot write the call log %s: %s",
                g_cfg.call_log, err);
        }
        return;
    }

    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", &tm);

    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[%s] ", ts);
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    fclose(f);
}

static void remove_call(int i, const char *why)
{
    long secs = (long)(time(NULL) - g.calls[i].start);
    LOG("Call #%lu ended (%s) after %lds, %d active",
        g.calls[i].id, why, secs, g.ncalls - 1);
    call_log("#%lu ended (%s) after %lds", g.calls[i].id, why, secs);
    g.calls[i] = g.calls[--g.ncalls];
}

static void on_sip_log(const char *msg)
{
    LOG("%s", msg);
}

/* Caller ID arrives sanitised (printable ASCII, bounded) from sip.c */
static int on_sip_incoming(sip_call_t *c, const char *caller)
{
    if (g.ncalls >= g_cfg.max_calls) {
        LOG("Rejected a call: %d calls active", g.ncalls);
        return 486;                     /* logged by on_sip_rejected */
    }

    if (g.ncalls == 0) {
        /* Start the shared audio clock */
        struct timespec rt;
        clock_gettime(CLOCK_MONOTONIC, &g.next_tx);
        clock_gettime(CLOCK_REALTIME, &rt);
        int64_t now = (int64_t)rt.tv_sec * 1000000000LL + rt.tv_nsec;
        g.next_tx_utc_ns = now + (int64_t)g_cfg.advance_ms * 1000000LL;
    }

    g.calls_served++;
    g.calls[g.ncalls].call  = c;
    g.calls[g.ncalls].start = time(NULL);
    g.calls[g.ncalls].id    = g.calls_served;
    g.ncalls++;
    LOG("Call #%lu answered, %d active", g.calls_served, g.ncalls);
    call_log("#%lu answered: from=%s", g.calls_served, caller);
    return 0;
}

/* A refused call: who it was goes to the call log only */
static void on_sip_rejected(const char *caller, int status, const char *why)
{
    call_log("Rejected call from %s: %d %s", caller, status, why);
}

static void on_sip_ended(sip_call_t *c, const char *why)
{
    int i = find_call(c);
    if (i >= 0) remove_call(i, why);
}

/* One frame of the broadcast, sent to every caller */
static void send_frame(void)
{
    int16_t pcm[FRAME_SAMPLES];

    track_utc();
    synth_frame(g.next_tx_utc_ns, pcm, FRAME_SAMPLES);
    for (int i = 0; i < g.ncalls; i++)
        sip_send_audio(g.calls[i].call, pcm, FRAME_SAMPLES);

    g.next_tx_utc_ns += (int64_t)FRAME_MS * 1000000LL;
}

static int run_daemon(void)
{
    sip_config_t sc = {
        .port = g_cfg.sip_port, .registrar = g_cfg.registrar, .do_register = 1,
        .username = g_cfg.username, .password = g_cfg.password,
        .local_ip = g_cfg.local_ip, .public_ip = g_cfg.public_ip,
        .allow = g_cfg.allow,
        .rtp_port_min = g_cfg.rtp_min, .rtp_port_max = g_cfg.rtp_max,
        .user_agent = "utbd/" UTBD_VERSION,
    };
    sip_handlers_t sh = {
        .on_incoming = on_sip_incoming, .on_ended = on_sip_ended,
        .on_rejected = on_sip_rejected,
        .log = on_sip_log,          /* received audio is not used */
    };
    if (sip_init(&sc, &sh) < 0)
        return -1;
    sdn_send("READY=1");

    time_t last_status = 0, last_log = time(NULL);
    while (g_running) {
        sdn_watchdog();
        time_t now = time(NULL);
        if (now != last_status) {
            last_status = now;
            update_status();
        }
        if (now - last_log >= 3600) {
            int reg = sip_registration_state();
            last_log = now;
            LOG("Status: %s, %d calls active, %lu served since start",
                reg == 1 ? "registered" : reg == 0 ? "NOT registered" : "no registration",
                g.ncalls, g.calls_served);
        }

        /* Calls over the time limit */
        for (int i = g.ncalls - 1; i >= 0; i--) {
            if (time(NULL) - g.calls[i].start >= g_cfg.max_call_sec) {
                sip_hangup(g.calls[i].call);
                remove_call(i, "time limit");
            }
        }

        /* Fixed-rate TX shared by all calls */
        if (g.ncalls > 0) {
            for (int i = 0; i < 3 && ms_until(&g.next_tx) <= 0; i++) {
                send_frame();
                ts_add_ms(&g.next_tx, FRAME_MS);
            }
            if (ms_until(&g.next_tx) < -FRAME_MS) {
                /* Fell behind: realign audio time with the wall clock */
                long behind = -ms_until(&g.next_tx);
                clock_gettime(CLOCK_MONOTONIC, &g.next_tx);
                g.next_tx_utc_ns += (int64_t)behind * 1000000LL;
            }
        }

        int wait_ms = FRAME_MS;
        if (g.ncalls > 0) {
            long tx = ms_until(&g.next_tx);
            if (tx < wait_ms) wait_ms = tx < 0 ? 0 : (int)tx;
        }
        sip_poll(wait_ms);
    }

    sdn_send("STOPPING=1");
    sip_shutdown();             /* hangs up and unregisters */
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[])
{
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.config_file, sizeof(g_cfg.config_file), "%s", DEFAULT_CONFIG_FILE);
    snprintf(g_cfg.voice_dir, sizeof(g_cfg.voice_dir), "%s", DEFAULT_VOICE_DIR);
    g_cfg.sip_port     = DEFAULT_SIP_PORT;
    g_cfg.rtp_min      = DEFAULT_RTP_MIN;
    g_cfg.rtp_max      = DEFAULT_RTP_MAX;
    g_cfg.station      = STATION_WWV;
    g_cfg.dst          = DST_EU;
    g_cfg.max_calls    = DEFAULT_MAX_CALLS;
    g_cfg.max_call_sec = DEFAULT_MAX_CALL_SEC;
    g_cfg.time_code    = 1;
    snprintf(g_cfg.call_log, sizeof(g_cfg.call_log), "%s", DEFAULT_CALL_LOG);

    /* First CLI pass finds --config; the second overrides the file */
    if (cli_parse(argc, argv, &g_cfg) < 0) return EXIT_FAILURE;
    if (config_parse(&g_cfg) < 0)          return EXIT_FAILURE;
    optind = 0;
    if (cli_parse(argc, argv, &g_cfg) < 0) return EXIT_FAILURE;

    int need_sip = !g_render_file[0] && !g_export_dir[0];
    if (config_validate(&g_cfg, need_sip) < 0) return EXIT_FAILURE;

    LOG("utbd %s starting: station=%s dst=%s dut1=%+d advance=%dms voice=%s",
        UTBD_VERSION, g_cfg.station == STATION_WWV ? "WWV" : "WWVH",
        g_cfg.dst == DST_EU ? "eu" : g_cfg.dst == DST_US ? "us" : "none",
        g_cfg.dut1, g_cfg.advance_ms, g_cfg.voice_dir);

    int missing = load_voice();
    if (missing)
        LOG("WARN: %d voice file(s) missing - announcements disabled "
            "(run gen-voice.sh)", missing);

    if (g_export_dir[0]) {
        if (export_voice(g_export_dir) < 0) return EXIT_FAILURE;
        LOG("Voice clips written to %s", g_export_dir);
        return EXIT_SUCCESS;
    }

    if (g_render_file[0]) {
        time_t start = g_render_start ? g_render_start : time(NULL);
        start -= start % 60;            /* begin at a minute marker */
        if (render_wav(g_render_file, g_render_seconds, start) < 0)
            return EXIT_FAILURE;
        LOG("Rendered %ds to %s", g_render_seconds, g_render_file);
        return EXIT_SUCCESS;
    }

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP,  SIG_IGN);       /* the call log is opened per line */

    LOG("SIP port %d, RTP %d-%d, registrar %s as %s, allowed callers: %s",
        g_cfg.sip_port, g_cfg.rtp_min, g_cfg.rtp_max,
        g_cfg.registrar[0] ? g_cfg.registrar : "(none)",
        g_cfg.username[0] ? g_cfg.username : "-",
        g_cfg.allow[0] ? g_cfg.allow : "registrar only");
    LOG("Up to %d calls of %ds", g_cfg.max_calls, g_cfg.max_call_sec);
    if (g_cfg.call_log[0]) {
        FILE *f = fopen(g_cfg.call_log, "a");
        const char *err = f ? NULL : strerror(errno);
        if (f) fclose(f);
        LOG("Caller IDs are logged to %s%s%s", g_cfg.call_log,
            err ? " - WARNING: cannot open it: " : "", err ? err : "");
    } else {
        LOG("Caller IDs are not logged (call_log = none)");
    }

    int rc = run_daemon();
    LOG("utbd stopped");
    return rc < 0 ? EXIT_FAILURE : EXIT_SUCCESS;    /* systemd restarts it */
}
