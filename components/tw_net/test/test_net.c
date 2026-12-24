/* Runs recorded sound through the C net and compares every score with PyTorch's.
 *
 * net_vectors.bin: u32 magic 'TWNV', u32 clips; per clip u32 samples, u32 scores,
 * i16 pcm[samples], f32 scores[scores] (raw 2 s scores, one per 16 spectra). */
#include "tw_net.h"

#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const double PI = 3.14159265358979323846;

static void fft(double complex *x, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { double complex t = x[i]; x[i] = x[j]; x[j] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const double complex wl = cexp(-2.0 * PI * I / len);
        for (int i = 0; i < n; i += len) {
            double complex w = 1;
            for (int k = 0; k < len / 2; k++) {
                const double complex u = x[i + k], v = x[i + k + len / 2] * w;
                x[i + k] = u + v; x[i + k + len / 2] = u - v; w *= wl;
            }
        }
    }
}

static void need(size_t got, size_t want) { if (got != want) { puts("short file"); exit(2); } }

int main(int argc, char **argv)
{
    FILE *f = fopen(argc > 1 ? argv[1] : "net_vectors.bin", "rb");
    if (!f) { puts("no vectors"); return 2; }
    uint32_t h[2];
    need(fread(h, 4, 2, f), 2);
    if (h[0] != 0x564E5754u) { puts("bad magic"); return 2; }
    int bad = 0, total = 0;
    double worst = 0;
    for (uint32_t c = 0; c < h[1]; c++) {
        uint32_t n[2];
        need(fread(n, 4, 2, f), 2);
        int16_t *pcm = malloc(n[0] * 2u);
        float *want = malloc(n[1] * 4u);
        need(fread(pcm, 2, n[0], f), n[0]);
        need(fread(want, 4, n[1], f), n[1]);
        /* the answer must not depend on the microphone's gain */
        const double gains[2] = { 1.0, 0.01 };
        for (int g = 0; g < 2; g++) {
            tw_net_reset();
            uint32_t k = 0;
            for (uint32_t at = 0; at + TW_NET_FFT <= n[0]; at += TW_NET_HOP) {
                double complex x[TW_NET_FFT];
                float psd[TW_NET_PSD];
                for (int i = 0; i < TW_NET_FFT; i++)
                    x[i] = gains[g] * pcm[at + i] / 32768.0 * 0.5 * (1.0 - cos(2.0 * PI * i / (TW_NET_FFT - 1)));
                fft(x, TW_NET_FFT);
                for (int i = 0; i < TW_NET_PSD; i++) psd[i] = (float)(creal(x[i]) * creal(x[i]) + cimag(x[i]) * cimag(x[i]));
                tw_net_out_t o;
                if (!tw_net_push(psd, &o)) continue;
                if (k >= n[1]) { puts("too many scores"); return 1; }
                const double d = fabs((double)o.raw - want[k++]);
                if (d > worst) worst = d;
                total++;
                if (d > 0.10) { bad++; printf("clip %u score %u: C %.3f, PyTorch %.3f\n", c, k - 1, o.raw, want[k - 1]); }
            }
            if (k != n[1]) { printf("clip %u: %u scores, wanted %u\n", c, k, n[1]); return 1; }
        }
        free(pcm); free(want);
    }
    fclose(f);
    printf("%s: %d scores, %d differ by more than 0.10, worst %.4f\n", bad ? "FAIL" : "PASS", total, bad, worst);
    return bad != 0;
}
