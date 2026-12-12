/* Guest-facing devices own all queues, I/O and completion timing. These
 * routines only do block decoding. There is no media file or playback API. */
#ifndef C7_DEC_H
#define C7_DEC_H
#include <stdint.h>
#include <stddef.h>

#define C7_AVC_SLICES 10
#define C7_AVC_REFS 16
#define C7_AVC_MAX_AU (512 * 1024)
#define C7_AVC_MAX_MB 2048

typedef struct C7AvcSlice {
    uint32_t mb_count, qp, kind, params;
    uint32_t skip, size;
    uint8_t *data;
} C7AvcSlice;

typedef struct C7AvcRequest {
    unsigned cols, rows, slices, refs;
    C7AvcSlice slice[C7_AVC_SLICES];
    uint8_t *ref[C7_AVC_REFS][3]; /* Unpadded planar samples in list 0 order */
    uint8_t *out[3];
} C7AvcRequest;

typedef struct C7AvcCore C7AvcCore;
int c7_avc_run(C7AvcCore **ctx, const C7AvcRequest *job);
void c7_avc_free(C7AvcCore **ctx);

void c7_aac_reset(void);
int c7_aac_channels(const uint8_t *data, size_t len);
int c7_aac_decode(const uint8_t *data, size_t len, int hz, int target_hz,
                  int channels, int16_t *pcm, size_t capacity);
#endif