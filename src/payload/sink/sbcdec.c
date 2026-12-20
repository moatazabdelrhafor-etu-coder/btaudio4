/* SBC decoder -- implemented from the A2DP specification bitstream format
 * (Appendix B) and Section 12.8 tables. Structure is independent; numeric
 * tables come from the spec (tools/sink/gen_tables.py). Validated bit-exact
 * against BlueZ libsbc 1.5 in the sandbox matrix test. No libsbc code. */
#include <stddef.h>

#include "sbcdec.h"
#include "sbc_tables_gen.h"

#define SBC_SYNC        0x9C
#define EXTRA_BITS      2      /* decoder fixed-point guard bits (spec Q format) */
#define SCALE_STAGED    15     /* synthesis post-shift */

static const unsigned char blocks_of_mode[4] = { 4, 8, 12, 16 };

uint8_t sbc_hdr_crc8(const uint8_t *data, unsigned len_bits)
{
    uint8_t crc = 0x0f;
    unsigned i;
    unsigned full = len_bits / 8;
    uint8_t octet;

    for (i = 0; i < full; i++)
        crc = sbc_crc8_table[crc ^ data[i]];
    octet = (len_bits % 8) ? data[full] : 0;
    for (i = 0; i < len_bits % 8; i++) {
        unsigned bit = ((octet ^ crc) & 0x80) >> 7;
        crc = (uint8_t)(((crc & 0x7f) << 1) ^ (bit ? 0x1d : 0));
        octet = (uint8_t)(octet << 1);
    }
    return crc;
}

/* Single-channel bit allocation, straight from the A2DP spec procedure. */
static void calc_bits_1ch(int freq, int snr, int subbands, int bitpool,
                          const uint32_t *sf, int *bits)
{
    int bitneed[8];
    int loudness, max_bitneed = 0, bitcount = 0, slicecount = 0, bitslice;
    int sb;

    for (sb = 0; sb < subbands; sb++) {
        if (snr) {
            bitneed[sb] = (int)sf[sb];
        } else if (sf[sb] == 0) {
            bitneed[sb] = -5;
        } else {
            loudness = (int)sf[sb] - (subbands == 4 ? sbc_offset4[freq][sb]
                                                    : sbc_offset8[freq][sb]);
            bitneed[sb] = (loudness > 0) ? loudness / 2 : loudness;
        }
        if (bitneed[sb] > max_bitneed)
            max_bitneed = bitneed[sb];
    }

    bitslice = max_bitneed + 1;
    do {
        bitslice--;
        bitcount += slicecount;
        slicecount = 0;
        for (sb = 0; sb < subbands; sb++) {
            if (bitneed[sb] > bitslice + 1 && bitneed[sb] < bitslice + 16)
                slicecount++;
            else if (bitneed[sb] == bitslice + 1)
                slicecount += 2;
        }
    } while (bitcount + slicecount < bitpool);

    if (bitcount + slicecount == bitpool) {
        bitcount += slicecount;
        bitslice--;
    }

    for (sb = 0; sb < subbands; sb++) {
        if (bitneed[sb] < bitslice + 2)
            bits[sb] = 0;
        else {
            bits[sb] = bitneed[sb] - bitslice;
            if (bits[sb] > 16)
                bits[sb] = 16;
        }
    }

    for (sb = 0; bitcount < bitpool && sb < subbands; sb++) {
        if (bits[sb] >= 2 && bits[sb] < 16) {
            bits[sb]++;
            bitcount++;
        } else if (bitneed[sb] == bitslice + 1 && bitpool > bitcount + 1) {
            bits[sb] = 2;
            bitcount += 2;
        }
    }
    for (sb = 0; bitcount < bitpool && sb < subbands; sb++) {
        if (bits[sb] < 16) {
            bits[sb]++;
            bitcount++;
        }
    }
}

