/* Embedded in-process FRPG2 loopback server (TCP Login + TCP Auth + UDP FSDP Game) on 127.0.0.1. */
#include "vonline_server.h"
#include "dcpgpu.h"
#include "vonline_crypto.h"
#include "vonline_ghosts.h"
#include "vonline_messages.h"
#include "vonline_world.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET vo_sock_t;
#define VO_INVALID_SOCK INVALID_SOCKET
#define vo_closesock closesocket
typedef HANDLE vo_thread_t;
typedef CRITICAL_SECTION vo_mutex_t;
static void vo_mutex_init(vo_mutex_t *m) { InitializeCriticalSection(m); }
static void vo_mutex_lock(vo_mutex_t *m) { EnterCriticalSection(m); }
static void vo_mutex_unlock(vo_mutex_t *m) { LeaveCriticalSection(m); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int vo_sock_t;
#define VO_INVALID_SOCK (-1)
#define vo_closesock close
typedef pthread_t vo_thread_t;
typedef pthread_mutex_t vo_mutex_t;
static void vo_mutex_init(vo_mutex_t *m) { pthread_mutex_init(m, NULL); }
static void vo_mutex_lock(vo_mutex_t *m) { pthread_mutex_lock(m); }
static void vo_mutex_unlock(vo_mutex_t *m) { pthread_mutex_unlock(m); }
#endif

/* ---- Endian helpers ---- */
static inline uint16_t rd_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void wr_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* ---- Minimal Protobuf wire builder & reader ---- */
typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
} PbBuf;

static void pb_put_varint(PbBuf *b, uint64_t v) {
    while (b->len < b->cap) {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) b->buf[b->len++] = byte | 0x80u;
        else { b->buf[b->len++] = byte; break; }
    }
}

static void pb_put_field_varint(PbBuf *b, uint32_t fnum, uint64_t v) {
    pb_put_varint(b, ((uint64_t)fnum << 3) | 0u);
    pb_put_varint(b, v);
}

static void pb_put_field_bytes(PbBuf *b, uint32_t fnum, const void *data, size_t n) {
    pb_put_varint(b, ((uint64_t)fnum << 3) | 2u);
    pb_put_varint(b, n);
    if (b->len + n <= b->cap) {
        if (n > 0) memcpy(b->buf + b->len, data, n);
        b->len += n;
    }
}

static void pb_put_field_str(PbBuf *b, uint32_t fnum, const char *s) {
    pb_put_field_bytes(b, fnum, s, strlen(s));
}

static void pb_put_group_start(PbBuf *b, uint32_t fnum) {
    pb_put_varint(b, ((uint64_t)fnum << 3) | 3u);
}

static void pb_put_group_end(PbBuf *b, uint32_t fnum) {
    pb_put_varint(b, ((uint64_t)fnum << 3) | 4u);
}

typedef struct {
    const uint8_t *p;
    size_t         len;
    size_t         off;
} PbRd;

static int pb_rd_varint(PbRd *r, uint64_t *out) {
    uint64_t v = 0;
    unsigned shift = 0;
    while (r->off < r->len) {
        uint8_t b = r->p[r->off++];
        if (shift < 64) v |= (uint64_t)(b & 0x7Fu) << shift;
        if (!(b & 0x80u)) { *out = v; return 1; }
        shift += 7;
    }
    return 0;
}

static int pb_rd_next(PbRd *r, uint32_t *fnum, uint32_t *wtype,
                      uint64_t *v_out, const uint8_t **b_out, size_t *blen_out) {
    uint64_t tag = 0;
    if (!pb_rd_varint(r, &tag)) return 0;
    *fnum = (uint32_t)(tag >> 3);
    *wtype = (uint32_t)(tag & 7u);
    if (*wtype == 0) {
        return pb_rd_varint(r, v_out);
    } else if (*wtype == 2) {
        uint64_t ln = 0;
        if (!pb_rd_varint(r, &ln) || r->off + ln > r->len) return 0;
        *b_out = r->p + r->off;
        *blen_out = (size_t)ln;
        r->off += (size_t)ln;
        return 1;
    } else if (*wtype == 5) {
        if (r->off + 4 > r->len) return 0;
        r->off += 4;
        return 1;
    } else if (*wtype == 1) {
        if (r->off + 8 > r->len) return 0;
        r->off += 8;
        return 1;
    } else if (*wtype == 3) {
        /* Skip protobuf group until matching END_GROUP (wire type 4). */
        unsigned depth = 1;
        while (depth > 0 && r->off < r->len) {
            uint64_t gtag = 0;
            if (!pb_rd_varint(r, &gtag)) return 0;
            uint32_t gwt = (uint32_t)(gtag & 7u);
            if (gwt == 3) ++depth;
            else if (gwt == 4) --depth;
            else if (gwt == 0) { uint64_t dummy = 0; if (!pb_rd_varint(r, &dummy)) return 0; }
            else if (gwt == 2) { uint64_t gln = 0; if (!pb_rd_varint(r, &gln) || r->off + gln > r->len) return 0; r->off += (size_t)gln; }
            else if (gwt == 5) { if (r->off + 4 > r->len) return 0; r->off += 4; }
            else if (gwt == 1) { if (r->off + 8 > r->len) return 0; r->off += 8; }
            else return 0;
        }
        return 1;
    } else if (*wtype == 4) {
        return 1;
    }
    return 0;
}

/* ---- Server state ---- */
static volatile int g_running = 0;
static vo_sock_t g_login_srv = VO_INVALID_SOCK;
static vo_sock_t g_auth_srv  = VO_INVALID_SOCK;
static vo_sock_t g_game_udp  = VO_INVALID_SOCK;
static uint16_t  g_login_port = 0;
static uint16_t  g_auth_port  = 0;
static uint16_t  g_game_port  = 0;

typedef struct {
    uint8_t token[8];
    uint8_t cwc_key[16];
    int     used;
} AuthEntry;

