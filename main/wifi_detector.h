#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void wifi_detector_init(void);
void WifiDetectorTask(void *arg);
void wifi_detector_pcm(const int32_t *samples, int count);
/* score is NAN without the trained net, or before it has heard enough. */
void wifi_detector_level(float laeq, float lzeq, float dbfs, bool alarm, uint32_t dma_overflows,
                         float score, float line);
/* This board's own key: the password of its network, and what a listener must send first. */
const char *wifi_detector_key(void);
#ifdef __cplusplus
}
#endif
