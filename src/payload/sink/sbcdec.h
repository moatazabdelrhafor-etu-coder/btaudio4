/* SBC (Bluetooth A2DP sub-band codec) decoder -- written from the A2DP
 * specification (v1.x) Appendix B bitstream format and Section 12.8 tables.
 * Independently structured; validated bit-exact against BlueZ libsbc 1.5 in
 * the sandbox test (tools/sink/tvec_gen.c). No third-party code included. */
#ifndef BTA_SBCDEC_H
#define BTA_SBCDEC_H

#include <stdint.h>

/* Persistent per-stream synthesis state (delay lines + ring offsets). */
struct sbc_dec_state {
    int subbands;          /* 4 or 8, fixed by the first decoded frame */
    int32_t V[2][170];     /* synthesis shift register (spec: 2*subbands*10+10) */
    int offset[2][16];     /* per-subband write positions */
    int inited;
};

/* Decode exactly one SBC frame from data.
 * Returns the frame length in bytes (> 0) on success, negative on error:
 *   -1 short stream, -2 bad syncword, -3 CRC error, -4 bitpool out of range
 * pcm receives interleaved little-endian s16 samples (channels * blocks *
 * subbands of them). state must persist across frames of one stream. */
int sbc_dec_frame(struct sbc_dec_state *state, const uint8_t *data, unsigned len,
                  int16_t *pcm);

/* CRC-8 of the SBC frame header (poly 0x1D, init 0x0F) over nbits bits. */
uint8_t sbc_hdr_crc8(const uint8_t *bits, unsigned nbits);

#endif