/* Two-channel shared-pool allocation (stereo / joint stereo), spec procedure. */
static void calc_bits_2ch(int freq, int snr, int subbands, int bitpool,
                          const uint32_t sf[2][8], int bits[2][8])
{
    int bitneed[2][8];
    int loudness, max_bitneed = 0, bitcount = 0, slicecount = 0, bitslice;
    int ch, sb;

    for (ch = 0; ch < 2; ch++) {
        for (sb = 0; sb < subbands; sb++) {
            if (snr) {
                bitneed[ch][sb] = (int)sf[ch][sb];
            } else if (sf[ch][sb] == 0) {
                bitneed[ch][sb] = -5;
            } else {
                loudness = (int)sf[ch][sb] - (subbands == 4 ? sbc_offset4[freq][sb]
                                                            : sbc_offset8[freq][sb]);
                bitneed[ch][sb] = (loudness > 0) ? loudness / 2 : loudness;
            }
            if (bitneed[ch][sb] > max_bitneed)
                max_bitneed = bitneed[ch][sb];
        }
    }

    bitslice = max_bitneed + 1;
    do {
        bitslice--;
        bitcount += slicecount;
        slicecount = 0;
        for (ch = 0; ch < 2; ch++) {
            for (sb = 0; sb < subbands; sb++) {
                if (bitneed[ch][sb] > bitslice + 1 && bitneed[ch][sb] < bitslice + 16)
                    slicecount++;
                else if (bitneed[ch][sb] == bitslice + 1)
                    slicecount += 2;
            }
        }
    } while (bitcount + slicecount < bitpool);

    if (bitcount + slicecount == bitpool) {
        bitcount += slicecount;
        bitslice--;
    }

    for (ch = 0; ch < 2; ch++) {
        for (sb = 0; sb < subbands; sb++) {
            if (bitneed[ch][sb] < bitslice + 2)
                bits[ch][sb] = 0;
            else {
                bits[ch][sb] = bitneed[ch][sb] - bitslice;
                if (bits[ch][sb] > 16)
                    bits[ch][sb] = 16;
            }
        }
    }

    ch = 0;
    sb = 0;
    while (bitcount < bitpool) {
        if (bits[ch][sb] >= 2 && bits[ch][sb] < 16) {
            bits[ch][sb]++;
            bitcount++;
        } else if (bitneed[ch][sb] == bitslice + 1 && bitpool > bitcount + 1) {
            bits[ch][sb] = 2;
            bitcount += 2;
        }
        if (ch == 1) {
            ch = 0;
            sb++;
            if (sb >= subbands)
                break;
        } else
            ch = 1;
    }

    ch = 0;
    sb = 0;
    while (bitcount < bitpool) {
        if (bits[ch][sb] < 16) {
            bits[ch][sb]++;
            bitcount++;
        }
        if (ch == 1) {
            ch = 0;
            sb++;
            if (sb >= subbands)
                break;
        } else
            ch = 1;
    }
}

static int32_t clip16(int32_t s)
{
    if (s > 32767)
        return 32767;
    if (s < -32768)
        return -32768;
    return s;
}

static void state_init(struct sbc_dec_state *st, int subbands)
{
    int ch, i;
    for (ch = 0; ch < 2; ch++) {
        for (i = 0; i < 170; i++)
            st->V[ch][i] = 0;
        for (i = 0; i < subbands * 2; i++)
            st->offset[ch][i] = 10 * i + 10;
    }
    st->subbands = subbands;
    st->inited = 1;
}

/* 4-subband synthesis: matrix + 40-tap polyphase window (spec).
 * Writes 4 samples into out[]. */
static void synth4(struct sbc_dec_state *st, const int32_t sb[4], int ch, int16_t *out)
{
    int32_t *v = st->V[ch];
    int *offset = st->offset[ch];
    int i, idx;

    for (i = 0; i < 8; i++) {
        int64_t acc;
        offset[i]--;
        if (offset[i] < 0) {
            offset[i] = 79;
            for (idx = 0; idx < 9; idx++)
                v[80 + idx] = v[idx];
        }
        acc = (int64_t)synmatrix4[i][0] * sb[0] +
              (int64_t)synmatrix4[i][1] * sb[1] +
              (int64_t)synmatrix4[i][2] * sb[2] +
              (int64_t)synmatrix4[i][3] * sb[3];
        v[offset[i]] = (int32_t)acc >> SCALE_STAGED;
    }

    for (idx = 0, i = 0; i < 4; i++, idx += 5) {
        int k = (i + 4) & 0xf;
        int64_t acc =
            (int64_t)v[offset[i] + 0] * sbc_proto_4_40m0[idx + 0] +
            (int64_t)v[offset[k] + 1] * sbc_proto_4_40m1[idx + 0] +
            (int64_t)v[offset[i] + 2] * sbc_proto_4_40m0[idx + 1] +
            (int64_t)v[offset[k] + 3] * sbc_proto_4_40m1[idx + 1] +
            (int64_t)v[offset[i] + 4] * sbc_proto_4_40m0[idx + 2] +
            (int64_t)v[offset[k] + 5] * sbc_proto_4_40m1[idx + 2] +
            (int64_t)v[offset[i] + 6] * sbc_proto_4_40m0[idx + 3] +
            (int64_t)v[offset[k] + 7] * sbc_proto_4_40m1[idx + 3] +
            (int64_t)v[offset[i] + 8] * sbc_proto_4_40m0[idx + 4] +
            (int64_t)v[offset[k] + 9] * sbc_proto_4_40m1[idx + 4];
        out[i] = (int16_t)clip16(((int32_t)acc) >> SCALE_STAGED);
    }
}

