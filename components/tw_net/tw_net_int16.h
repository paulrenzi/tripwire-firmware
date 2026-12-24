/*
 * tw_net_int16.h - the same network in whole numbers, for Arm Cortex-M4 and M33
 *
 * Included by tw_net.c in place of the float layers when TW_NET_INT16 is 1.
 * Those chips multiply two pairs of 16-bit numbers and add them up in one
 * cycle (SMLAD). One score takes 19.6 M cycles against 33.4 M for the float
 * version, counted in an emulator with the weights in RAM.
 * On any other machine it runs in plain C and gives the same numbers, which is
 * how the host test checks it.
 */
#pragma once

#include "tw_net_weights_int16.h"

#if defined(__ARM_FEATURE_DSP) && __ARM_FEATURE_DSP
#include <arm_acle.h>
#define MAC2(x, y, a)   __smlad((x), (y), (a))
#define LOW2(a, b)      ((int32_t)(((uint32_t)(a) & 0xFFFFu) | ((uint32_t)(b) << 16)))
#define HIGH2(a, b)     ((int32_t)(((uint32_t)(a) >> 16) | ((uint32_t)(b) & 0xFFFF0000u)))
#else
static inline int32_t MAC2(int32_t x, int32_t y, int32_t a)
{
    return a + (int32_t)(int16_t)x * (int16_t)y + (int32_t)(int16_t)(x >> 16) * (int16_t)(y >> 16);
}
static inline int32_t LOW2(int32_t a, int32_t b)  { return (int32_t)(((uint32_t)a & 0xFFFFu) | ((uint32_t)b << 16)); }
static inline int32_t HIGH2(int32_t a, int32_t b) { return (int32_t)(((uint32_t)a >> 16) | ((uint32_t)b & 0xFFFF0000u)); }
#endif

static inline int32_t two(const int16_t *p) { int32_t v; __builtin_memcpy(&v, p, 4); return v; }

/* sum * mult / 2^32, rounded, never below 0 (ReLU) or above the largest step */
static inline int16_t step(int32_t sum, int32_t mult)
{
    if (sum <= 0) return 0;
    const int32_t v = (int32_t)(((int64_t)sum * mult + (1LL << 31)) >> 32);
    return (int16_t)(v > TQ_MAX ? TQ_MAX : v);
}

typedef struct {
    int kh, ph, sw, tin, tout, cin, cout;
    const int16_t *dw, *pw;             /* stage 0 has only dw: its one full convolution */
    const int32_t *dwb, *dwm, *pwb, *pwm;
    int16_t *ring, *out;
    int count;
} stage_t;

static int16_t r0[7 * 61 + 1] __attribute__((aligned(4))), r1[5 * 31 * 16] __attribute__((aligned(4))), r2[5 * 31 * 24] __attribute__((aligned(4))),
               r3[5 * 16 * 32] __attribute__((aligned(4))), r4[5 * 16 * 48] __attribute__((aligned(4)));
static int16_t o0[31 * 16] __attribute__((aligned(4))), o1[31 * 24] __attribute__((aligned(4))), o2[16 * 32] __attribute__((aligned(4))),
               o3[16 * 48] __attribute__((aligned(4))), o4[8 * 64] __attribute__((aligned(4)));
static const int16_t s_none[48] __attribute__((aligned(4)));

static stage_t S[5] = {
    { 7, 3, 2, 61, 31,  1, 16, tq_w0,  0,      tq_b0,  tq_m0,  0,      0,      r0, o0, 0 },
    { 5, 2, 1, 31, 31, 16, 24, tq_dw1, tq_pw1, tq_db1, tq_dm1, tq_pb1, tq_pm1, r1, o1, 0 },
    { 5, 2, 2, 31, 16, 24, 32, tq_dw2, tq_pw2, tq_db2, tq_dm2, tq_pb2, tq_pm2, r2, o2, 0 },
    { 5, 2, 1, 16, 16, 32, 48, tq_dw3, tq_pw3, tq_db3, tq_dm3, tq_pb3, tq_pm3, r3, o3, 0 },
    { 5, 2, 2, 16,  8, 48, 64, tq_dw4, tq_pw4, tq_db4, tq_dm4, tq_pb4, tq_pm4, r4, o4, 0 },
};

static int32_t s_sum[64];
static int16_t s_max[64];
static int     s_cells;

