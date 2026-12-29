/* Auto scan of the video page: sweep the 5.8 GHz bands, then listen to each
 * signal found, strongest first, until one carries a picture (its vertical
 * sync locks). Wi-Fi and other carriers show up in the sweep but never lock.
 *
 * No ESP-IDF in here; the radio comes in through scan_ops_t. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "video.h"
#ifdef __cplusplus
extern "C" {
#endif

#define SCAN_SWEEPING -1                /* status(): no candidate yet */
#define SCAN_NONE 0
#define SCAN_ABORTED -1

typedef struct {
    /* one FPV_SAMPLES capture at 80 MS/s; false: stop the scan. *iq NULL: failed, skip it */
    bool (*hop)(void *ctx, int mhz, const uint32_t **iq);
    void (*tune)(void *ctx, int mhz);   /* for video, from the starting gain */
    bool (*step)(void *ctx);            /* one capture into the vid_t; false: stop */
    int64_t (*now_us)(void *ctx);
    void (*status)(void *ctx, int mhz); /* SCAN_SWEEPING, or the MHz being checked */
} scan_ops_t;

/* sweep: SWEEP_MAX_BINS (may be the vid_t's bb), psd: DSP_NFFT, scratch:
 * SWEEP_MAX_BINS. Returns the MHz the receiver is left on, locked, or
 * SCAN_NONE / SCAN_ABORTED. */
int scan_run(const scan_ops_t *op, void *ctx, vid_t *v, float *sweep, float *psd, uint32_t *scratch);

#ifdef __cplusplus
}
#endif
