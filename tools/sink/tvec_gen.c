/* Sandbox validation harness (host tool -- NOT shipped in the payload).
 *
 * 1. Runs a configuration matrix: reference-encodes PCM with BlueZ libsbc 1.5
 *    (LGPL, sandbox only), then decodes every stream twice -- once with
 *    libsbc, once with our payload decoder (src/payload/sink/sbcdec.c) -- and
 *    requires byte-identical PCM output.
 * 2. Emits src/payload/sink/test_sbc.h: an embedded SBC test stream
 *    (48 kHz, joint stereo, 16 blocks, 8 subbands, bitpool 51) plus the CRC32
 *    of the reference-decoded PCM, which sink_test.c verifies on the PS4.
 *
 * Build: tools/sink/build_and_test.sh
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sbc.h" /* BlueZ libsbc API (sandbox reference) */
#include "../../src/payload/sink/sbcdec.h"

#define VEC_FRAMES 480 /* 480 * 128 samples = 61440/ch = 1.28 s @48k */

static int failures = 0;

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}

/* deterministic test signal: two sines + LCG noise, per-channel decorrelated */
static void gen_pcm(int16_t *pcm, size_t frames, int ch, unsigned rate, uint32_t seed)
{
    uint32_t s = seed;
    for (size_t i = 0; i < frames; i++) {
        double t = (double)i / (double)rate;
        for (int c = 0; c < ch; c++) {
            s = s * 1664525u + 1013904223u;
            double noise = ((double)(s >> 8) / 8388608.0 - 1.0) * 0.08;
            double sig = 0.45 * sin(6.283185307179586 * (220.0 + 70.0 * c) * t) +
                         0.20 * sin(6.283185307179586 * (3000.0 + 500.0 * c) * t) +
                         noise;
            double v = sig * 32000.0;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            pcm[i * ch + c] = (int16_t)v;
        }
    }
}

struct cfg {
    int freq, blocks, subbands, mode, alloc, bp;
};

