#include "ore_tap_logic.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    assert(ORE_TAP_DEFAULT_SENSITIVITY==8);
    assert(ore_tap_threshold(8)==3); // 187.5 mg, one step more sensitive than 250 mg
    assert(ore_tap_threshold(7)==4);
    assert(!ore_tap_threshold(0) && !ore_tap_threshold(11) && !ore_tap_threshold(255));
    for(unsigned level=1;level<=10;level++){
        assert(ore_tap_threshold(level)>=1 && ore_tap_threshold(level)<=10);
        if(level>1)assert(ore_tap_threshold(level)<ore_tap_threshold(level-1));
    }
    lamp_state_t s={0,255,255,0,37,false};
    for(unsigned i=0;i<12;i++){
        s.brightness=i%2 ? 0 : 37; // Each preset must undo previous dimming.
        unsigned next=ore_next_color(&s);assert(next==(i+1)%4);
        assert(s.brightness==100 && !s.power);
        if(next==1)assert(s.r==255 && s.g==0 && s.b==0 && s.w==0);
        if(next==2)assert(s.r==0 && s.g==0 && s.b==0 && s.w==255);
        if(next==3)assert(s.r==255 && s.g==136 && s.b==0 && s.w==0);
        if(next==0)assert(s.r==0 && s.g==255 && s.b==255 && s.w==0);
    }
    s=(lamp_state_t){1,2,3,4,0,true};assert(ore_next_color(&s)==0 && s.brightness==100 && s.power);
    assert(ORE_TAP_DEFAULT_DEBOUNCE_MS==180);
    assert(!ore_tap_valid_debounce(0) && !ore_tap_valid_debounce(49) && !ore_tap_valid_debounce(55) && !ore_tap_valid_debounce(1001));
    for(unsigned ms=50;ms<=1000;ms+=10){
        ore_tap_gate_t gate={.settle_until_ms=500};
        assert(!ore_accept_tap(0x61,499,ms,&gate));
        assert(ore_accept_tap(0x61,500,ms,&gate));
        assert(!ore_accept_tap(0x64,500+ms-1,ms,&gate));
        assert(ore_accept_tap(0x6a,500+ms,ms,&gate));
    }
    for(unsigned src=0;src<256;src++){
        ore_tap_gate_t gate={0};assert(ore_accept_tap(src,0,180,&gate)==((src&0x70)==0x60));
    }
    ore_tap_gate_t gate={0};
    assert(ore_accept_tap(0x61,500,350,&gate));
    assert(!ore_accept_tap(0x61,700,350,&gate));
    assert(ore_accept_tap(0x61,700,180,&gate)); // shortening applies during an active interval
    assert(!ore_accept_tap(0x61,880,500,&gate)); // lengthening also takes immediate effect
    assert(ore_accept_tap(0x61,1200,500,&gate));
    assert(!ore_accept_tap(0x61,2000,0,&gate));
    gate=(ore_tap_gate_t){0};int64_t now=(int64_t)UINT32_MAX+2000;
    assert(ore_accept_tap(0x61,now,180,&gate));assert(!ore_accept_tap(0x61,now+179,180,&gate));
    assert(ore_accept_tap(0x61,now+180,180,&gate));
    puts("PASS: ore cycle, sensitivity, adjustable debounce boundaries, live interval changes, settling, source flags, long uptime");
}
