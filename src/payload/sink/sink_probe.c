/* Step 3 read-only A2DP Sink capability probe.
 *
 * Collects *evidence only* -- no patches, no kernel writes, no Bluetooth
 * commands, no ioctls. Everything privileged runs inside one GoldHEN
 * syscall-11 callback (same proven mechanism btaudio4 uses for its scanner):
 *
 *   phase A: locate kernel image (RDMSR LSTAR -> ELF header), parse PHDRs
 *   phase B: byte-scan every PT_LOAD segment for Sink-related indicators:
 *              - ASCII strings: A2DP/AVDTP/AVRCP/L2CAP/SDP/"Audio Sink"/...
 *              - u16 LE UUIDs: 0x110A Audio Source, 0x110B Audio Sink,
 *                0x110D A2DP, 0x110E/0x110F AVRCP, PSM 0x0019 AVDTP
 *            plus 32-byte context dumps for the key hits
 *   phase C (userland): open /dev/bt O_RDONLY (log result, then close)
 *
 * IMPORTANT interpretation note (also written into the log): the presence of
 * these strings/UUIDs is an INDICATOR, not proof, of Sink-role support --
 * Source stacks also reference 0x110B when they query remote sinks. The
 * decisive tests (SDP registration, incoming AVDTP) need a phone and run
 * only after this log is reviewed.
 *
 * Output: /data/bta_audio/sink_probe.log
 */
#include <stdint.h>
#include <stddef.h>

#include "../runtime.h"
#include "../kernel/kresolve.h"

void *memset(void *p, int value, u64 n) { u8 *d = p; while (n--) *d++ = (u8)value; return d; }
void *memcpy(void *d, const void *s, u64 n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }

#define NP 14   /* ASCII patterns */
#define NU 6    /* u16 patterns */
#define NA 3    /* addresses kept per pattern */
#define NCTX 3  /* context dumps */

struct pat_hit { u32 count; u64 addr[NA]; };
struct ctx_blk { u64 addr; u32 len; u32 pad; u8 bytes[32]; };

struct probe_result {
    u64 base, rx_start, rx_len, copyout;
    u32 ro_count, fail, nload, pad;
    u64 load_va[8];
    u32 load_sz[8];
    u32 load_fl[8];
    struct pat_hit strhit[NP];
    struct pat_hit u16hit[NU];
    struct ctx_blk ctx[NCTX];
    u32 ctx_used;
};

/* Syscall-11 convention (reverse-engineered from bt_devices.c/resolve_cb and
 * bt_accept_patch.c): sc3(11, fn, arg, 0) runs fn in kernel mode with the
 * second parameter pointing at a {fn, arg} wrapper, so the user-passed arg
 * appears in field 2. resolve_cb uses exactly this shape: arg = destination
 * struct, results transferred with copyout(). We mirror it 1:1. */
struct probe_args { void *fn; struct probe_result *out; };

static const char *const str_pat[NP] = {
    "A2DP", "a2dp", "AVDTP", "avdtp", "Audio Sink", "Audio Source", "AVRCP",
    "avrcp", "L2CAP", "l2cap", "SDP", "SBC", "Sink", "SNK"
};
static const u16 u16_pat[NU] = { 0x110A, 0x110B, 0x110D, 0x110E, 0x110F, 0x0019 };
static const char *const u16_label[NU] = {
    "uuid_110A_AudioSource", "uuid_110B_AudioSink", "uuid_110D_A2DP",
    "uuid_110E_AVRC", "uuid_110F_AVRCController", "psm_0019_AVDTP"
};
/* context dump targets: AVDTP str(2), Audio Sink str(4), 0x110B uuid(1) */

static u32 slen(const char *s) { u32 n = 0; while (s[n]) n++; return n; } /* no syscalls: runs in kernel ctx */

static void scan_bytes(const u8 *start, u64 len, const char *pat, unsigned plen,
                       struct pat_hit *hit, struct probe_result *res, int ctx_slot)
{
    if (!plen || len < plen) return;
    for (u64 i = 0; i + plen <= len; i++) {
        unsigned k;
        for (k = 0; k < plen; k++)
            if (start[i + k] != (u8)pat[k]) break;
        if (k != plen) continue;
        if (hit->count < NA)
            hit->addr[hit->count] = (u64)(start + i);
        if (hit->count == 0 && ctx_slot >= 0 && res->ctx_used < NCTX) {
            struct ctx_blk *c = &res->ctx[res->ctx_used++];
            u64 a = (u64)(start + i);
            u64 from = (i >= 16) ? a - 16 : (u64)start;
            u32 n = 32;
            if (from + n > (u64)(start + len)) n = (u32)((u64)(start + len) - from);
            c->addr = from;
            c->len = n;
            for (u32 j = 0; j < n; j++) c->bytes[j] = *(const u8 *)(from + j);
        }
        hit->count++;
    }
}

