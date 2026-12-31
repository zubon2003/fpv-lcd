/* Listening on Wi-Fi channels, receive only: FPV WIFI, and the Wi-Fi page's
 * check of the channels that can disturb a group. */
#include <stdio.h>
#include <string.h>

#include "esp_wifi.h"

#include "monitor.hpp"
#include "sdr_hw.h"

namespace fpv {

/* Frames heard on one Wi-Fi channel. Filled by the Wi-Fi driver's task while
 * sdr_hw_wifi_listen waits, read once it has returned. On the heap: .bss is
 * nearly full (see big_alloc). */
constexpr int WIFI_LISTEN_MAX_AP = 16;
struct WifiListen {
    unsigned frames, mgmt, ctrl, data, bytes;
    int rssi_max;
    int nap;
    WifiApInfo ap[WIFI_LISTEN_MAX_AP];
};
static WifiListen *s_wl;
bool s_wifi_used;
static unsigned s_wl_channel; /* channel being listened to (APs without HT info) */

bool wifi_scan_init() {
    s_wl = (WifiListen *)big_alloc(sizeof(WifiListen));
    s_scan = (WifiView *)big_alloc(sizeof(WifiView));
    s_scan_view = (WifiView *)big_alloc(sizeof(WifiView));
    if (!s_wl || !s_scan || !s_scan_view) return false;
    memset(s_scan, 0, sizeof(*s_scan));
    return true;
}

static int wifi_ch_mhz(int ch) { return ch <= 14 ? (ch == 14 ? 2484 : 2407 + 5 * ch) : 5000 + 5 * ch; }

/* Occupied span from the beacon: HT operation (40 MHz) and VHT operation
 * (80 / 160 MHz); 20 MHz around the primary otherwise. */
static void wifi_span(WifiApInfo &a, int ht_off, bool ht40, int vht_w, int seg0, int seg1) {
    int f = wifi_ch_mhz(a.chan ? a.chan : (int)s_wl_channel);
    int lo = f - 10, hi = f + 10;
    if (vht_w >= 1 && seg0) {
        int c = seg1 && (seg1 - seg0 == 8 || seg0 - seg1 == 8) ? seg1 : seg0;
        int half = c == seg0 ? 40 : 80;
        lo = wifi_ch_mhz(c) - half;
        hi = wifi_ch_mhz(c) + half;
    } else if (ht40 && ht_off == 1) {
        hi = f + 30;
    } else if (ht40 && ht_off == 3) {
        lo = f - 30;
    }
    a.lo_mhz = (uint16_t)lo;
    a.hi_mhz = (uint16_t)hi;
}

static void wifi_frame(void *buf, int type) {
    const wifi_promiscuous_pkt_t *pk = (const wifi_promiscuous_pkt_t *)buf;
    WifiListen &w = *s_wl;
    int rssi = pk->rx_ctrl.rssi;
    unsigned len = pk->rx_ctrl.sig_len;
    w.frames++;
    w.bytes += len;
    if (w.frames == 1 || rssi > w.rssi_max) w.rssi_max = rssi;
    if (type == WIFI_PKT_MGMT) w.mgmt++;
    else if (type == WIFI_PKT_CTRL) w.ctrl++;
    else if (type == WIFI_PKT_DATA) w.data++;
    if (type != WIFI_PKT_MGMT || len < 40) return;
    const uint8_t *f = pk->payload;
    unsigned sub = (f[0] >> 4) & 15;
    if (sub != 8 && sub != 5) return;               /* beacon / probe response */
    const uint8_t *bssid = f + 16;
    int i = 0;
    while (i < w.nap && memcmp(w.ap[i].bssid, bssid, 6)) i++;
    if (i == w.nap) {
        if (w.nap == WIFI_LISTEN_MAX_AP) return;
        WifiApInfo &a = w.ap[w.nap++];
        memset(&a, 0, sizeof(a));
        memcpy(a.bssid, bssid, 6);
        a.rssi = (int8_t)rssi;
        int ht_off = 0, vht_w = 0, seg0 = 0, seg1 = 0;
        bool ht40 = false;
        unsigned end = len > 4 ? len - 4 : len;        /* without the FCS */
        for (unsigned k = 36; k + 2 <= end;) {         /* information elements */
            unsigned id = f[k], n = f[k + 1];
            const uint8_t *v = f + k + 2;
            if (k + 2 + n > end) break;
            if (id == 0 && n <= 32) {
                for (unsigned j = 0; j < n; j++) a.ssid[j] = (v[j] >= 32 && v[j] < 127) ? (char)v[j] : '?';
            } else if (id == 3 && n >= 1) {
                a.chan = v[0];
            } else if (id == 61 && n >= 2) {               /* HT operation */
                a.chan = v[0];
                ht_off = v[1] & 3;
                ht40 = (v[1] >> 2) & 1;
            } else if (id == 192 && n >= 3) {              /* VHT operation */
                vht_w = v[0];
                seg0 = v[1];
                seg1 = v[2];
            }
            k += 2 + n;
        }
        wifi_span(a, ht_off, ht40, vht_w, seg0, seg1);
    }
    WifiApInfo &a = w.ap[i];
    if (sub == 8) a.beacons++;
    if (rssi > a.rssi) a.rssi = (int8_t)rssi;
}

static bool wifi_listen(int channel, int ms) {
    memset(s_wl, 0, sizeof(*s_wl));
    s_wl_channel = (unsigned)channel;
    bool ok = sdr_hw_wifi_listen((unsigned)channel, (unsigned)ms, wifi_frame);
    s_wifi_used = true;
    return ok;
}

void wifi_listen_reply(int channel, int ms) {
    char r[160];
    if (!wifi_listen(channel, ms)) {
        snprintf(r, sizeof(r), "ERR channel %d refused\n", channel);
        link_reply(r);
        return;
    }
    const WifiListen &w = *s_wl;
    snprintf(r, sizeof(r), "WIFI ch=%d ms=%d frames=%u mgmt=%u ctrl=%u data=%u bytes=%u rssi_max=%d aps=%d\n",
             channel, ms, w.frames, w.mgmt, w.ctrl, w.data, w.bytes, w.frames ? w.rssi_max : 0, w.nap);
    link_reply(r);
    for (int i = 0; i < w.nap; i++) {
        const WifiApInfo &a = w.ap[i];
        snprintf(r, sizeof(r), "AP %02x:%02x:%02x:%02x:%02x:%02x ch=%d mhz=%d-%d rssi=%d beacons=%u ssid=%s\n",
                 a.bssid[0], a.bssid[1], a.bssid[2], a.bssid[3], a.bssid[4], a.bssid[5], a.chan, a.lo_mhz,
                 a.hi_mhz, a.rssi, a.beacons, a.ssid);
        link_reply(r);
    }
    link_reply("END\n");
}

/* The LCD's Wi-Fi check, per group: of these 20 MHz channels, only those
 * whose signal would overlap one of the group's channels (Direct) or put a
 * third-order product on one (IMD: 2 x VTX - Wi-Fi, 2 x Wi-Fi - VTX), each
 * FPV_WIFI_DWELL_MS. A wider BSS is a run of these channels; it is heard on
 * each (frames), named where its beacons are (the primary). */
static const uint8_t WIFI_CANDIDATES[WIFI_SCAN_MAX_CH] = {100, 104, 108, 112, 116, 120, 124, 128, 132, 136,
                                                          140, 144, 149, 153, 157, 161, 165, 169, 173, 177};
WifiView *s_scan, *s_scan_view;
volatile uint32_t s_scan_ver;
static void scan_changed() { s_scan_ver = s_scan_ver + 1; }
volatile bool s_scan_req, s_scan_cancel;
volatile Mode s_scan_group = MODE_4CH;

/* What a signal on Wi-Fi channel ch does to the group's channels. */
static void wifi_relation(const GroupInfo &g, int ch, WifiChanInfo &c) {
    const float h = FPV_BW_MARK_OUTER_MHZ / 2;
    const float lo = (float)(5000 + 5 * ch - 10), hi = lo + 20;
    auto hits = [&](int k, float a, float b) { return (float)g.mhz[k] + h > a && (float)g.mhz[k] - h < b; };
    c.direct = 0;
    for (int k = 0; k < MAX_CH; k++) c.imd[k] = 0;
    for (int k = 0; k < g.n; k++)
        if (hits(k, lo, hi)) c.direct |= (uint8_t)(1u << k);
    for (int k = 0; k < g.n; k++)                       /* 2 x VTX - Wi-Fi first: the stronger one */
        for (int v = 0; v < g.n && !c.imd[k]; v++)
            if (v != k && hits(k, 2.0f * g.mhz[v] - hi, 2.0f * g.mhz[v] - lo)) c.imd[k] = (int8_t)(v + 1);
    for (int k = 0; k < g.n; k++)
        for (int v = 0; v < g.n && !c.imd[k]; v++)
            if (v != k && hits(k, 2.0f * lo - g.mhz[v], 2.0f * hi - g.mhz[v])) c.imd[k] = (int8_t)-(v + 1);
}

void scan_prepare(Mode group) {
    memset(s_scan, 0, sizeof(*s_scan));
    s_scan->group = group_info(group);
    s_scan->current = -1;
    for (int i = 0; i < WIFI_SCAN_MAX_CH; i++) {
        WifiChanInfo c{};
        c.ch = WIFI_CANDIDATES[i];
        wifi_relation(s_scan->group, c.ch, c);
        bool any = c.direct != 0;
        for (int k = 0; k < MAX_CH; k++) any = any || c.imd[k];
        if (any) s_scan->chan[s_scan->nch++] = c;
    }
    scan_changed();
}

void run_wifi_scan() {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    scan_prepare(s_scan_group);
    s_scan->running = true;
    const int nch = s_scan->nch;
    xSemaphoreGive(s_lock);
    for (int i = 0; i < nch && !s_scan_cancel; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_scan->current = i;
        const int ch = s_scan->chan[i].ch;
        scan_changed();
        xSemaphoreGive(s_lock);
        bool ok = wifi_listen(ch, FPV_WIFI_DWELL_MS);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        WifiChanInfo &c = s_scan->chan[i];
        c.frames = ok ? (uint16_t)(s_wl->frames > 65535 ? 65535 : s_wl->frames) : 0;
        c.rssi_max = (int8_t)(s_wl->frames ? s_wl->rssi_max : -127);
        for (int k = 0; ok && k < s_wl->nap; k++) {     /* merge, by BSSID */
            const WifiApInfo &a = s_wl->ap[k];
            int j = 0;
            while (j < s_scan->nap && memcmp(s_scan->ap[j].bssid, a.bssid, 6)) j++;
            if (j == s_scan->nap) {
                if (j == WIFI_SCAN_MAX_AP) continue;
                s_scan->ap[s_scan->nap++] = a;
            } else {
                WifiApInfo &m = s_scan->ap[j];
                if (a.rssi > m.rssi) m.rssi = a.rssi;
                m.beacons += a.beacons;
            }
        }
        s_scan->done = i + 1;
        scan_changed();
        xSemaphoreGive(s_lock);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_scan->running = false;
    s_scan->current = -1;
    scan_changed();
    xSemaphoreGive(s_lock);
}

}  // namespace fpv
