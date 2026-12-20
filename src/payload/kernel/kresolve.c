#include "kresolve.h"

struct kr_range {
    u64 start;
    u64 len;
};

static inline u16 rd16(u64 a) {
    const u8 *p = (const u8 *)a;
    return (u16)p[0] | ((u16)p[1] << 8);
}

static inline u32 rd32(u64 a) {
    const u8 *p = (const u8 *)a;
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static inline s32 rds32(u64 a) {
    return (s32)rd32(a);
}

static inline u64 rd64(u64 a) {
    return (u64)rd32(a) | ((u64)rd32(a + 4) << 32);
}

u64 kr_find_base(void) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xc0000082));
    u64 lstar = ((u64)hi << 32) | lo;
    if ((lstar >> 48) != 0xffff) return 0;

    u64 cand = lstar & ~0x3fffUL;
    for (int step = 0; step <= 16; step++) {
        /* ELF64 little-endian FreeBSD kernel image header (\x7fELF, class=2, data=1, ver=1, OSABI=9). */
        if (rd64(cand) == 0x09010102464c457fUL &&
            rd64(cand + 0x20) == 0x40UL &&
            rd16(cand + 0x36) == 0x38) {
            u16 phnum = rd16(cand + 0x38);
            if (phnum >= 1 && phnum <= 32) return cand;
        }
        cand -= 0x4000UL;
    }
    return 0;
}

static u32 kr_ro_ranges(u64 base, struct kr_range *out, u32 cap) {
    u64 phoff = rd64(base + 0x20);
    u16 phentsz = rd16(base + 0x36);
    u16 phnum = rd16(base + 0x38);
    u32 count = 0;
    for (u16 i = 0; i < phnum && count < cap; i++) {
        u64 ph = base + phoff + (u64)i * phentsz;
        u32 ptype = rd32(ph);
        u32 pflags = rd32(ph + 4);
        u64 pva = rd64(ph + 16);
        u64 pfsz = rd64(ph + 32);
        if (ptype == 1 && !(pflags & 2) && pva >= base && pfsz > 0 && pfsz <= 0x4000000UL) {
            out[count].start = pva;
            out[count].len = pfsz;
            count++;
        }
    }
    return count;
}

int kr_rx_bounds(u64 base, u64 *start, u64 *len) {
    u64 phoff = rd64(base + 0x20);
    u16 phentsz = rd16(base + 0x36);
    u16 phnum = rd16(base + 0x38);
    for (u16 i = 0; i < phnum; i++) {
        u64 ph = base + phoff + (u64)i * phentsz;
        u32 ptype = rd32(ph);
        u32 pflags = rd32(ph + 4);
        u64 pva = rd64(ph + 16);
        u64 pfsz = rd64(ph + 32);
        if (ptype == 1 && (pflags & 1) && pva >= base && pfsz >= 0x100000UL && pfsz <= 0x4000000UL) {
            *start = pva;
            *len = pfsz;
            return 0;
        }
    }
    return -1;
}

static u64 scan_first(u64 start, u64 len, const s16 *pat, u64 plen) {
    if (!plen || len < plen) return 0;
    const u8 *p = (const u8 *)start;
    u64 limit = len - plen + 1;
    s16 first = pat[0];
    for (u64 i = 0; i < limit; i++) {
        if (first >= 0 && p[i] != (u8)first) continue;
        int ok = 1;
        for (u64 k = 1; k < plen; k++) {
            if (pat[k] >= 0 && p[i + k] != (u8)pat[k]) {
                ok = 0;
                break;
            }
        }
        if (ok) return start + i;
    }
    return 0;
}

static u64 scan_unique_ex(u64 start, u64 len, const s16 *pat, u64 plen, u32 *hits_out) {
    u64 first = scan_first(start, len, pat, plen);
    if (!first) {
        if (hits_out) *hits_out = 0;
        return 0;
    }
    u64 next = first + 1;
    u64 end = start + len;
    if (next < end && scan_first(next, end - next, pat, plen)) {
        if (hits_out) *hits_out = 2;
        return 0;
    }
    if (hits_out) *hits_out = 1;
    return first;
}

static u64 scan_unique(u64 start, u64 len, const s16 *pat, u64 plen) {
    return scan_unique_ex(start, len, pat, plen, 0);
}

static u64 find_str_unique_ex(const struct kr_range *ro, u32 n_ro, const char *s, u32 *hits_out) {
    u64 slen = 0;
    while (s[slen]) slen++;
    slen++;
    if (slen > 64) { if (hits_out) *hits_out = 0; return 0; }
    s16 pat[64];
    for (u64 i = 0; i < slen; i++) pat[i] = (u8)s[i];
    u64 match = 0;
    for (u32 r = 0; r < n_ro; r++) {
        u64 pos = ro[r].start;
        u64 end = ro[r].start + ro[r].len;
        while (pos < end) {
            u64 hit = scan_first(pos, end - pos, pat, slen);
            if (!hit) break;
            if (match) {
                if (hits_out) *hits_out = 2;
                return 0;
            }
            match = hit;
            pos = hit + 1;
        }
    }
    if (hits_out) *hits_out = match ? 1 : 0;
    return match;
}

static u64 walk_prologue(u64 addr, u64 min_addr, u64 max_back) {
    for (u64 d = 0; d <= max_back && addr >= min_addr + d; d++) {
        u64 p = addr - d;
        if (rd32(p) != 0xe5894855U) continue;
        if (p == min_addr || (p & 0xf) == 0) return p;
        u8 prev = *(const u8 *)(p - 1);
        if (prev == 0x90 || prev == 0xc3 || prev == 0xcc) return p;
    }
    return 0;
}

