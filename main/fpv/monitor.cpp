/* Stand-alone FPV 5.8 GHz band monitor on a 3.5" ST7796S + FT6336U LCD.
 *
 * Two tasks:
 *   receiver (app_main's task): hops the LO over the current span, takes one
 *     80 MS/s snapshot per hop, FFTs it and min-combines it into a sweep;
 *     each finished sweep is published to the UI under a mutex.
 *   ui: polls the touch panel, folds each sweep into the average / peak hold /
 *     waterfall, measures the channels and redraws.
 *
 * Modes: 4CH (E2 E1 F3 F5), 4CH2 (E1 A8 A5 F5), 4CH3 (R2 F1 R4 R5),
 * 3CH (E1 F1 F4), 1CH (one of A5 A8 E1 E2 F1 F3 F4 F5 R2 R4 R5, centre
 * +-15 MHz).
 *
 * This file: the LCD, power, the receiver's sweep loop and the UI task. The
 * USB link, the settings, the Wi-Fi check, the video receiver and the splash
 * are in their own files (monitor.hpp lists them).
 */
#include <math.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_timer.h"

#include "analysis.h"
#include "battery.h"
#include "monitor.hpp"
#include "sdr_hw.h"

namespace fpv {

/* ------------------------------------------------------------------ LCD */

class LGFX : public lgfx::LGFX_Device {
    lgfx::Panel_ST7796 panel_;
    lgfx::Bus_SPI bus_;
    lgfx::Touch_FT5x06 touch_;      /* FT6336U */

public:
    LGFX() {
        {
            auto cfg = bus_.config();
            cfg.spi_host = SPI2_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = FPV_LCD_SPI_HZ;
            cfg.freq_read = 16000000;
            cfg.spi_3wire = false;
            cfg.use_lock = true;
            cfg.dma_channel = SPI_DMA_CH_AUTO;
            cfg.pin_sclk = FPV_PIN_SCLK;
            cfg.pin_mosi = FPV_PIN_MOSI;
            cfg.pin_miso = FPV_PIN_MISO;
            cfg.pin_dc = FPV_PIN_LCD_DC;
            bus_.config(cfg);
            panel_.setBus(&bus_);
        }
        {
            auto cfg = panel_.config();
            cfg.pin_cs = FPV_PIN_LCD_CS;
            cfg.pin_rst = FPV_PIN_LCD_RST;
            cfg.pin_busy = -1;
            cfg.panel_width = 320;
            cfg.panel_height = 480;
            cfg.offset_rotation = 0;
            cfg.readable = false;       /* MISO is not wired */
            cfg.invert = FPV_LCD_INVERT;
            cfg.rgb_order = false;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;     /* the touch is on I2C */
            panel_.config(cfg);
        }
        {
            auto cfg = touch_.config();
            /* reports panel pixels in the panel's own (portrait) frame */
            cfg.x_min = 0;
            cfg.x_max = 319;
            cfg.y_min = 0;
            cfg.y_max = 479;
            cfg.pin_int = -1;
            cfg.pin_rst = FPV_PIN_TOUCH_RST;
            cfg.bus_shared = false;
            cfg.offset_rotation = 0;
            cfg.i2c_port = 0;
            cfg.i2c_addr = FPV_TOUCH_I2C_ADDR;
            cfg.freq = FPV_TOUCH_I2C_HZ;
            cfg.pin_sda = FPV_PIN_TOUCH_SDA;
            cfg.pin_scl = FPV_PIN_TOUCH_SCL;
            touch_.config(cfg);
            panel_.setTouch(&touch_);
        }
        setPanel(&panel_);
    }
};

static LGFX s_lcd;
static Renderer s_ui;
bool s_have_psram;

/* --------------------------------------------------- receiver <-> UI */
struct Request {
    uint32_t gen;
    sweep_plan_t plan;
    int gain;
};

SemaphoreHandle_t s_lock;
TaskHandle_t s_ui_task;
static Request s_req;                       /* UI -> receiver */
static float *s_shared;                     /* receiver -> UI */
static uint32_t s_shared_seq, s_shared_gen;
static int64_t s_shared_t_us;
unsigned s_rx_errors;
volatile int s_bat_mv;               /* latest battery reading */
volatile int s_clip_permille;        /* last sweep: worst hop's saturated samples */
TouchLog s_touch_log[TOUCH_LOG_N];
volatile unsigned s_touch_n;
volatile int s_page_shown, s_hold_shown;
volatile int s_open_wifi = -1;              /* FPV WIFICHECK: group to open */
static volatile bool s_shutdown;            /* receiver -> UI: battery low */

/* ---------------------------------------------------------------- power */
/* Set while sleeping because of a low battery: the next timer wake then
 * waits for FPV_BAT_RESUME_MV (charged) instead of FPV_BAT_BOOT_MV. */
static RTC_DATA_ATTR bool s_low_sleep;

static const gpio_num_t HELD_PINS[] = {
    (gpio_num_t)FPV_PIN_LCD_CS, (gpio_num_t)FPV_PIN_LCD_RST,
#if FPV_PIN_BACKLIGHT >= 0
    (gpio_num_t)FPV_PIN_BACKLIGHT,
#endif
};

static void backlight(bool on) {
#if FPV_PIN_BACKLIGHT >= 0
    gpio_hold_dis((gpio_num_t)FPV_PIN_BACKLIGHT);
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << FPV_PIN_BACKLIGHT;
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level((gpio_num_t)FPV_PIN_BACKLIGHT, on ? FPV_BACKLIGHT_ON : !FPV_BACKLIGHT_ON);
#else
    (void)on;
#endif
}

/* Deep sleep until the next battery check. The LCD must already be asleep;
 * the backlight, the LCD chip select and reset are held while sleeping. */
[[noreturn]] static void power_off() {
    backlight(false);
    /* the chip select and the LCD reset high, so nothing wakes or resets the
     * panel while the pins would otherwise float */
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << FPV_PIN_LCD_CS) | (1ULL << FPV_PIN_LCD_RST);
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level((gpio_num_t)FPV_PIN_LCD_CS, 1);
    gpio_set_level((gpio_num_t)FPV_PIN_LCD_RST, 1);
    for (gpio_num_t p : HELD_PINS) gpio_hold_en(p);
    bat_park();
    s_low_sleep = true;
    esp_sleep_enable_timer_wakeup((uint64_t)FPV_BAT_WAKE_S * 1000000ULL);
    esp_deep_sleep_start();
}

static bool battery_low(int mv, int limit) {
    return FPV_BAT_CUTOFF_MV > 0 && mv >= FPV_BAT_ABSENT_MV && mv < limit;
}

float *s_work;
float *s_psd;
uint32_t *s_scratch;     /* medians: the UI's, or the auto scan's while the video page is up */

