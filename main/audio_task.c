/*
 * audio_task.c — I2S + ESP-DSP FFT harmonic drone detector (Core 1)
 */

#include "audio_task.h"
#include "audio_processor.h"
#include "drone_detector.h"
#include "pin_config.h"

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "sdkconfig.h"
#ifdef CONFIG_TRIPWIRE_WIFI_DETECTOR
#include "wifi_detector.h"
#endif

#if CONFIG_BATEAR_ROLE_WIRED_DETECTOR
#include "tf_recorder.h"
#endif

#if CONFIG_TRIPWIRE_NET
#include <stdio.h>
#include <string.h>
#include "mbedtls/base64.h"
#include "nvs.h"
#include "tw_net.h"
#endif

static const char *TAG = "audio";

#define I2S_MIC_BCLK_GPIO   ((gpio_num_t)PIN_I2S_BCLK)
#define I2S_MIC_WS_GPIO     ((gpio_num_t)PIN_I2S_WS)
#define I2S_MIC_DIN_GPIO    ((gpio_num_t)PIN_I2S_DIN)

#define SAMPLE_RATE_HZ      AUDIO_PROC_SAMPLE_RATE_HZ
#define FRAME_SAMPLES       AUDIO_PROC_FFT_SIZE
#define HOP_MS              100

/* Fundamental search band (Hz); 3×f0 must stay below Nyquist (8 kHz). */
#define HARM_F0_MIN_HZ      180.f
#define HARM_F0_MAX_HZ      2400.f

#define EMA_ALPHA           0.25f
#define CONF_ON             0.30f
#define CONF_OFF            0.18f
#define SUSTAIN_FRAMES_ON   2
#define SUSTAIN_FRAMES_OFF  8
/* Below this windowed RMS a frame counts as silence and is not analysed.
 * Batear's 0.0004 (-68 dBFS) sits near 57 dB SPL at the mic: louder than a
 * quiet field, so a distant drone could never be heard. 0.00003 (-90 dBFS,
 * about 37 dB SPL) sits just above the INMP441's own hiss (about 33 dB(A)). */
#define RMS_MIN             0.00003f

/* Level at the mic in dB SPL for a windowed RMS of 1.0: the INMP441 and the
 * ICS-43434 both read -26 dBFS (re a full-scale sine) at 94 dB SPL, so an RMS
 * of 1.0 is 94 + 26 + 3.0 = 123.0 dB SPL, plus 4.3 dB for the Hann window's
 * mean square of 3/8. */
#define LEVEL_DB_AT_WIN_RMS1  (123.0f - 10.f * log10f(0.375f))

static float __attribute__((aligned(16))) s_fft_work[2 * FRAME_SAMPLES];
static int32_t __attribute__((aligned(16))) s_raw[FRAME_SAMPLES];
/* Stereo DMA: L,R pairs — ESP32-S3 Philips RX (see i2s_microphone_init). */
static int32_t __attribute__((aligned(16))) s_stereo[FRAME_SAMPLES * 2];

#if CONFIG_BATEAR_ROLE_WIRED_DETECTOR
/* Down-sampled buffer handed off to the TF recorder — int16 mono @ 16 kHz.
 * The 32-bit I2S word from the ICS-43434 carries 24 valid bits in the upper
 * portion; right-shift by 16 keeps the most significant 16 bits. */
static int16_t __attribute__((aligned(16))) s_pcm16[FRAME_SAMPLES];
#endif

static i2s_chan_handle_t s_rx = NULL;
#if defined(CONFIG_TRIPWIRE_WIFI_DETECTOR) && !CONFIG_TRIPWIRE_NET
static uint32_t s_dma_overflows;
static bool mic_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *ctx)
{
    (void)handle; (void)event; (void)ctx;
    __atomic_fetch_add(&s_dma_overflows, 1, __ATOMIC_RELAXED);
    return false;
}
#endif

/* IEC 61672 A-weighting, as a power gain, per PSD bin. */
static float s_aw2[AUDIO_PROC_PSD_BINS];

static void build_a_weighting(void)
{
    for (int k = 0; k < AUDIO_PROC_PSD_BINS; k++) {
        const double f2 = (double)(k * AUDIO_PROC_BIN_HZ) * (double)(k * AUDIO_PROC_BIN_HZ);
        const double ra = (148693636.0 * f2 * f2) /
                          ((f2 + 424.36) * sqrt((f2 + 11599.29) * (f2 + 544496.41)) * (f2 + 148693636.0));
        s_aw2[k] = (float)(ra * ra * 1.584893192);  /* +2.00 dB: 0 dB at 1 kHz */
    }
}

