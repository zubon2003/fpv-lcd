#include "video.h"
#include "fpv_config.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Line period in ticks * 256: NTSC 63.5556 us, PAL 64 us. */
#define T_NTSC_Q8 162702
#define T_PAL_Q8 163840
#define TOL 6                           /* a sync edge this close to the grid fits it */
#define MAX_PULSES 96                   /* 26 lines and a vertical sync at 10 MS/s */

typedef struct { int16_t at, len; } pulse_t;

static int line_q8(const vid_t *v) { return v->pal ? T_PAL_Q8 : T_NTSC_Q8; }
/* rows from the vertical sync's start to the first one shown */
static int first_row(const vid_t *v) { return v->pal ? 23 : 18; }
static int active_rows(const vid_t *v) { return v->pal ? 288 : 240; }

/* the stream's byte -> phase table, in internal RAM (the big one is in PSRAM) */
static uint16_t s_lut8[256];

/* The hot loops in IRAM: from flash they wait on the cache, which the UI
 * fills with the picture it draws from PSRAM. */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define VID_HOT IRAM_ATTR
#define VID_DRAM DRAM_ATTR
#else
#define VID_HOT
#define VID_DRAM
#endif

void vid_init(vid_t *v, uint16_t *lut, int16_t *bb, uint8_t *pic, volatile uint8_t *dirty) {
    memset(v, 0, sizeof(*v));
    v->lut = lut;
    v->bb = bb;
    v->pic = pic;
    v->dirty = dirty;
    v->rnd = 1;
    v->decim = VID_DECIM;
    v->span = 5;
    for (int q = 0; q < 64; q++)
        for (int i = 0; i < 64; i++) {
            /* the upper 6 of the 10 bits, two's complement; complex = I - jQ,
             * as everywhere in this firmware */
            double a = atan2(-((q ^ 32) - 31.5), (i ^ 32) - 31.5) / (2.0 * 3.14159265358979323846);
            lut[(q << 6) | i] = (uint16_t)(int32_t)lround(a * 65536.0);
        }
    /* the stream's bytes: I = bits 0..3 (bit 0 is always 0: steps of 2),
     * Q = bits 4..7, two's complement, the middles of their steps */
    for (int b = 0; b < 256; b++) {
        double i = (double)(((b & 15) ^ 8) - 8) + 1.0, q = (double)(((b >> 4) ^ 8) - 8) + 0.5;
        double a = atan2(-q, i) / (2.0 * 3.14159265358979323846);
        lut[4096 + b] = s_lut8[b] = (uint16_t)(int32_t)lround(a * 65536.0);
    }
    vid_reset(v);
}

void vid_set_decim(vid_t *v, int decim, unsigned n) {
    v->decim = decim == 1 || decim == 2 ? decim : 4;
    /* lines whose sync and whole picture part are surely inside: the capture
     * starts a quarter line (15.9 us) before a sync */
    int nbb = (int)(n / (unsigned)v->decim), s = (nbb - 159 - 635) * 10 / 6355;
    v->span = s < 1 ? 1 : s;
    vid_search(v);
}

static void start_pass(vid_t *v) {
    memset(v->got, 0, sizeof(v->got));
    v->left = VID_H;
    v->pass_on = false;
    if (v->half) {                              /* the odd rows come with the even ones */
        for (int r = 1; r < VID_H; r += 2) v->got[r] = 2;
        v->left = VID_H / 2;
    }
}

static void lose(vid_t *v) {
    v->state = VID_NO_SYNC;
    v->v_miss = v->h_miss = 0;
    v->aim_v = false;
}

void vid_search(vid_t *v) {
    lose(v);
    v->inverted = false;
    v->inv_miss = 0;
    v->depth = 0;
    v->pictures = 0;
    v->mean_sum = 0;
    v->mean_n = 0;
    start_pass(v);
}

int vid_offset_mhz(const vid_t *v) {
    if (!v->pictures || !v->mean_n) return 0;
    int m = (int)(v->mean_sum / v->mean_n) * (v->inverted ? -1 : 1);
    return (m + (m >= 0 ? VID_LSB_PER_MHZ / 2 : -VID_LSB_PER_MHZ / 2)) / VID_LSB_PER_MHZ;
}

