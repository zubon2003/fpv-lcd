/* Screen layout and drawing: 480 x 320 landscape (Waveshare 3.5inch
 * Capacitive Touch LCD, ST7796S). Depends only on LovyanGFX sprites, so the
 * same code renders on the PC for previews. */
#pragma once
#include <stdint.h>
#include "analysis.h"
#include "channels.h"
#include "dsp.h"

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

namespace fpv {

constexpr int SCR_W = 480, SCR_H = 320;
constexpr int HDR_H = 22, SPEC_H = 140, AXIS_H = 14, WF_H = 64, RO_H = 80;
constexpr int HDR_Y = 0;
constexpr int SPEC_Y = HDR_Y + HDR_H;
constexpr int AXIS_Y = SPEC_Y + SPEC_H;
constexpr int WF_Y = AXIS_Y + AXIS_H;
constexpr int RO_Y = WF_Y + WF_H;
static_assert(RO_Y + RO_H == SCR_H, "layout must fill the screen");
constexpr int COLS = SCR_W;
constexpr int MAX_CH = 4;

/* Groups of channels (4CH, 4CH2, 4CH3, 3CH); MODE_1CH shows one channel of
 * the current group. MODE_PC: a span and channels set over USB ("FPV SPAN");
 * not stored. The values are stored in NVS: add new modes at the end. */
enum Mode : uint8_t {
    MODE_4CH = 0, MODE_3CH, MODE_1CH, MODE_4CH2, MODE_4CH3, MODE_COUNT, MODE_PC = MODE_COUNT
};
/* The groups, in the order of the mode list. */
constexpr int GROUP_COUNT = 4;
constexpr Mode GROUP_ORDER[GROUP_COUNT] = {MODE_4CH, MODE_4CH2, MODE_4CH3, MODE_3CH};
/* Whether a group has a Wi-Fi check. 4CH3 (Raceband) has none (user's choice). */
inline bool has_wifi_page(Mode m) { return m != MODE_4CH3; }
const char *mode_label(Mode m);

struct UiChannel {
    char name[8];
    int nominal_mhz;
    int color;              /* colour slot 0..5 */
    an_meas_t m;
    float smoothed;         /* NAN until first seen */
};

struct UiView {
    Mode mode = MODE_4CH;
    sweep_plan_t plan{};
    int nch = 0;
    UiChannel ch[MAX_CH]{};
    float col_raw[COLS], col_avg[COLS], col_hold[COLS];   /* dB, NAN = none */
    bool hold_on = false;
    bool have_data = false;
    float y_lo = -100, y_hi = -40;
    uint8_t wf[WF_H][COLS]{};    /* half-dB codes, newest row at wf_head */
    int wf_head = 0, wf_rows = 0;
    float wf_lo = -100, wf_hi = -60;
    float floor_db = __builtin_nanf("");
    float sweeps_per_s = 0;
    int gain = 40;               /* -1 = AGC */
    int snr_db = 18;             /* detection threshold */
    int bat_mv = 0;                /* 0 unknown, < FPV_BAT_ABSENT_MV: USB */
    int clip_permille = 0;         /* saturated ADC samples: "SAT" on the plot */
    Mode back_mode = MODE_4CH;     /* the group (1CH: where a tap on the readout goes back to) */
    const char *message = nullptr;  /* overlay text, e.g. "clear" */
};

/* Waterfall code: dB = -128 + code / 2. */
uint8_t wf_code(float db);

/* Main screen header: [channels / mode: opens the mode list] battery [SET]
 * [HOLD]; the plots take a long press (clear). Readouts: a card zooms into
 * its channel (1CH); in 1CH, < > step the channel and the middle goes back. */
enum Hit : uint8_t {
    HIT_NONE = 0, HIT_MODE, HIT_SETUP, HIT_HOLD, HIT_PLOT, HIT_CH_PREV, HIT_CH_NEXT, HIT_BACK,
    HIT_CARD0,                 /* + card index */
};
Hit hit_test(const UiView &v, int x, int y);

/* Setup screen: big buttons (45 px rows, about 8 mm). */
struct SetupView {
    int gain;                  /* -1 = AGC */
    int snr_db;
    int bat_mv;
    float sweeps_per_s;
    float floor_db;
    int clip_permille;
    unsigned rx_errors;
    bool rot180;               /* screen and touch turned upside down */
    bool fixed_scale;          /* spectrum axis and waterfall colours fixed */
    bool half_lines;           /* video: 120 lines (240 off) */
};
enum SetupHit : uint8_t {
    SH_NONE = 0, SH_DONE, SH_ROTATE, SH_SCALE, SH_LINES, SH_GAIN_DOWN, SH_GAIN_UP, SH_SNR_DOWN, SH_SNR_UP,
};
SetupHit setup_hit(int x, int y);
/* buttons that repeat while held */
inline bool setup_repeats(SetupHit h) { return h >= SH_GAIN_DOWN; }

/* A group's channels, coloured by frequency (red, green, blue, yellow). */
struct GroupInfo {
    Mode mode;
    int n;
    char name[MAX_CH][8];
    int mhz[MAX_CH];
    int color[MAX_CH];
};
/* Mode list (from the header): one row per group in GROUP_ORDER, each with
 * its own WiFi button. */
struct ModesView {
    GroupInfo row[GROUP_COUNT];
    Mode current;              /* the group shown; MODE_PC: none of them */
};
/* Wi-Fi scan (receive only) of the channels that can reach the FPV bands. */
constexpr int WIFI_SCAN_MAX_CH = 20, WIFI_SCAN_MAX_AP = 24;
struct WifiApInfo {
    uint8_t bssid[6];
    char ssid[33];
    int8_t rssi;               /* strongest beacon, dBm */
    uint8_t chan;              /* primary channel, 0 = unknown */
    uint16_t lo_mhz, hi_mhz;   /* occupied, from the beacon's HT / VHT operation */
    uint16_t beacons;
};
struct WifiChanInfo {
    uint8_t ch;
    uint16_t frames;           /* any frame heard while listening there */
    int8_t rssi_max;
    /* What a Wi-Fi signal on this 20 MHz channel does to the group's channel k:
     * direct bit k = overlaps it; imd[k] = v + 1: 2 x VTX v - Wi-Fi lands on
     * it, -(v + 1): 2 x Wi-Fi - VTX v; 0 = nothing. */
    uint8_t direct;
    int8_t imd[MAX_CH];
};
struct WifiView {
    GroupInfo group;           /* the group checked */
    int nch, done;             /* channels to scan (only those that can hurt it), scanned so far */
    bool running;
    int current;               /* channel index being listened to, -1 none */
    WifiChanInfo chan[WIFI_SCAN_MAX_CH];
    int nap;
    WifiApInfo ap[WIFI_SCAN_MAX_AP];
};

constexpr int PICK_NONE = -1, PICK_CLOSE = -2, PICK_RESCAN = -4, PICK_ALLCH = -5;
/* row in GROUP_ORDER (*wifi: its WiFi button), or PICK_CLOSE / PICK_ALLCH / PICK_NONE */
int modes_hit(int x, int y, bool *wifi);
int wifi_hit(int x, int y);                               /* PICK_CLOSE, PICK_RESCAN */

/* Video page: the picture at the left, buttons down the right side. */
constexpr int VP_X = 0, VP_Y = 20, VP_W = 400, VP_H = 300;   /* 400 x 240 rows, every 4th drawn twice */
struct VideoView {
    int mhz;
    char name[8];              /* channel, or "" */
    int sync;                  /* vid_state_t */
    bool pal, inverted, hold;
    bool autoscan;             /* AUTO is on */
    int scan;                  /* auto scan at work: SCAN_SWEEPING or the MHz being checked; 0 no */
    float pictures_per_s;
    int gain;                  /* automatic, not SETUP's */
    int clip_permille;
};
enum VideoHit : uint8_t { VH_NONE = 0, VH_CLOSE, VH_CH_PREV, VH_CHANNEL, VH_LIST, VH_AUTO, VH_HOLD };
VideoHit video_hit(int x, int y);
/* Channel list (ALL CH): every channel of the band table, one row per band
 * (A B E F R L), lit where the receiver's sweep finds a signal on it. */
constexpr int CHLIST_N = FPV_NUM_BANDS * FPV_CH_PER_BAND;
struct ChannelListView {
    uint32_t rounds;           /* sweeps of all the bands so far; 0: none yet */
    int8_t snr_db[CHLIST_N];   /* signal above the floor; 0: none (grey) */
    int16_t mhz[CHLIST_N];     /* where the signal is, else the channel's own */
};
/* channel index (band * 8 + number - 1), PICK_CLOSE or PICK_NONE */
int chlist_hit(int x, int y);
/* the frequency under a tap on the spectrum or waterfall, 0 when it is on neither */
int plot_mhz(const UiView &v, int x, int y);
/* the channel (index) under such a tap, -1 when none is near */
int plot_channel(const UiView &v, int x, int y);

class Renderer {
public:
    bool begin(lgfx::LovyanGFX *dst, bool psram = false);  /* allocates the sprites */
    void draw_all(const UiView &v);        /* full redraw */
    void draw_frame(const UiView &v);      /* everything that changes */
    size_t sprite_bytes() const { return bytes_; }
    /* single regions, for partial updates */
    void draw_header(const UiView &v);
    void draw_spectrum(const UiView &v);
    void draw_axis(const UiView &v);
    void draw_waterfall(const UiView &v);
    void draw_readouts(const UiView &v);
    /* full-screen pages, drawn straight onto the LCD */
    void draw_setup(const SetupView &s);
    void draw_modes(const ModesView &m);
    void draw_wifi(const WifiView &w);
    /* prev: the list as drawn (only what changed is drawn again); nullptr: all */
    void draw_channel_list(const ChannelListView &v, const ChannelListView *prev);
    void draw_video(const VideoView &w);            /* buttons and status */
    void draw_video_status(const VideoView &w);
    void draw_video_row(const uint8_t *grey, int row);

private:
    void readout_box(const UiView &v, const UiChannel &c, int x, int w);
    void readout_single(const UiView &v, const UiChannel &c);
    int x_of(const UiView &v, float mhz) const;

    lgfx::LovyanGFX *dst_ = nullptr;
    LGFX_Sprite hdr_, spec_, axis_, wf_, ro_;
    size_t bytes_ = 0;
};

}  // namespace fpv