/* Between captures, so the ADC never runs during one. */
void check_battery() {
    static int64_t t_bat;
    static int low_reads;
    int64_t now = esp_timer_get_time();
    if (now - t_bat < (int64_t)FPV_BAT_CHECK_MS * 1000) return;
    t_bat = now;
    int mv = bat_read_mv();
    s_bat_mv = mv;
    low_reads = battery_low(mv, FPV_BAT_CUTOFF_MV) ? low_reads + 1 : 0;
    if (low_reads >= FPV_BAT_LOW_READS) {
        s_shutdown = true;                   /* the UI powers off */
        for (;;) vTaskDelay(portMAX_DELAY);
    }
}

static void receiver_loop() {
    sdr_hw_bandwidth(0);                    /* widest analog filter */
    uint32_t gen = 0;
    int gain = -999;
    bool was_raw = false;
    sweep_plan_t plan{};
    for (;;) {
        if (link_service(plan, gain)) {        /* the PC has the radio */
            was_raw = true;
            vTaskDelay(1);
            continue;
        }
        if (s_scan_req) {                      /* the LCD's Wi-Fi page */
            s_scan_req = false;
            s_scan_cancel = false;
            run_wifi_scan();
            s_wifi_used = false;
            was_raw = true;                    /* then retune and set the gain again */
            continue;
        }
        if (s_chlist_open) {                   /* the LCD's channel list */
            run_channel_list();
            was_raw = true;
            continue;
        }
        if (s_video_mhz) {                     /* the LCD's video page */
            run_video(plan);
            was_raw = true;
            continue;
        }
        if (was_raw) {                         /* take it back: our filter and gain */
            was_raw = false;
            sdr_hw_bandwidth(0);
            gain = -999;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_req.gen != gen) { gen = s_req.gen; plan = s_req.plan; }
        int want_gain = s_req.gain;
        xSemaphoreGive(s_lock);
        if (plan.nhops == 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (want_gain != gain) {
            gain = want_gain;
            int gmax = sdr_hw_gain_max();
            sdr_hw_gain(gain < 0 ? -1 : (gain > gmax && gmax > 0 ? gmax : gain));
        }

        /* battery, between sweeps (the ADC never runs during a capture) */
        check_battery();

        sweep_clear(s_work, plan.nbins);
        bool aborted = false;
        unsigned clip_max = 0;
        for (int h = 0; h < plan.nhops; h++) {
            if (__atomic_load_n(&s_req.gen, __ATOMIC_RELAXED) != gen || s_scan_req || s_video_mhz || s_chlist_open) { aborted = true; break; }   /* mode changed / Wi-Fi scan */
            if (link_service(plan, gain)) { aborted = true; was_raw = true; break; }            /* PC took the radio */
            const uint32_t *iq = nullptr;
            if (!sdr_hw_tune((unsigned)plan.lo_mhz[h]) || !sdr_hw_capture(FPV_SAMPLES, &iq)) {
                s_rx_errors++;
                continue;
            }
            unsigned clip = dsp_clipped(iq, FPV_SAMPLES);
            if (clip > clip_max) clip_max = clip;
            dsp_hop_psd(iq, FPV_SAMPLES, s_psd);
            sweep_stitch(&plan, h, s_psd, s_work, FPV_USABLE_MHZ, FPV_DC_KHZ);
            vTaskDelay(1);                       /* let the idle task run */
        }
        if (aborted) continue;
        s_clip_permille = (int)(clip_max * 1000u / FPV_SAMPLES);

        int64_t t_done = esp_timer_get_time();
        if (!s_nolcd) {                         /* NOLCD: the UI does nothing */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            memcpy(s_shared, s_work, sizeof(float) * plan.nbins);
            s_shared_gen = gen;
            s_shared_seq++;
            s_shared_t_us = t_done;
            xSemaphoreGive(s_lock);
            xTaskNotifyGive(s_ui_task);
        }
        if (s_stream) send_sweep(plan, s_work, t_done);
    }
}

/* ------------------------------------------------------------------- UI */
/* Large buffers live on the heap (PSRAM when present): the C5's static
 * sections must end below the modem's capture bank at 0x40820000. */
static UiView *s_viewp;
#define s_view (*s_viewp)
static float *s_avg, *s_hold;
static float *s_ring;          /* FPV_AVG_SWEEPS stored sweeps, SWEEP_MAX_BINS apart */
static an_ring_t s_avg_ring;   /* their exact running mean */
static float s_row_lin[COLS];

struct UiState {
    uint32_t gen = 0;
    uint32_t seen_seq = 0;
    int64_t last_t_us = 0;
    float period_s = 0;
    bool hold_first = true;
    bool row_open = false;
    int64_t row_t_us = 0;
    float wf_top = NAN;
    float search_mhz = 8;
    an_smooth_t smooth[MAX_CH];
    int64_t message_until_us = 0;
    bool wf_dirty = false;        /* waterfall gained a row since drawn */
};
static UiState s_st;

static void reset_measurement() {
    an_ring_reset(&s_avg_ring, s_view.plan.nbins);
    s_st.hold_first = true;
    s_st.row_open = false;
    s_st.row_t_us = 0;
    s_st.last_t_us = 0;            /* the next span sweeps at its own rate */
    s_st.period_s = 0;
    s_st.wf_top = NAN;
    memset(s_st.smooth, 0, sizeof(s_st.smooth));
    s_view.have_data = false;
    s_view.wf_rows = 0;
    s_view.floor_db = NAN;
    for (int i = 0; i < s_view.nch; i++) {
        s_view.ch[i].smoothed = NAN;
        an_meas_clear(&s_view.ch[i].m, (float)s_view.ch[i].nominal_mhz);
    }
}

/* "FPV SPAN" from the PC: overrides the mode until a mode is chosen here. */
struct PcSpan {
    bool active;
    float start, stop;
    int n;
    fpv_channel_t ch[MAX_CH];
};
static PcSpan s_pc;

static void apply_settings() {
    Lineup l = group_lineup(s_set.mode);
    UiChannel grp[MAX_CH];
    for (int i = 0; i < l.n; i++) grp[i].nominal_mhz = l.ch[i].freq_mhz;
    assign_colours(grp, l.n);
    int keep = -1;                           /* 1CH: the one channel of the group shown */
    if (s_pc.active) {
        l.n = s_pc.n;
        for (int i = 0; i < l.n; i++) l.ch[i] = s_pc.ch[i];
    } else if (single_shown()) {
        keep = single_index() < l.n ? single_index() : 0;
    }
    float lo = 1e9f, hi = -1e9f;
    int freqs[MAX_CH];
    s_view.mode = s_pc.active ? MODE_PC : keep >= 0 ? MODE_1CH : (Mode)s_set.mode;
    s_shown_mode = s_view.mode;
    s_view.back_mode = (Mode)s_set.mode;
    s_view.nch = keep >= 0 ? 1 : l.n;
    for (int i = 0; i < s_view.nch; i++) {
        int src = keep >= 0 ? keep : i;
        UiChannel &c = s_view.ch[i];
        memcpy(c.name, l.ch[src].name, sizeof(c.name));
        c.nominal_mhz = l.ch[src].freq_mhz;
        c.color = grp[src].color;
        freqs[i] = c.nominal_mhz;
        lo = fminf(lo, (float)c.nominal_mhz);
        hi = fmaxf(hi, (float)c.nominal_mhz);
    }
    if (s_pc.active) assign_colours(s_view.ch, s_view.nch);
    if (s_pc.active) sweep_plan(&s_view.plan, s_pc.start, s_pc.stop, FPV_STEP_MHZ);
    else sweep_plan(&s_view.plan, lo - FPV_MARGIN_MHZ, hi + FPV_MARGIN_MHZ, FPV_STEP_MHZ);
    s_st.search_mhz = an_auto_search(freqs, s_view.nch, 8.0f);
    s_view.gain = s_set.gain;
    s_view.snr_db = s_set.snr;
    reset_measurement();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req.plan = s_view.plan;
    s_req.gain = s_set.gain;
    s_st.gen = ++s_req.gen;
    xSemaphoreGive(s_lock);
}

static void flash_message(const char *m) {
    s_view.message = m;
    s_st.message_until_us = esp_timer_get_time() + 900000;
}

static void set_gain_now(int gain) {
    s_view.gain = gain;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req.gain = gain;
    xSemaphoreGive(s_lock);
    an_ring_reset(&s_avg_ring, s_view.plan.nbins);   /* new gain: restart the average */
    s_st.hold_first = true;
}

/* Show a group (single < 0) or one of its channels (1CH); leaves PC mode. */
static void choose(Mode group, int single = -1, bool draw = true) {
    s_pc.active = false;
    s_set.mode = group;
    if (single >= 0) s_set.single = (uint8_t)(single | SINGLE_ON);
    else s_set.single &= (uint8_t)~SINGLE_ON;
    apply_settings();
    if (draw) s_ui.draw_all(s_view);
    settings_save();
}

/* Main screen taps (the setup screen and the lists are handled in ui_task). */
static void on_hit(Hit hit) {
    if (hit >= HIT_CARD0 && hit < HIT_CARD0 + s_view.nch) {   /* zoom into that channel */
        choose((Mode)s_set.mode, hit - HIT_CARD0);
        return;
    }
    switch (hit) {
    case HIT_BACK:                       /* 1CH -> its group */
        choose((Mode)s_set.mode);
        return;
    case HIT_HOLD:
        s_view.hold_on = !s_view.hold_on;
        s_st.hold_first = true;
        return;
    case HIT_CH_PREV:
    case HIT_CH_NEXT: {
        int n;                           /* step within the group */
        group_names(s_set.mode, &n);
        int step = hit == HIT_CH_NEXT ? 1 : n - 1;
        choose((Mode)s_set.mode, (single_index() + step) % n);
        return;
    }
    default:
        return;
    }
}

/* ---------------------------------------------------------- setup screen */
static Settings s_edit;          /* what the setup screen shows / edits */

static SetupView setup_view() {
    SetupView sv;
    sv.gain = s_edit.gain;
    sv.snr_db = s_edit.snr;
    sv.bat_mv = s_bat_mv;
    sv.sweeps_per_s = s_view.sweeps_per_s;
    sv.floor_db = s_view.floor_db;
    sv.clip_permille = s_clip_permille;
    sv.rx_errors = s_rx_errors;
    sv.rot180 = s_edit.rot180;
    sv.fixed_scale = s_edit.fixed_scale;
    sv.half_lines = s_edit.half_lines;
    return sv;
}

/* Returns true when the setup screen closes. */
static bool on_setup_hit(SetupHit h) {
    switch (h) {
    case SH_GAIN_DOWN:          /* AGC -> 60 -> ... -> 0 */
        s_edit.gain = s_edit.gain < 0 ? FPV_GAIN_MAX : (s_edit.gain > 0 ? s_edit.gain - 1 : 0);
        break;
    case SH_GAIN_UP:            /* ... -> 60 -> AGC */
        if (s_edit.gain >= 0) s_edit.gain = s_edit.gain >= FPV_GAIN_MAX ? -1 : s_edit.gain + 1;
        break;
    case SH_SNR_DOWN: if (s_edit.snr > FPV_SNR_MIN_DB) s_edit.snr--; break;
    case SH_SNR_UP: if (s_edit.snr < FPV_SNR_MAX_DB) s_edit.snr++; break;
    case SH_ROTATE:             /* at once (and saved), so the next press lands where it is drawn */
        s_edit.rot180 = s_set.rot180 = !s_set.rot180;
        settings_save();
        s_lcd.setRotation(lcd_rotation());
        break;
    case SH_SCALE:              /* at once (and saved), like ROTATE 180 */
        s_edit.fixed_scale = s_set.fixed_scale = !s_set.fixed_scale;
        settings_save();
        break;
    case SH_LINES:              /* at once (and saved): the video page follows */
        s_edit.half_lines = s_set.half_lines = !s_set.half_lines;
        settings_save();
        break;
    case SH_DONE: {
        bool regain = s_edit.gain != s_set.gain;
        s_set.gain = s_edit.gain;
        s_set.snr = s_edit.snr;
        settings_save();
        s_view.snr_db = s_set.snr;
        if (regain) set_gain_now(s_set.gain);
        return true;
    }
    default: break;
    }
    s_ui.draw_setup(setup_view());
    return false;
}

/* --------------------------------------------------------------- mode list */
static ModesView modes_view() {
    ModesView mv;
    for (int r = 0; r < GROUP_COUNT; r++) mv.row[r] = group_info(GROUP_ORDER[r]);
    mv.current = s_pc.active ? MODE_PC : (Mode)s_set.mode;
    return mv;
}

/* -------------------------------------------------------------- video page */
static VideoView video_view(int mhz, bool hold, float rate) {
    VideoView w{};
    w.autoscan = s_set.autoscan;
    w.scan = s_video_scan;
    if (w.scan > 0) mhz = w.scan;            /* the one being checked */
    Lineup l = group_lineup(s_set.mode);
    fpv_channel_label(mhz, w.name, sizeof(w.name));
    int best = 4;                            /* the group's own within 3 MHz, else the nearest of all */
    for (int i = 0; i < l.n; i++) {
        int d = l.ch[i].freq_mhz > mhz ? l.ch[i].freq_mhz - mhz : mhz - l.ch[i].freq_mhz;
        if (d < best) { best = d; memcpy(w.name, l.ch[i].name, sizeof(w.name)); }
    }
    w.mhz = mhz;
    w.sync = (int)s_vid->state;
    w.pal = s_vid->pal;
    w.inverted = s_vid->inverted;
    w.hold = hold;
    w.pictures_per_s = rate;
    w.gain = s_video_gain;
    w.clip_permille = s_vid->clip_permille;
    return w;
}

/* The group's next channel up from mhz, around to the lowest. */
static int video_next_channel(int mhz) {
    Lineup l = group_lineup(s_set.mode);
    int up = 0, low = 0;
    for (int i = 0; i < l.n; i++) {
        int f = l.ch[i].freq_mhz;
        if (!low || f < low) low = f;
        if (f > mhz + 3 && (!up || f < up)) up = f;
    }
    return up ? up : low;
}

/* The group's channel below mhz (more than 3 MHz down), round to the top. */
static int video_prev_channel(int mhz) {
    Lineup l = group_lineup(s_set.mode);
    int down = 0, high = 0;
    for (int i = 0; i < l.n; i++) {
        int f = l.ch[i].freq_mhz;
        if (f > high) high = f;
        if (f < mhz - 3 && f > down) down = f;
    }
    return down ? down : high;
}

static void clear_all() {
    reset_measurement();
    flash_message("cleared");
}

/* Fold the newest sweep into the view. Called with s_lock held. */
static void ingest_locked(int64_t t_us) {
    const int nb = s_view.plan.nbins;
    float dt = s_st.last_t_us ? (float)(t_us - s_st.last_t_us) * 1e-6f : 0.0f;
    s_st.last_t_us = t_us;
    if (dt > 0.0005f && dt < 5.0f)
        s_st.period_s = s_st.period_s > 0 ? s_st.period_s + 0.1f * (dt - s_st.period_s) : dt;

    /* store this sweep in the ring and average the ones held */
    an_ring_push(&s_avg_ring, s_shared, s_avg);
    if (s_view.hold_on) {
        an_peak_hold(s_hold, s_shared, nb, s_st.hold_first);
        s_st.hold_first = false;
    }
    an_columns_db(s_shared, nb, COLS, s_view.col_raw);
    an_columns_lin(s_shared, nb, COLS, s_view.col_avg);   /* scratch: raw lin */

    /* waterfall: one row per FPV_WF_ROW_MS holding the peak of its sweeps */
    if (!s_st.row_open) {
        memcpy(s_row_lin, s_view.col_avg, sizeof(s_row_lin));
        s_st.row_open = true;
        if (!s_st.row_t_us) s_st.row_t_us = t_us;
    } else {
        for (int x = 0; x < COLS; x++)
            if (dsp_valid(s_view.col_avg[x]) && (!dsp_valid(s_row_lin[x]) || s_view.col_avg[x] > s_row_lin[x]))
                s_row_lin[x] = s_view.col_avg[x];
    }
    if (t_us - s_st.row_t_us >= (int64_t)FPV_WF_ROW_MS * 1000) {
        s_view.wf_head = (s_view.wf_head + 1) % WF_H;
        for (int x = 0; x < COLS; x++)
            s_view.wf[s_view.wf_head][x] = wf_code(dsp_valid(s_row_lin[x]) ? dsp_db(s_row_lin[x]) : -128.0f);
        if (s_view.wf_rows < WF_H) s_view.wf_rows++;
        s_st.wf_dirty = true;
        s_st.row_t_us = t_us;
        s_st.row_open = false;
    }
    an_columns_db(s_avg, nb, COLS, s_view.col_avg);
    if (s_view.hold_on) an_columns_db(s_hold, nb, COLS, s_view.col_hold);
}

static void measure_and_level() {
    an_params_t prm;
    an_default_params(&prm);
    prm.search_mhz = s_st.search_mhz;
    prm.min_snr_db = (float)s_set.snr;
    float floor_db = an_floor_db(s_avg, s_view.plan.nbins, s_scratch);
    s_view.floor_db = floor_db;
    float top = floor_db;
    for (int i = 0; i < s_view.nch; i++) {
        UiChannel &c = s_view.ch[i];
        an_measure(s_avg, &s_view.plan, (float)c.nominal_mhz, &prm, floor_db, &c.m);
        c.smoothed = an_smooth(&s_st.smooth[i], &c.m, FPV_SMOOTH);
        if (c.m.peak_db == c.m.peak_db && c.m.peak_db > top) top = c.m.peak_db;
    }
    if (floor_db == floor_db) {
        /* spectrum: floor - 8 .. max(top + 8, floor + 30), eased */
        float lo = floor_db - 8.0f, hi = fmaxf(top + 8.0f, floor_db + 30.0f);
        if (!s_view.have_data) { s_view.y_lo = lo; s_view.y_hi = hi; }
        else { s_view.y_lo += 0.3f * (lo - s_view.y_lo); s_view.y_hi += 0.3f * (hi - s_view.y_hi); }
        /* waterfall: floor - 3 .. max(loudest + 3, floor + 25), loudest eased */
        float loud = -1e9f;
        for (int x = 0; x < COLS; x++)
            if (s_view.col_raw[x] == s_view.col_raw[x] && s_view.col_raw[x] > loud) loud = s_view.col_raw[x];
        if (loud > -1e8f) s_st.wf_top = s_st.wf_top == s_st.wf_top ? s_st.wf_top + 0.2f * (loud - s_st.wf_top) : loud;
        s_view.wf_lo = floor_db - 3.0f;
        s_view.wf_hi = fmaxf(s_st.wf_top + 3.0f, floor_db + 25.0f);
    }
    if (s_set.fixed_scale) {
        /* FIXED SCALE: the same range for both, whatever the floor and peaks */
        s_view.y_lo = s_view.wf_lo = (float)FPV_FIXED_LO_DB;
        s_view.y_hi = s_view.wf_hi = (float)FPV_FIXED_HI_DB;
    }
    s_view.sweeps_per_s = s_st.period_s > 0 ? 1.0f / s_st.period_s : 0.0f;
    s_view.bat_mv = s_bat_mv;
    s_view.clip_permille = s_clip_permille;
    s_view.have_data = true;
}

/* Settings sent over USB ("FPV MODE/CH/GAIN/SNR/SPAN"). True if any. */
static bool apply_pc_commands() {
    fpv_cmd_t c;
    bool any = false;
    while (xQueueReceive(s_pc_q, &c, 0) == pdTRUE) {
        if (c.kind != FC_AUTOSCAN) any = true;       /* that one redraws nothing but its button */
        switch (c.kind) {
        case FC_MODE:                    /* a group, or 1CH within the current one */
            s_pc.active = false;
            if (c.ival == MODE_1CH) s_set.single |= SINGLE_ON;
            else { s_set.mode = (uint8_t)c.ival; s_set.single = 0; }
            apply_settings();
            break;
        case FC_CH:                      /* index in the current group */
            s_set.single = (uint8_t)(c.ival | (s_set.single & SINGLE_ON));
            if (single_shown() && !s_pc.active) apply_settings();
            break;
        case FC_GAIN:
            s_set.gain = (int8_t)c.ival;
            set_gain_now(s_set.gain);
            break;
        case FC_AUTOSCAN:
            s_set.autoscan = (uint8_t)c.ival;
            break;
        case FC_SNR:
            s_set.snr = (uint8_t)c.ival;
            s_view.snr_db = s_set.snr;
            break;
        case FC_SPAN:
            s_pc.active = true;
            s_pc.start = c.start;
            s_pc.stop = c.stop;
            s_pc.n = c.nch;
            for (int i = 0; i < c.nch; i++) s_pc.ch[i] = c.ch[i];
            apply_settings();
            break;
        default:
            break;
        }
        if (c.kind != FC_SPAN) settings_save();
    }
    return any;
}

/* ---------------------------------------------------------------- UI task */
/* What is on the LCD: the monitor, or a full-screen page over it. */
enum Page { PG_MAIN, PG_SETUP, PG_MODES, PG_WIFI, PG_VIDEO, PG_CHANNELS };

/* This round's touch: a press acts once; long presses and held steppers go
 * by time. */
struct Touch {
    bool down, press, release;
    int x, y;
};

/* The UI task's state between rounds. */
struct UiTask {
    Page page = PG_MAIN;
    bool touching = false, long_done = false;
    int64_t touch_t0 = 0, t_repeat = 0;
    Hit touch_hit = HIT_NONE;
    int press_x = 0, press_y = 0;        /* where the press on the main screen began */
    SetupHit setup_touch = SH_NONE;
    bool raw_prev = false;               /* FPV TOUCH?: the press being logged */
    int64_t raw_t0 = 0;
    TouchLog *cur = nullptr;
    bool raw_shown = false;              /* the "PC is using the receiver" banner */
    bool lcd_off = false;                /* FPV NOLCD in effect */
    uint32_t wifi_drawn = 0;             /* s_scan_ver on the screen */
    uint32_t chlist_drawn = 0;           /* s_chlist_ver on the screen */
    int chlist_back = 0;                 /* the list's CLOSE: back to this channel's video, 0 main */
    /* Partial updates: the SPI transfer is most of the drawing cost, and the
     * CPU waits for it. Spectrum at most 10/s, waterfall when it gains a row,
     * readouts 4/s, header once a second or when a setting changes. */
    int64_t t_spec = 0, t_ro = 0, t_hdr = 0;
    bool spec_pending = false;           /* a sweep not yet on the screen */
    /* the video page */
    bool video_hold = false;
    float video_rate = 0;                /* pictures a second, shown */
    unsigned video_seen = 0;
    int64_t t_vstat = 0, t_vpic = 0;
    uint8_t auto_shown = 0;              /* AUTO as drawn (here, or FPV AUTOSCAN) */
    int scan_shown = 0, mhz_shown = 0;
};
static UiTask s_u;

static void draw_all_now(int64_t now) {
    s_ui.draw_frame(s_view);
    s_u.t_spec = s_u.t_ro = s_u.t_hdr = now;
    s_st.wf_dirty = false;
}

static void back_to_main(int64_t now) {
    s_u.page = PG_MAIN;
    s_chlist_open = false;
    s_video_mhz = 0;                     /* the receiver goes back to sweeping */
    s_lcd.fillScreen(TFT_BLACK);
    s_ui.draw_axis(s_view);
    draw_all_now(now);
}

static void draw_wifi_page() {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_scan_view, s_scan, sizeof(*s_scan_view));
    s_u.wifi_drawn = s_scan_ver;
    xSemaphoreGive(s_lock);
    s_ui.draw_wifi(*s_scan_view);
}