/* First RIP-relative lea in [start, start + len) resolving to target. */
static u64 find_lea_ref(u64 start, u64 len, u64 target) {
    if (len < 7) return 0;
    const u8 *p = (const u8 *)start;
    for (u64 i = 1; i + 6 <= len; i++) {
        if (p[i] != 0x8d) continue;
        if ((p[i + 1] & 0xc7) != 0x05) continue;
        u8 rex = p[i - 1];
        if ((rex & 0xf0) != 0x40) continue;
        u64 next_ip = start + i + 6;
        if (next_ip + (u64)(s64)rds32(start + i + 2) == target) return start + i - 1;
    }
    return 0;
}

/* Locate the thin wrapper right before helper that calls helper directly. */
static u64 find_wrapper_before(u64 helper, u64 min_addr) {
    u64 wstart = (helper > min_addr + 0x60) ? (helper - 0x60) : min_addr;
    for (u64 a = wstart; a + 5 <= helper; a++) {
        if (*(const u8 *)a != 0xe8) continue;
        if (a + 5 + (u64)(s64)rds32(a + 1) == helper) {
            u64 fn = walk_prologue(a, wstart, 0x20);
            if (fn) return fn;
        }
    }
    return 0;
}

static void kr_capture_dump(struct bt_koff *out, u64 addr, u64 lo, u64 hi, u32 want, u32 sub) {
    if (!out || out->dump_len || !addr || lo >= hi) return;
    if (addr < lo) addr = lo;
    if (addr >= hi) return;
    u64 avail = hi - addr;
    u32 n = want > (u32)sizeof(out->dump_bytes) ? (u32)sizeof(out->dump_bytes) : want;
    if ((u64)n > avail) n = (u32)avail;
    const u8 *p = (const u8 *)addr;
    for (u32 i = 0; i < n; i++) out->dump_bytes[i] = p[i];
    out->dump_addr = addr;
    out->dump_len = n;
    out->dump_sub = sub;
}

static int scan_has_err(u64 start, u64 end) {
    static const s16 e1[] = {0xba, 0x01, 0x34, 0x2f, 0x80};
    static const s16 e3[] = {0xba, 0x03, 0x34, 0x2f, 0x80};
    return scan_first(start, end - start, e1, sizeof(e1) / sizeof(e1[0])) ||
           scan_first(start, end - start, e3, sizeof(e3) / sizeof(e3[0]));
}

u64 kr_find_bt_err_site(u64 rx_start, u64 rx_len) {
    static const s16 e1[] = {0xba, 0x01, 0x34, 0x2f, 0x80};
    static const s16 e3[] = {0xba, 0x03, 0x34, 0x2f, 0x80};
    u64 hit = scan_first(rx_start, rx_len, e1, sizeof(e1) / sizeof(e1[0]));
    if (hit) return hit;
    return scan_first(rx_start, rx_len, e3, sizeof(e3) / sizeof(e3[0]));
}

static u64 kr_resolve_copyout_ex(u64 rx_start, u64 rx_len, u32 *hits_out) {
    /* John Tornblom's PS4 copyout pattern (kexec_find_copyout). */
    static const s16 pat[] = {
        0x55, 0x48, 0x89, 0xe5, 0x65, 0x48, 0x8b, 0x04, 0x25, 0x20, 0x00, 0x00, 0x00,
        0x4c, 0x8b, 0x05, -1, -1, -1, -1, 0x4c, 0x89, 0x80, 0xd0, 0x00, 0x00, 0x00,
        0x48, 0x85, 0xd2, 0x74, -1, 0x65, 0x48, 0x8b, 0x0c, 0x25, 0x00, 0x00, 0x00,
        0x00, 0x48, 0x8b, 0x41, 0x08, 0x48, 0x8b, 0x88, -1, -1, -1, -1,
        0x48, 0xf7, 0xc1, 0x00, 0x00, 0x00, 0x40
    };
    return scan_unique_ex(rx_start, rx_len, pat, sizeof(pat) / sizeof(pat[0]), hits_out);
}

u64 kr_resolve_copyout(u64 rx_start, u64 rx_len) {
    return kr_resolve_copyout_ex(rx_start, rx_len, 0);
}

static int scan_accept_pat(u64 rx_start, u64 end, const s16 *pat, u64 *match, u32 *cnt) {
    u64 pos = rx_start;
    while (pos < end) {
        u64 hit = scan_first(pos, end - pos, pat, 8);
        if (!hit) break;
        u64 w_end = (hit + 96 < end) ? (hit + 96) : end;
        u8 rex7 = *(const u8 *)(hit + 6);
        if (rex7 != 0x48 && rex7 != 0x49) { pos = hit + 1; continue; }
        if (hit + 16 < w_end && scan_has_err(hit + 16, w_end)) {
            if (*cnt < 0xffffffffU) (*cnt)++;
            if (*match && *match != hit) return -1;
            *match = hit;
        }
        pos = hit + 1;
    }
    return 0;
}