static void push_row(int k, const int16_t *row)
{
    stage_t *g = &S[k];
    const int n = g->tin * g->cin;
    int16_t *dst = g->ring + (g->count % g->kh) * n;
    if (row) memcpy(dst, row, (size_t)n * sizeof(int16_t));
    else     memset(dst, 0, (size_t)n * sizeof(int16_t));
    g->count++;
    const int done = g->count - g->kh;
    if (done < 0 || (done & 1)) return;              /* every stage steps two rows */

    const int16_t *rows[7];
    for (int j = 0; j < g->kh; j++) rows[j] = g->ring + ((done + j) % g->kh) * n;

    for (int t = 0; t < g->tout; t++) {
        int16_t *out = g->out + t * g->cout;
        const int t0 = t * g->sw - 1;
        if (k == 0) {
            int16_t v[22] __attribute__((aligned(4)));
            const int first = t0 < 0, last = t0 + 2 >= g->tin;
            for (int j = 0; j < 7; j++) {
                const int16_t *x = rows[j] + t0;
                v[j * 3]     = first ? 0 : x[0];
                v[j * 3 + 1] = x[1];
                v[j * 3 + 2] = last ? 0 : x[2];
            }
            v[21] = 0;
            const int16_t *w = g->dw;
            for (int c = 0; c < 16; c++, w += 22) {
                int32_t a = g->dwb[c];
                for (int i = 0; i < 22; i += 2) a = MAC2(two(w + i), two(v + i), a);
                out[c] = step(a, g->dwm[c]);
            }
            continue;
        }
        const int16_t *tap[16];
        for (int j = 0; j < 5; j++)
            for (int i = 0; i < 3; i++) {
                const int p = t0 + i;
                tap[j * 3 + i] = (p < 0 || p >= g->tin) ? s_none : rows[j] + p * g->cin;
            }
        tap[15] = s_none;
        int32_t acc[48];
        memcpy(acc, g->dwb, (size_t)g->cin * sizeof(int32_t));
        const int16_t *w = g->dw;
        for (int q = 0; q < 16; q += 4) {
            const int16_t *a = tap[q], *b = tap[q + 1], *c = tap[q + 2], *d = tap[q + 3];
            for (int i = 0; i < g->cin; i += 2, w += 8) {
                const int32_t xa = two(a + i), xb = two(b + i), xc = two(c + i), xd = two(d + i);
                int32_t e = acc[i], f = acc[i + 1];
                e = MAC2(LOW2(xa, xb),  two(w),     e);
                f = MAC2(HIGH2(xa, xb), two(w + 2), f);
                e = MAC2(LOW2(xc, xd),  two(w + 4), e);
                f = MAC2(HIGH2(xc, xd), two(w + 6), f);
                acc[i] = e; acc[i + 1] = f;
            }
        }
        int16_t h[48] __attribute__((aligned(4)));
        for (int c = 0; c < g->cin; c++) h[c] = step(acc[c], g->dwm[c]);
        const int16_t *pw = g->pw;
        for (int c = 0; c < g->cout; c++, pw += g->cin) {
            int32_t a = g->pwb[c];
            for (int i = 0; i < g->cin; i += 8) {
                a = MAC2(two(pw + i),     two(h + i),     a);
                a = MAC2(two(pw + i + 2), two(h + i + 2), a);
                a = MAC2(two(pw + i + 4), two(h + i + 4), a);
                a = MAC2(two(pw + i + 6), two(h + i + 6), a);
            }
            out[c] = step(a, g->pwm[c]);
        }
    }

    if (k < 4) { push_row(k + 1, g->out); return; }
    for (int t = 0; t < g->tout; t++)
        for (int c = 0; c < 64; c++) {
            const int16_t v = g->out[t * 64 + c];
            s_sum[c] += v;
            if (v > s_max[c]) s_max[c] = v;
        }
    s_cells += g->tout;
}

static float run(void)
{
    memset(s_sum, 0, sizeof s_sum);
    memset(s_max, 0, sizeof s_max);
    s_cells = 0;
    for (int k = 0; k < 5; k++) {
        S[k].count = 0;
        for (int j = 0; j < S[k].ph; j++) push_row(k, 0);
    }
    int16_t row[FRAMES];
    for (int b = 0; b < BINS; b++) {
        for (int t = 0, at = s_head; t < FRAMES; t++) { row[t] = s_feat[at][b]; if (++at == FRAMES) at = 0; }
        push_row(0, row);
    }
    for (int k = 0; k < 5; k++)
        for (int j = 0; j < S[k].ph; j++) push_row(k, 0);

    float a = tw_ob;
    for (int c = 0; c < 64; c++)
        a += tq_unit * (tw_ow[c] * ((float)s_sum[c] / (float)s_cells) + tw_ow[64 + c] * (float)s_max[c]);
    return a;
}