static int run_config(const struct cfg *cfg, size_t nframes, int verbose)
{
    int ch = (cfg->mode == SBC_MODE_MONO) ? 1 : 2;
    int blocks = 4 + cfg->blocks * 4;
    int subbands = cfg->subbands ? 8 : 4;
    size_t samples = nframes * (size_t)blocks * (size_t)subbands;
    size_t codesize = (size_t)blocks * subbands * ch * 2;
    int rc = 0;

    int16_t *pcm = malloc(samples * ch * 2);
    int16_t *pcm_ref = malloc(samples * ch * 2);
    int16_t *pcm_mine = malloc(samples * ch * 2);
    uint8_t *stream = malloc(nframes * 600 + 64);
    if (!pcm || !pcm_ref || !pcm_mine || !stream) {
        fprintf(stderr, "OOM\n");
        exit(2);
    }
    gen_pcm(pcm, samples, ch, 16000u << (unsigned)cfg->freq, 0xC0FFEEu ^ (uint32_t)cfg->bp);

    sbc_t enc;
    if (sbc_init(&enc, 0) < 0) { fprintf(stderr, "enc init\n"); exit(2); }
    enc.frequency = (uint8_t)cfg->freq;
    enc.blocks = (uint8_t)cfg->blocks;
    enc.subbands = (uint8_t)cfg->subbands;
    enc.mode = (uint8_t)cfg->mode;
    enc.allocation = (uint8_t)cfg->alloc;
    enc.bitpool = (uint8_t)cfg->bp;
    enc.endian = SBC_LE;

    size_t stream_len = 0;
    for (size_t f = 0; f < nframes; f++) {
        ssize_t written = 0;
        ssize_t got = sbc_encode(&enc, (uint8_t *)pcm + f * codesize, codesize,
                                 stream + stream_len, 600, &written);
        if (got <= 0 || written <= 0) {
            fprintf(stderr, "encode failed f=%zu got=%zd written=%zd cfg=(f%d b%d s%d m%d a%d bp%d)\n",
                    f, got, written, cfg->freq, cfg->blocks, cfg->subbands,
                    cfg->mode, cfg->alloc, cfg->bp);
            failures++;
            rc = -1;
            goto out;
        }
        stream_len += (size_t)written;
    }
    sbc_finish(&enc);

    /* reference decode */
    sbc_t dec;
    if (sbc_init(&dec, 0) < 0) { fprintf(stderr, "dec init\n"); exit(2); }
    dec.endian = SBC_LE;
    size_t off = 0, ref_bytes = 0;
    while (off < stream_len) {
        size_t written = 0;
        ssize_t used = sbc_decode(&dec, stream + off, stream_len - off,
                                  (uint8_t *)pcm_ref + ref_bytes,
                                  samples * ch * 2 - ref_bytes, &written);
        if (used <= 0) {
            fprintf(stderr, "ref decode failed off=%zu used=%zd\n", off, used);
            failures++;
            rc = -1;
            goto out;
        }
        off += (size_t)used;
        ref_bytes += written;
    }
    sbc_finish(&dec);
    if (ref_bytes != samples * ch * 2) {
        fprintf(stderr, "ref pcm size %zu expected %zu\n", ref_bytes, samples * ch * 2);
        failures++;
        rc = -1;
        goto out;
    }

    /* our decoder */
    struct sbc_dec_state st;
    memset(&st, 0, sizeof(st));
    off = 0;
    size_t mine_bytes = 0;
    while (off < stream_len) {
        int used = sbc_dec_frame(&st, stream + off, (unsigned)(stream_len - off),
                                 pcm_mine + mine_bytes / 2);
        if (used <= 0) {
            fprintf(stderr, "our decode failed off=%zu rc=%d cfg=(f%d b%d s%d m%d a%d bp%d)\n",
                    off, used, cfg->freq, cfg->blocks, cfg->subbands,
                    cfg->mode, cfg->alloc, cfg->bp);
            failures++;
            rc = -1;
            goto out;
        }
        off += (size_t)used;
        mine_bytes += (size_t)blocks * subbands * ch * 2;
    }
    if (mine_bytes != ref_bytes) {
        fprintf(stderr, "our pcm size %zu expected %zu\n", mine_bytes, ref_bytes);
        failures++;
        rc = -1;
        goto out;
    }

    if (memcmp(pcm_ref, pcm_mine, ref_bytes) != 0) {
        size_t i;
        for (i = 0; i < ref_bytes; i++)
            if (((uint8_t *)pcm_ref)[i] != ((uint8_t *)pcm_mine)[i])
                break;
        fprintf(stderr, "PCM MISMATCH at byte %zu cfg=(freq%d blk%d sb%d mode%d alloc%d bp%d) ref=%02x mine=%02x\n",
                i, cfg->freq, cfg->blocks, cfg->subbands, cfg->mode, cfg->alloc, cfg->bp,
                ((uint8_t *)pcm_ref)[i], ((uint8_t *)pcm_mine)[i]);
        failures++;
        rc = -1;
        goto out;
    }
    if (verbose)
        printf("  ok freq=%d blocks=%d sb=%d mode=%d alloc=%d bp=%d (%zu frames, %zu B pcm)\n",
               cfg->freq, cfg->blocks, cfg->subbands, cfg->mode, cfg->alloc, cfg->bp,
               nframes, ref_bytes);

out:
    free(pcm); free(pcm_ref); free(pcm_mine); free(stream);
    return rc;
}

