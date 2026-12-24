/*
 * tw_net.c - see tw_net.h
 *
 * The network runs one frequency row at a time. Each stage keeps only the last
 * few rows it needs, so it takes about 95 KB of RAM instead of 250 KB, or about
 * 62 KB in whole numbers (tw_net_int16.h), which Arm chips use.
 */
#include "tw_net.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "tw_net_weights.h"

#define BINS    256
#define FIRST   8            /* first FFT bin used: 125 Hz */
#define FRAMES  61           /* spectra in 2 s             */
#define HALF    16           /* local average: this many bins either side */
#define Q       4096.f       /* features are kept as int16 */

static int16_t s_feat[FRAMES][BINS];
static int     s_head, s_have, s_since, s_nscore;
static float   s_scores[TW_NET_SMOOTH];

/* Whole-number layers where the chip has the instructions for them. */
#ifndef TW_NET_INT16
#if defined(__ARM_FEATURE_DSP) && __ARM_FEATURE_DSP
#define TW_NET_INT16 1
#else
#define TW_NET_INT16 0
#endif
#endif

#if TW_NET_INT16
#include "tw_net_int16.h"
#else

typedef struct {
    int kh, ph, sw, tin, tout, cin, cout;
    const float *dw, *dwb, *pw, *pwb;   /* stage 0 has only dw/dwb: its one full convolution */
    float *ring, *out;
    int count;
} stage_t;

static float r0[7 * 61], r1[5 * 31 * 16], r2[5 * 31 * 24], r3[5 * 16 * 32], r4[5 * 16 * 48];
static float o0[31 * 16], o1[31 * 24], o2[16 * 32], o3[16 * 48], o4[8 * 64];

static stage_t S[5] = {
    { 7, 3, 2, 61, 31,  1, 16, tw_w0,  tw_b0,  0,      0,      r0, o0, 0 },
    { 5, 2, 1, 31, 31, 16, 24, tw_dw1, tw_db1, tw_pw1, tw_pb1, r1, o1, 0 },
    { 5, 2, 2, 31, 16, 24, 32, tw_dw2, tw_db2, tw_pw2, tw_pb2, r2, o2, 0 },
    { 5, 2, 1, 16, 16, 32, 48, tw_dw3, tw_db3, tw_pw3, tw_pb3, r3, o3, 0 },
    { 5, 2, 2, 16,  8, 48, 64, tw_dw4, tw_db4, tw_pw4, tw_pb4, r4, o4, 0 },
};

static float   s_sum[64], s_max[64];
static int     s_cells;

static inline float relu(float x) { return x > 0.f ? x : 0.f; }

static void push_row(int k, const float *row)
{
    stage_t *g = &S[k];
    const int n = g->tin * g->cin;
    float *dst = g->ring + (g->count % g->kh) * n;
    if (row) memcpy(dst, row, (size_t)n * sizeof(float));
    else     memset(dst, 0, (size_t)n * sizeof(float));
    g->count++;
    const int done = g->count - g->kh;
    if (done < 0 || (done & 1)) return;              /* every stage steps two rows */

    const float *rows[7];
    for (int j = 0; j < g->kh; j++) rows[j] = g->ring + ((done + j) % g->kh) * n;

    for (int t = 0; t < g->tout; t++) {
        float *out = g->out + t * g->cout;
        const int t0 = t * g->sw - 1;
        if (k == 0) {
            float v[21];
            for (int j = 0; j < 7; j++)
                for (int i = 0; i < 3; i++) {
                    const int p = t0 + i;
                    v[j * 3 + i] = (p < 0 || p >= g->tin) ? 0.f : rows[j][p];
                }
            for (int c = 0; c < 16; c++) {
                float a = g->dwb[c];
                const float *w = g->dw + c * 21;
                for (int i = 0; i < 21; i++) a += w[i] * v[i];
                out[c] = relu(a);
            }
            continue;
        }
        float h[48];
        memcpy(h, g->dwb, (size_t)g->cin * sizeof(float));
        const float *w = g->dw;                      /* [row][time][channel] */
        for (int j = 0; j < 5; j++)
            for (int i = 0; i < 3; i++, w += g->cin) {
                const int p = t0 + i;
                if (p < 0 || p >= g->tin) continue;
                const float *x = rows[j] + p * g->cin;
                for (int c = 0; c < g->cin; c++) h[c] += w[c] * x[c];
            }
        for (int c = 0; c < g->cin; c++) h[c] = relu(h[c]);
        const float *pw = g->pw;
        for (int c = 0; c < g->cout; c++, pw += g->cin) {
            float a = g->pwb[c];
            for (int i = 0; i < g->cin; i++) a += pw[i] * h[i];
            out[c] = relu(a);
        }
    }

    if (k < 4) { push_row(k + 1, g->out); return; }
    for (int t = 0; t < g->tout; t++)
        for (int c = 0; c < 64; c++) {
            const float v = g->out[t * 64 + c];
            s_sum[c] += v;
            if (v > s_max[c]) s_max[c] = v;
        }
    s_cells += g->tout;
}

