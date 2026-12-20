/* Step 2 proof payload: decode the embedded SBC test vector with our decoder
 * (src/payload/sink/sbcdec.c), verify CRC-32 against the reference decode,
 * then play the PCM through sceAudioOut (HDMI/main port).
 *
 * RAM-only, single-shot: runs ~7 s, logs every phase to
 * /data/bta_audio/sink_test.log, sends a notification, returns.
 *
 * API facts used (verified against OpenOrbis headers, liborbis samples and a
 * measured payload-process probe -- see turn notes):
 *   sceAudioOutInit()
 *   sceAudioOutOpen(0xff, 0, 0, grain, 48000, 1)  user=0xff port=MAIN fmt=S16_STEREO
 *   sceAudioOutOutput(h, buf) / (h, NULL) to pace
 *   module: /system/common/lib/libSceAudioOut.sprx
 */
#include <stdint.h>
#include <stddef.h>

#include "../runtime.h"
#include "sbcdec.h"
#include "test_sbc.h"

void *memset(void *p, int value, u64 n) { u8 *d = p; while (n--) *d++ = (u8)value; return p; }
void *memcpy(void *d, const void *s, u64 n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }

/* ---- timestamped line logger -> /data/bta_audio/sink_test.log ---- */
#define LOG_PATH "/data/bta_audio/sink_test.log"
static int logfd = -1;
static char lbuf[600];
static unsigned lused;