static void scan_u16(const u8 *start, u64 len, u16 want, struct pat_hit *hit)
{
    if (len < 2) return;
    for (u64 i = 0; i + 2 <= len; i++) {
        if ((u16)(start[i] | ((u16)start[i + 1] << 8)) != want) continue;
        if (hit->count < NA)
            hit->addr[hit->count] = (u64)(start + i);
        hit->count++;
    }
}

static int probe_cb(void *td, struct probe_args *a)
{
    (void)td;
    struct probe_result res;
    u8 *op = (u8 *)&res;
    for (u64 i = 0; i < sizeof(res); i++) op[i] = 0;

    res.base = kr_find_base();
    if (!res.base) { res.fail = 10; goto out; }
    if (kr_rx_bounds(res.base, &res.rx_start, &res.rx_len)) { res.fail = 11; goto out; }
    res.copyout = kr_resolve_copyout(res.rx_start, res.rx_len);

    /* collect PT_LOAD segments (image may be split RX / R / RW) */
    {
        u64 phoff = 0;
        const u8 *b = (const u8 *)res.base;
        /* ELF64: e_phoff@0x20 (u64), e_phentsize@0x36, e_phnum@0x38 */
        for (int i = 0; i < 8; i++)
            phoff |= (u64)b[0x20 + i] << (8 * i);
        u16 phentsz = (u16)(b[0x36] | ((u16)b[0x37] << 8));
        u16 phnum = (u16)(b[0x38] | ((u16)b[0x39] << 8));
        if (phnum > 64) phnum = 64;
        for (u16 i = 0; i < phnum && res.nload < 8; i++) {
            const u8 *p = b + phoff + (u64)i * phentsz;
            u32 ptype = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
            u32 pflags = (u32)p[4] | ((u32)p[5] << 8) | ((u32)p[6] << 16) | ((u32)p[7] << 24);
            if (ptype != 1) continue;
            u64 pva = 0, fsz = 0;
            for (int k = 0; k < 8; k++) {
                pva |= (u64)p[16 + k] << (8 * k);
                fsz |= (u64)p[32 + k] << (8 * k);
            }
            if (fsz == 0 || fsz > 0x4000000UL) continue;
            res.load_va[res.nload] = pva;
            res.load_sz[res.nload] = (u32)fsz;
            res.load_fl[res.nload] = pflags;
            res.nload++;
        }
    }

    /* scan all PT_LOAD segments (fall back to RX bounds alone) */
    for (u32 s = 0; s < (res.nload ? res.nload : 1); s++) {
        u64 va = res.nload ? res.load_va[s] : res.rx_start;
        u64 sz = res.nload ? res.load_sz[s] : res.rx_len;
        if (((va >> 48) != 0xffff) || sz == 0) continue;
        for (int i = 0; i < NP; i++) {
            int ctx_slot = -1;
            if (i == 2) ctx_slot = 0;        /* AVDTP */
            else if (i == 4) ctx_slot = 1;   /* Audio Sink */
            scan_bytes((const u8 *)va, sz, str_pat[i], slen(str_pat[i]),
                       &res.strhit[i], &res, ctx_slot);
        }
        for (int i = 0; i < NU; i++)
            scan_u16((const u8 *)va, sz, u16_pat[i], &res.u16hit[i]);
        /* context for 0x110B: capture from u16hit[1].addr[0] */
        if (res.u16hit[1].count && res.ctx_used < NCTX) {
            int have = 0;
            for (u32 k = 0; k < res.ctx_used; k++)
                if (res.ctx[k].addr + res.ctx[k].len > res.u16hit[1].addr[0] &&
                    res.ctx[k].addr <= res.u16hit[1].addr[0]) have = 1;
            if (!have) {
                struct ctx_blk *c = &res.ctx[res.ctx_used++];
                u64 a = res.u16hit[1].addr[0];
                u64 from = (a > va + 16) ? a - 16 : va;
                if (from < va) from = va;
                u32 n = 32;
                if (from + n > va + sz) n = (u32)(va + sz - from);
                c->addr = from;
                c->len = n;
                for (u32 j = 0; j < n; j++) c->bytes[j] = *(const u8 *)(from + j);
            }
        }
    }

out:
    if (!res.copyout)
        return res.fail ? (int)res.fail : 12;
    {
        int (*copyout)(const void *, void *, u64) = (void *)res.copyout;
        int c = copyout(&res, a->out, sizeof(res));
        return c ? c : (int)res.fail;
    }
}

/* ---- userland logging ---- */
#define LOG_PATH "/data/bta_audio/sink_probe.log"
static int logfd = -1;
static char lbuf[640];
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
static u64 (*gtime)(void);
static void lend(void) {
    if (lused + 1 < sizeof(lbuf)) lbuf[lused++] = '\n';
    sc3(4, logfd, (long)lbuf, lused);
    lused = 0;
}
static void lbegin(const char *tag) {
    lused = 0;
    u64 tenths = (gtime ? gtime() : 0) / 100000;
    lraw("[+"); ldec((long)(tenths / 10)); lraw(".");
    ldec((long)(tenths % 10)); lraw("s] ");
    lraw(tag); lraw(": ");
}