static u64 kr_resolve_accept_site_ex(u64 rx_start, u64 rx_len, u32 *hits_out) {
    /* Accept either unpatched (cmp dword [rax+0x20],0x40; jne +??; mov ..., [r12..])
     * or already-patched (test byte [rax+0x20],0x48; je +??; mov ..., [r12..]) form,
     * anchored by the Sony BT error codes (0x802f3401/0x802f3403) right after it.
     * Byte[6] allows 0x48 (REX.W) or 0x49 (REX.WB), gated in scan_accept_pat. */
    static const s16 orig[] = {0x83, 0x78, 0x20, 0x40, 0x75, -1, -1, 0x8b};
    static const s16 patched[] = {0xf6, 0x40, 0x20, 0x48, 0x74, -1, -1, 0x8b};
    u64 end = rx_start + rx_len;
    u64 match = 0;
    u32 cnt = 0;
    if (scan_accept_pat(rx_start, end, orig, &match, &cnt)) {
        if (hits_out) *hits_out = cnt;
        return 0;
    }
    if (scan_accept_pat(rx_start, end, patched, &match, &cnt)) {
        if (hits_out) *hits_out = cnt;
        return 0;
    }
    if (hits_out) *hits_out = cnt;
    return match;
}

u64 kr_resolve_accept_site(u64 rx_start, u64 rx_len) {
    return kr_resolve_accept_site_ex(rx_start, rx_len, 0);
}

u64 kr_resolve_rate_site(u64 rx_start, u64 rx_len, u64 accept_site) {
    /* Locate SceBt's SBC rate/frame selector: `mov eax, 48000` (b8 80 bb 00 00)
     * followed within 0x120 bytes by stores to stream+0x43cc and stream+0x43d0,
     * and return the `jle` (0x7e) / patched `jmp` (0xeb) that skips the 32 kHz downgrade. */
    static const s16 mov_48k[] = {0xb8, 0x80, 0xbb, 0x00, 0x00};
    static const s16 off_43cc[] = {0xcc, 0x43, 0x00, 0x00};
    static const s16 off_43d0[] = {0xd0, 0x43, 0x00, 0x00};

    u64 rx_end = rx_start + rx_len;
    u64 bt_start = (accept_site > rx_start + 0x60000UL) ? (accept_site - 0x60000UL) : rx_start;
    u64 bt_end = (accept_site + 0x60000UL < rx_end) ? (accept_site + 0x60000UL) : rx_end;

    u64 loop_head = 0;
    u64 pos = bt_start;
    while (pos < bt_end) {
        u64 hit = scan_first(pos, bt_end - pos, mov_48k, sizeof(mov_48k) / sizeof(mov_48k[0]));
        if (!hit) break;
        u64 w_end = (hit + 0x120 < bt_end) ? (hit + 0x120) : bt_end;
        if (hit + 0x20 < w_end &&
            scan_first(hit + 0x20, w_end - (hit + 0x20), off_43cc, 4) &&
            scan_first(hit + 0x20, w_end - (hit + 0x20), off_43d0, 4)) {
            if (loop_head) return 0;
            loop_head = hit;
        }
        pos = hit + 1;
    }
    if (!loop_head) return 0;

    u64 scan_lo = loop_head + 0x20;
    u64 scan_hi = (loop_head + 0x70 < bt_end) ? (loop_head + 0x70) : bt_end;
    u64 back_jmp = 0;
    for (u64 p = scan_lo; p + 2 <= scan_hi; p++) {
        if (*(const u8 *)p != 0xeb) continue;
        s8 disp = *(const s8 *)(p + 1);
        if (disp < 0 && (u64)((s64)p + 2 + (s64)disp) == loop_head) {
            if (back_jmp) return 0;
            back_jmp = p;
        }
    }
    if (!back_jmp) return 0;

    u64 site = 0;
    for (u64 j = scan_lo; j + 2 <= back_jmp; j++) {
        u8 op = *(const u8 *)j;
        if (op != 0x7e && op != 0xeb) continue;
        u64 target = j + 2 + (u64)*(const u8 *)(j + 1);
        if (target >= back_jmp + 2 && target <= back_jmp + 24) {
            if (site) return 0;
            site = j;
        }
    }
    if (!site || site + 8 > rx_end) return 0;
    return site;
}

static u64 resolve_lock_wrapper(u64 bt_start, u64 bt_len, const struct kr_range *ro, u32 n_ro,
                                const char *name, struct bt_koff *out, u32 stage) {
    u64 bt_end = bt_start + bt_len;
    u32 hits = 0;
    u64 s = find_str_unique_ex(ro, n_ro, name, &hits);
    if (!s) { out->fail_sub = 1; out->fail_aux = hits; return 0; }
    u64 ref = find_lea_ref(bt_start, bt_len, s);
    if (!ref) { out->fail_sub = 2; out->fail_aux = 0; return 0; }
    u64 helper = walk_prologue(ref, bt_start, 0x80);
    if (!helper) {
        out->fail_sub = 3; out->fail_aux = 0;
        kr_capture_dump(out, (ref > bt_start + 0x80) ? (ref - 0x80) : bt_start, bt_start, bt_end, 192, stage * 10 + 3);
        return 0;
    }
    u64 wrap = find_wrapper_before(helper, bt_start);
    if (!wrap) {
        out->fail_sub = 4; out->fail_aux = 0;
        kr_capture_dump(out, (helper > bt_start + 0x80) ? (helper - 0x80) : bt_start, bt_start, bt_end, 192, stage * 10 + 4);
        return 0;
    }
    return wrap;
}