/* Share of a frame's power that survives A-weighting. Interior bins stand for
 * both halves of the spectrum, so they count twice. */
static float a_weighted_share(const float *psd)
{
    double all = 0.0, a = 0.0;
    for (int k = 0; k < AUDIO_PROC_PSD_BINS; k++) {
        const double c = (k == 0 || k == AUDIO_PROC_PSD_BINS - 1) ? 1.0 : 2.0;
        all += c * psd[k];
        a   += c * psd[k] * s_aw2[k];
    }
    return all > 0.0 ? (float)(a / all) : 0.f;
}
static float             s_conf_ema = 0.f;

/* Once a second, the A-weighted level at the mic: the logger reads it over USB
 * and sets the mic phone's meter from it. gate is the RMS below which a frame
 * isn't analysed, 0 for no gate. */
static void log_level(float share, float rms, float gate)
{
    static double  lvl_a = 0.0, lvl_z = 0.0;
    static int     lvl_n = 0;
    static int64_t lvl_t0 = 0;
    const double ms = (double)rms * (double)rms;
    lvl_a += ms * share;
    lvl_z += ms;
    lvl_n++;
    const int64_t t = esp_timer_get_time();
    if (lvl_t0 == 0) lvl_t0 = t;
    if (t - lvl_t0 < 1000000LL) return;
    const double la = lvl_a / lvl_n, lz = lvl_z / lvl_n;
    ESP_LOGI(TAG, "level: LAeq=%.1f dBA LZeq=%.1f dB rms=%.1f dBFS gate=%.1f dBFS",
             la > 0.0 ? 10.0 * log10(la) + LEVEL_DB_AT_WIN_RMS1 : 0.0,
             lz > 0.0 ? 10.0 * log10(lz) + LEVEL_DB_AT_WIN_RMS1 : 0.0,
             lz > 0.0 ? 10.0 * log10(lz) : -120.0,
             gate > 0.f ? 20.0 * log10(gate) : -120.0);
    lvl_a = lvl_z = 0.0; lvl_n = 0; lvl_t0 = t;
}

#if CONFIG_TRIPWIRE_NET
/* Sound the I2S driver threw away because nobody read it in time. */
static volatile uint32_t s_lost;

static bool IRAM_ATTR on_rx_overflow(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    (void)h; (void)e; (void)ctx;
    s_lost++;
    return false;
}
#endif

static esp_err_t i2s_microphone_init(void)
{
    /*
     * ESP32-S3 Philips default slot_mask is BOTH (see i2s_std.h). Using MONO mode
     * (active_slot=1) with that mask can yield all-zero RX; use STEREO + software
     * deinterleave — same effective data as legacy ESP32 mono + LEFT.
     */
#ifdef PIN_MIC_LR
    gpio_reset_pin((gpio_num_t)PIN_MIC_LR);
    gpio_set_level((gpio_num_t)PIN_MIC_LR, 0);
    gpio_set_direction((gpio_num_t)PIN_MIC_LR, GPIO_MODE_OUTPUT);
#endif
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
#if CONFIG_TRIPWIRE_NET
    chan_cfg.dma_desc_num  = 16;   /* 256 ms: rides out one run of the net */
#else
    chan_cfg.dma_desc_num  = 6;
#endif
    chan_cfg.dma_frame_num = 256;

    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                         I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk  = I2S_GPIO_UNUSED,
            .bclk  = I2S_MIC_BCLK_GPIO,
            .ws    = I2S_MIC_WS_GPIO,
            .dout  = I2S_GPIO_UNUSED,
            .din   = I2S_MIC_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;

    err = i2s_channel_init_std_mode(s_rx, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return err;
    }
#if CONFIG_TRIPWIRE_NET
    const i2s_event_callbacks_t cbs = { .on_recv_q_ovf = on_rx_overflow };
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(s_rx, &cbs, NULL));
#elif defined(CONFIG_TRIPWIRE_WIFI_DETECTOR)
    i2s_event_callbacks_t callbacks = {.on_recv_q_ovf = mic_overflow};
    err = i2s_channel_register_event_callback(s_rx, &callbacks, NULL);
    if (err != ESP_OK) return err;