static vo_mutex_t g_auth_lock;
static AuthEntry  g_auth_entries[16];
static unsigned   g_auth_next = 0;

static void auth_store(const uint8_t token[8], const uint8_t key[16]) {
    vo_mutex_lock(&g_auth_lock);
    unsigned slot = g_auth_next % 16u;
    for (unsigned i = 0; i < 16u; ++i) {
        if (!g_auth_entries[i].used) { slot = i; break; }
    }
    memcpy(g_auth_entries[slot].token, token, 8);
    memcpy(g_auth_entries[slot].cwc_key, key, 16);
    g_auth_entries[slot].used = 1;
    g_auth_next = (slot + 1u) % 16u;
    vo_mutex_unlock(&g_auth_lock);
}

static int auth_lookup(const uint8_t token[8], uint8_t key_out[16]) {
    int ok = 0;
    vo_mutex_lock(&g_auth_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_auth_entries[i].used && memcmp(g_auth_entries[i].token, token, 8) == 0) {
            memcpy(key_out, g_auth_entries[i].cwc_key, 16);
            ok = 1;
            break;
        }
    }
    vo_mutex_unlock(&g_auth_lock);
    return ok;
}

/* ---- TCP Frpg2Stream helpers ---- */
typedef struct {
    vo_sock_t sock;
    uint16_t  send_counter;
    int       enc_mode; /* 0=none, 1=rsa, 2=cwc */
    int       dec_mode;
    uint8_t   cwc_key[16];
} TcpStream;

static int recv_exact(vo_sock_t s, uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        int r = (int)recv(s, (char *)buf + off, (int)(n - off), 0);
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int send_all(vo_sock_t s, const uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        int r = (int)send(s, (const char *)buf + off, (int)(n - off), 0);
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int tcp_recv_msg(TcpStream *st, uint32_t *msg_type, uint32_t *msg_index,
                        uint8_t *pt_out, size_t pt_cap) {
    uint8_t len_b[2];
    if (recv_exact(st->sock, len_b, 2) != 0) return -1;
    uint16_t frame_len = rd_be16(len_b);
    if (frame_len < 24 || frame_len > 4096) return -1;
    uint8_t pkt[4096];
    if (recv_exact(st->sock, pkt, frame_len) != 0) return -1;
    uint32_t plen = rd_be32(pkt + 4);
    if (plen < 12 || 12u + plen > frame_len) return -1;
    const uint8_t *body = pkt + 12;
    *msg_type  = rd_be32(body + 4);
    *msg_index = rd_le32(body + 8);
    const uint8_t *pay = body + 12;
    size_t pay_len = plen - 12;
    if (pay_len == 0) return 0;
    if (st->dec_mode == 1) {
        if (pay_len != 256) return -1;
        return vonline_rsa_oaep_decrypt(pay, pt_out, pt_cap);
    } else if (st->dec_mode == 2) {
        if (pay_len > pt_cap + 27) return -1;
        return vonline_cwc_decrypt(st->cwc_key, pay, pay_len, pt_out);
    } else {
        if (pay_len > pt_cap) return -1;
        memcpy(pt_out, pay, pay_len);
        return (int)pay_len;
    }
}

static int tcp_send_reply(TcpStream *st, uint32_t msg_index, const uint8_t *pt, size_t pt_len) {
    uint8_t enc[2048];
    size_t enc_len = 0;
    if (st->enc_mode == 1) {
        if (vonline_rsa_x931_encrypt(pt, pt_len, enc) != 0) return -1;
        enc_len = 256;
    } else if (st->enc_mode == 2) {
        int n = vonline_cwc_encrypt(st->cwc_key, pt, pt_len, enc);
        if (n < 0) return -1;
        enc_len = (size_t)n;
    } else {
        memcpy(enc, pt, pt_len);
        enc_len = pt_len;
    }
    uint8_t frame[2 + 12 + 12 + 16 + 2048];
    size_t msg_len = 12 + 16 + enc_len;
    size_t pkt_len = 12 + msg_len;
    wr_be16(frame, (uint16_t)pkt_len);
    ++st->send_counter;
    wr_be16(frame + 2, st->send_counter);
    frame[4] = 0; frame[5] = 0;
    wr_be32(frame + 6, (uint32_t)msg_len);
    wr_be16(frame + 10, 0);
    wr_be16(frame + 12, (uint16_t)msg_len);
    /* Frpg2MessageHeader (12) + Frpg2MessageResponseHeader (16) */
    wr_be32(frame + 14, 12);
    wr_be32(frame + 18, 0);
    wr_le32(frame + 22, msg_index);
    wr_be32(frame + 26, 0);
    wr_be32(frame + 30, 1);
    wr_be32(frame + 34, 0);
    wr_be32(frame + 38, 0);
    memcpy(frame + 42, enc, enc_len);
    return send_all(st->sock, frame, 2 + pkt_len);
}

static void handle_login_conn(vo_sock_t conn) {
    TcpStream st = {conn, 0, 1, 1, {0}};
    uint32_t mtype = 0, midx = 0;
    uint8_t pt[512];
    int n = tcp_recv_msg(&st, &mtype, &midx, pt, sizeof(pt));
    if (n >= 0) {
        uint8_t resp_b[128];
        PbBuf resp = {resp_b, 0, sizeof(resp_b)};
        pb_put_field_varint(&resp, 1, g_auth_port);
        pb_put_field_str(&resp, 2, "127.0.0.1");
        tcp_send_reply(&st, midx, resp.buf, resp.len);
    }
    vo_closesock(conn);
}

static void handle_auth_conn(vo_sock_t conn) {
    TcpStream st = {conn, 0, 1, 1, {0}};
    uint32_t mtype = 0, midx = 0;
    uint8_t pt[1024];

    /* 1. RequestHandshake (RSA-OAEP -> 16-byte CWC key in field 1) */
    int n = tcp_recv_msg(&st, &mtype, &midx, pt, sizeof(pt));
    if (n <= 0) { vo_closesock(conn); return; }
    PbRd rd = {pt, (size_t)n, 0};
    uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
    int got_key = 0;
    while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
        if (fn == 1 && wt == 2 && bl == 16) { memcpy(st.cwc_key, bv, 16); got_key = 1; }
    }
    if (!got_key) { vo_closesock(conn); return; }

    uint8_t hs_reply[27];
    vonline_rand_bytes(hs_reply, 11);
    memset(hs_reply + 11, 0, 16);
    st.enc_mode = 0;
    if (tcp_send_reply(&st, midx, hs_reply, sizeof(hs_reply)) != 0) { vo_closesock(conn); return; }
    st.enc_mode = 2;
    st.dec_mode = 2;

    /* 2. GetServiceStatus */
    n = tcp_recv_msg(&st, &mtype, &midx, pt, sizeof(pt));
    if (n < 0) { vo_closesock(conn); return; }
    uint64_t app_ver = 0;
    rd = (PbRd){pt, (size_t)n, 0};
    while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
        if (fn == 4 && wt == 0) app_ver = uv;
    }
    uint8_t sresp_b[64];
    PbBuf sresp = {sresp_b, 0, sizeof(sresp_b)};
    uint8_t zero1 = 0;
    pb_put_field_varint(&sresp, 1, 2);
    pb_put_field_bytes(&sresp, 2, &zero1, 1);
    pb_put_field_bytes(&sresp, 3, "", 0);
    pb_put_field_varint(&sresp, 4, app_ver);
    if (tcp_send_reply(&st, midx, sresp.buf, sresp.len) != 0) { vo_closesock(conn); return; }

    /* 3. KeyMaterial (8 bytes -> 16-byte game CWC key) */
    n = tcp_recv_msg(&st, &mtype, &midx, pt, sizeof(pt));
    if (n < 8) { vo_closesock(conn); return; }
    uint8_t game_key[16];
    memcpy(game_key, pt, 8);
    vonline_rand_bytes(game_key + 8, 8);
    if (tcp_send_reply(&st, midx, game_key, 16) != 0) { vo_closesock(conn); return; }

    /* 4. AuthTicket -> 184-byte Frpg2GameServerInfo */
    n = tcp_recv_msg(&st, &mtype, &midx, pt, sizeof(pt));
    if (n < 0) { vo_closesock(conn); return; }
    uint8_t auth_tok[8];
    vonline_rand_bytes(auth_tok, 8);
    auth_store(auth_tok, game_key);

    uint8_t info[184];
    memset(info, 0, sizeof(info));
    memcpy(info, auth_tok, 8);
    memcpy(info + 8, "127.0.0.1", 10);
    wr_be16(info + 136, g_game_port);
    static const uint32_t kGameCfg[11] = {
        0x00008000u, 0x00008000u, 0x0000A000u, 0x0000A000u,
        0x00000080u, 0x00008000u, 0x0000A000u, 0x000493E0u,
        0x000061A8u, 0x0000000Cu, 0u,
    };
    for (int i = 0; i < 11; ++i) wr_be32(info + 140 + i * 4, kGameCfg[i]);
    tcp_send_reply(&st, midx, info, sizeof(info));
    vo_closesock(conn);
}