static int resolve_cmd_and_fmt(u64 bt_start, u64 bt_len, struct bt_koff *out) {
    static const s16 err_0b02[] = {0x41, 0xbd, 0x02, 0x0b, 0x2f, 0x80};
    static const s16 err_0b02_imm[] = {-1, 0x02, 0x0b, 0x2f, 0x80};
    static const s16 call_a[] = {0xbe, 0x0f, 0x04, 0x00, 0x00, 0x41, 0xb8, 0x18, 0x3c, 0x00, 0x00};
    static const s16 call_b[] = {0x41, 0xb8, 0x18, 0x3c, 0x00, 0x00, 0xbe, 0x0f, 0x04, 0x00, 0x00};
    u64 bt_end = bt_start + bt_len;

    u32 hits = 0;
    u64 e = scan_unique_ex(bt_start, bt_len, err_0b02, sizeof(err_0b02) / sizeof(err_0b02[0]), &hits);
    if (!e && !hits) {
        /* Fallback when 0x802f0b02 is loaded into another GPR (`mov r32, imm32`). */
        u64 pos = bt_start;
        u64 match = 0;
        while (pos < bt_end) {
            u64 hit = scan_first(pos, bt_end - pos, err_0b02_imm, sizeof(err_0b02_imm) / sizeof(err_0b02_imm[0]));
            if (!hit) break;
            if ((*(const u8 *)hit & 0xf8) == 0xb8) {
                hits++;
                if (!match) match = hit;
                else { match = 0; break; }
            }
            pos = hit + 1;
        }
        e = match;
    }
    if (!e) { out->fail_sub = 1; out->fail_aux = hits; return -1; }
    u64 cmd_fn = walk_prologue(e, bt_start, 0x160);
    if (!cmd_fn) {
        out->fail_sub = 2; out->fail_aux = 0;
        kr_capture_dump(out, (e > bt_start + 0xc0) ? (e - 0xc0) : bt_start, bt_start, bt_end, 256, 62);
        return -1;
    }

    u64 c3c18 = scan_unique_ex(bt_start, bt_len, call_a, sizeof(call_a) / sizeof(call_a[0]), &hits);
    if (!c3c18) c3c18 = scan_unique_ex(bt_start, bt_len, call_b, sizeof(call_b) / sizeof(call_b[0]), &hits);
    if (!c3c18) {
        out->fail_sub = 3; out->fail_aux = hits;
        kr_capture_dump(out, cmd_fn, bt_start, bt_end, 256, 63);
        return -1;
    }

    /* Locate `lea rdx, [rip + disp32]` -> "22\0" near the 0x40f / 0x3c18 call setup. */
    u64 fmt = 0;
    u64 w0 = (c3c18 > bt_start + 0x24) ? (c3c18 - 0x24) : bt_start;
    u64 w1 = (c3c18 + 0x24 < bt_start + bt_len) ? (c3c18 + 0x24) : (bt_start + bt_len);
    for (u64 a = w0; a + 7 <= w1; a++) {
        if (*(const u8 *)a == 0x48 && *(const u8 *)(a + 1) == 0x8d && *(const u8 *)(a + 2) == 0x15) {
            u64 cand = (a + 7) + (u64)(s64)rds32(a + 3);
            if ((cand >> 48) == 0xffff &&
                *(const u8 *)cand == '2' && *(const u8 *)(cand + 1) == '2' && *(const u8 *)(cand + 2) == 0) {
                fmt = cand;
                break;
            }
        }
    }
    if (!fmt) {
        out->fail_sub = 4; out->fail_aux = 0;
        kr_capture_dump(out, (c3c18 > bt_start + 0x40) ? (c3c18 - 0x40) : bt_start, bt_start, bt_end, 192, 64);
        return -1;
    }

    /* Confirm control flow from c3c18 reaches cmd_fn (direct or via one short jmp). */
    u64 p = c3c18 + 11;
    u64 pend = p + 0x40;
    int jumped = 0;
    int confirmed = 0;
    while (p + 5 <= pend && p + 5 <= bt_start + bt_len) {
        u8 op = *(const u8 *)p;
        if (!jumped && op == 0xeb) {
            p = p + 2 + (s64)*(const s8 *)(p + 1);
            pend = p + 0x20;
            jumped = 1;
            continue;
        }
        if ((op == 0xe8 || op == 0xe9) && (p + 5 + (u64)(s64)rds32(p + 1) == cmd_fn)) {
            confirmed = 1;
            break;
        }
        p++;
    }
    if (!confirmed) {
        out->fail_sub = 5; out->fail_aux = 0;
        kr_capture_dump(out, (c3c18 > bt_start + 0x40) ? (c3c18 - 0x40) : bt_start, bt_start, bt_end, 192, 65);
        return -1;
    }

    /* Optionally refine policy/state offsets from the surrounding fn_3c18 function. */
    u64 fn3_start = walk_prologue(c3c18, bt_start, 0x180);
    if (fn3_start) {
        int got = 0;
        static const s16 pol_pat[] = {0x81, 0xb8, -1, -1, 0x00, 0x00, 0x18, 0x3c, 0x00, 0x00};
        u64 pol_hit = scan_first(fn3_start, c3c18 - fn3_start, pol_pat, sizeof(pol_pat) / sizeof(pol_pat[0]));
        if (pol_hit) { out->conn_policy_off = rd32(pol_hit + 2); got |= 1; }
        static const s16 st_pat[] = {0x83, 0xb8, -1, -1, 0x00, 0x00, 0x03};
        u64 st_hit = scan_first(fn3_start, c3c18 - fn3_start, st_pat, sizeof(st_pat) / sizeof(st_pat[0]));
        if (st_hit) { out->conn_state_off = rd32(st_hit + 2); got |= 2; }
        /* Scan [fn3_start, fn3_start + 0x20] for `mov rcx, [rdi + dev_off]` (48 8b 8f/87 disp32). */
        for (u64 k = fn3_start; k + 7 <= fn3_start + 0x20; k++) {
            if (*(const u8 *)k == 0x48 && *(const u8 *)(k + 1) == 0x8b &&
                (*(const u8 *)(k + 2) == 0x8f || *(const u8 *)(k + 2) == 0x87)) {
                u32 doff = rd32(k + 3);
                if (doff >= 0x100 && doff <= 0x1500) { out->conn_dev_off = doff; got |= 4; break; }
            }
        }
        /* Scan [w0, w1] for `movzx ecx, word ptr [rax + handle_off]` (0f b7 48 off8). */
        for (u64 k = w0; k + 4 <= w1; k++) {
            if (*(const u8 *)k == 0x0f && *(const u8 *)(k + 1) == 0xb7 && *(const u8 *)(k + 2) == 0x48) {
                out->conn_handle_off = *(const u8 *)(k + 3);
                got |= 8;
                break;
            }
        }
        if (got == 15) out->resolved_mask |= KR_RES_CONN_LAYOUT;
        else kr_capture_dump(out, fn3_start, bt_start, bt_end, 224, 91);
    }

    out->cmd_fn = cmd_fn;
    out->fmt_str = fmt;
    return 0;
}