/* negative tests: corrupt header -> our decoder must reject */
static void run_negative_tests(void)
{
    struct sbc_dec_state st;
    uint8_t frame[512];
    int16_t pcm[16 * 8 * 2];
    struct cfg c = { 3, 3, 1, SBC_MODE_JOINT_STEREO, SBC_AM_LOUDNESS, 51 };
    int ch = 2, blocks = 16, subbands = 8;
    size_t codesize = (size_t)blocks * subbands * ch * 2;
    int16_t *in = malloc(codesize);
    gen_pcm(in, (size_t)blocks * subbands, ch, 48000, 42);

    sbc_t enc;
    sbc_init(&enc, 0);
    enc.frequency = 3; enc.blocks = 3; enc.subbands = 1;
    enc.mode = SBC_MODE_JOINT_STEREO; enc.allocation = 0; enc.bitpool = 51;
    enc.endian = SBC_LE;
    ssize_t written = 0;
    if (sbc_encode(&enc, in, codesize, frame, sizeof(frame), &written) <= 0) {
        fprintf(stderr, "neg: encode failed\n");
        failures++;
        return;
    }
    sbc_finish(&enc);
    free(in);

    memset(&st, 0, sizeof(st));
    if (sbc_dec_frame(&st, frame, (unsigned)written, pcm) <= 0) {
        fprintf(stderr, "neg: clean frame rejected\n");
        failures++;
        return;
    }

    uint8_t bad[512];
    memcpy(bad, frame, (size_t)written);
    bad[0] = 0x9D; /* bad syncword -> -2 */
    if (sbc_dec_frame(&st, bad, (unsigned)written, pcm) != -2) {
        fprintf(stderr, "neg: syncword not rejected\n");
        failures++;
    }
    memcpy(bad, frame, (size_t)written);
    bad[3] ^= 0x55; /* CRC corruption -> -3 */
    if (sbc_dec_frame(&st, bad, (unsigned)written, pcm) != -3) {
        fprintf(stderr, "neg: CRC not rejected\n");
        failures++;
    }
    printf("  negative tests done (sync/CRC rejection)\n");
}

static void emit_vector_header(const uint8_t *stream, size_t stream_len,
                               const int16_t *pcm_ref, size_t pcm_bytes)
{
    FILE *f = fopen("src/payload/sink/test_sbc.h", "w");
    if (!f) { perror("test_sbc.h"); exit(2); }
    uint32_t crc = crc32_ieee((const uint8_t *)pcm_ref, pcm_bytes);
    fprintf(f, "/* Generated by tools/sink/tvec_gen.c -- do not edit.\n"
               " * SBC stream: 480 frames, 48 kHz, joint stereo, 16 blocks,\n"
               " * 8 subbands, bitpool 51, loudness allocation (A2DP-typical).\n"
               " * tvec_pcm_crc32 = CRC-32/IEEE of the reference-decoded\n"
               " * interleaved little-endian s16 stereo PCM (%zu bytes). */\n"
               "#ifndef BTA_TEST_SBC_H\n#define BTA_TEST_SBC_H\n",
            pcm_bytes);
    fprintf(f, "static const unsigned char tvec_sbc[] = {\n");
    for (size_t i = 0; i < stream_len; i++) {
        if (i % 16 == 0) fprintf(f, " ");
        fprintf(f, "0x%02x,", stream[i]);
        if (i % 16 == 15) fprintf(f, "\n");
    }
    if (stream_len % 16) fprintf(f, "\n");
    fprintf(f, "};\n");
    fprintf(f, "static const unsigned tvec_sbc_len = %zu;\n", stream_len);
    fprintf(f, "static const unsigned tvec_frames = %d;\n", VEC_FRAMES);
    fprintf(f, "static const unsigned tvec_pcm_samples = %zu; /* per channel */\n",
            pcm_bytes / (2 * 2));
    fprintf(f, "static const unsigned tvec_pcm_crc32 = 0x%08xU;\n", crc);
    fprintf(f, "#endif\n");
    fclose(f);
    printf("wrote src/payload/sink/test_sbc.h: %zu B sbc, crc32=0x%08x\n", stream_len, crc);
}

