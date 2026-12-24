/*
 * tw_net.h - the trained drone detector, in plain C
 *
 * Feed it one power spectrum per 512 new samples (16 kHz, 1024-point Hann FFT,
 * bins 0..512). Every 16 spectra, about twice a second, it scores the last 2 s.
 * The answer it returns is the average of the last five scores, about 4 s of
 * sound. The microphone's gain doesn't matter: only shape is used.
 *
 * Trained by tripwire/tools/detector/cnn41.py; weights written by export41.py.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TW_NET_HOP     512   /* new samples per spectrum                 */
#define TW_NET_FFT     1024
#define TW_NET_PSD     513   /* spectrum length: bins 0..Nyquist         */
/* Twice a second, averaged over 5. A slow chip can be built with 32 and 3: once
 * a second over the same 4 s, for half the work. Scored on 565 hours of sound
 * it hears as well (tripwire/tools/detector/pairs41.py). */
#ifndef TW_NET_EVERY
#define TW_NET_EVERY   16    /* spectra between scores                   */
#define TW_NET_SMOOTH  5     /* scores averaged into the answer          */
#endif

typedef struct {
    float raw;     /* score of the last 2 s                              */
    float score;   /* average of the last TW_NET_SMOOTH scores           */
    bool  ready;   /* false until that many scores exist (about 4 s)     */
} tw_net_out_t;

/* Forget all sound heard so far. */
void tw_net_reset(void);

/* Add one spectrum. Returns true when *out holds a new score. */
bool tw_net_push(const float *psd, tw_net_out_t *out);

/* The alarm line this net was given in training (see tw_net_weights.h). */
float tw_net_default_line(void);

/* A lower line, for posts where two must agree within 10 s (about one false
 * alarm a week between them). Alone, a post at this line is wrong too often. */
float tw_net_pair_line(void);

/* Short name of the net, for the boot log. */
const char *tw_net_name(void);

#ifdef __cplusplus
}
#endif