__attribute__((section(".text.launcher"))) int _start(void) {
    int result = 0;
    struct probe_result res;

    logfd = sc3(5, (long)LOG_PATH, 0x601, 0644);
    if (logfd < 0) return 10;
    resolve("sceKernelGetProcessTime", &gtime);
    (void)sc5; /* runtime.h noinline static, unused here; keep -Werror happy */

    lbegin("boot");
    lraw("ver=2.0.1-sinkprobe mode=read_only");
    lend();
    lbegin("note");
    lraw("indicator_scan_only: string/UUID presence is NOT proof of Sink support");
    lend();

    /* phase C first in log order? keep kernel scan first, bt open after */
    lbegin("kscan_begin");
    lraw("syscall=11 ro PT_LOAD + ASCII/u16 indicator scan");
    lend();

    memset(&res, 0, sizeof(res));
    long rc = sc3(11, (long)probe_cb, (long)&res, 0);
    result = (int)rc;

    lbegin("kscan_result");
    lraw("rc="); ldec(rc);
    lraw(" fail="); ldec((long)res.fail);
    lraw(" base="); lhex(res.base);
    lraw(" rx="); lhex(res.rx_start); lraw("+"); lhex(res.rx_len);
    lraw(" copyout="); lhex(res.copyout);
    lraw(" nload="); ldec((long)res.nload);
    lend();

    for (u32 i = 0; i < res.nload && i < 8; i++) {
        lbegin("phdr");
        lraw("i="); ldec((long)i);
        lraw(" va="); lhex(res.load_va[i]);
        lraw(" sz="); lhex(res.load_sz[i]);
        lraw(" fl="); lhex(res.load_fl[i]);
        lend();
    }

    for (int i = 0; i < NP; i++) {
        if (!res.strhit[i].count) continue;
        lbegin("str");
        lraw("pat="); lraw(str_pat[i]);
        lraw(" count="); ldec((long)res.strhit[i].count);
        lraw(" addr=");
        for (u32 k = 0; k < NA && k < res.strhit[i].count; k++) {
            if (k) lraw(",");
            lhex(res.strhit[i].addr[k]);
        }
        lend();
    }
    for (int i = 0; i < NU; i++) {
        if (!res.u16hit[i].count) continue;
        lbegin("u16");
        lraw("pat="); lraw(u16_label[i]);
        lraw(" count="); ldec((long)res.u16hit[i].count);
        lraw(" addr=");
        for (u32 k = 0; k < NA && k < res.u16hit[i].count; k++) {
            if (k) lraw(",");
            lhex(res.u16hit[i].addr[k]);
        }
        lend();
    }
    for (u32 i = 0; i < res.ctx_used && i < NCTX; i++) {
        lbegin("ctx");
        lraw("addr="); lhex(res.ctx[i].addr);
        lraw(" len="); ldec((long)res.ctx[i].len);
        lraw(" bytes=");
        for (u32 k = 0; k < res.ctx[i].len; k++) {
            const char *h = "0123456789abcdef";
            char s[3] = { h[res.ctx[i].bytes[k] >> 4], h[res.ctx[i].bytes[k] & 15], 0 };
            lraw(s);
        }
        lend();
    }

    /* phase C: open /dev/bt read-only (no write, no ioctl), then close */
    lbegin("bt_open");
    long fd = sc3(5, (long)"/dev/bt", 0, 0); /* O_RDONLY */
    lraw("rdonly_rc="); ldec(fd);
    if (fd < 0) {
        long fd2 = sc3(5, (long)"/dev/bt", 2, 0); /* O_RDWR fallback */
        lraw(" rdwr_rc="); ldec(fd2);
        if (fd2 >= 0) closefd(fd2);
    } else {
        closefd(fd);
    }
    lend();

    /* honest verdict summary */
    {
        u32 avdtp = res.strhit[2].count + res.strhit[3].count;
        u32 sinks = res.strhit[4].count;
        u32 uuid_sink = res.u16hit[1].count;
        u32 uuid_src = res.u16hit[0].count;
        u32 psm = res.u16hit[5].count;
        lbegin("verdict");
        lraw("avdtp_str="); ldec((long)avdtp);
        lraw(" audio_sink_str="); ldec((long)sinks);
        lraw(" uuid_110B="); ldec((long)uuid_sink);
        lraw(" uuid_110A="); ldec((long)uuid_src);
        lraw(" psm_0019="); ldec((long)psm);
        lraw(" next=phone_connect_test_required");
        lend();
    }

    lbegin("done");
    lraw("result="); ldec(result);
    lend();
    if (logfd >= 0) closefd(logfd);
    return result;
}
