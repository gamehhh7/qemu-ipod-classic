/* Offline tests of the actual display/scanout code. No guest assets needed.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t hwaddr;
typedef struct IPodClassicDispState { uint32_t reg[64]; } IPodClassicDispState;
#define MIN(a,b) ((a)<(b)?(a):(b))
#define CLAMP(v,a,b) ((v)<(a)?(a):MIN((v),(b)))
#define g_clear_pointer(p,destructor) do{destructor(*(p)); *(p)=NULL;}while(0)
#define g_new(t,n) ((t *)malloc((n)*sizeof(t)))
#define g_free free
#define QEMU_CLOCK_VIRTUAL 0
#define SDRAM 0x08000000u
static uint8_t ram[4096];
static unsigned mappings;
static uint16_t lcd[320*240];
static int64_t now, lag;
static void *cpu_physical_memory_map(hwaddr addr, hwaddr *n, bool wr)
{
    assert(!wr && addr>=SDRAM);
    addr-=SDRAM;
    if (addr>=sizeof(ram)) return NULL;
    *n=MIN(*n,sizeof(ram)-addr);
    mappings++;
    return &ram[addr];
}
static void cpu_physical_memory_unmap(void *mem, hwaddr bytes, bool wr, hwaddr used)
{
    assert(!wr && used<=bytes && mappings && mem);
    mappings--;
}
static inline uint16_t disp_rgb565(unsigned r, unsigned g, unsigned b)
{
    return ((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3);
}
static int64_t qemu_clock_get_us(int clock) {assert(!clock);return now;}
int64_t c7_speaker_queue_us(void) {return lag;}
#include <c7_video.inc>
#include <c7_present.inc>

static IPodClassicDispState chip;
static uint32_t *r=chip.reg;
static void color(unsigned y,unsigned u,unsigned v)
{
    for (int i=0;i<4;i++) memset(ram+8*i,y,4);
    for (int i=0;i<2;i++) {
        memset(ram+128+4*i,u,2);
        memset(ram+256+4*i,v,2);
    }
}
static bool draw(void)
{
    bool ok=c7_disp_video(&chip,lcd,320,240);
    assert(!mappings);
    return ok;
}
static void regs(void)
{
    memset(&chip,0,sizeof(chip));
    r[8/4]=0x80;
    r[0x2c/4]=(4<<16)|8;
    r[0x34/4]=0x30003;
    r[0x38/4]=SDRAM|0x80000000;
    r[0x3c/4]=SDRAM+128;
    r[0x44/4]=SDRAM+256;
    r[0x4c/4]=0x10001000;
    r[0x54/4]=0x40004;
}
static void post(unsigned serial)
{
    uint32_t a[3]={SDRAM,SDRAM+128,SDRAM+256};
    c7_video_decoded(a,serial);
}
int main(void)
{
    regs();
    color(235,128,128);
    assert(draw() && lcd[0]==0xffff && lcd[3*320+3]==0xffff && !lcd[4]);
    r[0x2c/4]=0x00020004;r[0x34/4]=0x00040004;
    memset(ram,235,16);memset(ram+128,128,4);memset(ram+256,128,4);
    assert(draw() && lcd[3*320+3]==0xffff && !lcd[4]);
    r[0x54/4]=0x00020002;r[0x4c/4]=0x20002000;
    assert(draw() && lcd[321]==0xffff && !lcd[322]);
    regs();
    color(81,90,240);
    assert(draw() && lcd[320]==0xf800);
    color(41,240,110);
    assert(draw() && lcd[321]==0x001f);
    color(145,54,34);
    assert(draw() && lcd[323]==0x07e0);
    color(16,128,128);
    ram[1]=235;
    r[0x4c/4]=0x10000800;
    r[0x50/4]=0x10001;
    assert(draw() && !lcd[321] && lcd[322]==0x8410 && lcd[323]==0xffff);
    r[0x50/4]=(319<<16)+239;
    r[0x30/4]=0x10000;
    assert(draw() && lcd[239*320+319]==0xffff);
    regs();r[0x38/4]=SDRAM-4;assert(!draw());
    regs();r[0x38/4]=0xbfffffe;assert(!draw());
    regs();r[0x44/4]=SDRAM+4094;assert(!draw());
    regs();r[0x3c/4]=SDRAM+4096;assert(!draw());
    regs();r[0x2c/4]=0x40003;assert(!draw());
    regs();r[0x4c/4]=0;assert(!draw());
    regs();r[8/4]=0;assert(!draw());
    regs();r[8/4]=0x180;lcd[7]=123;assert(draw() && lcd[7]==123);
    regs();lag=250000; color(81,90,240);assert(draw() && !panel.frame);
    post(1);assert(draw() && panel.count==1 && lcd[0]==0xf800);
    color(41,240,110);now=40000;post(2);c7_video_scan(&chip);color(16,128,128);
    assert(draw() && panel.count==2 && lcd[0]==0xf800);
    now=289999;assert(draw() && lcd[0]==0xf800);
    now++;assert(draw() && lcd[0]==0x001f && panel.count==1);
    r[8/4]=0;
    assert(c7_video_tail(&chip,lcd,320,240) && lcd[0]==0x001f);
    c7_video_user_exit();
    assert(!c7_video_tail(&chip,lcd,320,240));
    r[8/4]=0x80;
    color(235,128,128);now+=5000000;
    assert(draw() && lcd[0]==0x001f && panel.count==1);
    r[0x50/4]=1;assert(draw() && !lcd[0] && lcd[320]==0xffff);
    r[0x40/4]=4;assert(!draw() && !panel.frame);
    regs();lag=0;assert(draw() && !panel.frame);
    lag=300000;
    for(unsigned n=0;n<7;n++){
        now=10000000+40000*n+(n==3?14000:0);
        post(3+n);assert(draw() && panel.count==n+1);
    }
    assert(panel.frame[3].when==10422000);
    for(unsigned n=0;n<128;n++){
        now+=2000;
        post(n+10);assert(draw() && panel.count<=C7_CAPACITY);
    }
    r[8/4]=0x180;assert(draw() && !panel.frame && !panel.count);
    assert(!mappings);
    puts("DISP: YUV420 stride, color, crop, scale, DMA limits, UI, timing, pause and 128 queued frames OK");
    return 0;
}