void vid_reset(vid_t *v) {
    vid_search(v);
    memset(v->pic, 0, VID_W * VID_H);
    for (int y = 0; y < VID_H; y++) v->dirty[y] = 1;
    v->frame_done = 1;
}

/* ------------------------------------------------------------ demodulator */
static inline int32_t iq_i(uint32_t w) { return (int32_t)(w << 22) >> 22; }
static inline int32_t iq_q(uint32_t w) { return (int32_t)(w << 12) >> 22; }

/* Phase steps, summed over decim samples: frequency at 10 MS/s. */
static void demod(vid_t *v, const uint32_t *iq, int nbb) {
    uint32_t sum = 0, clip = 0, cnt = 0;
    const int dec = v->decim;
    for (int k = 0; k < nbb * dec; k += 16, cnt++) {
        int32_t a = abs(iq_i(iq[k])), b = abs(iq_q(iq[k]));
        sum += (uint32_t)(a + b);
        clip += a >= 510 || b >= 510;
    }
    v->level = (int)(sum / (2 * cnt));
    v->clip_permille = (int)(clip * 1000 / cnt);
    /* The upper 6 bits of I and Q are enough for the phase, as long as the
     * gain keeps the level up (the caller's job). */
    const uint16_t *lut = v->lut;
    int16_t *out = v->bb;
    uint32_t prev = 0;
    const int inv = v->inverted ? -1 : 1;
#define STEP(j) p = lut[((iq[j] >> 4) & 63) | ((iq[j] >> 8) & 0xFC0)]; s += (int16_t)(p - prev); prev = p
    if (dec == 4) {
        for (int k = 0; k < nbb; k++, iq += 4) {
            int32_t s = 0;
            uint32_t p;
            STEP(0); STEP(1); STEP(2); STEP(3);
            out[k] = (int16_t)((s >> 4) * inv);
        }
    } else if (dec == 2) {
        for (int k = 0; k < nbb; k++, iq += 2) {
            int32_t s = 0;
            uint32_t p;
            STEP(0); STEP(1);
            out[k] = (int16_t)((s >> 4) * inv);
        }
    } else {
        /* one step per 0.1 us: it wraps past +-5 MHz from the tuned frequency */
        for (int k = 0; k < nbb; k++, iq++) {
            int32_t s = 0;
            uint32_t p;
            STEP(0);
            out[k] = (int16_t)((s >> 4) * inv);
        }
    }
#undef STEP
    out[0] = out[1];                    /* no sample before the first one */
}

/* FM: the level only has to be somewhere sensible, so the band is wide (9 dB)
 * and nothing moves inside it. Far out of it, bigger steps. */
int vid_gain(const vid_t *v, int gain, int gain_max) {
    if (v->clip_permille > 500) gain -= 6;
    else if (v->clip_permille > 100 || v->level > FPV_VIDEO_LEVEL_HI) gain -= 2;
    else if (v->level < FPV_VIDEO_LEVEL_LO / 4) gain += 6;
    else if (v->level < FPV_VIDEO_LEVEL_LO) gain += 2;
    return gain < 0 ? 0 : gain > gain_max ? gain_max : gain;
}

/* ------------------------------------------------------------------- sync */
/* Lowest level held for 3.2 us: the sync tip. */
static VID_HOT int32_t find_tip(const int16_t *x, int n) {
    int32_t s = 0, best;
    for (int k = 0; k < 32; k++) s += x[k];
    best = s;
    for (int k = 32; k < n; k++) {
        s += x[k] - x[k - 32];
        if (s < best) best = s;
    }
    return best / 32;
}

/* Runs below thr of the 0.8 us mean. Runs cut by the capture's ends count
 * with at < 0 or an end past n, so their length is not trusted. */
static VID_HOT int find_pulses(const int16_t *x, int n, int32_t thr, pulse_t *p) {
    int np = 0, start = -1;
    int32_t s = 0, thr8 = thr * 8;
    for (int k = 0; k < 8; k++) s += x[k];
    bool low = s < thr8;
    if (low) start = -1000;
    for (int k = 8; k < n; k++) {
        s += x[k] - x[k - 8];
        if (!low && s < thr8) {
            low = true;
            start = k - 3;                                   /* the mean's centre */
        } else if (low && s > thr8 + 8 * 60) {               /* 0.15 MHz of hysteresis */
            low = false;
            if (k - 3 - start >= 15 && np < MAX_PULSES) {
                p[np].at = (int16_t)start;
                p[np++].len = (int16_t)(k - 3 - start);
            }
        }
    }
    return np;
}

