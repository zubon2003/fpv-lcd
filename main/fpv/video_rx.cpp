/* The video page's receiver: the continuous 40 MS/s stream, a block at a
 * time where video.c asks for it, and AUTO (scan.c) when the picture is
 * lost. Runs in the receiver's task. */
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "monitor.hpp"
#include "scan.h"
#include "sdr_hw.h"

namespace fpv {

volatile int s_video_mhz;
volatile int s_open_video = -1;
volatile int s_video_scan;
volatile int s_video_gain;
static struct {                              /* the stream's counters (FPV VIDEO?) */
    uint32_t reads, late, cut, alias;        /* blocks used; dropped, too little left; cut short; next channel */
    uint32_t wait_us, busy_us;               /* waiting for blocks; demodulating and processing them */
} s_vs;
uint8_t *s_vid_front;
volatile uint8_t s_vid_copying, s_ui_drawing, s_frame_new;
static UBaseType_t s_rx_prio;                /* the receiver's own priority (run_video) */
volatile bool s_video_hold;
vid_t *s_vid;

bool video_alloc() {
    if (s_vid) return true;
    /* internal SRAM first (the demodulator reads them on every sample), PSRAM
     * when the internal heap has no room left */
    auto fast_alloc = [](size_t bytes) {
        void *p = big_alloc(bytes, true);
        if (!p && s_have_psram) p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        return p;
    };
    vid_t *v = (vid_t *)fast_alloc(sizeof(vid_t));
    /* PSRAM only: the picture being drawn and the one shown */
    uint8_t *pic = nullptr, *front = nullptr;
    if (s_have_psram) {
        pic = (uint8_t *)big_alloc(VID_W * VID_H);
        front = (uint8_t *)big_alloc(VID_W * VID_H);
    }
    if (!v || !pic || !front) {
        for (void *p : {(void *)v, (void *)pic, (void *)front}) heap_caps_free(p);
        return false;
    }
    vid_init(v, pic);
    memset(front, 0, VID_W * VID_H);
    s_vid_front = front;
    s_vid = v;
    return true;
}

/* The video page has the radio, until s_video_mhz goes to 0. */
struct VideoRx {
    const sweep_plan_t *plan;
    int mhz, gain, gmax;                     /* mhz 0: not tuned for video */
    int asked;                               /* s_video_mhz when the scan began */
    unsigned n;
    unsigned scans;                          /* in a row without a picture */
};

static void video_tune(VideoRx &r, int mhz) {
    sdr_hw_bandwidth(FPV_VIDEO_BW_MHZ);
    r.mhz = sdr_hw_tune((unsigned)mhz) ? mhz : 0;
    r.gmax = sdr_hw_gain_max();
    if (r.gmax <= 0 || r.gmax > FPV_GAIN_MAX) r.gmax = FPV_GAIN_MAX;
    r.gain = FPV_VIDEO_GAIN > r.gmax ? r.gmax : FPV_VIDEO_GAIN;
    s_video_gain = r.gain;
    sdr_hw_gain(r.gain);
}

/* Only for the channel the UI wants: after CH< / CH> the old one's last
 * picture does not come back over the blanked screen. */
static void video_present(const VideoRx &r) {
    if (!s_vid->frame_done || !s_vid_front || s_ui_drawing || r.mhz != s_video_mhz) return;
    s_vid_copying = 1;
    memcpy(s_vid_front, s_vid->pic, VID_W * VID_H);
    s_vid_copying = 0;
    s_vid->frame_done = 0;
    s_frame_new = 1;
}

/* Now and then (often until locked): the gain from the level. A forced gain
 * takes effect when the receiver is prepared again: stop, and the next step
 * starts the stream with it. */
static void video_adjust_gain(VideoRx &r) {
    if (r.n & (s_vid->state == VID_LOCKED ? 7 : 3)) return;
    int g = vid_gain(s_vid, r.gain, r.gmax);
    if (g == r.gain) return;
    s_video_gain = r.gain = g;
    sdr_hw_stream_stop();
    sdr_hw_gain(g);
}

/* ---- the stream. Times are ticks of 0.1 us = 4 bytes of it, counted from
 * its start (on the esp_timer clock, so they go on across restarts). */
#define VS_PART 1008                         /* outputs: one DMA descriptor (4032 bytes) */
#define VS_MIN_KEEP 2048                     /* outputs: a block cut shorter is dropped */

/* Until the block from byte s0 has its first part in; sleeps while that is
 * more than 2 ms away. The bytes written. */
static uint64_t stream_wait(uint64_t s0) {
    const int64_t t = esp_timer_get_time();
    const uint64_t first = s0 + 4 * VS_PART;
    uint64_t w = sdr_hw_stream_written();
    while (w < first && first - w > 80000) {
        vTaskDelay(1);
        w = sdr_hw_stream_written();
    }
    while (w < first) w = sdr_hw_stream_written();
    s_vs.wait_us += (uint32_t)(esp_timer_get_time() - t);
    return w;
}

/* The block from byte s0 into bb. The demodulator (about 20 bytes a
 * microsecond) is slower than the DMA (40): it starts as soon as the first
 * part is in and follows the DMA a part at a time, before the next lap comes
 * round. Each part is checked afterwards (the DMA, a lap on, must not have
 * reached its start) and the block cut there. The outputs kept. */
static int stream_demod(const uint8_t *ring, unsigned size, uint64_t s0, int nbb, uint64_t w) {
    const unsigned off = (unsigned)(s0 % size);
    int k = 0;
    while (k < nbb) {
        const int k1 = k + VS_PART < nbb ? k + VS_PART : nbb;
        while (w < s0 + 4u * (uint64_t)k1) w = sdr_hw_stream_written();
        vid_demod_stream(s_vid, ring, size, off, k, k1, nbb);
        w = sdr_hw_stream_written();
        if (w + 4 * VS_PART > s0 + 4u * (uint64_t)k + size) break;
        k = k1;
    }
    if (k < nbb) {
        s_vs.cut++;
        vid_demod_stream(s_vid, ring, size, off, k, k, k);   /* the level of what is kept */
    }
    return k;
}

/* One block where video.c asks for it, straight from the ring, then the
 * picture to the UI if it is complete. */
static void video_step(VideoRx &r) {
    if ((++r.n & 15) == 0) vTaskDelay(1);    /* let the idle task run */
    if (!sdr_hw_stream_on() && sdr_hw_stream_start()) {
        s_rx_errors++;
        vTaskDelay(10);
        return;
    }
    unsigned size, spare_bytes;
    const uint8_t *ring = sdr_hw_stream_ring(&size);
    /* the demodulated block in internal RAM next to the ring: PSRAM (40 MHz
     * quad) takes it no faster than about 20 bytes a microsecond */
    s_vid->bb = (int16_t *)sdr_hw_stream_spare(&spare_bytes);
    const int nbb = VID_BLOCK;
    if (spare_bytes < sizeof(int16_t) * VID_BLOCK) {
        s_rx_errors++;
        vTaskDelay(10);
        return;
    }
    const int64_t base = sdr_hw_stream_start_us() * 10;
    const uint64_t w = sdr_hw_stream_written();
    int64_t at = vid_next(s_vid, base + (int64_t)(w / 4)) - base;
    if (at < (int64_t)(w / 4)) at = (int64_t)(w / 4);   /* gone already: now */
    const uint64_t s0 = (uint64_t)at * 4;
    /* Locked: above the UI task (a block must be read before the ring comes
     * round, and the reads go on back to back; the UI draws while the
     * receiver sleeps through the field not read). Searching, reads come one
     * after another without sleeping: below it, so the UI and the idle task
     * run. */
    vTaskPrioritySet(nullptr, s_vid->state == VID_LOCKED ? FPV_UI_PRIO + 1 : s_rx_prio);
    const uint64_t w0 = stream_wait(s0);
    const int64_t t = esp_timer_get_time();
    const int k = stream_demod(ring, size, s0, nbb, w0);
    bool level = true;
    if (k < VS_MIN_KEEP) {
        s_vs.late++;
        level = false;
    } else if (s_vid->adj > VID_ALIAS_ADJ) {
        /* the next channel's picture, folded onto this one: no sync here, so
         * AUTO goes and finds it where it is */
        s_vs.alias++;
        if (s_vid->state != VID_NO_SYNC) vid_search(s_vid);
    } else {
        vid_process(s_vid, base + at, k);
        s_vs.reads++;
    }
    s_vs.busy_us += (uint32_t)(esp_timer_get_time() - t);
    if (level) video_adjust_gain(r);
    video_present(r);
}

/* Between blocks; false: the PC took the radio. */
static bool video_service(VideoRx &r) {
    if (link_service(*r.plan, r.gain)) return false;
    check_battery();
    return true;
}

/* The scan goes on while nobody wants something else. */
static bool scan_wanted(VideoRx &r) {
    if (!video_service(r)) { s_video_mhz = 0; return false; }
    return s_video_mhz == r.asked && s_set.autoscan && !s_video_hold;
}

static const scan_ops_t SCAN_OPS = {
    [](void *c, int mhz, const uint32_t **iq) {
        if (!scan_wanted(*(VideoRx *)c)) return false;
        vTaskDelay(1);
        if (!sdr_hw_tune((unsigned)mhz) || !sdr_hw_capture(FPV_SAMPLES, iq)) {
            s_rx_errors++;
            *iq = nullptr;
        }
        return true;
    },
    [](void *c, int mhz) { video_tune(*(VideoRx *)c, mhz); },
    [](void *c) {
        if (!scan_wanted(*(VideoRx *)c)) return false;
        video_step(*(VideoRx *)c);
        return true;
    },
    [](void *) { return esp_timer_get_time(); },
    [](void *, int mhz) { s_video_scan = mhz; },
};

/* AUTO: true when it found a picture and left the receiver on it. */
static bool video_scan(VideoRx &r) {
    vTaskPrioritySet(nullptr, s_rx_prio);    /* (the sweep sleeps little) */
    r.asked = s_video_mhz;
    r.mhz = 0;                               /* tune again afterwards */
    vid_reset(s_vid);                        /* black: what was there is gone */
    sdr_hw_bandwidth(0);
    r.gain = r.scans++ & 1 ? FPV_SCAN_GAIN_HI : FPV_SCAN_GAIN;
    if (r.gmax > 0 && r.gain > r.gmax) r.gain = r.gmax;
    sdr_hw_gain(r.gain);
    int found = scan_run(&SCAN_OPS, &r, s_vid, s_work, s_psd, s_scratch);
    s_video_scan = 0;
    if (found <= 0) return false;
    r.scans = 0;
    /* unless the page was closed or moved in the meantime */
    int asked = r.asked;
    if (!__atomic_compare_exchange_n(&s_video_mhz, &asked, found, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        r.mhz = 0;
        return false;
    }
    return true;
}

void run_video(const sweep_plan_t &plan) {
    const UBaseType_t prio = s_rx_prio = uxTaskPriorityGet(nullptr);
    VideoRx r{};
    r.plan = &plan;
    bool settle = false;                     /* found by the scan: centre on it once */
    int64_t t_ok = esp_timer_get_time();     /* last time there was a picture (or a new frequency) */
    while (int want = s_video_mhz) {
        if (!video_service(r)) break;
        if (s_vid->half != (s_set.half_lines != 0)) {   /* SETUP 120 LINES */
            s_vid->half = s_set.half_lines != 0;
            vid_reset(s_vid);
        }
        if (want != r.mhz) {
            video_tune(r, want);
            if (!r.mhz) break;
            vid_reset(s_vid);
            settle = false;
            t_ok = esp_timer_get_time();
        }
        video_step(r);
        if (settle && s_vid->state == VID_LOCKED && s_vid->pictures) {
            /* One snapshot per hop put it within a few MHz; a whole picture
             * gives the centre, and so the channel. The sync's timing goes on. */
            settle = false;
            int d = vid_offset_mhz(s_vid), asked = r.mhz, to = r.mhz + d;
            if (d && d >= -FPV_SCAN_SETTLE_MHZ && d <= FPV_SCAN_SETTLE_MHZ && sdr_hw_tune((unsigned)to)) {
                r.mhz = to;                  /* if the UI moved meanwhile, the next round tunes there */
                __atomic_compare_exchange_n(&s_video_mhz, &asked, to, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            }
        }
        int64_t now = esp_timer_get_time();
        if (s_vid->state == VID_LOCKED || !s_set.autoscan || s_video_hold) t_ok = now;
        if (now - t_ok < FPV_SCAN_LOST_MS * 1000LL) continue;
        /* lost: scan, over and over, until there is a picture again */
        while (!video_scan(r) && s_video_mhz == r.asked && s_set.autoscan && !s_video_hold) {}
        settle = r.mhz != 0;
        t_ok = esp_timer_get_time();
    }
    sdr_hw_stream_stop();
    vTaskPrioritySet(nullptr, prio);
    s_video_mhz = 0;
}

void video_state_reply(int gain) {
    char r[320];
    if (!s_vid || !s_video_mhz) { link_reply("VIDEO mhz=0\n"); return; }
    int n = snprintf(r, sizeof(r),
             "VIDEO mhz=%d sync=%d std=%s inv=%d pictures=%u depth_khz=%d field_us=%d level=%d clip=%d gain=%d "
             "auto=%d scan=%d lines=%d pass_ms=%d",
             (int)s_video_mhz, (int)s_vid->state, s_vid->pal ? "PAL" : "NTSC", s_vid->inverted ? 1 : 0,
             s_vid->pictures, (int)(s_vid->depth * 1000 / VID_LSB_PER_MHZ), (int)(s_vid->field_q8 / 2560),
             s_vid->level, s_vid->clip_permille, gain, s_set.autoscan ? 1 : 0, (int)s_video_scan,
             s_vid->half ? 120 : 240, s_vid->pass_ms);
    if (n > 0 && n < (int)sizeof(r))
        snprintf(r + n, sizeof(r) - n, " reads=%lu late=%lu cut=%lu alias=%lu adj=%d wait_ms=%lu busy_ms=%lu",
                 (unsigned long)s_vs.reads, (unsigned long)s_vs.late, (unsigned long)s_vs.cut,
                 (unsigned long)s_vs.alias, s_vid->adj, (unsigned long)(s_vs.wait_us / 1000),
                 (unsigned long)(s_vs.busy_us / 1000));
    link_reply(r);
    link_reply("\n");
}

}  // namespace fpv
