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
        unsigned next=ore_next_color(&s);assert(next==(i+1)%4);
        assert(s.brightness==37 && !s.power);
        if(next==1)assert(s.r==255 && s.g==0 && s.b==0 && s.w==0);
        if(next==2)assert(s.r==0 && s.g==0 && s.b==0 && s.w==255);
        if(next==3)assert(s.r==255 && s.g==136 && s.b==0 && s.w==0);
        if(next==0)assert(s.r==0 && s.g==255 && s.b==255 && s.w==0);
    }
    s=(lamp_state_t){1,2,3,4,0,true};assert(ore_next_color(&s)==0 && s.brightness==0 && s.power);
    int64_t next=500;
    assert(!ore_accept_tap(0x61,499,&next)); // startup settling
    assert(ore_accept_tap(0x61,500,&next));
    assert(!ore_accept_tap(0x64,849,&next)); // one knock, multiple shocks
    assert(ore_accept_tap(0x6a,850,&next)); // another axis and sign
    for(unsigned src=0;src<256;src++){
        next=0;assert(ore_accept_tap(src,0,&next)==((src&0x70)==0x60));
    }
    next=0;int64_t now=(int64_t)UINT32_MAX+2000;
    assert(ore_accept_tap(0x61,now,&next));assert(!ore_accept_tap(0x61,now+349,&next));
    assert(ore_accept_tap(0x61,now+350,&next));
    puts("PASS: ore cycle, custom color, power/brightness, single-tap qualification, settling, debounce, long uptime");
}