static void lraw(const char *s) { while (*s && lused + 1 < sizeof(lbuf)) lbuf[lused++] = *s++; }
static void ldec(long n) {
    char b[24]; unsigned i = 0; u64 v;
    if (n < 0) { lraw("-"); v = (u64)(-(n + 1)) + 1; } else v = (u64)n;
    do { b[i++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (i) { char s[2] = { b[--i], 0 }; lraw(s); }
}
static void lhex(u64 v) {
    const char *h = "0123456789abcdef"; char b[16]; unsigned i = 0;
    lraw("0x");
    do { b[i++] = h[v & 15]; v >>= 4; } while (v);
    while (i) { char s[2] = { b[--i], 0 }; lraw(s); }
}
static void lflush(void) {
    if (!lused) return;
    if (lused + 1 < sizeof(lbuf)) lbuf[lused++] = '\n';
    sc3(4, logfd, (long)lbuf, lused);
    lused = 0;
}
static u64 (*gtime)(void);
static void lbegin(const char *tag) {
    lused = 0;
    u64 us = gtime ? gtime() : 0;
    u64 tenths = us / 100000;
    lraw("[+"); ldec((long)(tenths / 10)); lraw(".");
    ldec((long)(tenths % 10)); lraw("s] ");
    lraw(tag); lraw(": ");
}
static void lend(void) { lflush(); }

/* ---- CRC-32/IEEE ---- */
static u32 crc32_ieee(const u8 *data, u64 len) {
    u32 crc = 0xffffffffu;
    for (u64 i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}

/* ---- decoded PCM storage (interleaved s16 stereo) ---- */
#define PCM_SAMPLES 61440u /* per channel, one vector pass = 60 grains @1024 */
static int16_t pcm[PCM_SAMPLES * 2];
static int16_t grain[1024 * 2];

/* ---- notification (same verified layout as launcher.c) ---- */
static void notify_msg(const char *message) {
    int (*send)(int, void *, u64, int) = 0;
    if (resolve("sceKernelSendNotificationRequest", &send) || !send) return;
    struct {
        int type, request_id, priority, message_id, target_id, user_id, device_id, addressing_user_id, app_id, error_number, attribute;
        u8 use_icon_uri;
        char message[1024], icon_uri[1024], reserved[1027];
    } req;
    _Static_assert(sizeof(req) == 0xc30, "PS4 notification request size");
    memset(&req, 0, sizeof(req));
    req.target_id = -1;
    u64 n = length(message);
    if (n >= sizeof(req.message)) n = sizeof(req.message) - 1;
    memcpy(req.message, message, n);
    send(0, &req, sizeof(req), 0);
}

__attribute__((section(".text.launcher"))) int _start(void) {
    int result = 0;

    logfd = sc3(5, (long)LOG_PATH, 0x601, 0644); /* O_WRONLY|O_CREAT|O_TRUNC */
    if (logfd < 0) return 10;

    resolve("sceKernelGetProcessTime", &gtime);

    lbegin("boot");
    lraw("ver="); lraw("2.0.1-sinktest");
    lraw(" tvec_frames="); ldec(tvec_frames);
    lraw(" tvec_sbc_len="); ldec((long)tvec_sbc_len);
    lend();

    /* --- resolve audio-out API (log every attempt) --- */
    int (*ao_init)(void) = 0;
    int (*ao_open)(int, int, int, unsigned, unsigned, unsigned) = 0;
    int (*ao_out)(int, const void *) = 0;
    int (*ao_close)(int) = 0;
    lbegin("resolve");
    int r1 = resolve("sceAudioOutInit", &ao_init);
    int r2 = resolve("sceAudioOutOpen", &ao_open);
    int r3 = resolve("sceAudioOutOutput", &ao_out);
    int r4 = resolve("sceAudioOutClose", &ao_close);
    lraw("direct init="); ldec(r1); lraw(" open="); ldec(r2);
    lraw(" output="); ldec(r3); lraw(" close="); ldec(r4);
    lend();

    if (!ao_init || !ao_open || !ao_out || !ao_close) {
        const char *path = "/system/common/lib/libSceAudioOut.sprx";
        lbegin("load_module");
        lraw("path="); lraw(path);
        long h = load_system_module(path);
        lraw(" handle="); ldec(h);
        lend();
        r1 = resolve("sceAudioOutInit", &ao_init);
        r2 = resolve("sceAudioOutOpen", &ao_open);
        r3 = resolve("sceAudioOutOutput", &ao_out);
        r4 = resolve("sceAudioOutClose", &ao_close);
        lbegin("resolve_retry");
        lraw("init="); ldec(r1); lraw(" open="); ldec(r2);
        lraw(" output="); ldec(r3); lraw(" close="); ldec(r4);
        lend();
    }
    if (!ao_init || !ao_open || !ao_out || !ao_close) {
        lbegin("ERR resolve");
        lraw("sceAudioOut* unavailable; decode-only run");
        lend();
        result = 20;
    }

    /* --- phase 1: decode entire vector, verify CRC against reference --- */
    lbegin("decode_verify");
    lraw("pcm_samples_per_ch="); ldec((long)tvec_pcm_samples);
    lraw(" ");
    struct sbc_dec_state st;
    memset(&st, 0, sizeof(st));
    u32 frames_ok = 0;
    int decode_rc = 0;
    u64 off = 0;
    while (off < tvec_sbc_len) {
        int used = sbc_dec_frame(&st, tvec_sbc + off, (unsigned)(tvec_sbc_len - off),
                                 pcm + (u64)frames_ok * 128 * 2);
        if (used <= 0) { decode_rc = used; break; }
        off += (u64)used;
        frames_ok++;
    }
    u32 crc = crc32_ieee((const u8 *)pcm, (u64)PCM_SAMPLES * 2 * 2);
    lraw("frames="); ldec((long)frames_ok);
    lraw("/"); ldec(tvec_frames);
    lraw(" consumed="); ldec((long)off);
    lraw(" rc="); ldec(decode_rc);
    lraw(" crc_got="); lhex(crc);
    lraw(" crc_exp="); lhex(tvec_pcm_crc32);
    int match = (decode_rc == 0 && frames_ok == tvec_frames &&
                 off == tvec_sbc_len && crc == tvec_pcm_crc32);
    lraw(" match="); ldec(match);
    lend();
    if (!match) { result = 21; goto done; }

    if (result) goto done;

    /* --- phase 2: audio init (log before every risky call) --- */
    lbegin("audio_init");
    int irc = ao_init();
    lraw("rc="); ldec(irc);
    lend();
    if (irc < 0) { result = 22; goto done; }

    lbegin("audio_open");
    lraw("try grain=1024 fmt=1(S16_STEREO) rate=48000 user=0xff port=0(MAIN)");
    lend();
    int h = ao_open(0xff, 0, 0, 1024, 48000, 1);
    lbegin("audio_open_result");
    lraw("handle="); ldec(h);
    lend();
    if (h < 0) {
        lbegin("audio_open_retry");
        lraw("try grain=256");
        lend();
        h = ao_open(0xff, 0, 0, 256, 48000, 1);
        lbegin("audio_open_retry_result");
        lraw("handle="); ldec(h);
        lend();
    }
    if (h < 0) { result = 23; goto done; }

    /* --- phase 3: play 5 passes (300 grains ~= 6.4 s) --- */
    lbegin("play");
    lraw("grains=300 pass_grains=60");
    lend();
    int sync = ao_out(h, NULL);
    lbegin("play_sync");
    lraw("rc="); ldec(sync);
    lend();
    if (sync < 0) { ao_close(h); result = 24; goto done; }

    int play_err = 0;
    for (unsigned g = 0; g < 300 && !play_err; g++) {
        unsigned pos = (g % 60) * 1024;
        for (unsigned i = 0; i < 1024; i++) {
            grain[i * 2 + 0] = pcm[(pos + i) * 2 + 0];
            grain[i * 2 + 1] = pcm[(pos + i) * 2 + 1];
        }
        int rc = ao_out(h, grain);
        if (rc < 0) {
            play_err = 1;
            lbegin("ERR play");
            lraw("grain="); ldec((long)g);
            lraw(" rc="); lhex((u64)(u32)rc);
            lend();
        } else if (g == 0 || g == 299 || (g % 100) == 99) {
            lbegin("play_progress");
            lraw("grain="); ldec((long)g);
            lraw(" rc="); ldec(rc);
            lend();
        }
    }
    if (play_err) result = 25;

    lbegin("close");
    int crc2 = ao_close(h);
    lraw("rc="); ldec(crc2);
    lend();

done:
    lbegin("done");
    lraw("result="); ldec(result);
    lend();
    if (logfd >= 0) closefd(logfd);
    if (result == 0)
        notify_msg("SBC sink test OK: decode CRC matched, audio played. See sink_test.log.");
    else
        notify_msg("SBC sink test FAILED - pull /data/bta_audio/sink_test.log");
    return result;
}