/* ---- UDP Game Server (FSDP Reliable UDP + AES-CWC-128) ---- */
typedef struct {
    int                used;
    uint8_t            token[8];
    uint8_t            cwc_key[16];
    struct sockaddr_in addr;
    uint16_t           seq;
    uint16_t           remote_seq;
    uint16_t           frag_counter;
    uint8_t            frag_buf[16384];
    size_t             frag_len;
    size_t             frag_expected;
    uint8_t            frag_next_idx;
    int                frag_compressed;
    uint32_t           frag_decomp_len;
    uint32_t           char_id;
    char               steam_id[64];
} UdpSession;

static UdpSession g_udp_sessions[4];
static unsigned   g_udp_next = 0;

static void pack_ack(uint8_t out[3], uint16_t local_seq, uint16_t remote_seq) {
    out[0] = (uint8_t)(local_seq & 0xFFu);
    out[1] = (uint8_t)((((local_seq >> 8) & 0xFu) << 4) | ((remote_seq >> 8) & 0xFu));
    out[2] = (uint8_t)(remote_seq & 0xFFu);
}

static void unpack_ack(const uint8_t b[3], uint16_t *local_seq, uint16_t *remote_seq) {
    *local_seq  = (uint16_t)(b[0] | (((b[1] & 0xF0u) >> 4) << 8));
    *remote_seq = (uint16_t)(b[2] | ((b[1] & 0x0Fu) << 8));
}

static void udp_send_raw(UdpSession *s, uint8_t opcode, uint16_t lseq, uint16_t rseq,
                         const uint8_t *payload, size_t plen) {
    uint8_t pt[1400], ct[1450];
    if (7 + plen > sizeof(pt)) return;
    wr_le16(pt, 0x02F5u);
    pack_ack(pt + 2, lseq, rseq);
    pt[5] = opcode;
    pt[6] = 0xFFu;
    if (plen > 0) memcpy(pt + 7, payload, plen);
    int cn = vonline_cwc_encrypt(s->cwc_key, pt, 7 + plen, ct);
    if (cn > 0) {
        sendto(g_game_udp, (const char *)ct, cn, 0,
               (const struct sockaddr *)&s->addr, (int)sizeof(s->addr));
    }
}

