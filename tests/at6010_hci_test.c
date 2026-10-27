#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "at6010_hci.h"

static const uint8_t captured[] = {
    0x59,0x30,0x14,0x01,0x10,0xc4,0x13,0xf7,0xff,0,0,0x3c,0,0,0,0,
    0,0x10,0x0f,0x99,0x93,0,0,0x02,0x05
};
static unsigned frames;
static void frame_cb(const uint8_t *p, size_t n, void *context) {
    (void)context;
    assert(at6010_hci_checksum_valid(p,n));
    ++frames;
}

int main(void) {
    assert(at6010_hci_frame_size(NULL,0)==0);
    assert(at6010_hci_frame_size(captured,2)==0);
    assert(at6010_hci_frame_size(captured,sizeof(captured))==25);
    assert(at6010_hci_checksum_valid(captured,sizeof(captured)));
    const uint8_t status[]={0x59,0xd0,1,1,0x2b,1};
    assert(at6010_hci_checksum_valid(status,sizeof(status)));
    yoke_rad60_radar_data_t d={0};
    assert(at6010_hci_decode(0x30,captured+3,20,&d)==1);
    assert(d.detection_valid && d.is_detected && d.radar_info.obj_num==1);
    assert(d.radar_info.obj[0].range_mm==5060 && d.radar_info.obj[0].angle_val==-9);
    assert(!d.radar_info.obj[0].velocity_valid);
    assert(d.confidence_valid && d.range_confidence==16 && d.angle_confidence==15);
    assert(d.frame_index_valid && d.frame_index==0x9399);
    // Truncated/unsupported payloads must not corrupt the previous snapshot.
    yoke_rad60_radar_data_t original=d;
    for (size_t n=0;n<20;++n) {
        assert(at6010_hci_decode(0x30,captured+3,n,&d)==-1);
        assert(!memcmp(&d,&original,sizeof(d)));
    }
    assert(at6010_hci_decode(2,captured+3,4,&d)==0);
    assert(!memcmp(&d,&original,sizeof(d)));
    uint8_t none[20]={0};
    assert(at6010_hci_decode(0,none,20,&d)==1);
    assert(d.detection_valid && !d.is_detected && d.radar_info.obj_num==0);
    uint8_t motion[]={1,4,0xff,0xff,0,0x80,0xff,0x7f};
    assert(at6010_hci_decode(3,motion,8,&d)==1);
    assert(d.radar_info.obj[0].range_mm==65535 && d.radar_info.obj[0].angle_val==-32768);
    assert(!d.confidence_valid && !d.frame_index_valid && !d.radar_info.obj[0].velocity_valid);
    uint8_t regions[]={3,0,0,0, 0xe8,3,0xfb,0xff, 0xd0,7,0,0, 0xb8,0xb,10,0};
    assert(at6010_hci_decode(5,regions,16,&d)==1);
    assert(d.radar_info.obj_num==3 && d.radar_info.obj[0].angle_val==-5);
    assert(d.radar_info.obj[2].range_mm==3000 && d.radar_info.obj[2].angle_val==10);
    regions[0]=4;
    assert(at6010_hci_decode(5,regions,16,&d)==-1);
    const uint8_t legacy[]={1,0,0,0,16,0xf6,0xe0,7};
    assert(at6010_hci_decode(0x0a,legacy,8,&d)==1);
    assert(d.radar_info.obj[0].range_mm==1000 && d.radar_info.obj[0].velo_val==-1);
    // Report envelope: 8-bit sum; response envelope: 16-bit little-endian sum.
    uint8_t report[12]={0x5a,9,3};
    memcpy(report+3,motion,8);
    for (size_t i=0;i<11;++i) report[11]+=report[i];
    assert(at6010_hci_checksum_valid(report,12));
    uint8_t stream[100]={0x13,0x5a,0};
    memcpy(stream+3,captured,25); stream[6]^=1; // checksum failure
    memcpy(stream+28,captured,25);
    memcpy(stream+53,report,12);
    uint8_t buffer[100]; size_t buffered=0;
    for (size_t i=0;i<65;++i) {
        buffer[buffered++]=stream[i];
        size_t used=at6010_hci_consume(buffer,buffered,frame_cb,NULL);
        assert(used<=buffered);
        buffered-=used;
        memmove(buffer,buffer+used,buffered);
    }
    assert(frames==2 && buffered==0);
    // Truncated tail is retained, not delivered; caller expires it on RX timeout.
    assert(at6010_hci_consume(captured,8,frame_cb,NULL)==0 && frames==2);
    // Exercise all lengths and kinds under ASan/UBSan.
    uint8_t random[260]; unsigned seed=1;
    for (unsigned trial=0;trial<3000;++trial) {
        for (size_t i=0;i<sizeof(random);++i) { seed=seed*1664525U+1013904223U; random[i]=seed>>24; }
        size_t n=trial%sizeof(random);
        assert(at6010_hci_consume(random,n,frame_cb,NULL)<=n);
        for (unsigned kind=0;kind<256;++kind) (void)at6010_hci_decode(kind,random,n,&d);
    }
    puts("PASS: captured HCI frame, checksum, fragmentation/resync, signed angles, mm units, no-target, stale-field clearing, region bounds, legacy format, malformed/fuzz inputs");
}