/* A group's Wi-Fi check: the channels to listen to are shown at once, the
 * receiver then goes through them. */
static void open_wifi(Mode group) {
    s_u.page = PG_WIFI;
    s_scan_group = group;
    s_scan_cancel = false;
    s_scan_req = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    scan_prepare(s_scan_group);
    xSemaphoreGive(s_lock);
    draw_wifi_page();
}

/* The picture black: the old channel's picture goes at once (CH< / CH>). */
static void video_blank() {
    s_ui_drawing = 1;                        /* the receiver copies no picture now */
    while (s_vid_copying) vTaskDelay(1);
    memset(s_vid_front, 0, VID_W * VID_H);
    s_frame_new = 0;
    s_lcd.startWrite();
    for (int y = 0; y < VID_H; y++) s_ui.draw_video_row(s_vid_front + y * VID_W, y);
    s_lcd.endWrite();
    s_ui_drawing = 0;
}

static void open_video(int mhz, int64_t now) {
    if (!video_alloc()) {
        flash_message("no memory for video");
        return;
    }
    s_chlist_open = false;
    s_u.page = PG_VIDEO;
    s_video_hold = s_u.video_hold = false;
    s_u.video_rate = 0;
    s_u.video_seen = 0;
    s_u.t_vstat = s_u.t_vpic = now;
    s_video_mhz = mhz;                   /* the receiver starts */
    s_lcd.fillScreen(TFT_BLACK);
    s_ui.draw_video(video_view(mhz, false, 0));
    memset(s_vid_front, 0, VID_W * VID_H);
}

