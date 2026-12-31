/* Host test of main/fpv/scan.c: several transmitters on the air, the radio replaced by a model of it.
 *   gcc -O3 -march=native -w -I../../main/fpv scan_sim.c ../../main/fpv/{scan,video,dsp,analysis,channels}.c -lm -o scan_sim
 *   ./scan_sim scene.ppm */
#define main video_sim_main
#include "video_sim.c"
#undef main
#include "scan.h"
#include "dsp.h"
#include "channels.h"
#include "fpv_config.h"
#include <complex.h>
enum { VIDEO, CW, WIFI };
typedef struct { int kind; double mhz, db; int inv; } tx_t;          /* db over the noise in 20 MHz */
static tx_t *T; static int NT; static double now_; static int lo_, checked[32], nchecked;
#define AIR_MAX (4 * VID_BLOCK + 4)                                     /* a block and the byte before it */
static uint32_t buf[AIR_MAX]; static uint8_t ring[AIR_MAX]; static int16_t bb[VID_BLOCK]; static vid_t v; static int amp_;
static double hlp[63], mean_ire;
static void air(double us, int n, int dec, uint32_t *o) {
    int N = n * dec + 64; static float complex x[AIR_MAX * 2 + 128];
    double ns = sqrt(4.0 / 2);                                       /* noise power 4 in 80 MHz = 1 in 20 */
    for (int k = 0; k < N; k++) x[k] = ns * gauss() + I * ns * gauss();
    for (int t = 0; t < NT; t++) {
        double a = pow(10, T[t].db / 20), ph = 6.28 * rand() / RAND_MAX, base = T[t].mhz - lo_;
        if (fabs(base) > 45) continue;
        if (T[t].kind == WIFI && rand() % 3) continue;               /* bursts */
        double complex w = 0;
        for (int k = 0; k < N; k++) {
            double f = base;
            /* the mean of the video sits on the nominal frequency */
            if (T[t].kind == VIDEO) { double d = .8 * (ire(us + k / 80.0 + t * 4321.0) - mean_ire) / 140 * 6.7; f += T[t].inv ? -d : d; }
            ph += 6.283185307 * f / 80;
            double complex e = cexp(I * ph);
            if (T[t].kind == WIFI) { w = .55 * w + (gauss() + I * gauss()) * .59; e *= w; }
            double att = fabs(base) > 24 ? pow(10, -(fabs(base) - 24) / 10) : 1;
            x[k] += a * att * e;
        }
    }
    for (int k = 0; k < n; k++) {
        double complex y = 0;
        if (dec == 2) for (int j = 0; j < 63; j++) y += hlp[j] * x[k * 2 + j]; else y = x[k];
        double s = amp_ / 100.0 * 4;
        int i = lrint(creal(y) * s), q = -lrint(cimag(y) * s);
        i = i > 511 ? 511 : i < -512 ? -512 : i; q = q > 511 ? 511 : q < -512 ? -512 : q;
        o[k] = (i & 1023) | ((q & 1023) << 10);
    }
}
static bool hop(void *c, int mhz, const uint32_t **iq) { lo_ = mhz; now_ += 30000; air(now_, FPV_SAMPLES, 1, buf); *iq = buf; now_ += 9000; return true; }
static void tune(void *c, int mhz) { lo_ = mhz; now_ += 2000; amp_ = 100; checked[nchecked++ & 31] = mhz; }
/* One block of the stream, as monitor.cpp reads it (the top four bits of I and Q). */
static bool step(void *c) {
    int64_t tr = vid_next(&v, (int64_t)(now_ * 10)); if (tr < now_ * 10) tr = (int64_t)(now_ * 10);
    now_ = tr / 10.0;
    air(now_ - 0.1, AIR_MAX, 2, buf);
    for (int k = 0; k < AIR_MAX; k++) {
        int i = (int)(buf[k] << 22) >> 22, q = (int)(buf[k] << 12) >> 22;
        ring[k] = (uint8_t)(((i >> 6) & 14) | (((q >> 6) & 15) << 4));
    }
    vid_demod_stream(&v, ring, AIR_MAX, 4, 0, VID_BLOCK, VID_BLOCK);
    if (v.adj <= VID_ALIAS_ADJ) vid_process(&v, tr, VID_BLOCK);
    else if (v.state != VID_NO_SYNC) vid_search(&v);
    if (v.level > FPV_VIDEO_LEVEL_HI) amp_ = amp_ * .8; else if (v.level < FPV_VIDEO_LEVEL_LO) amp_ = amp_ * 1.3 + 1;
    now_ += 4 * VID_BLOCK / 40.0 + 1500; return true;
}
static int64_t clk(void *c) { return (int64_t)now_; }
static void status(void *c, int mhz) {}
int main(int c, char **a) {
    static const scan_ops_t op = {hop, tune, step, clk, status};
    FILE *f = fopen(a[1], "rb"); fscanf(f, "P6 %d %d 255", &W, &H); fgetc(f); img = malloc(3 * W * H); fread(img, 1, 3 * W * H, f);
    double s = 0; for (int j = 0; j < 63; j++) { double t = j - 31, h = t ? sin(6.283185307 * 13 / 80 * t) / (3.14159265 * t) : 2 * 13 / 80.; h *= .5 + .5 * cos(3.14159265 * t / 32); hlp[j] = h; s += h; }
    for (int j = 0; j < 63; j++) hlp[j] /= s;
    for (int k = 0; k < 400000; k++) mean_ire += ire(k * 33366.67 / 400000) / 400000;
    static uint8_t pic[VID_W * VID_H]; static float sweep[SWEEP_MAX_BINS], psd[DSP_NFFT]; static uint32_t scr[SWEEP_MAX_BINS];
    dsp_init(); vid_init(&v, pic); v.bb = bb;
    static tx_t C[][5] = {
        {{VIDEO, 5780, 25}},
        {{VIDEO, 5917, 15}, {WIFI, 5745, 35}, {CW, 5850, 30}},
        {{VIDEO, 5658, 30}, {VIDEO, 5880, 20}},
        {{VIDEO, 5733, 12, 1}, {WIFI, 5825, 25}},
        {{WIFI, 5745, 30}, {CW, 5800, 30}, {WIFI, 5865, 25}},
        {{VIDEO, 5945, 20}}, {{VIDEO, 5645, 20}}, {{VIDEO, 5795, 20}},
        {{VIDEO, 5705, 40}, {VIDEO, 5685, 38}, {VIDEO, 5780, 35}, {VIDEO, 5820, 33}},
        {{CW, 0, 0}},
    };
    int bad = 0;
    for (int k = 0; k < (int)(sizeof C / sizeof C[0]); k++)
        for (int seed = 1; seed <= 3; seed++) {
            srand(seed); T = C[k]; NT = 0; while (NT < 5 && T[NT].mhz) NT++;
            amp_ = 100; nchecked = 0; now_ = 1e6 * seed + rand() % 20000; double t0 = now_;
            vid_reset(&v); int r = scan_run(&op, 0, &v, sweep, psd, scr); char l[8] = ""; double t1 = now_; int r0 = r;
            if (r > 0) { while (v.pictures < 1 && now_ - t1 < 3e6) step(0); r += vid_offset_mhz(&v); lo_ = r; unsigned p = v.pictures; for (int j = 0; j < 150; j++) step(0);   /* retuned: still locked? */
                if (v.state != VID_LOCKED || v.pictures == p) r = -9; }
            if (r > 0) fpv_channel_label(r, l, 8);
            bool any = false, ok = false; for (int t = 0; t < NT; t++) if (T[t].kind == VIDEO) { any = true; if (abs(r - (int)T[t].mhz) <= 1) ok = true; }
            ok = any ? ok : r == 0; bad += !ok;
            printf("%s case %d seed %d: found %d, centred %d %-6s in %.2f s, checked", ok ? "ok  " : "FAIL", k, seed, r0, r, l, (t1 - t0) / 1e6);
            for (int i = 0; i < nchecked; i++) printf(" %d", checked[i]); puts("");
        }
    int m[] = {5780, 5781, 5732, 5733, 5865, 5880, 5885, 5705, 5806, 5712, 5970, 5945};
    for (int i = 0; i < 12; i++) { char l[8]; fpv_channel_label(m[i], l, 8); printf("%d=%s ", m[i], l); }
    puts(bad ? "\nFAILED" : "\nPASS"); return bad;
}
