/* 5.8 GHz analogue FPV channel table (same as fpv-band-monitor-c5). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#define FPV_NUM_BANDS 6
#define FPV_CH_PER_BAND 8

typedef struct {
    char name[8];      /* "F3", or "5795" for a bare frequency */
    int freq_mhz;
} fpv_channel_t;

/* Band letters in table order: A B E F R L. */
extern const char FPV_BAND_LETTERS[FPV_NUM_BANDS];
int fpv_band_freq(int band, int number);          /* number 1..8 */
fpv_channel_t fpv_channel(int band, int number);
/* The channel(s) of bands A B E F R at a measured frequency: the nearest
 * within 6 MHz, with a second one if it is as good to 1 MHz ("R3/B1"); ""
 * when there is none. n: at least 6. */
void fpv_channel_label(int mhz, char *out, int n);
/* "F3" -> channel, or a bare frequency "5795" (5000..6000 MHz); 0 on success. */
int fpv_channel_parse(const char *name, fpv_channel_t *out);

#ifdef __cplusplus
}
#endif
