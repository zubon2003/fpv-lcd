#include "scan.h"
#include "analysis.h"
#include "dsp.h"
#include "fpv_config.h"

#define MAX_CAND 10
typedef struct { float mhz, db; } cand_t;

/* Keep the strongest MAX_CAND, strongest first; the same signal seen in both
 * halves once. */
static int add(cand_t *c, int n, float mhz, float db) {
    for (int i = 0; i < n; i++) {
        float d = c[i].mhz - mhz;
        if (d > -FPV_SCAN_APART_MHZ && d < FPV_SCAN_APART_MHZ) {
            if (db <= c[i].db) return n;
            for (int k = i; k < n - 1; k++) c[k] = c[k + 1];
            n--;
            break;
        }
    }
    int at = n;
    while (at > 0 && c[at - 1].db < db) at--;
    if (at >= MAX_CAND) return n;
    if (n < MAX_CAND) n++;
    for (int k = n - 1; k > at; k--) c[k] = c[k - 1];
    c[at].mhz = mhz;
    c[at].db = db;
    return n;
}

/* Signals of one sweep; takes them out of it as it goes. */
static int pick(float *lin, const sweep_plan_t *p, uint32_t *scratch, cand_t *c, int n) {
    an_params_t prm;
    an_default_params(&prm);
    prm.min_snr_db = FPV_SCAN_SNR_DB;
    const float floor_db = an_floor_db(lin, p->nbins, scratch);
    if (!(floor_db == floor_db)) return n;
    for (int j = 0; j < MAX_CAND; j++) {
        int best = -1;
        for (int k = 0; k < p->nbins; k++)
            if (dsp_valid(lin[k]) && (best < 0 || lin[k] > lin[best])) best = k;
        if (best < 0) break;
        an_meas_t m;
        an_measure(lin, p, sweep_bin_mhz(p, best), &prm, floor_db, &m);
        if (!m.present) break;
        n = add(c, n, m.centre_mhz, m.peak_db);
        for (int k = 0; k < p->nbins; k++) {
            float d = sweep_bin_mhz(p, k) - m.centre_mhz;
            if ((d > -FPV_SCAN_APART_MHZ && d < FPV_SCAN_APART_MHZ) || k == best) lin[k] = dsp_inf();
        }
    }
    return n;
}

int scan_run(const scan_ops_t *op, void *ctx, vid_t *v, float *sweep, float *psd, uint32_t *scratch) {
    cand_t c[MAX_CAND];
    int n = 0;
    op->status(ctx, SCAN_SWEEPING);
    /* two halves: one sweep buffer holds 180 MHz */
    const float mid = (FPV_SCAN_LO_MHZ + FPV_SCAN_HI_MHZ) / 2.0f;
    for (int half = 0; half < 2; half++) {
        sweep_plan_t p;
        if (sweep_plan(&p, half ? mid - 8 : FPV_SCAN_LO_MHZ, half ? FPV_SCAN_HI_MHZ : mid + 8, FPV_STEP_MHZ)) return SCAN_NONE;
        sweep_clear(sweep, p.nbins);
        for (int h = 0; h < p.nhops; h++) {
            const uint32_t *iq = 0;
            if (!op->hop(ctx, p.lo_mhz[h], &iq)) return SCAN_ABORTED;
            if (!iq) continue;
            dsp_hop_psd(iq, FPV_SAMPLES, psd);
            sweep_stitch(&p, h, psd, sweep, FPV_USABLE_MHZ, FPV_DC_KHZ);
        }
        n = pick(sweep, &p, scratch, c, n);
    }
    for (int i = 0; i < n; i++) {
        const int mhz = (int)(c[i].mhz + 0.5f);
        op->status(ctx, mhz);
        op->tune(ctx, mhz);
        vid_search(v);
        /* a short listen; longer once there are lines that look like video */
        const int64_t t0 = op->now_us(ctx);
        bool lines = false;
        for (;;) {
            if (!op->step(ctx)) return SCAN_ABORTED;
            if (v->state == VID_LOCKED) return mhz;
            lines = lines || v->state == VID_LINES;
            if (op->now_us(ctx) - t0 > (lines ? FPV_SCAN_LINES_MS : FPV_SCAN_LISTEN_MS) * 1000LL) break;
        }
    }
    return SCAN_NONE;
}