static void udp_send_reliable(UdpSession *s, uint32_t msg_type, uint32_t msg_index,
                              const uint8_t *pb, size_t pb_len, uint16_t ack_remote, int is_reply) {
    uint8_t full[16384];
    size_t full_len = 0;
    if (is_reply) {
        if (28 + pb_len > sizeof(full)) return;
        wr_be32(full + 0, 12);
        wr_be32(full + 4, 0);
        wr_le32(full + 8, msg_index);
        wr_be32(full + 12, 0);
        wr_be32(full + 16, 1);
        wr_be32(full + 20, 0);
        wr_be32(full + 24, 0);
        if (pb_len > 0) memcpy(full + 28, pb, pb_len);
        full_len = 28 + pb_len;
    } else {
        if (12 + pb_len > sizeof(full)) return;
        wr_be32(full + 0, 12);
        wr_be32(full + 4, msg_type);
        wr_le32(full + 8, msg_index);
        if (pb_len > 0) memcpy(full + 12, pb, pb_len);
        full_len = 12 + pb_len;
    }

    /* Fragment into <= 900-byte uncompressed chunks (proven with DS2 multi-fragment reassembly). */
    const size_t max_frag = 900;
    size_t n_frags = (full_len + max_frag - 1) / max_frag;
    if (n_frags == 0) n_frags = 1;
    uint16_t pcnt = s->frag_counter++;
    for (size_t fi = 0; fi < n_frags; ++fi) {
        size_t off = fi * max_frag;
        size_t flen = (full_len - off > max_frag) ? max_frag : (full_len - off);
        uint8_t fbuf[12 + 900];
        wr_le16(fbuf + 0, pcnt);
        fbuf[2] = 0; fbuf[3] = 0; fbuf[4] = 0; fbuf[5] = 0;
        wr_be16(fbuf + 6, (uint16_t)full_len);
        fbuf[8] = 0;
        fbuf[9] = (uint8_t)fi;
        wr_be16(fbuf + 10, (uint16_t)flen);
        memcpy(fbuf + 12, full + off, flen);
        uint16_t ack = (fi == 0) ? ack_remote : 0;
        uint8_t op = (ack > 0) ? 0x34u : 0x04u;
        udp_send_raw(s, op, s->seq, ack, fbuf, 12 + flen);
        s->seq = (uint16_t)((s->seq + 1u) % 4096u);
    }
}