static int32_t mean(const int16_t *x, int a, int b) {
    int32_t s = 0;
    for (int k = a; k < b; k++) s += x[k];
    return s / (b - a);
}

/* Fit the line grid to the horizontal syncs: how many fit, *phase = a sync's
 * leading edge. */
static int fit_grid(const pulse_t *p, int np, int t_q8, int *phase) {
    int best = 0;
    for (int a = 0; a < np; a++) {
        if (p[a].len < 33 || p[a].len > 62) continue;
        int cnt = 0;
        int32_t err = 0;
        for (int b = 0; b < np; b++) {
            if (p[b].len < 33 || p[b].len > 62) continue;
            int32_t d = (p[b].at - p[a].at) * 256;
            int32_t m = (d + (d >= 0 ? t_q8 / 2 : -t_q8 / 2)) / t_q8;
            int32_t e = d - m * t_q8;
            if (abs(e) <= TOL * 256) { cnt++; err += e; }
        }
        if (cnt > best) { best = cnt; *phase = p[a].at + err / cnt / 256; }
    }
    return best;
}

/* A real horizontal sync sits between two porches at the same level. Bright
 * parts of an inverted picture can fit the line grid too, but not that. */
static bool porches_match(const int16_t *x, int n, int phase, int t_q8) {
    int c = 0, good = 0;
    for (int32_t q = phase * 256 % t_q8; (q >> 8) + 90 < n; q += t_q8) {
        int at = q >> 8;
        if (at < 14) continue;
        int32_t back = mean(x, at + 54, at + 86), d = back - mean(x, at + 12, at + 38);
        c++;
        if (d > VID_LSB_PER_MHZ / 3 && abs(mean(x, at - 12, at - 3) - back) < d * 2 / 5) good++;
    }
    return good >= 2 && good * 3 >= c * 2;
}

/* Start of the vertical sync: 6 (PAL 5) broad pulses, half a line apart, with
 * ordinary half lines around them. Any broad pulse may be the anchor; the
 * pattern is then checked on means, so clicks do not break it. */
static bool find_vsync(const int16_t *x, int n, int32_t thr, const pulse_t *p, int np, bool pal, int *at) {
    const int half = pal ? 320 : 318, count = pal ? 5 : 6;
    for (int a = 0; a < np; a++) {
        if (p[a].at < 0 || p[a].len < 150 || p[a].len > 284) continue;
        for (int j = 0; j < count; j++) {
            const int s = p[a].at - j * half;
            int low = 0, edges = 0, prev = -1;
            bool ok = true;
            for (int i = -2; i < count + 2 && ok; i++) {
                int b = s + i * half;
                if (b < 0 || b + 260 > n) { prev = -1; continue; }
                bool want = i >= 0 && i < count, is = mean(x, b + 30, b + 260) < thr;
                ok = is == want;
                if (want && b >= 38) ok = ok && mean(x, b - 38, b - 6) > thr;   /* the gap before it */
                low += want;
                edges += prev >= 0 && prev != want;
                prev = want;
            }
            if (ok && low >= 2 && edges) { *at = s; return true; }
        }
    }
    return false;
}

/* --------------------------------------------------------------- schedule */
/* Whole fields from the reference to t. */
static int64_t fields_to(const vid_t *v, int64_t t) {
    int64_t d = (t - v->v_time) * 256;
    int64_t f = d / v->field_q8;
    return d < 0 && f * v->field_q8 != d ? f - 1 : f;
}

/* Line number in its field: the two fields of a frame are half a line apart. */
static int row_at(const vid_t *v, int64_t t) {
    int64_t in = (t - v->v_time) * 256 - fields_to(v, t) * v->field_q8;
    return (int)((in + line_q8(v) / 4) / line_q8(v));
}

/* 240 lines: the odd field. The even one is half a line lower and 1/60 s
 * later: mixed into the same rows it leaves combs behind anything that moves,
 * so it only fills rows the odd fields have not given in VID_FILL_T.
 * 120 lines: rows in pairs, from any of the four lines (two in each field). */
