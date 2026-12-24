/*
 * pair_rule.h - one post alone is a "maybe"; two within a few seconds is an alarm
 *
 * Plain C with no board code, so tests/test_pair_rule.py can run it on a PC.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* A post sends CLEAR about 4 s after the sound falls below its line. */
#define PAIR_CLEAR_LAG_MS  4000
/* Radio can lose a CLEAR. A post that has said nothing since its ALARM stops
 * counting after this long, or it would confirm every later maybe. */
#define PAIR_STUCK_MS      300000

typedef struct {
    int64_t on_ms, off_ms;
    bool    on, heard;           /* alarming now; has alarmed at least once */
} pair_post_t;

/**
 * Feed every ALARM and CLEAR. Returns the other post's number when this ALARM
 * comes within window_ms of another post's, or -1.
 */
static inline int pair_event(pair_post_t post[256], uint8_t id, bool alarm, int64_t now_ms, int64_t window_ms)
{
    pair_post_t *me = &post[id];
    if (!alarm) {
        if (me->on) me->off_ms = now_ms - PAIR_CLEAR_LAG_MS;
        me->on = false;
        return -1;
    }
    me->on = me->heard = true;
    me->on_ms = now_ms;

    int     other = -1;
    int64_t latest = INT64_MIN;
    for (int i = 0; i < 256; i++) {
        const pair_post_t *p = &post[i];
        if (i == id || !p->heard) continue;
        if (p->on ? now_ms - p->on_ms > PAIR_STUCK_MS : now_ms - p->off_ms > window_ms) continue;
        if (p->on_ms > latest) { latest = p->on_ms; other = i; }
    }
    return other;
}
