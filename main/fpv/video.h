/* A simple monochrome picture from analogue FPV video (FM-ATV, NTSC / PAL),
 * out of the C5's short snapshots.
 *
 * The C5 cannot stream I/Q here: one capture is at most 16380 samples, 410 us
 * at 40 MS/s, about six lines. So the picture is put together like a sampling
 * oscilloscope does: find the vertical sync once, predict it from then on,
 * and trigger each capture where lines are still missing. A full picture
 * takes some tens of captures, so anything that moves is torn between them.
 *
 * No ESP-IDF in here (the host test runs the same code). Times are in ticks
 * of 0.1 us, which is also the sample period after the demodulator. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define VID_W 400
#define VID_H 240                       /* rows of one field kept (PAL: 5 of 6) */
#define VID_IQ_SAMPLES 16380            /* one capture, 40 MS/s */
#define VID_DECIM 4                     /* 40 -> 10 MS/s (the default; vid_set_decim) */
#define VID_BB (VID_IQ_SAMPLES / VID_DECIM)
#define VID_BB_MAX VID_IQ_SAMPLES       /* bb for a capture at 10 MS/s (decim 1) */
#define VID_PHASE_LUT (4096 + 256)      /* 64 x 64, then one per byte of the stream */
/* Above this (0.31 turn: the carrier more than about 12 MHz off at
 * 40 MS/s) the block is the next channel's picture folded onto this one:
 * every other sample, as demod8 takes them, cannot tell 20 MHz from 0. */
#define VID_ALIAS_ADJ 20000
#define VID_STREAM_SAMPLES 32768        /* one feed from the stream at 40 MS/s: 819 us, 12 lines */
#define VID_LSB_PER_MHZ 410             /* demodulated units */

typedef enum { VID_NO_SYNC = 0, VID_LINES, VID_LOCKED } vid_state_t;

typedef struct {
    /* buffers, given to vid_init */
    uint16_t *lut;                      /* VID_PHASE_LUT: 65536 = one turn */
    int16_t *bb;                        /* VID_BB, or VID_BB_MAX with vid_set_decim */
    int decim;                          /* capture samples per 0.1 us: 4 (40 MS/s), 2, 1 (10 MS/s) */
    int span;                           /* whole lines one capture is counted for */
    uint8_t *pic;                       /* VID_W * VID_H grey */
    volatile uint8_t *dirty;            /* VID_H: row written, not drawn yet */
    volatile uint8_t frame_done;        /* pic holds a whole new picture (or was cleared): show it */

    vid_state_t state;
    bool pal, inverted;
    int32_t tip, blank;                 /* sync tip and blanking, demodulated units */
    int32_t depth;                      /* blank - tip, eased; 0 = none yet */
    int level;                          /* mean of |I| and |Q| of the last capture */
    int clip_permille;
    int adj;                            /* the stream: mean |phase step| between neighbouring samples
                                         * (1/65536 turn); a carrier 20 MHz off steps half a turn */
    int64_t mean_sum;                   /* of the demodulated captures since locked: the carrier's */
    int mean_n;                         /* offset, as transmitters couple the video by AC */
    unsigned pictures;                  /* complete passes */

    /* internal */
    int64_t v_time;                     /* a vertical sync start */
    int par;                            /* 1: the field at v_time is the even one (240: filler only) */
    int par_vote;                       /* blocks in a row that measured the other parity */
    uint32_t par_flips;                 /* debug: times the measured parity changed it */
    bool pass_on;                       /* a row of this pass is drawn (pass_t0 valid) */
    bool half;                          /* 120 lines: rows in pairs, from either field */
    bool greedy;                        /* the stream: the first row still missing, at once (reads cost
                                         * little; a picture then spans few fields) */
    int64_t pass_t0;                    /* debug: the first row of this pass, when */
    int pass_ms, pass_stale, pass_fill;
    uint32_t prof_us[6];                /* debug: tip+pulses, fits, porches, vsync, levels, draw */            /* debug: the last picture's time spread; rows not drawn in it */
    int64_t field_q8;                   /* field period, ticks * 256 */
    int64_t v_check;                    /* when to look at the sync again */
    int v_step;                         /* fields until the next look */
    int v_miss, h_miss, inv_miss;
    int64_t aim_t;                      /* the capture asked for: when */
    bool aim_v;                         /* the capture asked for is at a sync */
    uint8_t got[VID_H];                 /* rows tried in this pass */
    int left;
    uint32_t rnd;
} vid_t;

void vid_init(vid_t *v, uint16_t *lut, int16_t *bb, uint8_t *pic, volatile uint8_t *dirty);
/* Capture rate 40 / decim MS/s (decim 4, 2 or 1), captures of n samples; bb
 * must hold n / decim. Starts the search again. */
void vid_set_decim(vid_t *v, int decim, unsigned n);
/* New frequency: forget the sync, black picture. */
void vid_reset(vid_t *v);
/* The same, the picture left alone. */
void vid_search(vid_t *v);
/* How far the signal's centre is from the tuned frequency, whole MHz; only
 * after a complete picture (0 before). */
int vid_offset_mhz(const vid_t *v);
/* The gain-table index for the next captures, from the level of the last one. */
int vid_gain(const vid_t *v, int gain, int gain_max);
/* When to trigger the next capture (>= now + lead). */
int64_t vid_next(vid_t *v, int64_t now, int lead);
/* One capture (IQ10 words, 40 MS/s) triggered at t. */
void vid_feed(vid_t *v, int64_t t, const uint32_t *iq, unsigned n);
/* The same from the continuous stream (sdr_hw_stream): n bytes at 40 MS/s
 * from ring[off] on, wrapping at size (off, size and n multiples of 4); each
 * byte is I in bits 0..3 (bit 0 always 0) and Q in bits 4..7, the top four of
 * the ten ADC bits. Needs vid_set_decim(v, 4, n). */
void vid_feed8(vid_t *v, int64_t t, const uint8_t *ring, unsigned size, unsigned off, unsigned n);
/* vid_feed8 in its two halves (to time them): demodulate, then the rest. */
int vid_demod8(vid_t *v, const uint8_t *ring, unsigned size, unsigned off, unsigned n);
void vid_process(vid_t *v, int64_t t, int nbb);
/* vid_demod8 a part at a time: outputs k0 .. k1 - 1 of nbb (4 bytes each),
 * in order from 0, so it can follow the DMA as the block comes in. */
void vid_demod8_part(vid_t *v, const uint8_t *ring, unsigned size, unsigned off, int k0, int k1, int nbb);

#ifdef __cplusplus
}
#endif