int main(void)
{
    const int freqs[] = { 0, 1, 2, 3 };            /* 16/32/44.1/48 kHz */
    const int blocks[] = { 0, 1, 2, 3 };           /* 4/8/12/16 */
    const int subs[] = { 0, 1 };                   /* 4/8 */
    const int modes[] = { 0, 1, 2, 3 };            /* mono/dual/stereo/joint */
    const int allocs[] = { 0, 1 };                 /* loudness/SNR */
    int cfg_count = 0;

    printf("SBC decode validation matrix (libsbc-1.5 ref vs payload decoder)\n");
    for (size_t fi = 0; fi < 4; fi++)
        for (size_t bi = 0; bi < 4; bi++)
            for (size_t si = 0; si < 2; si++)
                for (size_t mi = 0; mi < 4; mi++)
                    for (size_t ai = 0; ai < 2; ai++) {
                        int subbands = subs[si] ? 8 : 4;
                        int stereo = (modes[mi] >= 2);
                        int maxbp = (stereo ? 32 : 16) * subbands;
                        int bps[4];
                        int nb = 0;
                        bps[nb++] = 2;
                        if (16 < maxbp) bps[nb++] = 16;
                        if (51 <= maxbp) bps[nb++] = 51;
                        bps[nb++] = maxbp > 255 ? 255 : maxbp;
                        for (int k = 0; k < nb; k++) {
                            struct cfg c = { freqs[fi], blocks[bi], subs[si],
                                             modes[mi], allocs[ai], bps[k] };
                            run_config(&c, 48, 0);
                            cfg_count++;
                        }
                    }
    printf("matrix: %d configurations, %d failures\n", cfg_count, failures);

    run_negative_tests();

    /* embedded test vector (the stream sink_test.c will play) */
    int ch = 2, vblocks = 16, vsubbands = 8;
    size_t samples = (size_t)VEC_FRAMES * vblocks * vsubbands;
    size_t codesize = (size_t)vblocks * vsubbands * ch * 2;
    int16_t *pcm = malloc(samples * ch * 2);
    int16_t *pcm_ref = malloc(samples * ch * 2);
    uint8_t *stream = malloc(VEC_FRAMES * 600 + 64);
    gen_pcm(pcm, samples, ch, 48000, 0xB7E51u);

    sbc_t enc;
    sbc_init(&enc, 0);
    enc.frequency = 3; enc.blocks = 3; enc.subbands = 1;
    enc.mode = SBC_MODE_JOINT_STEREO; enc.allocation = 0; enc.bitpool = 51;
    enc.endian = SBC_LE;
    size_t stream_len = 0;
    for (size_t f = 0; f < VEC_FRAMES; f++) {
        ssize_t written = 0;
        if (sbc_encode(&enc, (uint8_t *)pcm + f * codesize, codesize,
                       stream + stream_len, 600, &written) <= 0) {
            fprintf(stderr, "vector encode failed\n");
            return 1;
        }
        stream_len += (size_t)written;
    }
    sbc_finish(&enc);

    sbc_t dec;
    sbc_init(&dec, 0);
    dec.endian = SBC_LE;
    size_t off = 0, ref_bytes = 0;
    while (off < stream_len) {
        size_t written = 0;
        ssize_t used = sbc_decode(&dec, stream + off, stream_len - off,
                                  (uint8_t *)pcm_ref + ref_bytes,
                                  samples * ch * 2 - ref_bytes, &written);
        if (used <= 0) { fprintf(stderr, "vector ref decode failed\n"); return 1; }
        off += (size_t)used;
        ref_bytes += written;
    }
    sbc_finish(&dec);

    /* our decoder must reproduce it exactly */
    struct sbc_dec_state st;
    memset(&st, 0, sizeof(st));
    int16_t *pcm_mine = malloc(samples * ch * 2);
    off = 0; size_t mine_bytes = 0;
    while (off < stream_len) {
        int used = sbc_dec_frame(&st, stream + off, (unsigned)(stream_len - off),
                                 pcm_mine + mine_bytes / 2);
        if (used <= 0) { fprintf(stderr, "vector our decode failed rc=%d\n", used); return 1; }
        off += (size_t)used;
        mine_bytes += (size_t)vblocks * vsubbands * ch * 2;
    }
    if (mine_bytes != ref_bytes || memcmp(pcm_ref, pcm_mine, ref_bytes) != 0) {
        fprintf(stderr, "VECTOR MISMATCH\n");
        return 1;
    }
    emit_vector_header(stream, stream_len, pcm_ref, ref_bytes);
    free(pcm); free(pcm_ref); free(pcm_mine); free(stream);

    if (failures) {
        printf("RESULT: FAIL (%d)\n", failures);
        return 1;
    }
    printf("RESULT: PASS (all configs bit-exact)\n");
    return 0;
}