static float run(void)
{
    memset(s_sum, 0, sizeof s_sum);
    memset(s_max, 0, sizeof s_max);                  /* after relu nothing is below 0 */
    s_cells = 0;
    for (int k = 0; k < 5; k++) {
        S[k].count = 0;
        for (int j = 0; j < S[k].ph; j++) push_row(k, 0);
    }
    float row[FRAMES];
    for (int b = 0; b < BINS; b++) {
        for (int t = 0; t < FRAMES; t++) row[t] = s_feat[(s_head + t) % FRAMES][b] * (1.f / Q);
        push_row(0, row);
    }
    for (int k = 0; k < 5; k++)
        for (int j = 0; j < S[k].ph; j++) push_row(k, 0);

    float a = tw_ob;
    for (int c = 0; c < 64; c++) a += tw_ow[c] * (s_sum[c] / (float)s_cells) + tw_ow[64 + c] * s_max[c];
    return a;
}

#endif /* TW_NET_INT16 */

void tw_net_reset(void)
{
    s_head = s_have = s_since = s_nscore = 0;
}

bool tw_net_push(const float *psd, tw_net_out_t *out)
{
    /* Training adds a whisper of noise 80 dB down, so digital silence has no
     * shape. The same floor here, from this spectrum's own power without DC. */
    float p = 0.f;
    for (int i = 2; i < TW_NET_PSD - 1; i++) p += 2.f * psd[i];
    const float floor_ = p * (1e-8f / 1024.f) + 1e-30f;

    float L[BINS], cum[BINS + 2 * HALF + 1];
    for (int i = 0; i < BINS; i++) L[i] = 10.f * log10f(psd[FIRST + i] + floor_);
    cum[0] = 0.f;
    for (int i = 0; i < BINS + 2 * HALF; i++) {
        int b = i - HALF;
        b = b < 0 ? 0 : b >= BINS ? BINS - 1 : b;    /* edges repeat, as in training */
        cum[i + 1] = cum[i] + (L[b] - L[0]);
    }
    int16_t *f = s_feat[s_head];
    for (int i = 0; i < BINS; i++) {
        float v = L[i] - L[0] - (cum[i + 2 * HALF + 1] - cum[i]) * (1.f / (2 * HALF + 1));
        v = v < -6.f ? -6.f : v > 15.f ? 15.f : v;
        f[i] = (int16_t)lrintf(v * (Q / 5.f));
    }
    s_head = (s_head + 1) % FRAMES;                  /* now the oldest one */
    if (s_have < FRAMES) {
        if (++s_have < FRAMES) return false;
        s_since = TW_NET_EVERY - 1;                  /* first score as soon as 2 s are in */
    }
    if (++s_since < TW_NET_EVERY) return false;
    s_since = 0;

    out->raw = run();
    s_scores[s_nscore++ % TW_NET_SMOOTH] = out->raw;
    const int n = s_nscore < TW_NET_SMOOTH ? s_nscore : TW_NET_SMOOTH;
    float a = 0.f;
    for (int i = 0; i < n; i++) a += s_scores[i];
    out->score = a / (float)n;
    out->ready = s_nscore >= TW_NET_SMOOTH;
    if (s_nscore >= 2 * TW_NET_SMOOTH) s_nscore -= TW_NET_SMOOTH;
    return true;
}

float tw_net_default_line(void) { return TW_NET_LINE; }
float tw_net_pair_line(void)    { return TW_NET_LINE_PAIR; }
const char *tw_net_name(void)   { return TW_NET_NAME; }