static void udp_handle_message(UdpSession *s, const uint8_t *data, size_t len, uint16_t ack_seq) {
    if (len < 12) return;
    uint32_t mtype = rd_be32(data + 4);
    uint32_t midx  = rd_le32(data + 8);
    const uint8_t *pb = data + 12;
    size_t pb_len = len - 12;

    static int trace_checked = 0, trace_on = 0;
    if (!trace_checked) {
        const char *t = getenv("DCP_VONLINE_TRACE");
        trace_on = (t && *t && strcmp(t, "0") != 0);
        trace_checked = 1;
    }
    if (trace_on) {
        printf("VOnline: UDP msg type=0x%04x idx=%u pb_len=%zu\n", mtype, midx, pb_len);
        fflush(stdout);
    }

    static uint8_t out_b[16384];
    PbBuf out = {out_b, 0, sizeof(out_b)};

    if (mtype == 0x0386u) { /* RequestWaitForUserLogin */
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        strcpy(s->steam_id, "ScholarPlayer");
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 2 && bl > 0 && bl < sizeof(s->steam_id)) {
                memcpy(s->steam_id, bv, bl);
                s->steam_id[bl] = '\0';
            }
        }
        pb_put_field_str(&out, 1, s->steam_id);
        pb_put_field_varint(&out, 2, 1);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);

        /* Push PlayerInfoUploadConfigPushMessage (0x038C) */
        uint8_t cfg_b[64], push_b[128];
        PbBuf cfg = {cfg_b, 0, sizeof(cfg_b)};
        for (uint64_t m = 0; m <= 4; ++m) pb_put_field_varint(&cfg, 1, m);
        pb_put_field_varint(&cfg, 2, 300);
        PbBuf push = {push_b, 0, sizeof(push_b)};
        pb_put_field_varint(&push, 1, 0x038Cu);
        pb_put_field_bytes(&push, 2, cfg.buf, cfg.len);
        pb_put_field_varint(&push, 3, 600);
        pb_put_field_varint(&push, 4, 300);
        udp_send_reliable(s, 0x0320u, 0, push.buf, push.len, 0, 0);
    } else if (mtype == 0x03ECu) { /* RequestGetAnnounceMessageList */
        pb_put_field_bytes(&out, 1, "", 0);
        pb_put_field_bytes(&out, 2, "", 0);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03B3u) { /* RequestGetLoginPlayerCharacter */
        pb_put_field_varint(&out, 1, 1);
        pb_put_field_varint(&out, 2, 1);
        pb_put_field_bytes(&out, 3, "", 0);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03B6u) { /* RequestUpdateLoginPlayerCharacter */
        uint64_t cid = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) cid = uv;
        }
        if (cid > 0) s->char_id = (uint32_t)cid;
        pb_put_field_varint(&out, 1, cid);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03ABu) { /* RequestCreateBloodMessage */
        uint32_t area = 0, cell = 0, cid = 0;
        const uint8_t *mdata = NULL; size_t mlen = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) cell = (uint32_t)uv;
            else if (fn == 3 && wt == 0) cid  = (uint32_t)uv;
            else if (fn == 4 && wt == 2) { mdata = bv; mlen = bl; }
        }
        if (cid > 0) s->char_id = cid;
        uint32_t new_id = vonline_messages_create(area, cell, cid, mdata, mlen);
        pb_put_field_varint(&out, 1, new_id);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03AFu) { /* RequestRemoveBloodMessage */
        uint32_t msg_id = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 3 && wt == 0) msg_id = (uint32_t)uv;
        }
        vonline_messages_remove(msg_id);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03ACu) { /* RequestEvaluateBloodMessage */
        uint32_t msg_id = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 3 && wt == 0) msg_id = (uint32_t)uv;
        }
        vonline_messages_evaluate(msg_id);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03B0u) { /* RequestGetBloodMessageEvaluation */
        uint32_t msg_id = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 3 && wt == 0) msg_id = (uint32_t)uv;
        }
        uint32_t rating = vonline_messages_get_rating(msg_id);
        pb_put_field_varint(&out, 1, msg_id);
        pb_put_field_varint(&out, 2, rating);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03AEu || mtype == 0x03FFu) { /* RequestGetBloodMessageList / Area */
        uint32_t area = 0, max_msgs = 32;
        uint32_t cells[64];
        size_t n_cells = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) max_msgs = (uint32_t)uv;
            else if (fn == 3 && wt == 2 && n_cells < 64) {
                PbRd srd = {bv, bl, 0};
                uint32_t sfn, swt; uint64_t suv; const uint8_t *sbv; size_t sbl;
                while (pb_rd_next(&srd, &sfn, &swt, &suv, &sbv, &sbl)) {
                    if (sfn == 1 && swt == 0) { cells[n_cells++] = (uint32_t)suv; break; }
                }
            }
        }
        if (max_msgs > 32) max_msgs = 32;
        VOnlineOutMsg msgs[32];
        size_t count = dcpgpu_vonline_messages()
            ? vonline_messages_query(area, cells, n_cells, s->char_id, msgs, max_msgs)
            : 0;
        pb_put_field_varint(&out, 1, area);
        for (size_t i = 0; i < count; ++i) {
            uint8_t eb[128];
            PbBuf ent = {eb, 0, sizeof(eb)};
            pb_put_field_varint(&ent, 1, msgs[i].player_id);
            pb_put_field_varint(&ent, 2, msgs[i].char_id);
            pb_put_field_varint(&ent, 3, msgs[i].msg_id);
            pb_put_field_varint(&ent, 4, msgs[i].good);
            pb_put_field_bytes(&ent, 5, msgs[i].blob, 28);
            pb_put_field_str(&ent, 6, msgs[i].author);
            pb_put_field_varint(&ent, 7, msgs[i].cell_id);
            pb_put_field_bytes(&out, 2, ent.buf, ent.len);
        }
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03B1u) { /* RequestCreateGhostData */
        uint32_t area = 0, cell = 0;
        const uint8_t *gdata = NULL; size_t glen = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) cell = (uint32_t)uv;
            else if (fn == 3 && wt == 2) { gdata = bv; glen = bl; }
        }
        vonline_ghosts_add(area, cell, gdata, glen);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03B2u) { /* RequestGetGhostDataList */
        uint32_t area = 0, max_ghosts = 4;
        uint32_t cells[64];
        size_t n_cells = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) max_ghosts = (uint32_t)uv;
            else if (fn == 3 && wt == 2 && n_cells < 64) {
                PbRd srd = {bv, bl, 0};
                uint32_t sfn, swt; uint64_t suv; const uint8_t *sbv; size_t sbl;
                while (pb_rd_next(&srd, &sfn, &swt, &suv, &sbv, &sbl)) {
                    if (sfn == 1 && swt == 0) { cells[n_cells++] = (uint32_t)suv; break; }
                }
            }
        }
        if (max_ghosts > 4) max_ghosts = 4;
        VOnlineGhostView ghosts[4];
        size_t count = dcpgpu_vonline_ghosts()
            ? vonline_ghosts_query(area, cells, n_cells, ghosts, max_ghosts)
            : 0;
        pb_put_field_varint(&out, 1, area);
        for (size_t i = 0; i < count; ++i) {
            static uint8_t gb[4096];
            PbBuf ent = {gb, 0, sizeof(gb)};
            pb_put_field_varint(&ent, 1, ghosts[i].cell_id);
            pb_put_field_varint(&ent, 2, ghosts[i].ghost_id);
            pb_put_field_bytes(&ent, 3, ghosts[i].data, ghosts[i].data_len);
            pb_put_field_bytes(&out, 2, ent.buf, ent.len);
        }
        if (count > 0) printf("VOnline: served %zu ghost(s) for area=%u\n", count, area);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x0391u) { /* RequestCreateBloodstain */
        uint32_t area = 0, cell = 0;
        const uint8_t *sdata = NULL, *gdata = NULL;
        size_t slen = 0, glen = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) cell = (uint32_t)uv;
            else if (fn == 3 && wt == 2) { sdata = bv; slen = bl; }
            else if (fn == 4 && wt == 2) { gdata = bv; glen = bl; }
        }
        vonline_stains_add(area, cell, sdata, slen, gdata, glen);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x0392u || mtype == 0x0400u) { /* RequestGetBloodstainList / Area */
        uint32_t area = 0, max_stains = 32;
        uint32_t cells[64];
        size_t n_cells = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) max_stains = (uint32_t)uv;
            else if (mtype == 0x0392u && fn == 3 && wt == 2 && n_cells < 64) {
                PbRd srd = {bv, bl, 0};
                uint32_t sfn, swt; uint64_t suv; const uint8_t *sbv; size_t sbl;
                while (pb_rd_next(&srd, &sfn, &swt, &suv, &sbv, &sbl)) {
                    if (sfn == 1 && swt == 0) { cells[n_cells++] = (uint32_t)suv; break; }
                }
            }
        }
        if (max_stains > 32) max_stains = 32;
        VOnlineStainView stains[32];
        size_t count = dcpgpu_vonline_bloodstains()
            ? vonline_stains_query(area, cells, n_cells, stains, max_stains)
            : 0;
        for (size_t i = 0; i < count; ++i) {
            uint8_t sb[512];
            PbBuf ent = {sb, 0, sizeof(sb)};
            pb_put_field_varint(&ent, 1, stains[i].area_id);
            pb_put_field_varint(&ent, 2, stains[i].cell_id);
            pb_put_field_varint(&ent, 3, stains[i].stain_id);
            pb_put_field_bytes(&ent, 4, stains[i].data, stains[i].data_len);
            pb_put_field_bytes(&out, 1, ent.buf, ent.len);
        }
        if (count > 0) printf("VOnline: served %zu bloodstain(s) for area=%u (op=0x%04x)\n", count, area, mtype);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x0393u) { /* RequestGetDeadingGhost */
        uint32_t area = 0, cell = 0, stain_id = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) area = (uint32_t)uv;
            else if (fn == 2 && wt == 0) cell = (uint32_t)uv;
            else if (fn == 3 && wt == 0) stain_id = (uint32_t)uv;
        }
        VOnlineStainView st;
        if (vonline_stains_find(stain_id, &st)) {
            pb_put_field_varint(&out, 1, st.area_id);
            pb_put_field_varint(&out, 2, st.cell_id);
            pb_put_field_varint(&out, 3, st.stain_id);
            pb_put_field_bytes(&out, 4, st.ghost_data, st.ghost_len);
            printf("VOnline: served bloodstain death ghost id=%u (%u B)\n", stain_id, st.ghost_len);
        } else {
            pb_put_field_varint(&out, 1, area);
            pb_put_field_varint(&out, 2, cell);
            pb_put_field_varint(&out, 3, stain_id);
            pb_put_field_bytes(&out, 4, "", 0);
        }
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03B8u) { /* RequestUpdatePlayerStatus */
        /* Field 1: Frpg2PlayerData.AllStatus -> Field 2: PlayerStatus */
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 2) {
                PbRd ard = {bv, bl, 0};
                uint32_t afn, awt; uint64_t auv; const uint8_t *abv; size_t abl;
                while (pb_rd_next(&ard, &afn, &awt, &auv, &abv, &abl)) {
                    if (afn == 2 && awt == 2) {
                        char cname[64];
                        cname[0] = '\0';
                        uint32_t sflags = 0, cov = 0, sin_lv = 0, lv = 0, sm = 0;
                        PbRd prd = {abv, abl, 0};
                        uint32_t pfn, pwt; uint64_t puv; const uint8_t *pbv; size_t pbl;
                        while (pb_rd_next(&prd, &pfn, &pwt, &puv, &pbv, &pbl)) {
                            if (pfn == 1 && pwt == 2 && pbl > 0) {
                                size_t cl = pbl < sizeof(cname) - 1 ? pbl : sizeof(cname) - 1;
                                memcpy(cname, pbv, cl);
                                cname[cl] = '\0';
                            } else if (pfn == 3 && pwt == 0) {
                                cov = (uint32_t)puv;
                                sflags |= VOW_STATUS_COVENANT;
                            } else if (pfn == 6 && pwt == 0) {
                                sin_lv = (uint32_t)puv;
                                sflags |= VOW_STATUS_SINNER;
                            } else if (pfn == 15 && pwt == 0) {
                                lv = (uint32_t)puv;
                                sflags |= VOW_STATUS_LEVEL;
                            } else if (pfn == 19 && pwt == 0) {
                                sm = (uint32_t)puv;
                                sflags |= VOW_STATUS_SOUL_TOTAL;
                            }
                        }
                        if (cname[0] || sflags) {
                            vonline_world_update_player_status(cname, sflags, cov, sin_lv, lv, sm);
                            if (trace_on) {
                                printf("VOnline: status flags=0x%x name='%s' cov=%u sin=%u lv=%u sm=%u\n",
                                       sflags, cname, vonline_world_covenant(), vonline_world_sinner_level(),
                                       vonline_world_player_level(), vonline_world_soul_total());
                                fflush(stdout);
                            }
                        }
                    }
                }
            }
        }
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03EFu) { /* RequestNotifyRingBell */
        if (trace_on) { printf("VOnline: Belfry bell rung\n"); fflush(stdout); }
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03F0u) { /* RequestGetTotalDeathCount */
        uint64_t total = vonline_world_total_deaths();
        pb_put_field_varint(&out, 1, total);
        printf("VOnline: served worldwide death count = %llu\n", (unsigned long long)total);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03F1u) { /* RequestNotifyDeath */
        vonline_world_record_deaths(1ULL);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03F2u) { /* RequestNotifyOfflineDeathCount */
        uint64_t delta = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) delta = uv;
        }
        vonline_world_record_deaths(delta);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03F3u) { /* RequestRegisterPowerStoneData */
        uint32_t cid = s->char_id, score = 0;
        const uint8_t *adata = NULL; size_t alen = 0;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) cid = (uint32_t)uv;
            else if (fn == 2 && wt == 0) score = (uint32_t)uv;
            else if (fn == 3 && wt == 2) { adata = bv; alen = bl; }
        }
        vonline_world_register_power_stone(cid, score, adata, alen);
        printf("VOnline: registered Victors' Stone score=%u (char=%u, %zu B)\n", score, cid, alen);
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    } else if (mtype == 0x03F4u) { /* RequestGetPowerStoneRanking */
        uint32_t base_seq = 1, count = 20;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) base_seq = (uint32_t)uv;
            else if (fn == 2 && wt == 0) count = (uint32_t)uv;
        }
        if (count > 20u) count = 20u;
        VOnlinePowerStoneEntry rows[20];
        size_t n = vonline_world_power_stone_ranking(base_seq, count, rows, 20u);
        for (size_t i = 0; i < n; ++i) {
            uint8_t eb[640];
            PbBuf ent = {eb, 0, sizeof(eb)};
            pb_put_field_varint(&ent, 1, rows[i].player_id);
            pb_put_field_varint(&ent, 2, rows[i].character_id);
            pb_put_field_varint(&ent, 3, rows[i].seq);
            pb_put_field_varint(&ent, 4, rows[i].rank);
            pb_put_field_varint(&ent, 5, rows[i].score);
            pb_put_field_bytes(&ent, 6, rows[i].append_data, rows[i].append_len);
            pb_put_field_bytes(&out, 1, ent.buf, ent.len);
        }
        printf("VOnline: served %zu Victors' Stone ranking row(s) (base_seq=%u)\n", n, base_seq);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03F5u) { /* RequestGetPowerStoneMyRanking */
        uint32_t cid = s->char_id;
        PbRd rd = {pb, pb_len, 0};
        uint32_t fn, wt; uint64_t uv; const uint8_t *bv; size_t bl;
        while (pb_rd_next(&rd, &fn, &wt, &uv, &bv, &bl)) {
            if (fn == 1 && wt == 0) cid = (uint32_t)uv;
        }
        VOnlinePowerStoneEntry me;
        if (vonline_world_power_stone_my_ranking(cid, &me)) {
            uint8_t eb[640];
            PbBuf ent = {eb, 0, sizeof(eb)};
            pb_put_field_varint(&ent, 1, me.player_id);
            pb_put_field_varint(&ent, 2, me.character_id);
            pb_put_field_varint(&ent, 3, me.seq);
            pb_put_field_varint(&ent, 4, me.rank);
            pb_put_field_varint(&ent, 5, me.score);
            pb_put_field_bytes(&ent, 6, me.append_data, me.append_len);
            pb_put_field_bytes(&out, 1, ent.buf, ent.len);
        }
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03F8u) { /* RequestGetPowerStoneRankingRecordCount */
        uint32_t cnt = vonline_world_power_stone_count();
        pb_put_field_varint(&out, 1, cnt);
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else if (mtype == 0x03FAu) { /* RequestGetRightMatchingArea */
        VOnlineAreaActivity areas_act[6];
        size_t n = vonline_world_matching_areas(dcpgpu_vonline_covenants(), areas_act, 6u);
        for (size_t i = 0; i < n; ++i) {
            /* WireFormatLite::WriteGroup(1): repeated group Area_info = 1 */
            pb_put_group_start(&out, 1);
            pb_put_field_varint(&out, 1, areas_act[i].area_id);
            pb_put_field_varint(&out, 2, areas_act[i].count);
            pb_put_group_end(&out, 1);
        }
        printf("VOnline: served %zu active bonfire warp area(s) (SM=%u)\n",
               n, vonline_world_soul_total());
        udp_send_reliable(s, 0, midx, out.buf, out.len, ack_seq, 1);
    } else {
        /* Empty response so client never stalls (covers 0x0397, 0x03A8, etc.) */
        udp_send_reliable(s, 0, midx, NULL, 0, ack_seq, 1);
    }
}