static void resolve_role_fmt(u64 bt_start, u64 bt_len, struct bt_koff *out) {
    static const s16 op_80b[] = {0xbe, 0x0b, 0x08, 0x00, 0x00};
    static const s16 op_409[] = {0xbe, 0x09, 0x04, 0x00, 0x00};
    u64 end = bt_start + bt_len;
    for (int p = 0; p < 2; p++) {
        const s16 *pat = (p == 0) ? op_80b : op_409;
        u64 pos = bt_start;
        while (pos < end) {
            u64 hit = scan_first(pos, end - pos, pat, 5);
            if (!hit) break;
            u64 w0 = (hit > bt_start + 0x20) ? (hit - 0x20) : bt_start;
            for (u64 a = w0; a + 7 <= hit; a++) {
                if (*(const u8 *)a == 0x48 && *(const u8 *)(a + 1) == 0x8d && *(const u8 *)(a + 2) == 0x15) {
                    u64 cand = (a + 7) + (u64)(s64)rds32(a + 3);
                    if ((cand >> 48) == 0xffff &&
                        *(const u8 *)cand == '6' && *(const u8 *)(cand + 1) == '1' && *(const u8 *)(cand + 2) == 0) {
                        out->fmt_role_str = cand;
                        out->resolved_mask |= KR_RES_ROLE_FMT;
                        break;
                    }
                }
            }
            if (p == 0 && out->fmt_role_str) {
                u64 w1 = (hit + 0x20 < end) ? (hit + 0x20) : end;
                for (u64 a = hit; a + 4 <= w1; a++) {
                    u8 rex = *(const u8 *)a;
                    if ((rex == 0x48 || rex == 0x49) && *(const u8 *)(a + 1) == 0x8b) {
                        u8 modrm = *(const u8 *)(a + 2);
                        if ((modrm & 0xc7) == 0x46 || (modrm & 0xc7) == 0x47) {
                            u32 off8 = *(const u8 *)(a + 3);
                            if (off8 >= 0x20 && off8 <= 0x80) {
                                out->conn_bdaddr_off = off8;
                                out->resolved_mask |= KR_RES_BDADDR_OFF;
                                break;
                            }
                        }
                    }
                }
                return;
            }
            if (out->fmt_role_str) return;
            pos = hit + 1;
        }
    }
}

