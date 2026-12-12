/* Regression of the actual SM1 request walker and slot publication code.
 * Deterministic PCM isolates the protocol from compression: each request
 * has a unique block ID. The reader follows the ARM driver's offsets.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#define ARRAY_SIZE(x) (sizeof(x)/sizeof((x)[0]))
#define QEMU_CLOCK_VIRTUAL 0
#define S5L8702_I2S_MCLK_HZ 12000000u
#define MINIMP3_MAX_SAMPLES_PER_FRAME 2304
#define le16_to_cpu(v) (v)
#define cpu_to_le16(v) (v)
typedef int16_t mp3d_sample_t;
typedef struct {int active;} mp3dec_t;
typedef struct {int layer,hz,channels,frame_bytes,frame_offset;} mp3dec_frame_info_t;
typedef struct {int64_t when;} QEMUTimer;
typedef struct {unsigned clkdiv;} I2S;
typedef struct {bool frame_pending;I2S *i2s;} IPodClassicSM1State;
static bool sm1_mp3_reservoir_deficit,sm1_mp3_reservoir_saved;
static int sm1_mp3_need,sm1_mp3_pre,sm1_mp3_post;
static unsigned idx,token;
static uint8_t mem[0x8000];
static QEMUTimer done;
static void timer_del(QEMUTimer *q){q->when=0;}
static void timer_mod(QEMUTimer *q,int64_t when){q->when=when;}
static int64_t qemu_clock_get_ns(int unused){return 9000;}
static bool sm1_engine_verbose_frame(uint64_t unused){return false;}
static uint32_t sm1_exec_fnv1a(uint64_t addr,unsigned size){return 0;}
static uint32_t sm1_exec_ld(uint64_t addr){
    switch(addr){
        case 0x08a0ec70:return idx;
        case 0x08a0ec68:return 0x22038000;
        case 0x08000000:return 0x08000021;
        case 0x08000004:return 4<<16;
        case 0x08000008:return 0x08000040;
        case 0x08000020:return 1;
        case 0x08000024:return 4<<16;
        case 0x08000028:return 0x88000080;
        default:abort();
    }
}
/* Keep the fake memory bus as a checked I/O boundary, like QEMU. */
static __attribute__((noinline)) uint8_t *map(uint64_t addr,size_t size){
    uint64_t off=addr-0x22038000u;
    assert(size<=sizeof(mem) && off<=sizeof(mem)-size);
    return &mem[off];
}
static void cpu_physical_memory_write(uint64_t addr,const void *src,size_t n){
    memcpy(map(addr,n),src,n);
}
static void cpu_physical_memory_read(uint64_t addr,void *dst,size_t n){
    if(addr==0x08000040){assert(n==4);memset(dst,0,n);return;}
    if(addr==0x08000080){assert(n==4);memcpy(dst,&token,n);return;}
    memcpy(dst,map(addr,n),n);
}
static void mp3dec_init(mp3dec_t *d){d->active=1;}
static int mp3dec_decode_frame(mp3dec_t *d,const uint8_t *data,int n,
        int16_t *pcm,mp3dec_frame_info_t *info){
    unsigned v=0;
    assert(d->active && n==4);
    memcpy(&v,data,n);
    assert(v==token);
    info->layer=3;info->channels=2;info->hz=44100;info->frame_bytes=n;
    for(int k=0;k<2304;k++)pcm[k]=(int16_t)(v+k);
    return 1152;
}
static void c7_aac_reset(void){abort();}
static int c7_aac_channels(const uint8_t *p,size_t n){abort();}
static int c7_aac_decode(const uint8_t *p,size_t n,int hz,int target,int channels,int16_t *pcm,size_t len){abort();}
#include "sm1_test.inc"
int main(void)
{
    IPodClassicSM1State s={0};
    engine_done_timer=&done;
    memset(mem+0x100+2*4608,0x5c,128);
    for(token=1;token<=4096;token++){
        int before=idx^1;
        uint8_t other[4608];
        memcpy(other,mem+0x100+before*4608,4608);
        done.when=0;
        sm1_engine_frame(&s,0x08000001);
        assert(done.when==9000);
        assert(sm1_engine_r16(0x2203ff2a)==0);
        assert(sm1_engine_r16(0x22038002)==2);
        unsigned pitch=sm1_engine_r16(0x22038004);
        assert(pitch==2304);
        assert(sm1_engine_r16(0x2203800a+4*idx)==1);
        assert(sm1_engine_r16(0x2203800c+4*idx)==2304);
        for(unsigned k=0;k<2304;k++)
           assert(sm1_engine_r16(0x22038100+2*(idx*pitch+k))==token+k);
        assert(!memcmp(other,mem+0x100+before*4608,4608));
        sm1_engine_w16(0x2203800a+4*idx,0);
        idx^=1;
        sm1_engine_desc_update(&s);
        assert(sm1_engine_r16(0x2203ff2a)==2);
    }
    for(int i=0;i<128;i++)assert(mem[0x100+2*4608+i]==0x5c);
    puts("SM1: 4096 alternating PCM blocks, exact stride, status, owner and adjacent guard OK");
    return 0;
}