#define VID_FILL_T 2500000                      /* 250 ms */
static int field_even(const vid_t *v, int64_t t) { return (int)((v->par ^ fields_to(v, t)) & 1); }
static bool filling(const vid_t *v, int64_t t) { return v->pass_on && t - v->pass_t0 > VID_FILL_T; }
static int field_skipped(const vid_t *v, int64_t t) {
    return v->half || filling(v, t) ? 0 : field_even(v, t);
}

/* Which field is odd: its vertical sync starts with a line, the even one's
 * half a line into one. From a block's line syncs (phase, in its samples)
 * against the field start the reference predicts; three blocks in a row
 * must disagree before it changes, and the pass starts over. */
static void check_parity(vid_t *v, int64_t t, int phase) {
    const int t_q8 = line_q8(v);
    const int64_t f = fields_to(v, t + phase);
    int64_t d = (v->v_time * 256 + f * v->field_q8 - (t + phase) * 256) % t_q8;
    if (d < 0) d += t_q8;
    const bool odd = d < t_q8 / 4 || d > t_q8 * 3 / 4;   /* the field starts with a line */
    const int par = (int)(f & 1) ^ (odd ? 0 : 1);
    if (par == v->par) { v->par_vote = 0; return; }
    if (++v->par_vote < 3) return;
    v->par = par;
    v->par_vote = 0;
    v->par_flips++;
    if (!v->half) start_pass(v);                /* (120: either field will do) */
}

/* Field line -> row of the picture, or -1. */
static int pic_row(const vid_t *v, int line) {
    int r = line - first_row(v);
    if (r < 0 || r >= active_rows(v)) return -1;
    if (!v->pal) return r;
    return r % 6 == 5 ? -1 : r / 6 * 5 + r % 6;
}

int64_t vid_next(vid_t *v, int64_t now, int lead) {
    int64_t t0 = now + lead;
    v->aim_v = false;
    if (v->state != VID_LOCKED) {
        /* search: any time will do, but not in step with the fields */
        v->rnd = v->rnd * 1103515245u + 12345u;
        return t0 + ((v->rnd >> 16) & 2047);
    }
    if (now >= v->v_check) {
        int64_t f = fields_to(v, t0 + 1100) + 1;
        v->aim_v = true;
        v->aim_t = v->v_time + ((f * v->field_q8) >> 8) - 1100;  /* the sync well inside */
        return v->aim_t;
    }
    /* The first moment within a field from which enough missing lines follow. */
    const int t_q8 = line_q8(v), lines = (int)(v->field_q8 / t_q8);
    const int64_t f0 = fields_to(v, t0);
    int64_t base = v->v_time * 256 + f0 * v->field_q8;
    int l0 = (int)((t0 * 256 - base) / t_q8) + 1, best = -1, best_n = 0;
    const bool any_field = v->half || filling(v, t0);
    if (!any_field && ((v->par ^ f0) & 1)) { base += v->field_q8; l0 = 0; }   /* the odd field is the next one */
    const int span = v->span;
    int want = v->left < span ? v->left : span;
    if (v->greedy) want = 1;                    /* from the first row missing */
    for (int k = 0; k < lines; k++) {
        int c = 0;
        for (int j = 0; j < span; j++) {
            int l = l0 + k + j;
            if (l >= lines) l -= lines;
            int r = pic_row(v, l);
            if (v->half && r >= 0) r &= ~1;
            if (r >= 0 && !v->got[r]) c++;
            if (v->greedy) break;               /* only the band's first row counts */
        }
        if (c > best_n) { best_n = c; best = k; if (c >= want) break; }
    }
    if (best < 0) best = 0;
    int l = l0 + best;
    if (l >= lines) { l -= lines; base += (any_field ? 1 : 2) * v->field_q8; }   /* (240: the even one between) */
    /* a quarter line early: the first sync is inside in both fields */
    return (base + (int64_t)l * t_q8 - t_q8 / 4) >> 8;
}