/* 8-subband synthesis: matrix + 80-tap polyphase window (spec).
 * Writes 8 samples into out[]. */
static void synth8(struct sbc_dec_state *st, const int32_t sb[8], int ch, int16_t *out)
{
    int32_t *v = st->V[ch];
    int *offset = st->offset[ch];
    int i, j, idx;

    for (i = 0; i < 16; i++) {
        int64_t acc;
        offset[i]--;
        if (offset[i] < 0) {
            offset[i] = 159;
            for (j = 0; j < 9; j++)
                v[160 + j] = v[j];
        }
        acc = 0;
        for (j = 0; j < 8; j++)
            acc += (int64_t)synmatrix8[i][j] * sb[j];
        v[offset[i]] = (int32_t)acc >> SCALE_STAGED;
    }

    for (idx = 0, i = 0; i < 8; i++, idx += 5) {
        int k = (i + 8) & 0xf;
        int64_t acc =
            (int64_t)v[offset[i] + 0] * sbc_proto_8_80m0[idx + 0] +
            (int64_t)v[offset[k] + 1] * sbc_proto_8_80m1[idx + 0] +
            (int64_t)v[offset[i] + 2] * sbc_proto_8_80m0[idx + 1] +
            (int64_t)v[offset[k] + 3] * sbc_proto_8_80m1[idx + 1] +
            (int64_t)v[offset[i] + 4] * sbc_proto_8_80m0[idx + 2] +
            (int64_t)v[offset[k] + 5] * sbc_proto_8_80m1[idx + 2] +
            (int64_t)v[offset[i] + 6] * sbc_proto_8_80m0[idx + 3] +
            (int64_t)v[offset[k] + 7] * sbc_proto_8_80m1[idx + 3] +
            (int64_t)v[offset[i] + 8] * sbc_proto_8_80m0[idx + 4] +
            (int64_t)v[offset[k] + 9] * sbc_proto_8_80m1[idx + 4];
        out[i] = (int16_t)clip16(((int32_t)acc) >> SCALE_STAGED);
    }
}

