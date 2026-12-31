/* The channel list page: all 48 channels of the band table, lit where a sweep
 * of 5340..5960 MHz finds a signal centred on them; a tap on a lit one opens
 * the video page there. The receiver sweeps over and over while it is open. */
#include <math.h>
#include <string.h>

#include "esp_timer.h"

#include "monitor.hpp"
#include "sdr_hw.h"

namespace fpv {

volatile bool s_chlist_open;
ChannelListView *s_chlist;
ChannelListView *s_chlist_view, *s_chlist_prev;
volatile uint32_t s_chlist_ver;
volatile int s_open_chlist = -1;

/* The last time each channel had a signal, and how it was. */
struct ChSeen {
    int64_t at_us;
    float snr_db, centre_mhz;
};
static ChSeen *s_seen;
constexpr int CHLIST_REPLY = CHLIST_N * 16 + 48;
static char *s_reply;                         /* FPV CHLIST? (heap: .bss is nearly full) */

bool chlist_init() {
    s_chlist = (ChannelListView *)big_alloc(sizeof(ChannelListView));
    s_chlist_view = (ChannelListView *)big_alloc(sizeof(ChannelListView));
    s_chlist_prev = (ChannelListView *)big_alloc(sizeof(ChannelListView));
    s_seen = (ChSeen *)big_alloc(sizeof(ChSeen) * CHLIST_N);
    s_reply = (char *)big_alloc(CHLIST_REPLY);
    if (!s_chlist || !s_chlist_view || !s_chlist_prev || !s_seen || !s_reply) return false;
    memset(s_chlist, 0, sizeof(*s_chlist));
    return true;
}

/* One sweep buffer holds 180 MHz: the L band and 5.8 GHz in four pieces,
 * 20 MHz over each other so every channel is well inside one of them. */
static const float SEG[][2] = {{5340, 5510}, {5490, 5660}, {5640, 5810}, {5790, 5960}};
constexpr int NSEG = sizeof(SEG) / sizeof(SEG[0]);
constexpr float CHLIST_OFF_MHZ = 4;           /* the signal's centre this close: on this channel */
constexpr int64_t CHLIST_HOLD_US = 2500000;   /* lit this long after it was last seen */

int chlist_mhz(int i) { return fpv_band_freq(i / FPV_CH_PER_BAND, i % FPV_CH_PER_BAND + 1); }

/* The piece a channel is measured in: the one it is deepest inside. */
static int seg_of(int mhz) {
    int best = 0;
    float margin = -1e9f;
    for (int s = 0; s < NSEG; s++) {
        float m = fminf((float)mhz - SEG[s][0], SEG[s][1] - (float)mhz);
        if (m > margin) { margin = m; best = s; }
    }
    return best;
}

static void publish(uint32_t rounds) {
    const int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_chlist->rounds = rounds;
    for (int i = 0; i < CHLIST_N; i++) {
        const ChSeen &c = s_seen[i];
        const bool lit = c.at_us && now - c.at_us < CHLIST_HOLD_US;
        float snr = c.snr_db < 1 ? 1 : c.snr_db > 99 ? 99 : c.snr_db;
        s_chlist->snr_db[i] = lit ? (int8_t)snr : 0;
        s_chlist->mhz[i] = (int16_t)(lit ? (int)(c.centre_mhz + 0.5f) : chlist_mhz(i));
    }
    s_chlist_ver = s_chlist_ver + 1;
    xSemaphoreGive(s_lock);
}

/* FPV CHLIST?: "CHLIST open=1 rounds=N A1:5865:+23 ..." (the lit ones). */
void chlist_state_reply() {
    char *b = s_reply;
    const int size = CHLIST_REPLY;
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    n += snprintf(b + n, size - n, "CHLIST open=%d rounds=%lu", s_chlist_open ? 1 : 0, (unsigned long)s_chlist->rounds);
    for (int i = 0; i < CHLIST_N && n < size - 20; i++)
        if (s_chlist->snr_db[i] > 0)
            n += snprintf(b + n, size - n, " %c%d:%d:+%d", FPV_BAND_LETTERS[i / FPV_CH_PER_BAND],
                          i % FPV_CH_PER_BAND + 1, s_chlist->mhz[i], s_chlist->snr_db[i]);
    xSemaphoreGive(s_lock);
    snprintf(b + n, size - n, "\n");
    link_reply(b);
}

void run_channel_list() {
    sdr_hw_bandwidth(0);                      /* widest analog filter */
    const int gmax = sdr_hw_gain_max(), g = s_set.gain;   /* as on the main screen */
    sdr_hw_gain(g < 0 ? -1 : (g > gmax && gmax > 0 ? gmax : g));
    an_params_t prm;
    an_default_params(&prm);
    prm.min_snr_db = (float)s_set.snr;
    memset(s_seen, 0, sizeof(ChSeen) * CHLIST_N);
    uint32_t rounds = 0;
    sweep_plan_t p{};
    while (s_chlist_open) {
        check_battery();
        for (int s = 0; s < NSEG; s++) {
            if (sweep_plan(&p, SEG[s][0], SEG[s][1], FPV_STEP_MHZ)) continue;
            sweep_clear(s_work, p.nbins);
            for (int h = 0; h < p.nhops; h++) {
                if (!s_chlist_open) return;
                if (link_service(p, g)) {     /* the PC took the radio: the page closes */
                    s_chlist_open = false;
                    return;
                }
                const uint32_t *iq = nullptr;
                if (!sdr_hw_tune((unsigned)p.lo_mhz[h]) || !sdr_hw_capture(FPV_SAMPLES, &iq)) {
                    s_rx_errors++;
                    continue;
                }
                dsp_hop_psd(iq, FPV_SAMPLES, s_psd);
                sweep_stitch(&p, h, s_psd, s_work, FPV_USABLE_MHZ, FPV_DC_KHZ);
                vTaskDelay(1);                /* let the idle task run */
            }
            const float floor_db = an_floor_db(s_work, p.nbins, s_scratch);
            if (!(floor_db == floor_db)) continue;
            const int64_t now = esp_timer_get_time();
            for (int i = 0; i < CHLIST_N; i++) {
                const int f = chlist_mhz(i);
                if (seg_of(f) != s) continue;
                an_meas_t m;
                an_measure(s_work, &p, (float)f, &prm, floor_db, &m);
                if (m.present && fabsf(m.centre_mhz - (float)f) <= CHLIST_OFF_MHZ)
                    s_seen[i] = {now, m.snr_db, m.centre_mhz};
            }
        }
        publish(++rounds);
    }
}

}  // namespace fpv