static void resolve_audio_off(u64 bt_start, u64 bt_len, struct bt_koff *out) {
    static const s16 cmp5_pat[] = {0x83, 0xf8, 0x05, 0x0f, 0x8c};
    u64 end = bt_start + bt_len;
    u64 pos = bt_start;
    while (pos < end) {
        u64 hit = scan_first(pos, end - pos, cmp5_pat, 5);
        if (!hit) break;
        /* Confirm `cdq; idiv` (99 f7) shortly before `cmp eax, 5; jl`. */
        u64 w_idiv = (hit > bt_start + 0x24) ? (hit - 0x24) : bt_start;
        u64 idiv_at = 0;
        for (u64 a = w_idiv; a + 2 <= hit; a++) {
            if (*(const u8 *)a == 0x99 && *(const u8 *)(a + 1) == 0xf7) idiv_at = a;
        }
        /* Confirm `inc dword [r+disp32]; (rex) inc qword [r+disp32]` within drop block. */
        u64 drop_end = (hit + 0xa0 < end) ? (hit + 0xa0) : end;
        u32 dropped = 0;
        for (u64 a = hit + 9; a + 13 <= drop_end; a++) {
            u8 b0 = *(const u8 *)a;
            u8 mod = *(const u8 *)(a + 1);
            if (b0 == 0xff && mod >= 0x80 && mod <= 0x87 && mod != 0x84) {
                u32 d = rd32(a + 2);
                u8 n0 = *(const u8 *)(a + 6);
                u8 n1 = *(const u8 *)(a + 7);
                if (d >= 0x1000 && d < 0x8000 && (n0 == 0x48 || n0 == 0x49) && n1 == 0xff) {
                    dropped = d;
                    break;
                }
            }
        }
        if (idiv_at && dropped) {
            out->stream_dropped_off = dropped;
            out->resolved_mask |= KR_RES_AUDIO_OFF;
            if (hit >= w_idiv + 6 && *(const u8 *)(hit - 6) == 0x03) {
                u32 inf = rd32(hit - 4);
                if (inf >= 0x1000 && inf < 0x8000) out->stream_inflight_off = inf;
            }
            u64 w_q = (idiv_at > bt_start + 0x20) ? (idiv_at - 0x20) : bt_start;
            u32 loads[2] = {0, 0};
            int nloads = 0;
            for (u64 a = w_q; a + 6 <= idiv_at && nloads < 2; a++) {
                if (*(const u8 *)a == 0x8b && (*(const u8 *)(a + 1) & 0xc0) == 0x80) {
                    u32 d = rd32(a + 2);
                    if (d >= 0x1000 && d < 0x8000) loads[nloads++] = d;
                }
            }
            if (nloads == 2) {
                out->stream_queued_off = loads[0];
                out->stream_frames_off = loads[1];
            }
            u64 w_bp = (idiv_at > bt_start + 0xf0) ? (idiv_at - 0xf0) : bt_start;
            for (u64 a = w_bp; a + 2 <= idiv_at; a++) {
                if (*(const u8 *)a == 0x0f && *(const u8 *)(a + 1) == 0x4e) {
                    u64 scan0 = (a > w_bp + 0x20) ? (a - 0x20) : w_bp;
                    for (u64 b = scan0; b + 6 <= a; b++) {
                        if (*(const u8 *)b == 0x8b && (*(const u8 *)(b + 1) & 0xc0) == 0x80) {
                            u32 d = rd32(b + 2);
                            if (d >= 0x1000 && d < 0x8000) {
                                out->stream_bitpool_off = d;
                                out->resolved_mask |= KR_RES_BITPOOL_OFF;
                            } else if (d >= 0x600 && d < 0x1500) {
                                out->conn_max_bp_off = d;
                                out->conn_min_bp_off = d - 4;
                            }
                        }
                    }
                    break;
                }
            }
            /* Resolve stream_rate_idx_off, sbc_ctx_off + stream_enc_bp_off, conn_neg_rate_off, conn_neg_ch_off. */
            u32 sbc_ctx_off = 0;
            for (u64 a = w_bp; a + 10 <= idiv_at; a++) {
                /* 50 6a 02 e8 <disp32> (push rax; push 2; call sbc_init) */
                if (*(const u8 *)a == 0x50 && *(const u8 *)(a + 1) == 0x6a &&
                    *(const u8 *)(a + 2) == 0x02 && *(const u8 *)(a + 3) == 0xe8) {
                    u64 sbc_init = a + 8 + (u64)(s64)rds32(a + 4);
                    /* Look right after call for mov reg,[base+rate_idx]; mov [base+sbc_ctx_off],reg */
                    for (u64 b = a + 8; b + 9 <= idiv_at && b < a + 0x28; b++) {
                        if (*(const u8 *)b == 0x8b && (*(const u8 *)(b + 1) & 0xc0) == 0x80) {
                            u32 ridx = rd32(b + 2);
                            if (ridx >= 0x1000 && ridx < 0x8000 && *(const u8 *)(b + 6) == 0x89 &&
                                (*(const u8 *)(b + 7) & 0xc0) == 0x40) {
                                out->stream_rate_idx_off = ridx;
                                sbc_ctx_off = *(const u8 *)(b + 8);
                                break;
                            }
                        }
                    }
                    if (sbc_ctx_off && sbc_init >= bt_start && sbc_init + 0x40 <= end) {
                        /* Inside sbc_init: 44 89 57 <off8> (mov [rdi+off8], r10d) */
                        for (u64 s = sbc_init; s + 4 <= sbc_init + 0x40; s++) {
                            if (*(const u8 *)s == 0x44 && *(const u8 *)(s + 1) == 0x89 &&
                                *(const u8 *)(s + 2) == 0x57) {
                                u32 bp8 = *(const u8 *)(s + 3);
                                if (bp8 >= 0x10 && bp8 <= 0x40) {
                                    out->stream_enc_bp_off = sbc_ctx_off + bp8;
                                    out->resolved_mask |= KR_RES_ENC_BP;
                                    break;
                                }
                            }
                        }
                    }
                    break;
                }
            }
            for (u64 a = w_bp; a + 6 <= idiv_at; a++) {
                /* cmp reg, [rsi/r + disp32] (3b 86/96 disp32) before cmp5 */
                if (*(const u8 *)a == 0x3b && (*(const u8 *)(a + 1) & 0xc0) == 0x80) {
                    u32 d = rd32(a + 2);
                    if (d >= 0xb00 && d < 0x1500) {
                        if (!out->conn_neg_rate_off) out->conn_neg_rate_off = d;
                        else if (d != out->conn_neg_rate_off) { out->conn_neg_ch_off = d; break; }
                    }
                }
            }
            /* Resolve stream_ring_used_off, stream_ring_cap_off, stream_ring_drops_off after cmp5. */
            for (u64 a = hit + 9; a + 8 <= drop_end; a++) {
                if ((*(const u8 *)a == 0x41 || *(const u8 *)a == 0x40) &&
                    *(const u8 *)(a + 1) == 0x83 && (*(const u8 *)(a + 2) & 0xc0) == 0x80 &&
                    *(const u8 *)(a + 7) == 0x05) {
                    u32 ru = rd32(a + 3);
                    if (ru >= 0x1000 && ru < 0x8000) { out->stream_ring_used_off = ru; break; }
                }
            }
            u64 rd_end = (hit + 0x2a0 < end) ? (hit + 0x2a0) : end;
            for (u64 a = hit + 0x180; a + 20 <= rd_end; a++) {
                if (*(const u8 *)a == 0x8b && (*(const u8 *)(a + 1) & 0xc0) == 0x80 &&
                    *(const u8 *)(a + 6) == 0x2b && (*(const u8 *)(a + 7) & 0xc0) == 0x80) {
                    u32 rc_off = rd32(a + 2);
                    u32 ru_off = rd32(a + 8);
                    if (ru_off == out->stream_ring_used_off && rc_off == ru_off + 4) {
                        out->stream_ring_cap_off = rc_off;
                        for (u64 b = a + 12; b + 6 <= rd_end && b < a + 0x24; b++) {
                            if (*(const u8 *)b == 0xff && (*(const u8 *)(b + 1) & 0xc0) == 0x80) {
                                u32 rd_off = rd32(b + 2);
                                if (rd_off >= 0x1000 && rd_off < 0x8000) {
                                    out->stream_ring_drops_off = rd_off;
                                    break;
                                }
                            }
                        }
                        break;
                    }
                }
            }
            /* Resolve stream_pool_off / end / stride from stream pool allocator (4 * 0x4480). */
            static const s16 stride_pat[] = {0xbe, 0x80, 0x44, 0x00, 0x00};
            u64 sp_hit = scan_first(bt_start, bt_len, stride_pat, sizeof(stride_pat) / sizeof(stride_pat[0]));
            if (sp_hit && sp_hit >= bt_start + 0x140) {
                u32 p_off = 0, p_end = 0;
                for (u64 k = sp_hit - 0x140; k + 7 <= sp_hit; k++) {
                    if ((*(const u8 *)k == 0x48 || *(const u8 *)k == 0x49) && *(const u8 *)(k + 1) == 0x8d &&
                        (*(const u8 *)(k + 2) & 0xc0) == 0x80) {
                        u32 d = rd32(k + 3);
                        if (d >= 0x10000 && d < 0x80000) {
                            if (!p_off) p_off = d;
                            else if (d > p_off && (d - p_off) == 4U * 0x4480U) {
                                p_end = d;
                                break;
                            }
                        }
                    }
                }
                if (p_off && p_end) {
                    out->stream_pool_off = p_off;
                    out->stream_pool_end = p_end;
                    out->stream_pool_stride = 0x4480;
                    out->resolved_mask |= KR_RES_STREAM_POOL;
                }
            }
            return;
        }
        pos = hit + 1;
    }
    /* Fallback: if audio drop block wasn't matched, dump around first `cmp eax, 5` or `idiv` in bt_start..end. */
    u64 f_cmp = scan_first(bt_start, bt_len, cmp5_pat, 5);
    if (f_cmp) {
        kr_capture_dump(out, (f_cmp > bt_start + 0x40) ? (f_cmp - 0x40) : bt_start, bt_start, end, 224, 93);
    }
}