/* ---------------------------------------------------------------- picture */
static VID_HOT void draw_line(vid_t *v, int at, int row) {
    /* 52 us from 9.4 us (PAL 10.5) after the sync's edge */
    int a = at + (v->pal ? 105 : 94);
    const int16_t *x = v->bb + a;
    uint32_t *o = (uint32_t *)(v->pic + row * VID_W);   /* (4-byte aligned: VID_W % 4 == 0) */
    /* white is 2.5 sync depths above blanking (100 : 40 IRE); three samples
     * are summed: a zero at 3.3 MHz, against the colour subcarrier */
    int32_t g = (255 << 14) / (v->depth * 5 / 2 * 3), b3 = v->blank * 3;
    uint32_t pos = 0;
    const uint32_t step = (520u << 16) / VID_W;
    /* four pixels a store: the picture is in PSRAM */
    for (int k = 0; k < VID_W / 4; k++) {
        uint32_t w4 = 0;
        for (int j = 0; j < 4; j++, pos += step) {
            const int16_t *s = x + (pos >> 16);
            int32_t y = (s[-1] + s[0] + s[1] - b3);
            if (y > 24000) y = 24000;
            if (y < 0) y = 0;
            y = (y * g) >> 14;
            w4 |= (uint32_t)(y > 255 ? 255 : y) << (8 * j);
        }
        o[k] = w4;
        if (v->half) o[k + VID_W / 4] = w4;     /* the pair's second row */
    }
    v->dirty[row] = 1;
    if (v->half) v->dirty[row + 1] = 1;
}

static void on_vsync(vid_t *v, int64_t at) {
    if (v->state != VID_LOCKED) {
        v->v_time = at;
        v->field_q8 = v->pal ? 200000LL * 256 : 42709333LL;    /* 312.5 / 262.5 lines */
        v->v_step = 1;
        v->v_miss = 0;
        v->state = VID_LOCKED;
        v->par = 0;
        start_pass(v);
    } else {
        /* the reference moves to this sync; the period from the time between */
        int64_t f = fields_to(v, at + v->field_q8 / 512);
        if (f > 0) v->field_q8 = (at - v->v_time) * 256 / f;
        v->par ^= (int)(f & 1);                     /* the same field shown */
        v->v_time = at;
        v->v_miss = 0;
        if (v->v_step < 32) v->v_step *= 2;
    }
    v->v_check = at + ((v->v_step * v->field_q8) >> 8) - 3000;
}

static void process(vid_t *v, int64_t t, int nbb);

void vid_feed(vid_t *v, int64_t t, const uint32_t *iq, unsigned n) {
    const int nmax = v->decim == 4 ? VID_BB : VID_BB_MAX;
    const int nbb = (int)(n / (unsigned)v->decim) > nmax ? nmax : (int)(n / (unsigned)v->decim);
    demod(v, iq, nbb);
    process(v, t, nbb);
}

/* The stream's demodulator: four bytes per 0.1 us, as demod() at 40 MS/s. */
/* Outputs k0 .. k1 - 1 of a block starting at byte off (4 bytes each);
 * k1 == nbb finishes the level and clip of the whole block. */
static VID_HOT void demod8(vid_t *v, const uint8_t *ring, unsigned size, unsigned off, int k0, int k1, int nbb) {
    static VID_DRAM const uint8_t mag[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 7, 6, 5, 4, 3, 2, 1};   /* |x| of a nibble, roughly */
    static uint32_t sum, clip, cnt, adj;
    if (k0 == 0) sum = clip = cnt = adj = 0;
    const uint16_t *lut = s_lut8;
    int16_t *out = v->bb;
    const int inv = v->inverted ? -1 : 1;
    unsigned at = (off + 4u * (unsigned)k0) % size;
    uint32_t prev = lut[ring[(at + size - 1) % size]];
    for (int k = k0; k < k1; k++) {
        const uint8_t *s = ring + at;
        const uint32_t wd = *(const uint32_t *)s;   /* (off and size are multiples of 4) */
        /* The phase steps add up to the last minus the first: every other
         * sample is enough to unwrap them (to 10 MHz either way) */
        uint32_t p1 = lut[(wd >> 8) & 255], p3 = lut[wd >> 24];
        int32_t d = (int16_t)(p1 - prev) + (int16_t)(p3 - p1);
        prev = p3;
        out[k] = (int16_t)((d >> 4) * inv);
        if ((k & 3) == 0) {
            adj += (uint32_t)abs((int16_t)(p1 - lut[wd & 255]));
            uint8_t b = s[0];
            unsigned a = mag[b & 15], q = mag[b >> 4];
            sum += a + q;
            clip += a >= 7 || q >= 7;
            cnt++;
        }
        at += 4;
        if (at >= size) at -= size;
    }
    if (k0 == 0) out[0] = out[1];
    if (k1 < nbb) return;
    /* in the ten-bit units of demod(): a nibble step is 64 */
    v->level = cnt ? (int)(sum * 64 / (2 * cnt)) : 0;
    v->clip_permille = cnt ? (int)(clip * 1000 / cnt) : 0;
    v->adj = cnt ? (int)(adj / cnt) : 0;
}

