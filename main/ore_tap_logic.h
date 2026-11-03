#pragma once
#include <stdbool.h>
#include <stdint.h>

#define ORE_TAP_DEFAULT_SENSITIVITY 8
#define ORE_TAP_MAX_SENSITIVITY 10
#define ORE_TAP_DEFAULT_DEBOUNCE_MS 180
#define ORE_TAP_MIN_DEBOUNCE_MS 50
#define ORE_TAP_MAX_DEBOUNCE_MS 1000
static inline bool ore_tap_valid_debounce(uint16_t ms)
{
    return ms>=ORE_TAP_MIN_DEBOUNCE_MS && ms<=ORE_TAP_MAX_DEBOUNCE_MS && ms%10==0;
}
/* Larger UI level means lower XYZ threshold (one unit = 62.5 mg at +/-2 g). */
static inline uint8_t ore_tap_threshold(uint8_t sensitivity)
{
    return sensitivity>=1 && sensitivity<=ORE_TAP_MAX_SENSITIVITY ? 11-sensitivity : 0;
}

typedef struct { uint8_t r,g,b,w,brightness; bool power; } lamp_state_t;
/* Same order and channels as the web presets. Each selection restores full
 * brightness while preserving power. Custom colors restart at diamond. */
static inline unsigned ore_next_color(lamp_state_t *s)
{
    static const uint8_t colors[4][4]={{0,255,255,0},{255,0,0,0},{0,0,0,255},{255,136,0,0}};
    unsigned next=0;
    for(unsigned i=0;i<4;i++)
        if(s->r==colors[i][0] && s->g==colors[i][1] && s->b==colors[i][2] && s->w==colors[i][3]){next=(i+1)%4;break;}
    s->r=colors[next][0];s->g=colors[next][1];s->b=colors[next][2];s->w=colors[next][3];
    s->brightness=100;
    return next;
}
typedef struct {
    int64_t settle_until_ms,last_ms;
    bool has_last;
} ore_tap_gate_t;
/* Measure from the last accepted tap so changing the delay takes effect immediately. */
static inline bool ore_accept_tap(uint8_t source,int64_t now_ms,uint16_t debounce_ms,ore_tap_gate_t *gate)
{
    if(!ore_tap_valid_debounce(debounce_ms) || (source&0x70)!=0x60 || now_ms<gate->settle_until_ms ||
       (gate->has_last && now_ms-gate->last_ms<debounce_ms))return false;
    gate->last_ms=now_ms;gate->has_last=true;
    return true;
}