static void draw_chlist_page(bool all) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_chlist_prev, s_chlist_view, sizeof(*s_chlist_prev));
    memcpy(s_chlist_view, s_chlist, sizeof(*s_chlist_view));
    s_u.chlist_drawn = s_chlist_ver;
    xSemaphoreGive(s_lock);
    s_ui.draw_channel_list(*s_chlist_view, all ? nullptr : s_chlist_prev);
}

/* The channel list; CLOSE goes back to back_mhz's video (0: the main screen). */
static void open_chlist(int back_mhz) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_chlist, 0, sizeof(*s_chlist));   /* all grey until the first sweep */
    for (int i = 0; i < CHLIST_N; i++) s_chlist->mhz[i] = (int16_t)chlist_mhz(i);
    xSemaphoreGive(s_lock);
    s_u.page = PG_CHANNELS;
    s_u.chlist_back = back_mhz;
    s_chlist_open = true;                     /* first, so the receiver goes to the list */
    s_video_mhz = 0;
    draw_chlist_page(true);
}

/* The LCD up, the splash, then the monitor. */
static void ui_start() {
    s_lcd.init();
    backlight(true);
    s_lcd.setRotation(lcd_rotation());
    s_lcd.fillScreen(TFT_BLACK);

    draw_splash(s_lcd);
    forget_touch_cal();
    vTaskDelay(pdMS_TO_TICKS(1500));

    if (!s_ui.begin(&s_lcd, s_have_psram)) {
        s_lcd.fillScreen(TFT_BLACK);
        s_lcd.setTextColor(TFT_RED, TFT_BLACK);
        char b[64];
        snprintf(b, sizeof(b), "out of memory (free %u / %u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        s_lcd.drawString(b, SCR_W / 2, SCR_H / 2);
        for (;;) vTaskDelay(portMAX_DELAY);
    }
    s_lcd.fillScreen(TFT_BLACK);
    apply_settings();
    s_ui.draw_all(s_view);
}

/* The receiver saw a flat battery (and stopped): say so, then sleep. */
[[noreturn]] static void shut_down() {
    char b[48];
    int mv = s_bat_mv;
    s_lcd.fillScreen(TFT_BLACK);
    s_lcd.setFont(&fonts::Font4);
    s_lcd.setTextDatum(textdatum_t::middle_center);
    s_lcd.setTextColor(TFT_RED, TFT_BLACK);
    snprintf(b, sizeof(b), "Battery low  %d.%02d V", mv / 1000, (mv % 1000) / 10);
    s_lcd.drawString(b, SCR_W / 2, SCR_H / 2 - 16);
    s_lcd.setFont(&fonts::Font2);
    s_lcd.setTextColor(TFT_WHITE, TFT_BLACK);
    s_lcd.drawString("shutting down - charge to restart", SCR_W / 2, SCR_H / 2 + 16);
    vTaskDelay(pdMS_TO_TICKS(3000));
    s_lcd.sleep();
    power_off();
}

/* FPV NOLCD: panel asleep, backlight off, no processing; a tap (or FPV LCD /
 * the end of the stream) brings it back. True while it is off. */
static bool lcd_sleep_tick(int64_t now) {
    if (s_nolcd != s_u.lcd_off) {
        s_u.lcd_off = s_nolcd;
        if (s_u.lcd_off) {
            s_chlist_open = false;
            s_video_mhz = 0;
            s_lcd.fillScreen(TFT_BLACK);
            backlight(false);
            s_lcd.sleep();
        } else {
            s_lcd.wakeup();
            backlight(true);
            s_u.page = PG_MAIN;
            s_lcd.fillScreen(TFT_BLACK);
            reset_measurement();
            s_ui.draw_axis(s_view);
            s_ui.draw_frame(s_view);
            s_u.t_spec = s_u.t_ro = s_u.t_hdr = now;
        }
    }
    if (!s_u.lcd_off) return false;
    apply_pc_commands();                     /* still take settings, draw nothing */
    int32_t tx, ty;
    if (s_lcd.getTouch(&tx, &ty)) {
        s_nolcd = false;                     /* woken by hand */
        s_u.touching = true;                 /* this tap does nothing else */
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    return true;
}

/* Settings from the PC; a list on the screen is stale then. */
static void pc_settings_tick(int64_t now) {
    if (!apply_pc_commands()) return;
    if (s_u.page == PG_SETUP) {
        s_edit = s_set;
        s_ui.draw_setup(setup_view());
    } else if (s_u.page != PG_MAIN) {
        s_scan_cancel = true;
        back_to_main(now);
    } else {
        s_ui.draw_all(s_view);
        s_u.t_spec = s_u.t_ro = s_u.t_hdr = now;
    }
}

/* The PC drives the radio with raw I/Q: say so on the plot. */
static void raw_banner_tick() {
    if (s_raw == s_u.raw_shown) return;
    s_u.raw_shown = s_raw;
    s_view.message = s_u.raw_shown ? "PC is using the receiver (I/Q)" : nullptr;
    s_st.message_until_us = s_u.raw_shown ? INT64_MAX : 0;
    if (s_u.page == PG_MAIN) s_ui.draw_spectrum(s_view);
}

/* Diagnostics (FPV TOUCH?): every press, where and how long; and the page. */
static void log_touch(bool raw, int x, int y, int64_t now) {
    if (raw && !s_u.raw_prev) {
        s_u.raw_t0 = now;
        s_u.cur = &s_touch_log[s_touch_n % TOUCH_LOG_N];
        s_u.cur->ms = (uint32_t)(now / 1000);
        s_u.cur->x = (int16_t)x;
        s_u.cur->y = (int16_t)y;
        s_u.cur->page = (uint8_t)s_u.page;
        s_u.cur->dur_ms = 0;
        s_touch_n = s_touch_n + 1;
    }
    if (s_u.cur && raw) {
        int64_t d = (now - s_u.raw_t0) / 1000;
        s_u.cur->dur_ms = (uint16_t)(d > 65535 ? 65535 : d);
    }
    s_u.raw_prev = raw;
    s_page_shown = s_u.page;
    s_hold_shown = s_view.hold_on;
}

/* Pages the PC asks for: FPV WIFICHECK, FPV VIDEO. */
static void pc_pages_tick(int64_t now) {
    if (s_open_wifi >= 0 && s_u.page == PG_MAIN) {
        Mode group = (Mode)s_open_wifi;
        s_open_wifi = -1;
        open_wifi(group);
    }
    if (s_open_chlist >= 0) {
        int open = s_open_chlist;
        s_open_chlist = -1;
        if (s_u.page == PG_WIFI) s_scan_cancel = true;
        if (open && s_u.page != PG_CHANNELS) open_chlist(s_u.page == PG_VIDEO ? s_video_mhz : 0);
        else if (!open && s_u.page == PG_CHANNELS) back_to_main(now);
    }
    if (s_open_video >= 0) {
        int mhz = s_open_video;
        s_open_video = -1;
        if (s_u.page == PG_WIFI) s_scan_cancel = true;
        if (mhz) open_video(mhz, now);
        else if (s_u.page == PG_VIDEO) back_to_main(now);
    }
}

/* The video page. True: it closed (nothing more this round). */
static bool video_page_tick(const Touch &t, int64_t now) {
    int mhz = s_video_mhz;
    VideoHit h = VH_NONE;
    if (t.press) {
        s_u.touch_t0 = s_u.t_repeat = now;
        h = video_hit(t.x, t.y);
        s_u.touch_hit = HIT_NONE;
    }
    if (h == VH_CLOSE || !mhz) {             /* !mhz: the PC took the radio */
        back_to_main(now);
        return true;
    }
    if (h == VH_LIST) {
        open_chlist(mhz);
        return true;
    }
    int to = h == VH_CH_PREV ? video_prev_channel(mhz) : h == VH_CHANNEL ? video_next_channel(mhz) : mhz;
    if (to < FPV_VIDEO_MIN_MHZ) to = FPV_VIDEO_MIN_MHZ;
    if (to > FPV_VIDEO_MAX_MHZ) to = FPV_VIDEO_MAX_MHZ;
    if (to != mhz) {
        s_video_mhz = to;
        s_u.video_rate = 0;
        s_u.video_seen = 0;
        s_u.t_vpic = now;
        video_blank();                       /* pictures come from the new channel only */
    }
    if (h == VH_HOLD) {
        s_video_hold = s_u.video_hold = !s_u.video_hold;
        s_ui.draw_video(video_view(to, s_u.video_hold, s_u.video_rate));
        s_frame_new = 1;
    }
    if (h == VH_AUTO) {
        s_set.autoscan = !s_set.autoscan;
        settings_save();
    }
    if (s_u.auto_shown != s_set.autoscan) {
        s_u.auto_shown = s_set.autoscan;
        s_ui.draw_video(video_view(to, s_u.video_hold, s_u.video_rate));
        s_frame_new = 1;
    }
    unsigned pics = s_vid->pictures;
    if (pics < s_u.video_seen) { s_u.video_seen = pics; s_u.t_vpic = now; }
    if (pics > s_u.video_seen && now - s_u.t_vpic >= 1000000) {
        s_u.video_rate = (float)(pics - s_u.video_seen) * 1e6f / (float)(now - s_u.t_vpic);
        s_u.video_seen = pics;
        s_u.t_vpic = now;
    }
    if (to != s_u.mhz_shown || s_video_scan != s_u.scan_shown || now - s_u.t_vstat >= 500000) {
        s_u.t_vstat = now;
        s_u.scan_shown = s_video_scan;
        s_u.mhz_shown = to;
        s_ui.draw_video_status(video_view(to, s_u.video_hold, s_u.video_rate));
    }
    if (!s_u.video_hold) {
        /* a whole new picture at once */
        s_ui_drawing = 1;
        if (!s_vid_copying && s_frame_new) {
            s_frame_new = 0;
            s_lcd.startWrite();
            for (int y = 0; y < VID_H; y++) s_ui.draw_video_row(s_vid_front + y * VID_W, y);
            s_lcd.endWrite();
        }
        s_ui_drawing = 0;
    }
    return false;
}

/* The setup screen: act on press, repeat steppers while held. */
static void setup_page_tick(const Touch &t, int64_t now) {
    bool close = false;
    if (t.press) {
        s_u.touch_t0 = s_u.t_repeat = now;
        s_u.setup_touch = setup_hit(t.x, t.y);
        close = on_setup_hit(s_u.setup_touch);
    } else if (t.down && setup_repeats(s_u.setup_touch) && now - s_u.touch_t0 > 500000 &&
               now - s_u.t_repeat > 120000) {
        s_u.t_repeat = now;
        close = on_setup_hit(s_u.setup_touch);
    }
    if (close) back_to_main(now);
}

static void wifi_page_tick(const Touch &t, int64_t now) {
    if (t.press) {
        int i = wifi_hit(t.x, t.y);
        if (i == PICK_CLOSE) {
            s_scan_cancel = true;                /* the receiver goes back to sweeping */
            back_to_main(now);
        } else if (i == PICK_RESCAN) {
            if (s_scan_view->running) s_scan_cancel = true;
            else s_scan_req = true;
        }
    }
    if (s_u.page == PG_WIFI && s_scan_ver != s_u.wifi_drawn) draw_wifi_page();
}

/* The channel list: a lit channel opens its video. */
static void chlist_page_tick(const Touch &t, int64_t now) {
    if (!s_chlist_open) {                         /* the PC took the radio */
        back_to_main(now);
        return;
    }
    if (t.press) {
        int i = chlist_hit(t.x, t.y);
        if (i == PICK_CLOSE) {
            if (s_u.chlist_back) open_video(s_u.chlist_back, now);
            else back_to_main(now);
            return;
        }
        if (i >= 0 && s_chlist_view->snr_db[i] > 0) {
            open_video(s_chlist_view->mhz[i], now);
            return;
        }
    }
    if (s_chlist_ver != s_u.chlist_drawn) draw_chlist_page(false);
}

/* The mode list: a group, or that group's Wi-Fi check. */
static void modes_page_tick(const Touch &t, int64_t now) {
    if (!t.press) return;
    bool wifi = false;
    int i = modes_hit(t.x, t.y, &wifi);
    if (i == PICK_CLOSE) {
        back_to_main(now);
    } else if (i == PICK_ALLCH) {
        open_chlist(0);
    } else if (i >= 0 && wifi) {
        open_wifi(GROUP_ORDER[i]);
    } else if (i >= 0) {
        choose(GROUP_ORDER[i], -1, false);
        back_to_main(now);
    }
}

/* The main screen's touch. A short tap on the spectrum or the waterfall (any
 * view) shows the picture of what is there, a long press clears; a group's
 * card zooms into its channel. */
static void main_page_touch(const Touch &t, int64_t now) {
    if (t.press) {
        s_u.long_done = false;
        s_u.touch_t0 = now;
        s_u.touch_hit = hit_test(s_view, t.x, t.y);
        s_u.press_x = t.x;
        s_u.press_y = t.y;
        if (s_u.touch_hit == HIT_SETUP) {
            s_u.page = PG_SETUP;
            s_edit = s_set;
            s_ui.draw_setup(setup_view());
        } else if (s_u.touch_hit == HIT_MODE) {
            s_u.page = PG_MODES;
            s_ui.draw_modes(modes_view());
        } else {
            if (s_u.touch_hit != HIT_PLOT) on_hit(s_u.touch_hit);
            draw_all_now(now);
        }
    } else if (t.down && s_u.touch_hit == HIT_PLOT && !s_u.long_done && now - s_u.touch_t0 > 800000) {
        s_u.long_done = true;
        clear_all();
        draw_all_now(now);
    } else if (t.release) {
        if (s_u.touch_hit == HIT_PLOT && !s_u.long_done) {
            int mhz = plot_mhz(s_view, s_u.press_x, s_u.press_y);
            if (mhz >= FPV_VIDEO_MIN_MHZ && mhz <= FPV_VIDEO_MAX_MHZ) open_video(mhz, now);
        }
        s_u.touch_hit = HIT_NONE;
    }
}

/* The newest sweep into the view (on every page), and the main screen's
 * partial redraws. */
static void spectrum_tick(bool fresh, int64_t now) {
    bool spec_due = false;
    if (s_view.message && now > s_st.message_until_us) {
        s_view.message = nullptr;
        spec_due = true;                          /* take the overlay off */
    }
    if (fresh) {
        bool got = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_shared_gen == s_st.gen && s_shared_seq != s_st.seen_seq) {
            s_st.seen_seq = s_shared_seq;
            ingest_locked(s_shared_t_us);
            got = true;
        }
        xSemaphoreGive(s_lock);
        if (got) {
            measure_and_level();
            s_u.spec_pending = true;
        }
    }
    if (s_u.spec_pending && now - s_u.t_spec >= 100000) spec_due = true;
    if (s_u.page != PG_MAIN) return;              /* keep measuring, draw nothing */
    if (spec_due) { s_ui.draw_spectrum(s_view); s_u.t_spec = now; s_u.spec_pending = false; }
    if (s_st.wf_dirty) { s_ui.draw_waterfall(s_view); s_st.wf_dirty = false; }
    if (s_view.have_data && now - s_u.t_ro >= 250000) { s_ui.draw_readouts(s_view); s_u.t_ro = now; }
    if (now - s_u.t_hdr >= 1000000) { s_ui.draw_header(s_view); s_u.t_hdr = now; }
}

static void ui_task(void *) {
    ui_start();
    for (;;) {
        bool fresh = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15)) > 0;
        if (s_shutdown) shut_down();
        int64_t now0 = esp_timer_get_time();
        if (lcd_sleep_tick(now0)) continue;
        pc_settings_tick(now0);
        raw_banner_tick();

        int32_t tx = 0, ty = 0;
        bool raw = s_lcd.getTouch(&tx, &ty);
        int64_t now = esp_timer_get_time();
        log_touch(raw, (int)tx, (int)ty, now);
        const Touch t = {raw, raw && !s_u.touching, !raw && s_u.touching, (int)tx, (int)ty};
        s_u.touching = raw;
        pc_pages_tick(now);
        switch (s_u.page) {
        case PG_VIDEO:
            if (video_page_tick(t, now)) continue;
            break;
        case PG_SETUP: setup_page_tick(t, now); break;
        case PG_WIFI: wifi_page_tick(t, now); break;
        case PG_MODES: modes_page_tick(t, now); break;
        case PG_CHANNELS: chlist_page_tick(t, now); break;
        case PG_MAIN: main_page_touch(t, now); break;
        }
        spectrum_tick(fresh, now);
    }
}


