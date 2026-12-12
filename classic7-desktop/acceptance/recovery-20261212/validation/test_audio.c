/* AAC-LC silence elements, no files or player. Exercise the same SM1 block
 * and stateful filter as the shipping peripheral.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <c7_dec.h>
static const uint8_t sce[]={0x01,0x18,0x20,0x07};
static const uint8_t cpe[]={0x21,0x10,0x04,0x60,0x8c,0x1c};
static void check(int in, int out, int channels)
{
    const uint8_t *data=channels==1?sce:cpe;
    size_t len=channels==1?sizeof(sce):sizeof(cpe);
    int16_t pcm[2306];
    int total=0;
    c7_aac_reset();
    for(int i=0;i<120;i++){
        pcm[2304]=1234;pcm[2305]=-1234;
        assert(c7_aac_channels(data,len)==channels);
        int bytes=c7_aac_decode(data,len,in,out,channels,pcm,2304*2);
        assert(bytes>0 && bytes<=2304*2 && !(bytes%(2*channels)));
        assert(pcm[2304]==1234 && pcm[2305]==-1234);
        for(int j=0;j<bytes/2;j++)assert(pcm[j]==0);
        total+=bytes/(2*channels);
    }
    int expected=(int)(120LL*1024*out/in);
    assert(total>=expected-64 && total<=expected+1);
    if(in==out)assert(total==expected);
}
int main(void)
{
    int16_t pcm[2304];
    const uint8_t leading[]={0xc0,0x00,0x00}; /* FIL count 0, SCE */
    assert(c7_aac_channels(leading,sizeof(leading))==1);
    check(44100,44100,2);
    check(48000,44117,2);
    check(32000,32000,1);
    check(48000,44117,1);
    check(44100,44100,1);
    assert(c7_aac_decode(cpe,0,44100,44100,2,pcm,sizeof(pcm))<0);
    assert(c7_aac_decode(cpe,sizeof(cpe),12345,44100,2,pcm,sizeof(pcm))<0);
    assert(c7_aac_decode(cpe,sizeof(cpe),44100,44100,3,pcm,sizeof(pcm))<0);
    assert(c7_aac_decode(cpe,sizeof(cpe),44100,44100,2,pcm,100)<0);
    c7_aac_reset();
    puts("AAC-LC: 600 mono/stereo blocks, output bounds, phase, reset, invalid inputs OK");
    return 0;
}