#endif
    return i2s_channel_enable(s_rx);
}

/**
 * Block until one full FRAME_SAMPLES mono int32 frame is available.
 * Accumulates partial reads so FreeRTOS I2S DMA chunking never drops samples.
 */
/** First-frame + rare heartbeat so bring-up shows mic activity (not only on ALARM). */
static float raw_i32_rms_norm(const int32_t *s, int n)
{
    if (n <= 0 || s == NULL) {
        return 0.f;
    }
    double acc = 0.0;
    for (int i = 0; i < n; i++) {
        const double v = (double)s[i] / 2147483648.0;
        acc += v * v;
    }
    return (float)sqrt(acc / (double)n);
}

static void log_pcm_int32_span(const int32_t *s, int n, float raw_rms_norm, const char *note)
{
    if (n <= 0 || s == NULL) {
        return;
    }
    int32_t lo = s[0], hi = s[0];
    for (int i = 1; i < n; i++) {
        if (s[i] < lo) {
            lo = s[i];
        }
        if (s[i] > hi) {
            hi = s[i];
        }
    }
    ESP_LOGI(TAG, "mic %s: int32 min=%" PRId32 " max=%" PRId32 " span=%" PRId32 " raw_rms~%.5f",
             note, lo, hi, (int32_t)(hi - lo), raw_rms_norm);
}

static bool read_pcm_chunk_bytes(uint8_t *dst, size_t need_bytes)
{
    size_t got = 0;
    while (got < need_bytes) {
        size_t    chunk = 0;
        esp_err_t e     = i2s_channel_read(s_rx, dst + got, need_bytes - got, &chunk, pdMS_TO_TICKS(1000));
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "I2S read err %s", esp_err_to_name(e));
            return false;
        }
        if (chunk == 0) {
            vTaskDelay(1);
            continue;
        }
        got += chunk;
    }
    return true;
}

/** STEREO Philips: read 2 * n int32 (L,R,…), copy one channel to mono `out`. */
static bool read_pcm_frame_i32(int32_t *out, int n)
{
    if (n <= 0 || n > FRAME_SAMPLES) {
        return false;
    }
    const size_t need_bytes = (size_t)n * 2u * sizeof(int32_t);
    if (!read_pcm_chunk_bytes((uint8_t *)s_stereo, need_bytes)) {
        return false;
    }
#if CONFIG_BATEAR_I2S_MIC_SLOT_RIGHT
    const unsigned ch = 1u;
#else
    const unsigned ch = 0u;
#endif
    for (int i = 0; i < n; i++) {
        out[i] = s_stereo[i * 2 + ch];
    }
    return true;
}

static void push_event(DroneEventType type, float ratio, int active, float rms)
{
    DroneEvent_t ev = {
        .type         = type,
        .peak_ratio   = ratio,
        .f0_bin       = active,
        .rms          = rms,
        .timestamp_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS),
    };
    if (xQueueSend(g_drone_event_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full — dropped 0x%02X", (unsigned)type);
    }
}

#if CONFIG_TRIPWIRE_NET
/* ------------------------------------------------------------------------
 * Tripwire: the trained net, listening without a gap
 * ---------------------------------------------------------------------- */

#define NET_CLEAR_AFTER  8       /* scores below the line before CLEAR: about 4 s */
#define PCM_SHIFT        14      /* 16-bit copy at +12 dB: clips at about 108 dB SPL */

static volatile float s_line;
static volatile bool  s_stream;
#ifndef CONFIG_TRIPWIRE_WIFI_DETECTOR
static QueueHandle_t  s_pcm_q;
#endif

typedef struct {
    uint32_t seq;
    int16_t  pcm[TW_NET_HOP];
} pcm_block_t;

float audio_line(void) { return s_line; }

esp_err_t audio_set_line(float line)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("tw_cfg", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_i32(h, "line_milli", (int32_t)lrintf(line * 1000.f));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) s_line = line;
    return err;
}

float audio_default_line(void) { return tw_net_default_line(); }
float audio_pair_line(void)    { return tw_net_pair_line(); }
void  audio_stream(bool on)    { s_stream = on; }

