/* The USB link: FPV commands (link.h), SWEEP frames to the PC, and the
 * stock ESP-SDR protocol, which lends the PC the radio. */
#include <stdio.h>
#include <string.h>

#include "esp_rom_crc.h"
#include "esp_timer.h"

extern "C" {
#include "burst_serial.h"
}
#include "monitor.hpp"
#include "sdr_hw.h"

namespace fpv {

QueueHandle_t s_pc_q;
bool s_stream;
static uint32_t s_stream_seq;
static uint16_t *s_codes;                   /* frame payload */
volatile bool s_raw;
volatile bool s_nolcd;
static const char *mode_name(int m) { return mode_label((Mode)m); }
volatile int s_shown_mode;

bool link_init() {
    s_codes = (uint16_t *)big_alloc(sizeof(uint16_t) * SWEEP_MAX_BINS);
    s_pc_q = xQueueCreate(8, sizeof(fpv_cmd_t));
    return s_codes && s_pc_q;
}

void link_reply(const char *s) { burst_serial_send(s, strlen(s)); }

/* Everything or nothing within the deadline; a host that stopped reading
 * turns streaming off instead of stalling the receiver. */
static bool link_send(const void *data, size_t n, int64_t deadline) {
    const uint8_t *p = (const uint8_t *)data;
    while (n) {
        size_t done = burst_serial_try_send(p, n);
        p += done;
        n -= done;
        if (n && esp_timer_get_time() > deadline) return false;
    }
    return true;
}

void send_sweep(const sweep_plan_t &plan, const float *sweep, int64_t t_us) {
    fpv_encode(sweep, plan.nbins, s_codes);
    size_t bytes = sizeof(uint16_t) * plan.nbins;
    uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)s_codes, bytes);
    char h[96];
    int n = snprintf(h, sizeof(h), "SWEEP %u %d %d %d %u %08x\n", (unsigned)++s_stream_seq, plan.start_mhz,
                     plan.nbins, DSP_BIN_HZ, (unsigned)(t_us / 1000), (unsigned)crc);
    int64_t deadline = esp_timer_get_time() + 300000;
    if (!link_send(h, (size_t)n, deadline) || !link_send(s_codes, bytes, deadline)) {
        s_stream = false;                    /* host gone: the LCD comes back */
        s_nolcd = false;
    }
}

/* "FPV CH" takes a channel of the current group. */
static fpv_cmd_kind_t parse_line(const char *line, fpv_cmd_t *c) {
    int n;
    const char *const *names = group_names(s_set.mode, &n);
    return fpv_parse(line, names, n, c);
}

static void fpv_command(const char *line, const sweep_plan_t &plan, int gain) {
    fpv_cmd_t c;
    char r[320];
    switch (parse_line(line, &c)) {
    case FC_HELLO:
        snprintf(r, sizeof(r), "FPV %d bin_hz=%d maxbins=%d step=%d usable=%.0f dc_khz=%.0f samples=%d\n",
                 FPV_LINK_VERSION, DSP_BIN_HZ, SWEEP_MAX_BINS, FPV_STEP_MHZ, (double)FPV_USABLE_MHZ,
                 (double)FPV_DC_KHZ, FPV_SAMPLES);
        link_reply(r);
        return;
    case FC_STATE:
        snprintf(r, sizeof(r),
                 "STATE mode=%s ch=%s gain=%d snr=%d start=%d nbins=%d hops=%d stream=%d lcd=%d bat_mv=%d clip=%d page=%d hold=%d\n",
                 mode_name(s_shown_mode), single_name(), gain, s_set.snr, plan.start_mhz,
                 plan.nbins, plan.nhops, s_stream ? 1 : 0, s_nolcd ? 0 : 1, (int)s_bat_mv,
                 (int)s_clip_permille, (int)s_page_shown, (int)s_hold_shown);
        link_reply(r);
        return;
    case FC_STREAM:
        s_stream = c.ival != 0;
        if (!s_stream) s_nolcd = false;
        link_reply("OK\n");
        return;
    case FC_NOLCD:
        s_nolcd = true;
        xTaskNotifyGive(s_ui_task);
        link_reply("OK\n");
        return;
    case FC_LCD:
        s_nolcd = false;
        xTaskNotifyGive(s_ui_task);
        link_reply("OK\n");
        return;
    case FC_WIFI:
        wifi_listen_reply(c.ival, c.ms);
        return;
    case FC_VLINES:
        s_set.half_lines = (uint8_t)c.ival;
        settings_save();
        link_reply("OK\n");
        return;
    case FC_VIDEO:
        s_open_video = c.ival;
        link_reply("OK\n");
        return;
    case FC_VIDEOSTATE:
        video_state_reply(gain);
        return;
    case FC_CHLIST:
        s_open_chlist = c.ival;
        link_reply("OK\n");
        return;
    case FC_CHLISTSTATE:
        chlist_state_reply();
        return;
    case FC_WIFICHECK:
        if (!is_group(c.ival) || !has_wifi_page((Mode)c.ival)) {
            link_reply("ERR no WiFi check for that group\n");
            return;
        }
        s_open_wifi = c.ival;
        link_reply("OK\n");
        return;
    case FC_TOUCHLOG: {
        unsigned n = s_touch_n, first = n > TOUCH_LOG_N ? n - TOUCH_LOG_N : 0;
        for (unsigned i = first; i < n; i++) {
            const TouchLog &e = s_touch_log[i % TOUCH_LOG_N];
            snprintf(r, sizeof(r), "TOUCH %u %d %d %d %u\n", (unsigned)e.ms, e.x, e.y, e.page, e.dur_ms);
            link_reply(r);
        }
        link_reply("END\n");
        return;
    }
    case FC_BAD:
        snprintf(r, sizeof(r), "ERR %s\n", c.err);
        link_reply(r);
        return;
    default:                                 /* settings: applied by the UI task */
        if (xQueueSend(s_pc_q, &c, 0) == pdTRUE) link_reply("OK\n");
        else link_reply("ERR busy\n");
        return;
    }
}

bool link_service(const sweep_plan_t &plan, int gain) {
    static int64_t raw_until;
    char line[160];
    int st;
    while ((st = burst_serial_poll_line(line, sizeof(line))) != 0) {
        if (st < 0) { link_reply("ERR command_length\n"); continue; }
        const char *t = line;
        while (*t == ' ' || *t == '\r') t++;
        if (!*t) continue;                   /* blank: hosts send one to resync */
        fpv_cmd_t probe;
        if (parse_line(line, &probe) != FC_NONE) {
            fpv_command(line, plan, gain);
            continue;
        }
        sdr_hw_command(line);                /* stock protocol: the PC's own sweep */
        raw_until = !strcmp(line, "RELEASE") ? 0 : esp_timer_get_time() + 5000000;
    }
    bool raw = raw_until && esp_timer_get_time() < raw_until;
    if (!raw) raw_until = 0;
    s_raw = raw;
    bool lent = s_wifi_used;              /* FPV WIFI: take the radio back too */
    s_wifi_used = false;
    return raw || lent;
}

}  // namespace fpv
