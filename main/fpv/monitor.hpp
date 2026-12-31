/* Shared by the monitor's parts (namespace fpv, internal):
 *   monitor.cpp      the UI task, the receiver's sweep loop, power, buffers
 *   settings.cpp     the saved settings and the groups' channels
 *   fpv_command.cpp  the USB link: FPV commands, SWEEP frames, the PC's lease
 *   wifi_scan.cpp    listening on Wi-Fi channels (FPV WIFI, the Wi-Fi page)
 *   video_rx.cpp     the video page's receiver (the stream, AUTO)
 *   splash.cpp       the start-up screen
 * The receiver runs in app_main's task, the UI in its own (FPV_UI_PRIO). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "channels.h"
#include "dsp.h"
#include "fpv_config.h"
#include "link.h"
#include "ui.hpp"
#include "video.h"

#define FPV_UI_PRIO 5                       /* the UI task's priority */

namespace fpv {

/* ---- settings.cpp */
struct Settings {
    uint8_t mode = MODE_4CH;            /* the group (never MODE_1CH) */
    uint8_t single = 2;                 /* index in the group (F3 in 4CH), SINGLE_ON: 1CH shown */
    int8_t gain = FPV_DEFAULT_GAIN;
    uint8_t snr = FPV_DEFAULT_SNR_DB;   /* detection threshold */
    uint8_t rot180 = 0;                 /* screen and touch upside down (added later: older blobs lack it) */
    uint8_t fixed_scale = 0;            /* spectrum axis and waterfall colours fixed (FPV_FIXED_*_DB) */
    uint8_t autoscan = 0;               /* video page: AUTO */
    uint8_t half_lines = 0;             /* video page: 120 lines, from both fields (else 240, one field) */
};
constexpr uint8_t SINGLE_ON = 0x80;     /* Settings.single: 1CH shown */
extern Settings s_set;
const char *const *group_names(int group, int *n);
bool is_group(int m);
int lcd_rotation();
int single_index();
bool single_shown();
const char *single_name();
void settings_load();
void settings_save();
void forget_touch_cal();
void assign_colours(UiChannel *ch, int n);
struct Lineup {
    int n;
    fpv_channel_t ch[MAX_CH];
};
Lineup group_lineup(int group);
GroupInfo group_info(Mode group);

/* ---- monitor.cpp */
extern bool s_have_psram;
extern SemaphoreHandle_t s_lock;
extern TaskHandle_t s_ui_task;
extern unsigned s_rx_errors;
extern volatile int s_bat_mv;               /* latest battery reading */
extern volatile int s_clip_permille;        /* last sweep: worst hop's saturated samples */
/* Diagnostics: the last presses seen by the UI (FPV TOUCH?) and its page. */
struct TouchLog { uint32_t ms; int16_t x, y; uint8_t page; uint16_t dur_ms; };
constexpr int TOUCH_LOG_N = 12;
extern TouchLog s_touch_log[TOUCH_LOG_N];
extern volatile unsigned s_touch_n;
extern volatile int s_page_shown, s_hold_shown;
extern volatile int s_open_wifi;            /* FPV WIFICHECK: group to open */
extern float *s_work, *s_psd;
extern uint32_t *s_scratch;
/* Large buffers on the heap (PSRAM when present): the C5's static sections
 * must end below the modem's capture bank at 0x40820000. */
void *big_alloc(size_t bytes, bool internal = false);
/* Between captures, so the ADC never runs during one. */
void check_battery();

/* ---- fpv_command.cpp */
extern QueueHandle_t s_pc_q;                /* receiver -> UI: settings from the PC */
extern bool s_stream;                       /* SWEEP frames on */
extern volatile bool s_raw;                 /* PC drives the radio (ESP-SDR protocol) */
extern volatile bool s_nolcd;               /* FPV NOLCD: LCD off, sweep flat out */
extern volatile int s_shown_mode;           /* what the LCD runs, for STATE? */
bool link_init();
void link_reply(const char *s);
void send_sweep(const sweep_plan_t &plan, const float *sweep, int64_t t_us);
/* Serve the USB port. True while the PC holds the radio with the ESP-SDR
 * protocol (5 s lease after its last line, or until RELEASE), or after
 * FPV WIFI lent it to the Wi-Fi driver. */
bool link_service(const sweep_plan_t &plan, int gain);

/* ---- wifi_scan.cpp */
extern bool s_wifi_used;                    /* the radio was lent to the Wi-Fi driver: retune */
extern WifiView *s_scan;                    /* shared with the UI, under s_lock */
extern WifiView *s_scan_view;               /* the UI's copy */
extern volatile uint32_t s_scan_ver;        /* bumped on every change (under s_lock) */
extern volatile bool s_scan_req, s_scan_cancel;
extern volatile Mode s_scan_group;
bool wifi_scan_init();
void wifi_listen_reply(int channel, int ms);
/* The channels to check for a group. Called with s_lock held. */
void scan_prepare(Mode group);
void run_wifi_scan();

/* ---- video_rx.cpp */
/* UI -> receiver the frequency (0: off, the sweep runs); the receiver clears
 * it when the PC takes the radio. */
extern volatile int s_video_mhz;
extern volatile int s_open_video;           /* FPV VIDEO: MHz to open, 0 = close */
extern volatile int s_video_scan;           /* auto scan: SCAN_SWEEPING, the MHz being checked, 0 no */
extern volatile int s_video_gain;           /* the video page's own gain */
extern volatile bool s_video_hold;          /* the picture is frozen: no scan either */
extern vid_t *s_vid;                        /* allocated the first time */
/* Whole pictures only: video.c draws into s_vid->pic; when a picture is
 * complete the receiver copies it to s_vid_front, and the UI shows that one.
 * Single core: the flags hand it over (the UI skips while a copy runs; the
 * receiver does not copy while the UI draws, and copies after). */
extern uint8_t *s_vid_front;
extern volatile uint8_t s_vid_copying, s_ui_drawing, s_frame_new;
/* The buffers, the first time the page opens. */
bool video_alloc();
/* The receiver on the video page, until s_video_mhz goes to 0. */
void run_video(const sweep_plan_t &plan);
/* FPV VIDEO? */
void video_state_reply(int gain);

/* ---- channel_list.cpp */
/* UI -> receiver: the channel list page is open (the receiver sweeps all the
 * bands); the receiver clears it when the PC takes the radio. */
extern volatile bool s_chlist_open;
extern ChannelListView *s_chlist;           /* shared with the UI, under s_lock */
extern ChannelListView *s_chlist_view, *s_chlist_prev;   /* the UI's: shown, and as drawn before */
extern volatile uint32_t s_chlist_ver;      /* bumped on every change (under s_lock) */
extern volatile int s_open_chlist;          /* FPV CHLIST: 1 open, 0 close, -1 nothing asked */
bool chlist_init();
void chlist_state_reply();                  /* FPV CHLIST? */
int chlist_mhz(int i);                      /* the channel's own frequency */
void run_channel_list();

/* ---- splash.cpp */
/* The one written from the web page, else the built-in one (logo.h). */
void draw_splash(lgfx::LovyanGFX &d);

}  // namespace fpv