void *big_alloc(size_t bytes, bool internal) {
    void *p = nullptr;
    if (!internal && s_have_psram) p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
}

static void halt(const char *what) {
    /* Before the LCD is up: report on the USB console and stop. */
    printf("fpv monitor: %s (internal free %u, psram free %u)\n", what,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    for (;;) vTaskDelay(portMAX_DELAY);
}

static void alloc_buffers() {
    s_have_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    /* hot paths (FFT, per-hop spectrum) stay in internal SRAM */
    if (!dsp_init()) halt("no memory for the FFT");
    s_psd = (float *)big_alloc(sizeof(float) * DSP_NFFT, true);
    s_work = (float *)big_alloc(sizeof(float) * SWEEP_MAX_BINS, true);
    s_shared = (float *)big_alloc(sizeof(float) * SWEEP_MAX_BINS);
    s_avg = (float *)big_alloc(sizeof(float) * SWEEP_MAX_BINS);
    s_hold = (float *)big_alloc(sizeof(float) * SWEEP_MAX_BINS);
    s_scratch = (uint32_t *)big_alloc(sizeof(uint32_t) * SWEEP_MAX_BINS);
    s_ring = (float *)big_alloc(sizeof(float) * SWEEP_MAX_BINS * FPV_AVG_SWEEPS);   /* 92 KB */
    if (!link_init()) halt("out of memory (USB link)");
    if (!wifi_scan_init()) halt("no memory for the Wi-Fi page");
    if (!chlist_init()) halt("no memory for the channel list");
    uint64_t *sum = (uint64_t *)big_alloc(sizeof(uint64_t) * SWEEP_MAX_BINS, true);
    uint8_t *cnt = (uint8_t *)big_alloc(SWEEP_MAX_BINS, true);
    void *v = big_alloc(sizeof(UiView));
    if (!s_psd || !s_work || !s_shared || !s_avg || !s_hold || !s_scratch || !s_ring || !sum || !cnt || !v)
        halt("out of memory");
    an_ring_init(&s_avg_ring, s_ring, sum, cnt, FPV_AVG_SWEEPS, SWEEP_MAX_BINS);
    s_viewp = new (v) UiView();
}
}  // namespace fpv