static void load_line(void)
{
    s_line = tw_net_default_line();
    nvs_handle_t h;
    int32_t milli;
    if (nvs_open("tw_cfg", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_i32(h, "line_milli", &milli) == ESP_OK) s_line = (float)milli / 1000.f;
    nvs_close(h);
}

#ifndef CONFIG_TRIPWIRE_WIFI_DETECTOR      /* that build sends the sound over Wi-Fi, and needs the memory */
/* Sends the microphone's own sound over USB, one text line per 32 ms:
 *   ~A <block number> <base64 of 512 little-endian int16>
 * On its own core and at low priority, so a slow PC can't hold up the mic. */
static void StreamTask(void *arg)
{
    (void)arg;
    static pcm_block_t   b;
    static unsigned char line[16 + 4 * ((sizeof b.pcm + 2) / 3) + 2];
    for (;;) {
        if (xQueueReceive(s_pcm_q, &b, portMAX_DELAY) != pdTRUE) continue;
        const int n = snprintf((char *)line, 16, "~A %08" PRIx32 " ", b.seq);
        size_t got = 0;
        if (mbedtls_base64_encode(line + n, sizeof line - (size_t)n - 1, &got,
                                  (const unsigned char *)b.pcm, sizeof b.pcm) != 0) continue;
        line[(size_t)n + got] = '\n';
        fwrite(line, 1, (size_t)n + got + 1, stdout);
    }
}
#endif

#ifdef CONFIG_TRIPWIRE_WIFI_DETECTOR
static double s_pw_a, s_pw_z;    /* power since the last report, A-weighted and flat */
static int    s_pw_n;

static float as_db(double sum) { return sum > 0.0 ? (float)(10.0 * log10(sum / s_pw_n)) : -120.f; }

/** Once a score: the level since the last one, the score and the alarm state. */
static void wifi_report(const tw_net_out_t *o, float line, bool alarm)
{
    wifi_detector_level(as_db(s_pw_a) + LEVEL_DB_AT_WIN_RMS1, as_db(s_pw_z) + LEVEL_DB_AT_WIN_RMS1,
                        as_db(s_pw_z), alarm, s_lost, o->ready ? o->score : NAN, line);
    s_pw_a = s_pw_z = 0.0;
    s_pw_n = 0;
}
#endif

static void net_loop(void)
{
    load_line();
    tw_net_reset();
#ifndef CONFIG_TRIPWIRE_WIFI_DETECTOR
    static pcm_block_t blk;
    s_pcm_q = xQueueCreate(8, sizeof(pcm_block_t));
    if (s_pcm_q == NULL ||
        xTaskCreatePinnedToCore(StreamTask, "StreamTask", 4096, NULL, 2, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "no room for the USB sound stream");
        s_pcm_q = NULL;
    }
#endif
    ESP_LOGI(TAG, "net: %s, alarm line %.2f (trained line %.2f)", tw_net_name(),
             (double)s_line, (double)tw_net_default_line());

    while (!read_pcm_frame_i32(s_raw, FRAME_SAMPLES)) vTaskDelay(pdMS_TO_TICKS(10));
    log_pcm_int32_span(s_raw, FRAME_SAMPLES, raw_i32_rms_norm(s_raw, FRAME_SAMPLES), "first frame");

    bool     alarm = false;
    int      below = 0, count = 0;
    uint32_t hop = 0, lost_seen = s_lost;
    for (;;) {
        memmove(s_raw, s_raw + TW_NET_HOP, TW_NET_HOP * sizeof(int32_t));
        if (!read_pcm_frame_i32(s_raw + TW_NET_HOP, TW_NET_HOP)) {
            tw_net_reset();
            continue;
        }
        hop++;
#ifdef CONFIG_TRIPWIRE_WIFI_DETECTOR
        wifi_detector_pcm(s_raw + TW_NET_HOP, TW_NET_HOP);
#else
        if (s_stream && s_pcm_q != NULL) {
            blk.seq = hop;
            for (int i = 0; i < TW_NET_HOP; i++) {
                const int32_t v = s_raw[TW_NET_HOP + i] >> PCM_SHIFT;
                blk.pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            (void)xQueueSend(s_pcm_q, &blk, 0);   /* full: the block number shows the gap */
        }
#endif
        if (audio_processor_compute_psd(s_fft_work, s_raw, FRAME_SAMPLES) != ESP_OK) continue;
        const float *psd = audio_processor_last_psd();
        const float  rms = audio_processor_last_rms();
        const float  share = a_weighted_share(psd);
        log_level(share, rms, 0.f);
#ifdef CONFIG_TRIPWIRE_WIFI_DETECTOR
        s_pw_z += (double)rms * rms;
        s_pw_a += (double)rms * rms * share;
        s_pw_n++;
#endif

        tw_net_out_t  o;
        const int64_t t0 = esp_timer_get_time();
        if (!tw_net_push(psd, &o)) continue;
        const int ms = (int)((esp_timer_get_time() - t0) / 1000);
        const float line = s_line;
        ESP_LOGI(TAG, "net: score=%.2f raw=%.2f line=%.2f alarm=%d ready=%d ms=%d lost=%" PRIu32 " at=%" PRIu32,
                 (double)o.score, (double)o.raw, (double)line, alarm, o.ready, ms, s_lost, hop);
        if (s_lost != lost_seen) {
            ESP_LOGW(TAG, "mic: lost %" PRIu32 " blocks of 16 ms", s_lost - lost_seen);
            lost_seen = s_lost;
        }
        if (rms < 1e-6f) ESP_LOGW(TAG, "mic: silent. Check its wires");
#ifdef CONFIG_TRIPWIRE_WIFI_DETECTOR
        wifi_report(&o, line, o.ready && (o.score > line || (alarm && below + 1 < NET_CLEAR_AFTER)));
#endif
        if (!o.ready) continue;

        /* 0.5 at the line, for the packet's confidence byte and the logger */
        const float conf = 1.f / (1.f + expf(line - o.score));
        if (o.score > line) {
            below = 0;
            if (!alarm) {
                HarmonicAnalysisResult hr;
                (void)analyze_harmonics(psd, AUDIO_PROC_PSD_BINS, HARM_F0_MIN_HZ, HARM_F0_MAX_HZ, &hr);
                alarm = true;
                ESP_LOGW(TAG, "ALARM #%d: f0=%.1f Hz conf=%.2f rms=%.5f",
                         ++count, (double)hr.fundamental_hz, (double)conf, (double)rms);
                push_event(DRONE_EVENT_ALARM, conf,
                           hr.fundamental_bin > 255 ? 255 : hr.fundamental_bin, rms);
            }
        } else if (alarm && ++below >= NET_CLEAR_AFTER) {
            alarm = false;
            ESP_LOGI(TAG, "CLEAR (score=%.2f)", (double)o.score);
            push_event(DRONE_EVENT_CLEAR, conf, 0, rms);
        }
    }
}
#endif /* CONFIG_TRIPWIRE_NET */

void AudioTask(void *pvParameters)
{
    (void)pvParameters;

    ESP_LOGI(TAG, "AudioTask start (core %d) FFT N=%d", xPortGetCoreID(), FRAME_SAMPLES);

    esp_err_t err = audio_processor_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio_processor_init failed — suspending");
        vTaskSuspend(NULL);
        return;
    }

    err = i2s_microphone_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S init failed: %s — suspending", esp_err_to_name(err));
        audio_processor_deinit();
        vTaskSuspend(NULL);
        return;
    }
    ESP_LOGI(TAG, "I2S OK — port0 STEREO→mono BCLK=%d WS=%d DIN=%d",
             PIN_I2S_BCLK, PIN_I2S_WS, PIN_I2S_DIN);

    build_a_weighting();

#if CONFIG_TRIPWIRE_NET
    net_loop();   /* never returns */
#endif

    int  sustain_on      = 0;
    int  sustain_off     = 0;
    bool alarm           = false;
    int  detection_count = 0;
    bool mic_diag_logged = false;
    int  frames_total    = 0;

    for (;;) {
        if (!read_pcm_frame_i32(s_raw, FRAME_SAMPLES)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

#ifdef CONFIG_TRIPWIRE_WIFI_DETECTOR
        wifi_detector_pcm(s_raw, FRAME_SAMPLES);
#endif
        if (!mic_diag_logged) {
            log_pcm_int32_span(s_raw, FRAME_SAMPLES, raw_i32_rms_norm(s_raw, FRAME_SAMPLES), "first frame");
            mic_diag_logged = true;
        }

#if CONFIG_BATEAR_ROLE_WIRED_DETECTOR
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            s_pcm16[i] = (int16_t)(s_raw[i] >> 16);
        }
        tf_recorder_push_pcm(s_pcm16, FRAME_SAMPLES);
#endif

#if CONFIG_BATEAR_AUDIO_PERF_LOG
        const int64_t t_psd_start = esp_timer_get_time();
#endif
        err = audio_processor_compute_psd(s_fft_work, s_raw, FRAME_SAMPLES);
#if CONFIG_BATEAR_AUDIO_PERF_LOG
        const int32_t dt_psd_us = (int32_t)(esp_timer_get_time() - t_psd_start);
#endif
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "compute_psd: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(HOP_MS));
            continue;
        }

        const float *psd = audio_processor_last_psd();
        const float rms  = audio_processor_last_rms();
        const float weighted_share = a_weighted_share(psd);

        log_level(weighted_share, rms, RMS_MIN);

        frames_total++;
        if ((frames_total % 300) == 0) {
            ESP_LOGI(TAG, "mic heartbeat (~30s): win_rms=%.5f (gate %.4f)", rms, RMS_MIN);
            /* Silence-recovery policy:
             *   - 1st silent heartbeat (~30 s): restart the I2S channel once
             *     in case the ESP-side DMA is stuck.
             *   - Subsequent silent heartbeats: just warn. The ICS-43434 can
             *     latch up after a 3.3 V transient (e.g. SD card yank); the
             *     mic recovers on its own in 1–3 minutes when its internal
             *     brown-out logic releases. ESP-side I2S restarts don't help
             *     because we can't power-cycle the mic in software. */
            static int  silent_streak = 0;
            static bool restart_tried = false;
            if (rms < 1e-6f) {
                silent_streak++;
                if (silent_streak == 1 && !restart_tried) {
                    ESP_LOGW(TAG, "I2S silent — trying one channel restart");
                    esp_err_t e1 = i2s_channel_disable(s_rx);
                    esp_err_t e2 = i2s_channel_enable(s_rx);
                    ESP_LOGI(TAG, "I2S restart: disable=%s enable=%s",
                             esp_err_to_name(e1), esp_err_to_name(e2));
                    mic_diag_logged = false;  /* re-log first frame after restart */
                    restart_tried   = true;
                } else {
                    ESP_LOGW(TAG,
                             "I2S still silent — likely ICS-43434 latch-up after a power "
                             "transient (SD yank). Recovers on its own in 1–3 min, or RST the board.");
                }
            } else {
                silent_streak = 0;
                restart_tried = false;  /* re-arm for the next event */
            }
        }

        HarmonicAnalysisResult hr;
#if CONFIG_BATEAR_AUDIO_PERF_LOG
        const int64_t t_harm_start = esp_timer_get_time();
#endif
        const bool harm_ok =
            analyze_harmonics(psd, AUDIO_PROC_PSD_BINS, HARM_F0_MIN_HZ, HARM_F0_MAX_HZ, &hr);
#if CONFIG_BATEAR_AUDIO_PERF_LOG
        const int32_t dt_harm_us = (int32_t)(esp_timer_get_time() - t_harm_start);
        static int      s_perf_n;
        static int32_t  s_psd_sum, s_harm_sum, s_psd_min = INT32_MAX, s_psd_max, s_harm_min = INT32_MAX,
            s_harm_max;
        s_psd_sum += dt_psd_us;
        s_harm_sum += dt_harm_us;
        if (dt_psd_us < s_psd_min) {
            s_psd_min = dt_psd_us;
        }
        if (dt_psd_us > s_psd_max) {
            s_psd_max = dt_psd_us;
        }
        if (dt_harm_us < s_harm_min) {
            s_harm_min = dt_harm_us;
        }
        if (dt_harm_us > s_harm_max) {
            s_harm_max = dt_harm_us;
        }
        s_perf_n++;
        if (s_perf_n >= 100) {
            ESP_LOGI(TAG,
                     "perf (100 frames): psd_fft min/avg/max=%" PRId32 "/%" PRId32 "/%" PRId32 " us  "
                     "harm min/avg/max=%" PRId32 "/%" PRId32 "/%" PRId32 " us  dsp_tot_avg=%" PRId32 " us",
                     s_psd_min, s_psd_sum / s_perf_n, s_psd_max, s_harm_min, s_harm_sum / s_perf_n, s_harm_max,
                     (s_psd_sum + s_harm_sum) / s_perf_n);
            s_perf_n     = 0;
            s_psd_sum    = 0;
            s_harm_sum   = 0;
            s_psd_min    = INT32_MAX;
            s_psd_max    = 0;
            s_harm_min   = INT32_MAX;
            s_harm_max   = 0;
        }
#endif

        float conf_display  = s_conf_ema;

        if (rms < RMS_MIN) {
            s_conf_ema *= (1.f - EMA_ALPHA);
            if (alarm) {
                sustain_off++;
                if (sustain_off >= SUSTAIN_FRAMES_OFF) {
                    alarm = false;
                    ESP_LOGI(TAG, "CLEAR (silent)");
                    push_event(DRONE_EVENT_CLEAR, 0.f, 0, rms);
                }
            }
        } else {
            if (harm_ok) {
                s_conf_ema = EMA_ALPHA * hr.confidence + (1.f - EMA_ALPHA) * s_conf_ema;
            } else {
                s_conf_ema = EMA_ALPHA * fminf(hr.confidence, 0.15f) + (1.f - EMA_ALPHA) * s_conf_ema;
            }

            const int active_metric = harm_ok ? 1 : 0;

            if (!alarm) {
                if (harm_ok && s_conf_ema >= CONF_ON) {
                    sustain_on++;
                    sustain_off = 0;
                    if (sustain_on >= SUSTAIN_FRAMES_ON) {
                        alarm = true;
                        detection_count++;
                        ESP_LOGW(TAG, "ALARM #%d: f0=%.1f Hz conf=%.2f rms=%.5f",
                                 detection_count, hr.fundamental_hz, (double)s_conf_ema, rms);
                        push_event(DRONE_EVENT_ALARM, hr.confidence,
                                   hr.fundamental_bin > 255 ? 255 : hr.fundamental_bin, rms);
                    }
                } else {
                    sustain_on = 0;
                }
            } else {
                if (!harm_ok || s_conf_ema < CONF_OFF) {
                    sustain_off++;
                    sustain_on = 0;
                    if (sustain_off >= SUSTAIN_FRAMES_OFF) {
                        alarm = false;
                        ESP_LOGI(TAG, "CLEAR (harm_ok=%d conf=%.2f)", harm_ok, (double)s_conf_ema);
                        push_event(DRONE_EVENT_CLEAR, hr.confidence, active_metric, rms);
                    }
                } else {
                    sustain_off = 0;
                }
            }
        }

#if defined(CONFIG_TRIPWIRE_WIFI_DETECTOR) && !CONFIG_TRIPWIRE_NET
        /* One fresh level/state update per 1024-sample frame (64 ms).
         * Serial diagnostics retain their one-second averaging interval. */
        const double frame_power = (double)rms * rms;
        const double weighted_power = frame_power * weighted_share;
        wifi_detector_level(
            weighted_power > 0.0 ? 10.0 * log10(weighted_power) + LEVEL_DB_AT_WIN_RMS1 : 0.0,
            frame_power > 0.0 ? 10.0 * log10(frame_power) + LEVEL_DB_AT_WIN_RMS1 : 0.0,
            frame_power > 0.0 ? 10.0 * log10(frame_power) : -120.0, alarm,
            __atomic_load_n(&s_dma_overflows, __ATOMIC_RELAXED), NAN, NAN);
#endif

        static int64_t last_cal_us = 0;
        const int64_t now_us       = esp_timer_get_time();
        if (alarm && now_us - last_cal_us > 1000000LL) {
            ESP_LOGI(TAG,
                     "cal: f0=%.1f Hz h2=%.2f h3=%.2f snr=%.1f nf=%.2e conf_ema=%.2f rms=%.5f",
                     hr.fundamental_hz, hr.h2_ratio, hr.h3_ratio, hr.snr, hr.noise_floor,
                     (double)conf_display, rms);
            last_cal_us = now_us;
        }

#if CONFIG_BATEAR_AUDIO_DEBUG_LOG
        static int64_t last_dbg_us = 0;
        if (now_us - last_dbg_us > 1000000LL) {
            ESP_LOGI(TAG,
                     "dbg: rms=%.5f gate=%.4f harm_ok=%d conf_ema=%.2f (on=%.2f off=%.2f) "
                     "f0=%.1f h2=%.2f h3=%.2f snr=%.1f alarm=%d",
                     rms, RMS_MIN, harm_ok ? 1 : 0, (double)s_conf_ema,
                     CONF_ON, CONF_OFF,
                     hr.fundamental_hz, hr.h2_ratio, hr.h3_ratio, hr.snr,
                     alarm ? 1 : 0);
            last_dbg_us = now_us;
        }
#endif

#ifndef CONFIG_TRIPWIRE_WIFI_DETECTOR
        vTaskDelay(pdMS_TO_TICKS(HOP_MS));
#endif
    }
}
