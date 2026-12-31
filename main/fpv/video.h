/* A simple monochrome picture from analogue FPV video (FM-ATV, NTSC / PAL),
 * out of the continuous 40 MS/s stream (sdr_hw_stream: four bits of I and Q
 * a byte, in a ring that holds 1.2 ms).
 *
 * The picture is put together like a sampling oscilloscope does: find the
 * vertical sync once, predict it from then on, and read the stream where
 * rows are still missing, block after block from the first one missing
 * (vid_next, vid_demod_stream, vid_process). A picture is complete when
 * every row is drawn (frame_done). 240 lines are the odd field's (the even
 * one only fills rows the odd fields have not given in 250 ms); 120 lines
 * (half) take rows in pairs from any of their four lines.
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
#define VID_BLOCK 8192                  /* outputs of one block: 32768 bytes, 819 us, 12 lines */
/* Above this (0.31 turn: the carrier more than about 12 MHz off) a block is
 * the next channel's picture folded onto this one: every other sample, as
 * the demodulator takes them, cannot tell 20 MHz from 0. */
#define VID_ALIAS_ADJ 20000
#define VID_LSB_PER_MHZ 410             /* demodulated units */

typedef enum { VID_NO_SYNC = 0, VID_LINES, VID_LOCKED } vid_state_t;

typedef struct {
    uint8_t *pic;                       /* VID_W * VID_H grey, being drawn (given to vid_init) */
    int16_t *bb;                        /* the demodulated block, the caller's: room for its outputs */
    volatile uint8_t frame_done;        /* pic holds a whole new picture (or was cleared): show it */

    bool half;                          /* setting, 120 lines: rows in pairs, from any of their four lines */

    /* state, read by the caller */
    vid_state_t state;
    bool pal, inverted;
    int32_t tip, blank;                 /* sync tip and blanking, demodulated units */
    int32_t depth;                      /* blank - tip, eased; 0 = none yet */
    int level;                          /* mean of |I| and |Q| of the last block, in ADC units (of 512) */
    int clip_permille;
    int adj;                            /* mean |phase step| between neighbouring samples
                                         * (1/65536 turn); a carrier 20 MHz off steps half a turn */
    int64_t mean_sum;                   /* of the demodulated blocks since locked: the carrier's */
    int mean_n;                         /* offset, as transmitters couple the video by AC */
    unsigned pictures;                  /* complete passes */
    int pass_ms;                        /* the last picture: from its first row to its last */

    /* internal */
    int64_t v_time;                     /* a vertical sync start */
    int64_t field_q8;                   /* field period, ticks * 256 */
    int par;                            /* 1: the field at v_time is the even one */
    int par_vote;                       /* blocks in a row that measured the other parity */
    int64_t v_check;                    /* when to look at the sync again */
    int v_step;                         /* fields until the next look */
    int v_miss, h_miss, inv_miss;
    int64_t aim_t;                      /* the block asked for: when */
    bool aim_v;                         /* the block asked for is at a sync */
    uint8_t got[VID_H];                 /* rows: 0 missing, 1 filled from the even field, 2 drawn */
    int left;                           /* rows still missing */
    bool pass_on;                       /* a row of this pass is drawn: pass_t0 holds */
    int64_t pass_t0;
    uint32_t rnd;
    uint32_t ds_sum, ds_clip, ds_cnt, ds_adj;   /* vid_demod_stream: the block so far */
} vid_t;

void vid_init(vid_t *v, uint8_t *pic);
/* New frequency: forget the sync, black picture. */
void vid_reset(vid_t *v);
/* The same, the picture left alone. */
void vid_search(vid_t *v);
/* How far the signal's centre is from the tuned frequency, whole MHz; only
 * after a complete picture (0 before). */
int vid_offset_mhz(const vid_t *v);
/* The gain-table index for the next blocks, from the level of the last one. */
int vid_gain(const vid_t *v, int gain, int gain_max);
/* Where the next block should start (>= now, or soon after while searching). */
int64_t vid_next(vid_t *v, int64_t now);
/* The stream into bb: outputs k0 .. k1 - 1 of a block of nbb (4 bytes each)
 * from ring[off] on, wrapping at size (off and size multiples of 4), in
 * order from 0, so it can follow the DMA as the block comes in. Each byte is
 * I in bits 0..3 (bit 0 always 0) and Q in bits 4..7, the top four of the
 * ten ADC bits. k1 == nbb sets level, clip and adj for the block. */
void vid_demod_stream(vid_t *v, const uint8_t *ring, unsigned size, unsigned off, int k0, int k1, int nbb);
/* Then the block, nbb outputs from time t: syncs, levels, rows. */
void vid_process(vid_t *v, int64_t t, int nbb);

#ifdef __cplusplus
}
#endif