/* Before the radio starts: refuse to run on a flat battery. After a
 * low-battery shutdown the timer wakes us every FPV_BAT_WAKE_S; we go back to
 * sleep without touching the LCD until the battery has been charged. */
extern "C" void fpv_monitor_early(void) {
    using namespace fpv;
    for (gpio_num_t p : HELD_PINS) gpio_hold_dis(p);
    bool timer_wake = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
    int need = (timer_wake && s_low_sleep) ? FPV_BAT_RESUME_MV : FPV_BAT_BOOT_MV;
    if (!bat_init()) { s_low_sleep = false; return; }
    int mv = bat_read_mv();
    s_bat_mv = mv;
    if (!battery_low(mv, need)) { s_low_sleep = false; return; }
    if (!timer_wake) {
        /* power-on or reset: say why, then sleep */
        char b[48];
        s_lcd.init();
        s_lcd.setRotation(FPV_LCD_ROTATION);
        backlight(true);
        s_lcd.fillScreen(TFT_BLACK);
        s_lcd.setFont(&fonts::Font4);
        s_lcd.setTextDatum(textdatum_t::middle_center);
        s_lcd.setTextColor(TFT_RED, TFT_BLACK);
        snprintf(b, sizeof(b), "Battery low  %d.%02d V", mv / 1000, (mv % 1000) / 10);
        s_lcd.drawString(b, SCR_W / 2, SCR_H / 2 - 16);
        s_lcd.setFont(&fonts::Font2);
        s_lcd.setTextColor(TFT_WHITE, TFT_BLACK);
        s_lcd.drawString("charge the battery", SCR_W / 2, SCR_H / 2 + 16);
        vTaskDelay(pdMS_TO_TICKS(3000));
        s_lcd.sleep();
    }
    power_off();
}

extern "C" void fpv_monitor_main(void) {
    using namespace fpv;
    alloc_buffers();
    s_lock = xSemaphoreCreateMutex();
    settings_load();
    s_req.gain = s_set.gain;
    xTaskCreate(ui_task, "fpv_ui", 8192, nullptr, FPV_UI_PRIO, &s_ui_task);
    receiver_loop();
}