int vid_demod8(vid_t *v, const uint8_t *ring, unsigned size, unsigned off, unsigned n) {
    const int nbb = (int)(n / 4) > VID_BB_MAX ? VID_BB_MAX : (int)(n / 4);
    demod8(v, ring, size, off, 0, nbb, nbb);
    return nbb;
}

void vid_demod8_part(vid_t *v, const uint8_t *ring, unsigned size, unsigned off, int k0, int k1, int nbb) {
    demod8(v, ring, size, off, k0, k1, nbb);
}

void vid_process(vid_t *v, int64_t t, int nbb) { process(v, t, nbb); }

void vid_feed8(vid_t *v, int64_t t, const uint8_t *ring, unsigned size, unsigned off, unsigned n) {
    process(v, t, vid_demod8(v, ring, size, off, n));
}

#ifdef ESP_PLATFORM
#include "esp_timer.h"
#define PROF(i) do { int64_t n_ = esp_timer_get_time(); v->prof_us[i] += (uint32_t)(n_ - pt_); pt_ = n_; } while (0)
#define PROF0() int64_t pt_ = esp_timer_get_time()
#else
#define PROF(i) ((void)0)
#define PROF0() ((void)0)
#endif
static void process(vid_t *v, int64_t t, int nbb) {
    pulse_t p[MAX_PULSES];
    const int16_t *x = v->bb;
    PROF0();

    /* Locked, between looks at the vertical sync: the first lines are
     * enough for the horizontal phase (the line period is known; 4 lines on
     * it is off by less than a pixel), and the search is the costly part. */
    const int nsrch = v->state == VID_LOCKED && !v->aim_v && v->depth && nbb > 2700 ? 2700 : nbb;
    int32_t tip = find_tip(x, nsrch);
    int32_t thr = tip + (v->depth ? v->depth / 2 : VID_LSB_PER_MHZ * 6 / 10);
    int np = find_pulses(x, nsrch, thr, p);
    PROF(0);
    int phase = 0, phase_p = 0;
    int fit = fit_grid(p, np, T_NTSC_Q8, &phase), fit_p = fit_grid(p, np, T_PAL_Q8, &phase_p);
    if (fit < 3 && nsrch < nbb) {               /* (the vertical blanking, say): all of it */
        tip = find_tip(x, nbb);
        thr = tip + v->depth / 2;
        np = find_pulses(x, nbb, thr, p);
        fit = fit_grid(p, np, T_NTSC_Q8, &phase);
        fit_p = fit_grid(p, np, T_PAL_Q8, &phase_p);
    }
    bool pal = v->state == VID_LOCKED ? v->pal : fit_p != fit ? fit_p > fit : v->pal;
    if (pal) { fit = fit_p; phase = phase_p; }
    PROF(1);
    if (fit >= 3 && !porches_match(x, nbb, phase, pal ? T_PAL_Q8 : T_NTSC_Q8)) fit = 0;
    PROF(2);
    int vs = 0;
    bool has_v = find_vsync(x, nbb, thr, p, np, pal, &vs);
    PROF(3);

    if (fit < 3 && !has_v) {
        /* No sync. When searching, try the other polarity now and then (some
         * transmitters, or a receiver on the image side, invert the video). */
        if (++v->h_miss > 40) lose(v);
        if (v->state == VID_LINES && v->h_miss > 8) v->state = VID_NO_SYNC;
        if (v->state == VID_NO_SYNC && ++v->inv_miss >= 60) {
            v->inv_miss = 0;
            v->inverted = !v->inverted;
            v->depth = 0;
        }
    } else {
        v->h_miss = v->inv_miss = 0;
        if (v->state == VID_NO_SYNC) v->state = VID_LINES;
        if (v->state != VID_LOCKED) v->pal = pal;
    }

    if (fit >= 3) {
        /* levels: sync tip and back porch (the colour burst averages out) */
        int32_t st = 0, bl = 0, c = 0;
        const int t_q8 = line_q8(v);
        int first = phase * 256 % t_q8;
        for (int32_t q = first; (q >> 8) + 90 < nbb; q += t_q8) {
            int at = q >> 8;
            if (at < 0) continue;
            st += mean(x, at + 12, at + 38);
            bl += mean(x, at + 54, at + 86);
            c++;
        }
        if (c && !has_v) {
            v->tip = st / c;
            v->blank = bl / c;
            int32_t d = v->blank - v->tip;
            if (d > VID_LSB_PER_MHZ / 3 && d < VID_LSB_PER_MHZ * 5)
                v->depth = v->depth ? v->depth + (d - v->depth) / 8 : d;
        }
    }

    PROF(4);
    if (v->state != VID_LOCKED) {
        if (has_v && v->depth) on_vsync(v, t + vs);
        return;
    }
    if (v->aim_v) {
        /* the first look may be half a line or more off (cameras with 262 or
         * 263 lines a field); after that the prediction is good to a few us */
        int64_t e = 0;
        if (has_v) {                                /* off the nearest predicted one */
            e = (t + vs - v->v_time) * 256 - fields_to(v, t + vs) * v->field_q8;
            if (e > v->field_q8 / 2) e -= v->field_q8;
        }
        if (has_v && llabs(e) < (v->v_step == 1 ? 900 : 150) * 256) {
            on_vsync(v, t + vs);
        } else {
            v->v_check = t + 5000;                  /* look again in the next field */
            if (t - v->aim_t < 1000 && ++v->v_miss >= 8) lose(v);   /* a late capture proves nothing */
        }
        return;
    }

    const int t_q8 = line_q8(v);
    if (fit >= 3 && v->depth) {
        const int whole = 6 * t_q8 >> 8;                /* whole lines, so each part of one counts the same */
        if (v->mean_n < 1000 && whole <= nbb) { v->mean_sum += mean(x, 0, whole); v->mean_n++; }
        int first = phase * 256 % t_q8;
        if (first < 0) first += t_q8;
        if (!has_v) check_parity(v, t, phase);
        for (int32_t q = first; (q >> 8) + 635 < nbb; q += t_q8) {
            int at = q >> 8;
            int r = pic_row(v, row_at(v, t + at));
            if (r < 0) continue;
            /* got: 2 drawn (120: any line; 240: odd field), 1 filled from the even field */
            int mark = 2;
            if (v->half) r &= ~1;
            else if (field_even(v, t + at)) {
                if (v->got[r] || !filling(v, t + at)) continue;
                mark = 1;
            }
            draw_line(v, at, r);
            if (!v->pass_on) { v->pass_on = true; v->pass_t0 = t + at; }
            if (!v->got[r]) v->left--;
            v->got[r] = (uint8_t)mark;
        }
    }
    PROF(5);
    /* tried, seen or not: weak lines keep their old content */
    /* (the stream: only rows drawn count; reads are cheap and come again) */
    for (int k = 0; k < (v->greedy ? 0 : v->span); k++) {
        const int64_t tk = t + 159 + ((k * t_q8) >> 8);
        if (field_skipped(v, tk)) continue;
        int r = pic_row(v, row_at(v, tk));
        if (v->half && r >= 0) r &= ~1;
        if (r >= 0 && !v->got[r]) { v->got[r] = 1; v->left--; }
    }
    /* the stream: a picture not complete in half a second is shown as it is */
    if (v->greedy && v->pass_on && t - v->pass_t0 > 5000000) v->left = 0;
    if (v->left <= 0) {
        int stale = 0;
        int fill = 0;
        for (int r = 0; r < VID_H; r++) { stale += !v->got[r]; fill += v->got[r] == 1; }
        v->pass_stale = stale;
        v->pass_fill = fill;
        v->pass_ms = (int)((t + nbb - v->pass_t0) / 10000);
        v->pictures++;
        v->frame_done = 1;
        start_pass(v);
    }
}