int sbc_dec_frame(struct sbc_dec_state *st, const uint8_t *data, unsigned len,
                  int16_t *pcm)
{
    uint32_t sf[2][8];
    int bits[2][8];
    int32_t sb_sample[16][2][8];
    int32_t sb_cur[8];
    int16_t synth_tmp[16];
    uint32_t levels[2][8];
    uint32_t joint = 0;
    uint8_t crc_header[11];
    unsigned consumed, crc_pos;
    int freq, mode, snr, subbands, bitpool, blocks, channels;
    int ch, sb, blk, bit, i;

    if (len < 4)
        return -1;
    if (data[0] != SBC_SYNC)
        return -2;

    freq = (data[1] >> 6) & 0x03;
    mode = (data[1] >> 2) & 0x03;
    snr = (data[1] >> 1) & 0x01;
    subbands = (data[1] & 0x01) ? 8 : 4;
    bitpool = data[2];
    blocks = blocks_of_mode[(data[1] >> 4) & 0x03];
    channels = (mode == 0) ? 1 : 2;

    if ((mode == 0 || mode == 1) && bitpool > 16 * subbands)
        return -4;
    if ((mode == 2 || mode == 3) && bitpool > 32 * subbands)
        return -4;

    /* header CRC covers bytes 1..2, joint flags (if any), scalefactors */
    for (i = 0; i < 11; i++)
        crc_header[i] = 0;
    crc_header[0] = data[1];
    crc_header[1] = data[2];
    consumed = 32;
    crc_pos = 16;

    if (mode == 3) { /* joint stereo */
        if (len * 8 < consumed + (unsigned)subbands)
            return -1;
        for (sb = 0; sb < subbands - 1; sb++)
            joint |= ((data[4] >> (7 - sb)) & 0x01u) << sb;
        if (subbands == 4)
            crc_header[crc_pos / 8] = (uint8_t)(data[4] & 0xf0);
        else
            crc_header[crc_pos / 8] = data[4];
        consumed += (unsigned)subbands;
        crc_pos += (unsigned)subbands;
    }

    if (len * 8 < consumed + 4u * (unsigned)subbands * (unsigned)channels)
        return -1;

    for (ch = 0; ch < channels; ch++) {
        for (sb = 0; sb < subbands; sb++) {
            uint32_t v = (data[consumed >> 3] >> (4 - (consumed & 0x7))) & 0x0Fu;
            crc_header[crc_pos >> 3] |= (uint8_t)(v << (4 - (crc_pos & 0x7)));
            sf[ch][sb] = v;
            consumed += 4;
            crc_pos += 4;
        }
    }
    for (ch = channels; ch < 2; ch++)
        for (sb = 0; sb < 8; sb++)
            sf[ch][sb] = 0;

    if (data[3] != sbc_hdr_crc8(crc_header, crc_pos))
        return -3;

    /* bit allocation */
    if (mode == 0) {
        calc_bits_1ch(freq, snr, subbands, bitpool, sf[0], bits[0]);
    } else if (mode == 1) {
        calc_bits_1ch(freq, snr, subbands, bitpool, sf[0], bits[0]);
        calc_bits_1ch(freq, snr, subbands, bitpool, sf[1], bits[1]);
    } else {
        calc_bits_2ch(freq, snr, subbands, bitpool, sf, bits);
    }

    for (ch = 0; ch < channels; ch++)
        for (sb = 0; sb < subbands; sb++)
            levels[ch][sb] = (1u << bits[ch][sb]) - 1u;

    /* sample unpack (MSB-first bit order) */
    for (blk = 0; blk < blocks; blk++) {
        for (ch = 0; ch < channels; ch++) {
            for (sb = 0; sb < subbands; sb++) {
                uint32_t sample = 0;
                unsigned shift;

                if (levels[ch][sb] == 0) {
                    sb_sample[blk][ch][sb] = 0;
                    continue;
                }
                shift = sf[ch][sb] + 1 + EXTRA_BITS;
                for (bit = 0; bit < bits[ch][sb]; bit++) {
                    if (consumed > len * 8)
                        return -1;
                    if ((data[consumed >> 3] >> (7 - (consumed & 0x7))) & 0x01)
                        sample |= 1u << (bits[ch][sb] - bit - 1);
                    consumed++;
                }
                sb_sample[blk][ch][sb] =
                    (int32_t)((((uint64_t)((sample << 1) | 1)) << shift) /
                              levels[ch][sb]) -
                    (int32_t)(1u << shift);
            }
        }
    }

    /* joint stereo reconstruction */
    if (mode == 3) {
        for (blk = 0; blk < blocks; blk++) {
            for (sb = 0; sb < subbands; sb++) {
                if (joint & (1u << sb)) {
                    int32_t a = sb_sample[blk][0][sb];
                    int32_t b = sb_sample[blk][1][sb];
                    sb_sample[blk][0][sb] = a + b;
                    sb_sample[blk][1][sb] = a - b;
                }
            }
        }
    }

    if (consumed & 0x7)
        consumed += 8 - (consumed & 0x7);

    /* synthesis + interleave into pcm (LE s16) */
    if (!st->inited)
        state_init(st, subbands);

    for (ch = 0; ch < channels; ch++) {
        for (blk = 0; blk < blocks; blk++) {
            for (sb = 0; sb < subbands; sb++)
                sb_cur[sb] = sb_sample[blk][ch][sb];
            if (subbands == 4)
                synth4(st, sb_cur, ch, synth_tmp);
            else
                synth8(st, sb_cur, ch, synth_tmp);
            for (i = 0; i < subbands; i++)
                pcm[((size_t)blk * (unsigned)subbands + (unsigned)i) * (unsigned)channels +
                    (unsigned)ch] = synth_tmp[i];
        }
    }

    return (int)((consumed + 7) / 8);
}
