#include "channels.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

const char FPV_BAND_LETTERS[FPV_NUM_BANDS] = {'A', 'B', 'E', 'F', 'R', 'L'};

static const short BANDS[FPV_NUM_BANDS][FPV_CH_PER_BAND] = {
    {5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725},  /* A */
    {5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866},  /* B */
    {5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945},  /* E */
    {5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880},  /* F */
    {5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917},  /* R */
    {5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621},  /* L */
};

int fpv_band_freq(int band, int number) {
    if (band < 0 || band >= FPV_NUM_BANDS || number < 1 || number > FPV_CH_PER_BAND)
        return 0;
    return BANDS[band][number - 1];
}

fpv_channel_t fpv_channel(int band, int number) {
    fpv_channel_t c;
    snprintf(c.name, sizeof(c.name), "%c%d", FPV_BAND_LETTERS[band], number);
    c.freq_mhz = fpv_band_freq(band, number);
    return c;
}

void fpv_channel_label(int mhz, char *out, int n) {
    int best = 7, second = 7;
    char a[3] = "", b[3] = "";
    for (int band = 0; band < FPV_NUM_BANDS; band++) {
        if (FPV_BAND_LETTERS[band] == 'L') continue;
        for (int k = 0; k < FPV_CH_PER_BAND; k++) {
            int d = BANDS[band][k] - mhz;
            if (d < 0) d = -d;
            if (d >= second) continue;
            char c[3] = {FPV_BAND_LETTERS[band], (char)('1' + k), 0};
            if (d < best) {
                second = best;
                memcpy(b, a, sizeof(b));
                best = d;
                memcpy(a, c, sizeof(a));
            } else {
                second = d;
                memcpy(b, c, sizeof(b));
            }
        }
    }
    if (b[0] && second - best <= 1) snprintf(out, (size_t)n, "%s/%s", a, b);
    else snprintf(out, (size_t)n, "%s", a);
}

int fpv_channel_parse(const char *name, fpv_channel_t *out) {
    if (!name || !name[0] || !name[1]) return -1;
    if (isdigit((unsigned char)name[0])) {
        int f = 0, i = 0;
        for (; name[i] && i < 5; i++) {
            if (!isdigit((unsigned char)name[i])) return -1;
            f = f * 10 + (name[i] - '0');
        }
        if (name[i] || f < 5000 || f > 6000) return -1;
        snprintf(out->name, sizeof(out->name), "%d", f);
        out->freq_mhz = f;
        return 0;
    }
    if (name[2]) return -1;
    char b = (char)toupper((unsigned char)name[0]);
    int n = name[1] - '0';
    for (int i = 0; i < FPV_NUM_BANDS; i++) {
        if (FPV_BAND_LETTERS[i] == b && n >= 1 && n <= FPV_CH_PER_BAND) {
            *out = fpv_channel(i, n);
            return 0;
        }
    }
    return -1;
}
