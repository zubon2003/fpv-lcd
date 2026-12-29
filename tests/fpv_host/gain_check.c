/* vid_gain settles whatever the signal and the size of a gain step.
 *   gcc -w -I../../main/fpv gain_check.c ../../main/fpv/video.c -lm -o gain_check && ./gain_check */
#include "video.h"
#include "fpv_config.h"
#include <math.h>
#include <stdio.h>
int main(void) {
    int bad = 0;
    for (double step = .5; step <= 2; step += .5)
        for (int db = -60; db <= 30; db += 5) {             /* level at gain 25, dB over 150 */
            vid_t v = {0}; int g = FPV_VIDEO_GAIN, last = 0;
            for (int k = 1; k <= 60; k++) {
                double l = 150 * pow(10, (db + (g - 25) * step) / 20);
                v.level = l > 480 ? 480 : l; v.clip_permille = l > 1000 ? 900 : l > 330 ? 300 : 0;
                int n = vid_gain(&v, g, 60); if (n != g) last = k; g = n;
            }
            bool ok = last < 40; bad += !ok;
            if (db % 15 == 0) printf("%s step %.1f dB, signal %+d dB: gain %d, level %d, %d changes\n", ok ? "ok  " : "FAIL", step, db, g, v.level, last);
        }
    puts(bad ? "FAILED" : "PASS"); return bad;
}