static void udp_on_datagram(UdpSession *s, const uint8_t *raw, size_t raw_len) {
    uint8_t pt[4096];
    uint8_t ptype = 0;
    int pt_len = vonline_cwc_udp_decrypt_client(s->cwc_key, raw, raw_len, pt, &ptype);
    if (pt_len < 7) return;

    size_t off = 0;
    if (ptype == 1) {
        for (size_t i = 0; i + 2 <= (size_t)pt_len; ++i) {
            if (pt[i] == 0xF5 && pt[i + 1] == 0x02) { off = i; break; }
        }
    }
    if (off + 7 > (size_t)pt_len || pt[off] != 0xF5 || pt[off + 1] != 0x02) return;

    uint16_t in_local = 0, in_remote = 0;
    unpack_ack(pt + off + 2, &in_local, &in_remote);
    uint8_t opcode = pt[off + 5];
    const uint8_t *body = pt + off + 7;
    size_t body_len = (size_t)pt_len - off - 7;

    if (opcode == 0x02u) { /* SYN */
        s->remote_seq = in_local;
        static const uint8_t syn_ack[8] = {0x12, 0x10, 0x20, 0x20, 0x00, 0x01, 0x00, 0x00};
        udp_send_raw(s, 0x32u, s->seq, in_local, syn_ack, sizeof(syn_ack));
        s->seq = (uint16_t)((s->seq + 1u) % 4096u);
        udp_send_raw(s, 0x31u, 0, in_local, NULL, 0);
    } else if (opcode == 0x05u) { /* HBT */
        udp_send_raw(s, 0x31u, 0, s->remote_seq, NULL, 0);
    } else if (opcode == 0x06u) { /* FIN */
        udp_send_raw(s, 0x36u, s->seq, in_local, NULL, 0);
    } else if (opcode == 0x04u || opcode == 0x34u) { /* DAT / DAT_ACK */
        if (body_len < 12) return;
        s->remote_seq = in_local;
        uint8_t  comp      = body[2];
        uint16_t total_len = rd_be16(body + 6);
        uint8_t  frag_idx  = body[9];
        uint16_t frag_len  = rd_be16(body + 10);
        size_t foff = 12;
        if (comp && frag_idx == 0) {
            if (body_len < 16) return;
            s->frag_decomp_len = rd_be32(body + 12);
            foff = 16;
        }
        if (foff + frag_len > body_len) return;
        if (frag_idx == 0) {
            if (frag_len > sizeof(s->frag_buf)) {
                s->frag_len = s->frag_expected = 0;
                s->frag_next_idx = 0;
                return;
            }
            memcpy(s->frag_buf, body + foff, frag_len);
            s->frag_len = frag_len;
            s->frag_expected = total_len;
            s->frag_next_idx = 1;
            s->frag_compressed = comp ? 1 : 0;
        } else {
            if (frag_idx != s->frag_next_idx || s->frag_len + frag_len > sizeof(s->frag_buf)) {
                s->frag_len = s->frag_expected = 0;
                s->frag_next_idx = 0;
                return;
            }
            memcpy(s->frag_buf + s->frag_len, body + foff, frag_len);
            s->frag_len += frag_len;
            ++s->frag_next_idx;
        }
        if (s->frag_len < s->frag_expected) {
            udp_send_raw(s, 0x31u, 0, in_local, NULL, 0);
            return;
        }
        size_t ready_len = s->frag_len;
        int is_comp = s->frag_compressed;
        s->frag_len = s->frag_expected = 0;
        s->frag_next_idx = 0;
        if (is_comp) {
            uint8_t decomp[16384];
            uLongf dlen = sizeof(decomp);
            if (uncompress(decomp, &dlen, s->frag_buf, (uLong)ready_len) != Z_OK) return;
            udp_handle_message(s, decomp, (size_t)dlen, in_local);
        } else {
            udp_handle_message(s, s->frag_buf, ready_len, in_local);
        }
    }
}

