/*
 * audio_task.h — AudioTask declaration (pinned to Core 1)
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Entry point for the audio engine task.
 * Launched via xTaskCreatePinnedToCore() in main.cpp.
 * pvParameters is unused (pass NULL).
 */
void AudioTask(void *pvParameters);

/* CONFIG_TRIPWIRE_NET only. */
float     audio_line(void);            /* the net alarms above this score    */
float     audio_default_line(void);    /* the one it was given in training   */
float     audio_pair_line(void);       /* lower, where two posts must agree  */
esp_err_t audio_set_line(float line);  /* takes effect at once, kept in NVS  */
void      audio_stream(bool on);       /* the mic's sound over USB, as text  */

#ifdef __cplusplus
}
#endif
