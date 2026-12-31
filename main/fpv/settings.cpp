/* The saved settings (NVS) and the groups' channels. */
#include <stddef.h>
#include <string.h>

#include "nvs.h"

#include "monitor.hpp"

namespace fpv {

/* The groups' channels. 1CH shows one of the current group's channels: the
 * triangle buttons (and "FPV CH") step through the group, in this order. */
static const char *const G4[] = {"E2", "E1", "F3", "F5"};
static const char *const G4_2[] = {"E1", "A8", "A5", "F5"};
static const char *const G4_3[] = {"R2", "F1", "R4", "R5"};
static const char *const G3[] = {"E1", "F1", "F4"};

const char *const *group_names(int group, int *n) {
    switch (group) {
    case MODE_4CH2: *n = 4; return G4_2;
    case MODE_4CH3: *n = 4; return G4_3;
    case MODE_3CH: *n = 3; return G3;
    default: *n = 4; return G4;
    }
}

bool is_group(int m) { return m == MODE_4CH || m == MODE_4CH2 || m == MODE_4CH3 || m == MODE_3CH; }

constexpr size_t SETTINGS_V3_SIZE = offsetof(Settings, rot180);
Settings s_set;
static const char *NVS_NS = "fpvmon";

/* LovyanGFX turns the touch with the panel: one setRotation covers both and
 * costs nothing per frame. */
int lcd_rotation() { return s_set.rot180 ? (FPV_LCD_ROTATION + 2) & 3 : FPV_LCD_ROTATION; }

int single_index() { return s_set.single & 0x7f; }
bool single_shown() { return s_set.single & SINGLE_ON; }
const char *single_name() {
    int n;
    const char *const *names = group_names(s_set.mode, &n);
    return names[single_index() < n ? single_index() : 0];
}

/* "set3": the group and 1CH within it. Older firmware ("set2", "set") had
 * 1CH as a mode of its own: it comes back as its group (4CH for 1CH). */
static const char *NVS_SET = "set3";

void settings_load() {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    Settings t;
    size_t n = sizeof(t);
    bool ok = nvs_get_blob(h, NVS_SET, &t, &n) == ESP_OK && n >= SETTINGS_V3_SIZE;
    if (!ok) {
        const char *old[] = {"set2", "set"};
        for (int i = 0; i < 2 && !ok; i++) {
            t = Settings();
            n = sizeof(t);
            ok = nvs_get_blob(h, old[i], &t, &n) == ESP_OK && n == SETTINGS_V3_SIZE;
        }
        if (ok) {
            if (!is_group(t.mode)) t.mode = MODE_4CH;
            t.single = 0;
        }
    }
    int gn;
    group_names(t.mode, &gn);
    if (ok && is_group(t.mode) && (t.single & 0x7f) < gn && t.snr >= FPV_SNR_MIN_DB && t.snr <= FPV_SNR_MAX_DB)
        s_set = t;
    nvs_close(h);
}

void settings_save() {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_SET, &s_set, sizeof(s_set));
    nvs_commit(h);
    nvs_close(h);
}

/* Touch calibration is gone: the touch maps by its config alone. Drop the
 * values older firmware saved, or a bad one would come back after an update
 * that does not erase the flash. */
void forget_touch_cal() {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    bool any = false;
    for (const char *k : {"tcal", "tcal35", "tcalcap"}) any |= nvs_erase_key(h, k) == ESP_OK;
    if (any) nvs_commit(h);
    nvs_close(h);
}

/* Colour slots (red, green, blue, yellow, purple, cyan): by frequency, lowest
 * first: red, green, blue, yellow. 1CH keeps the colour its channel has in
 * the group. */
void assign_colours(UiChannel *ch, int n) {
    for (int i = 0; i < n; i++) {
        int rank = 0;
        for (int j = 0; j < n; j++)
            if (ch[j].nominal_mhz < ch[i].nominal_mhz || (ch[j].nominal_mhz == ch[i].nominal_mhz && j < i)) rank++;
        ch[i].color = rank;
    }
}

Lineup group_lineup(int group) {
    Lineup l{};
    const char *const *names = group_names(group, &l.n);
    for (int i = 0; i < l.n; i++) fpv_channel_parse(names[i], &l.ch[i]);
    return l;
}

/* A group with its colours, for the mode list and the Wi-Fi page. */
GroupInfo group_info(Mode group) {
    Lineup l = group_lineup(group);
    UiChannel ch[MAX_CH];
    for (int i = 0; i < l.n; i++) ch[i].nominal_mhz = l.ch[i].freq_mhz;
    assign_colours(ch, l.n);
    GroupInfo g;
    g.mode = group;
    g.n = l.n;
    for (int i = 0; i < l.n; i++) {
        memcpy(g.name[i], l.ch[i].name, sizeof(g.name[i]));
        g.mhz[i] = l.ch[i].freq_mhz;
        g.color[i] = ch[i].color;
    }
    return g;
}

}  // namespace fpv