/* ---- Single background reactor thread (select() over Login TCP, Auth TCP, Game UDP) ---- */
/* The guest's login port is remapped in sceNetConnect. Use a distinct local
 * endpoint per instance so simultaneous saves never share a login server. */
static vo_sock_t bind_loopback(int type, uint16_t *out_port) {
    vo_sock_t s = socket(AF_INET, type, 0);
    if (s == VO_INVALID_SOCK) return VO_INVALID_SOCK;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        vo_closesock(s);
        return VO_INVALID_SOCK;
    }
    if (type == SOCK_STREAM && listen(s, 8) != 0) { vo_closesock(s); return VO_INVALID_SOCK; }
    socklen_t slen = sizeof(sa);
    if (getsockname(s, (struct sockaddr *)&sa, &slen) != 0) {
        vo_closesock(s);
        return VO_INVALID_SOCK;
    }
    *out_port = ntohs(sa.sin_port);
    return s;
}

#ifdef _WIN32
static DWORD WINAPI server_thread_main(LPVOID arg)
#else
static void *server_thread_main(void *arg)
#endif
{
    (void)arg;
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_login_srv, &rfds);
        FD_SET(g_auth_srv,  &rfds);
        FD_SET(g_game_udp,  &rfds);
        int nfds = 0;
#ifndef _WIN32
        if (g_login_srv > nfds) nfds = g_login_srv;
        if (g_auth_srv  > nfds) nfds = g_auth_srv;
        if (g_game_udp  > nfds) nfds = g_game_udp;
        ++nfds;
