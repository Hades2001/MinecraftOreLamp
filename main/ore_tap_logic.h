#pragma once
#include <stdbool.h>
#include <stdint.h>

#define ORE_TAP_DEFAULT_SENSITIVITY 8
#define ORE_TAP_MAX_SENSITIVITY 10
/* Larger UI level means lower XYZ threshold (one unit = 62.5 mg at +/-2 g). */
static inline uint8_t ore_tap_threshold(uint8_t sensitivity)
{
    return sensitivity>=1 && sensitivity<=ORE_TAP_MAX_SENSITIVITY ? 11-sensitivity : 0;
}

typedef struct { uint8_t r,g,b,w,brightness; bool power; } lamp_state_t;
/* Same order and channels as the web presets. Custom colors restart at diamond. */
static inline unsigned ore_next_color(lamp_state_t *s)
{
    static const uint8_t colors[4][4]={{0,255,255,0},{255,0,0,0},{0,0,0,255},{255,136,0,0}};
    unsigned next=0;
    for(unsigned i=0;i<4;i++)
        if(s->r==colors[i][0] && s->g==colors[i][1] && s->b==colors[i][2] && s->w==colors[i][3]){next=(i+1)%4;break;}
    s->r=colors[next][0];s->g=colors[next][1];s->b=colors[next][2];s->w=colors[next][3];
    return next;
}
/* TAP_IA + SINGLE_TAP, reject double taps; consume even suppressed latched events. */
static inline bool ore_accept_tap(uint8_t source,int64_t now_ms,int64_t *next_ms)
{
    if((source&0x70)!=0x60 || now_ms<*next_ms)return false;
    *next_ms=now_ms+350;
    return true;
}