static int resolve_cache_and_bounds(u64 bt_start, u64 bt_len, struct bt_koff *out) {
    static const s16 pat_3200[] = {0x41, 0xbd, 0x00, 0x32, 0x00, 0x00};
    static const s16 pat_0107[] = {0x41, 0xbc, 0x07, 0x01, 0x2f, 0x80};

    u64 bt_end = bt_start + bt_len;
    u64 hit = scan_first(bt_start, bt_len, pat_3200, sizeof(pat_3200) / sizeof(pat_3200[0]));
    if (!hit) { out->fail_sub = 1; return -1; }
    u64 cache_fn = walk_prologue(hit, bt_start, 0xa0);
    if (!cache_fn) {
        out->fail_sub = 2;
        kr_capture_dump(out, (hit > bt_start + 0xa0) ? (hit - 0xa0) : bt_start, bt_start, bt_end, 224, 72);
        return -1;
    }
    out->cache_fn = cache_fn;

    /* Extract/verify cache array bounds & stride from name_lookup (0x802f0107) if matching. */
    u64 nl = scan_unique(bt_start, bt_len, pat_0107, sizeof(pat_0107) / sizeof(pat_0107[0]));
    if (nl && nl >= bt_start + 0x18 && nl + 0x30 <= bt_start + bt_len) {
        u64 fn = walk_prologue(nl, bt_start, 0x30);
        if (fn) {
            u32 c_off = 0, c_end = 0, c_stride = 0;
            for (u64 k = fn; k + 7 <= nl; k++) {
                if (*(const u8 *)k == 0x48 && *(const u8 *)(k + 1) == 0x8d && *(const u8 *)(k + 2) == 0x9f)
                    c_off = rd32(k + 3);
                else if (*(const u8 *)k == 0x48 && *(const u8 *)(k + 1) == 0x81 && *(const u8 *)(k + 2) == 0xc7)
                    c_end = rd32(k + 3);
            }
            for (u64 k = nl; k + 7 <= nl + 0x30; k++) {
                if (*(const u8 *)k == 0x48 && *(const u8 *)(k + 1) == 0x81 && *(const u8 *)(k + 2) == 0xc3) {
                    c_stride = rd32(k + 3);
                    break;
                }
            }
            if (c_off && c_end > c_off && c_stride >= 0x100 && c_stride <= 0x2000 &&
                ((c_end - c_off) % c_stride) == 0) {
                out->cache_off = c_off;
                out->cache_end = c_end;
                out->cache_stride = c_stride;
                out->resolved_mask |= KR_RES_CACHE_BOUNDS;
            } else {
                kr_capture_dump(out, fn, bt_start, bt_end, 192, 92);
            }
        }
    }
    return 0;
}

