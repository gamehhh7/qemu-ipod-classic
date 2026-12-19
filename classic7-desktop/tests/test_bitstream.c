/* Scalar oracles for Classic AVC byte escaping and unaligned slice bodies.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdio.h>
#include "c7_dec.c"

static C7AvcCore core;
static uint8_t expected[AU_LIMIT], original[RBSP_LIMIT];

static void check_escape(size_t n)
{
    const size_t prefix = 7;
    memset(core.au, 0x55, prefix);
    memcpy(core.rbsp, original, n);
    core.bits = 8 * n;
    core.len = prefix;
    unsigned zeros = 0;
    size_t used = 0;
    for (size_t i = 0; i < n; ++i) {
        uint8_t value = original[i];
        if (zeros == 2 && value <= 3) {
            expected[used++] = 3;
            zeros = 0;
        }
        expected[used++] = value;
        zeros = value ? 0 : zeros + 1;
    }
    assert(!end_nal(&core, 0x41, 0));
    assert(!core.bits && core.len == prefix + 5 + used);
    for (size_t i = 0; i < prefix; ++i) {
        assert(core.au[i] == 0x55);
    }
    assert(!memcmp(core.au + prefix, "\0\0\0\1\x41", 5));
    uint8_t *body = core.au + prefix + 5;
    assert(!memcmp(expected, body, used));
    assert(unescape(body, used) == n && !memcmp(body, original, n));
}

static void check_body(unsigned n, unsigned skip, unsigned offset)
{
    uint8_t source[128];
    memcpy(source, original, n);
    C7AvcSlice slice = {.data = source, .size = n, .skip = skip};
    core.bits = 0;
    fixed(&core, offset, 0xff);
    size_t end = offset + 8 * n - skip;
    memset(expected, 0, (end + 7) / 8);
    for (unsigned i = 0; i < end; ++i) {
        unsigned j = i + skip - offset;
        unsigned value = i < offset ? 1 : (original[j / 8] >> (7 - j % 8)) & 1;
        expected[i / 8] |= value << (7 - i % 8);
    }
    assert(!append_body(&core, &slice));
    assert(core.bits == end && !memcmp(core.rbsp, expected, (end + 7) / 8));
}

int main(void)
{
    check_escape(0);
    check_escape(RBSP_LIMIT);
    for (unsigned pattern = 0; pattern < 65536; ++pattern) {
        for (unsigned i = 0; i < 8; ++i) {
            unsigned v = (pattern >> (2 * i)) & 3;
            original[i] = v == 3 ? 4 : v == 2 ? 3 : v;
        }
        check_escape(8);
    }
    uint32_t state = 0x8702;
    for (unsigned i = 0; i < RBSP_LIMIT; ++i) {
        state = state * 1664525u + 1013904223u;
        original[i] = state >> 24;
    }
    check_escape(RBSP_LIMIT);
    for (unsigned i = 0; i < 128; ++i) {
        original[i] |= 0x08; /* No escapes in the bit-by-bit copy oracle. */
    }
    for (unsigned n = 1; n <= 128; ++n) {
        for (unsigned skip = 0; skip < 8; ++skip) {
            for (unsigned offset = 0; offset < 8; ++offset) {
                check_body(n, skip, offset);
            }
        }
    }
    C7AvcCore *ctx = NULL;
    C7AvcRequest job = {.cols = 1, .rows = 1, .slices = 1, .refs = 1};
    assert(c7_avc_run(NULL, &job) < 0 && c7_avc_run(&ctx, NULL) < 0);
    assert(c7_avc_run(&ctx, &job) < 0 && !ctx);
    for (unsigned i = 0; i < 3; ++i) {
        job.out[i] = original;
    }
    assert(c7_avc_run(&ctx, &job) < 0 && !ctx);
    puts("AVC: 65536 escape patterns, maximum buffers and 8192 bit alignments OK");
    return 0;
}