#endif
        struct timeval tv = {0, 200000};
        int r = select(nfds, &rfds, NULL, NULL, &tv);
        if (r <= 0) continue;

        if (FD_ISSET(g_login_srv, &rfds)) {
            vo_sock_t c = accept(g_login_srv, NULL, NULL);
            if (c != VO_INVALID_SOCK) handle_login_conn(c);
        }
        if (FD_ISSET(g_auth_srv, &rfds)) {
            vo_sock_t c = accept(g_auth_srv, NULL, NULL);
            if (c != VO_INVALID_SOCK) handle_auth_conn(c);
        }
        if (FD_ISSET(g_game_udp, &rfds)) {
            uint8_t buf[4096];
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            int n = (int)recvfrom(g_game_udp, (char *)buf, sizeof(buf), 0,
                                  (struct sockaddr *)&from, &flen);
            if (n >= 36) {
                UdpSession *sess = NULL;
                for (int i = 0; i < 4; ++i) {
                    if (g_udp_sessions[i].used && memcmp(g_udp_sessions[i].token, buf, 8) == 0) {
                        sess = &g_udp_sessions[i];
                        break;
                    }
                }
                if (!sess) {
                    uint8_t key[16];
                    if (auth_lookup(buf, key)) {
                        unsigned slot = g_udp_next % 4u;
                        for (unsigned i = 0; i < 4u; ++i) {
                            if (!g_udp_sessions[i].used) { slot = i; break; }
                        }
                        sess = &g_udp_sessions[slot];
                        memset(sess, 0, sizeof(*sess));
                        sess->used = 1;
                        memcpy(sess->token, buf, 8);
                        memcpy(sess->cwc_key, key, 16);
                        sess->seq = 1;
                        g_udp_next = (slot + 1u) % 4u;
                    }
                }
                if (sess) {
                    sess->addr = from;
                    udp_on_datagram(sess, buf, (size_t)n);
                }
            }
        }
    }
    return 0;
}

static vo_thread_t g_server_thread;
static int g_started = 0;

int vonline_server_start(const char *user_dir, uint16_t *out_login_port) {
    if (g_started) {
        if (out_login_port) *out_login_port = g_login_port;
        return 0;
    }
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    vo_mutex_init(&g_auth_lock);
    vonline_messages_init(user_dir);
    vonline_ghosts_init(user_dir);
    vonline_world_init(user_dir);

    g_login_srv = bind_loopback(SOCK_STREAM, &g_login_port);
    g_auth_srv  = bind_loopback(SOCK_STREAM, &g_auth_port);
    g_game_udp  = bind_loopback(SOCK_DGRAM, &g_game_port);
    if (g_login_srv == VO_INVALID_SOCK || g_auth_srv == VO_INVALID_SOCK || g_game_udp == VO_INVALID_SOCK) {
        fprintf(stderr, "VOnline: failed to bind local loopback server sockets\n");
        return -1;
    }

    g_running = 1;
#ifdef _WIN32
    g_server_thread = CreateThread(NULL, 0, server_thread_main, NULL, 0, NULL);
#else
    pthread_create(&g_server_thread, NULL, server_thread_main, NULL);
#endif
    g_started = 1;
    atexit(vonline_server_stop);
    if (out_login_port) *out_login_port = g_login_port;
    printf("VOnline: embedded FRPG2 server listening on 127.0.0.1 (login=%u auth=%u game=%u)\n",
           g_login_port, g_auth_port, g_game_port);
    return 0;
}

void vonline_server_stop(void) {
    if (!g_started) return;
    g_running = 0;
#ifdef _WIN32
    WaitForSingleObject(g_server_thread, 1000);
    CloseHandle(g_server_thread);
#else
    pthread_join(g_server_thread, NULL);
#endif
    if (g_login_srv != VO_INVALID_SOCK) vo_closesock(g_login_srv);
    if (g_auth_srv  != VO_INVALID_SOCK) vo_closesock(g_auth_srv);
    if (g_game_udp  != VO_INVALID_SOCK) vo_closesock(g_game_udp);
    g_login_srv = g_auth_srv = g_game_udp = VO_INVALID_SOCK;
    g_started = 0;
}