static u64 resolve_ctx_ptr(u64 bt_start, u64 bt_len, const struct kr_range *ro, u32 n_ro, struct bt_koff *out) {
    static const s16 store_pat[] = {
        0xba, 0x01, 0x01, 0x00, 0x00,
        0xe8, -1, -1, -1, -1,
        0x48, 0x85, 0xc0,
        0x48, 0x89, 0x05, -1, -1, -1, -1
    };
    u64 bt_end = bt_start + bt_len;
    u32 hits = 0;
    u64 s_drv = find_str_unique_ex(ro, n_ro, "SceBtDriver", &hits);
    if (!s_drv) { out->fail_sub = 1; out->fail_aux = hits; return 0; }
    u64 ref_drv = find_lea_ref(bt_start, bt_len, s_drv);
    if (!ref_drv) { out->fail_sub = 2; out->fail_aux = 0; return 0; }
    u64 w = (ref_drv > bt_start + 0xa0) ? (ref_drv - 0xa0) : bt_start;
    u64 hit = scan_first(w, ref_drv - w, store_pat, sizeof(store_pat) / sizeof(store_pat[0]));
    if (!hit) {
        out->fail_sub = 3; out->fail_aux = 0;
        kr_capture_dump(out, w, bt_start, bt_end, 224, 83);
        return 0;
    }
    u64 ctx_ptr = (hit + 20) + (u64)(s64)rds32(hit + 16);
    if ((ctx_ptr >> 48) != 0xffff) {
        out->fail_sub = 4; out->fail_aux = 0;
        kr_capture_dump(out, (hit > bt_start + 0x20) ? (hit - 0x20) : bt_start, bt_start, bt_end, 128, 84);
        return 0;
    }
    return ctx_ptr;
}

int kr_resolve_bt(u64 base, struct bt_koff *out) {
    for (u64 i = 0; i < sizeof(*out); i++) ((volatile u8 *)out)[i] = 0;

    out->base = base;
    u64 rx_start = 0, rx_len = 0;
    if (kr_rx_bounds(base, &rx_start, &rx_len)) {
        out->fail_stage = 1;
        out->fail_aux = rd16(base + 0x38);
        return -1;
    }
    out->rx_start = rx_start;
    out->rx_len = rx_len;

    struct kr_range ro[4];
    u32 n_ro = kr_ro_ranges(base, ro, 4);
    out->ro_count = n_ro;
    if (!n_ro) { ro[0].start = rx_start; ro[0].len = rx_len; n_ro = 1; }

    u32 hits = 0;
    out->copyout_fn = kr_resolve_copyout_ex(rx_start, rx_len, &hits);
    if (!out->copyout_fn) { out->fail_stage = 2; out->fail_aux = hits; return -1; }

    u64 site = kr_resolve_accept_site_ex(rx_start, rx_len, &hits);
    if (!site) {
        out->fail_stage = 3; out->fail_aux = hits;
        u64 err_site = kr_find_bt_err_site(rx_start, rx_len);
        if (err_site) {
            u64 da = (err_site > rx_start + 0x80) ? (err_site - 0x80) : rx_start;
            kr_capture_dump(out, da, rx_start, rx_start + rx_len, 192, 30);
        }
        return -1;
    }
    out->accept_site = site;

    u64 rx_end = rx_start + rx_len;
    u64 bt_start = (site > rx_start + 0x60000UL) ? (site - 0x60000UL) : rx_start;
    u64 bt_end = (site + 0x60000UL < rx_end) ? (site + 0x60000UL) : rx_end;
    u64 bt_len = bt_end - bt_start;

    /* Default known struct layout, refined/verified dynamically below where matched. */
    out->cache_off = 0x18da8;
    out->cache_end = 0x20ea8;
    out->cache_stride = 0x408;
    out->conn_off = 0x42a8;
    out->conn_end = 0xd960;
    out->conn_stride = 0x1588;
    out->conn_dev_off = 0x638;
    out->conn_state_off = 0x1560;
    out->conn_policy_off = 0x1564;
    out->conn_handle_off = 0x48;
    out->conn_bdaddr_off = 0x30;
    out->conn_stream_off = 0x8;
    out->conn_min_bp_off = 0xb88;
    out->conn_max_bp_off = 0xb8c;
    out->stream_queued_off = 0x3930;
    out->stream_inflight_off = 0x3934;
    out->stream_dropped_off = 0x3944;
    out->stream_frames_off = 0x43cc;
    out->stream_bitpool_off = 0x43d0;
    out->stream_enc_bp_off = 0x5c;
    out->stream_ring_used_off = 0x3080;
    out->stream_ring_cap_off = 0x3084;
    out->stream_ring_drops_off = 0x393c;
    out->stream_rate_idx_off = 0x43c8;
    out->conn_neg_rate_off = 0xba0;
    out->conn_neg_ch_off = 0xb94;
    out->stream_pool_off = 0x23080;
    out->stream_pool_end = 0x34280;
    out->stream_pool_stride = 0x4480;

    out->lock_fn = resolve_lock_wrapper(bt_start, bt_len, ro, n_ro, "bt_sdio_lock", out, 4);
    if (!out->lock_fn) { out->fail_stage = 4; return -1; }

    out->unlock_fn = resolve_lock_wrapper(bt_start, bt_len, ro, n_ro, "bt_sdio_unlock", out, 5);
    if (!out->unlock_fn) { out->fail_stage = 5; return -1; }

    if (resolve_cmd_and_fmt(bt_start, bt_len, out)) { out->fail_stage = 6; return -1; }
    if (resolve_cache_and_bounds(bt_start, bt_len, out)) { out->fail_stage = 7; return -1; }
    out->ctx_ptr = resolve_ctx_ptr(bt_start, bt_len, ro, n_ro, out);
    if (!out->ctx_ptr) { out->fail_stage = 8; return -1; }
    resolve_role_fmt(bt_start, bt_len, out);
    resolve_audio_off(bt_start, bt_len, out);

    out->fail_sub = 0;
    out->fail_aux = 0;
    out->valid = 1;
    return 0;
}
