#include "syncn/sip_proto.h"
#include "syncn/alaw.h"
#include "syncn/util.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------ MD5 (RFC 1321) */

static uint32_t rol(uint32_t v, unsigned n) { return (v << n) | (v >> (32 - n)); }

static void md5_block(uint32_t s[4], const uint8_t *p)
{
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
    static const uint8_t R[16] = { 7,12,17,22, 5,9,14,20, 4,11,16,23, 6,10,15,21 };
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i*4] | (uint32_t)p[i*4+1] << 8 |
               (uint32_t)p[i*4+2] << 16 | (uint32_t)p[i*4+3] << 24;

    uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if      (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5*i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3*i + 5) & 15; }
        else             { f = c ^ (b | ~d);       g = (7*i) & 15; }
        const uint32_t t = d;
        d = c;
        c = b;
        b += rol(a + f + K[i] + w[g], R[(i / 16) * 4 + (i & 3)]);
        a = t;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d;
}

void syncn_md5_hex(const void *data, size_t len, char out[33])
{
    uint32_t s[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    const uint8_t *p = data;
    size_t left = len;
    for (; left >= 64; left -= 64, p += 64)
        md5_block(s, p);

    uint8_t tail[128] = { 0 };
    if (left)
        memcpy(tail, p, left);
    tail[left] = 0x80;
    const size_t total = left < 56 ? 64 : 128;
    const uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++)
        tail[total - 8 + (size_t)i] = (uint8_t)(bits >> (8 * i));
    md5_block(s, tail);
    if (total == 128)
        md5_block(s, tail + 64);

    for (int i = 0; i < 16; i++)
        snprintf(out + i * 2, 3, "%02x", (unsigned)((s[i / 4] >> (8 * (i & 3))) & 0xff));
}

/* A quoted or bare value of name= in a comma separated challenge. */
static bool challenge_value(const char *s, const char *name, char *out, size_t cap)
{
    const size_t n = strlen(name);
    bool quoted = false;
    for (const char *p = s; *p; p++) {
        if (*p == '"') { quoted = !quoted; continue; }
        if (quoted || strncasecmp(p, name, n) != 0 || p[n] != '=')
            continue;
        if (p != s && p[-1] != ' ' && p[-1] != ',' && p[-1] != '\t')
            continue;
        p += n + 1;
        const bool q = (*p == '"');
        if (q) p++;
        size_t o = 0;
        while (*p && (q ? *p != '"' : (*p != ',' && !isspace((unsigned char)*p)))) {
            if (o + 1 >= cap) return false;
            out[o++] = *p++;
        }
        out[o] = '\0';
        return true;
    }
    return false;
}

bool syncn_sip_digest(const char *challenge, const char *user, const char *password,
                      const char *method, const char *uri, const char *cnonce,
                      char *out, size_t cap)
{
    char realm[128], nonce[256], opaque[256], qop[64], alg[32];
    if (strncasecmp(challenge, "Digest ", 7) != 0 ||
        !challenge_value(challenge + 7, "realm", realm, sizeof realm) ||
        !challenge_value(challenge + 7, "nonce", nonce, sizeof nonce))
        return false;
    if (challenge_value(challenge + 7, "algorithm", alg, sizeof alg) && strcasecmp(alg, "MD5") != 0)
        return false;
    const bool has_opaque = challenge_value(challenge + 7, "opaque", opaque, sizeof opaque);
    const bool has_qop = challenge_value(challenge + 7, "qop", qop, sizeof qop);

    char tmp[1024], ha1[33], ha2[33], resp[33];
    int n = snprintf(tmp, sizeof tmp, "%s:%s:%s", user, realm, password);
    if (n < 0 || (size_t)n >= sizeof tmp) return false;
    syncn_md5_hex(tmp, (size_t)n, ha1);
    n = snprintf(tmp, sizeof tmp, "%s:%s", method, uri);
    if (n < 0 || (size_t)n >= sizeof tmp) return false;
    syncn_md5_hex(tmp, (size_t)n, ha2);
    n = has_qop ? snprintf(tmp, sizeof tmp, "%s:%s:00000001:%s:auth:%s", ha1, nonce, cnonce, ha2)
                : snprintf(tmp, sizeof tmp, "%s:%s:%s", ha1, nonce, ha2);
    if (n < 0 || (size_t)n >= sizeof tmp) return false;
    syncn_md5_hex(tmp, (size_t)n, resp);

    n = snprintf(out, cap,
                 "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                 "response=\"%s\", algorithm=MD5%s%s%s%s%s%s",
                 user, realm, nonce, uri, resp,
                 has_opaque ? ", opaque=\"" : "", has_opaque ? opaque : "", has_opaque ? "\"" : "",
                 has_qop ? ", qop=auth, nc=00000001, cnonce=\"" : "", has_qop ? cnonce : "",
                 has_qop ? "\"" : "");
    return n > 0 && (size_t)n < cap;
}

/* --------------------------------------------------------------- messages --- */

static const char *compact_of(const char *name)
{
    static const char *const map[][2] = {
        { "Via", "v" }, { "From", "f" }, { "To", "t" }, { "Call-ID", "i" },
        { "Contact", "m" }, { "Content-Type", "c" }, { "Content-Length", "l" } };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcasecmp(map[i][0], name))
            return map[i][1];
    return NULL;
}

bool syncn_sip_header(const char *msg, const char *name, int index, char *out, size_t cap)
{
    const char *compact = compact_of(name);
    const char *line = strstr(msg, "\r\n");
    while (line) {
        line += 2;
        const char *end = strstr(line, "\r\n");
        if (!end || end == line)
            return false;               /* the blank line: headers are over */
        const char *colon = memchr(line, ':', (size_t)(end - line));
        if (colon) {
            size_t n = (size_t)(colon - line);
            while (n && (line[n-1] == ' ' || line[n-1] == '\t')) n--;
            const bool hit =
                (n == strlen(name) && !strncasecmp(line, name, n)) ||
                (compact && n == 1 && tolower((unsigned char)line[0]) == compact[0]);
            if (hit && index-- == 0) {
                const char *v = colon + 1;
                while (v < end && (*v == ' ' || *v == '\t')) v++;
                while (end > v && (end[-1] == ' ' || end[-1] == '\t')) end--;
                const size_t len = (size_t)(end - v);
                if (len >= cap)
                    return false;
                memcpy(out, v, len);
                out[len] = '\0';
                return true;
            }
        }
        line = end;
    }
    return false;
}

int syncn_sip_status(const char *msg)
{
    return strncmp(msg, "SIP/2.0 ", 8) == 0 ? atoi(msg + 8) : 0;
}

void syncn_sip_method(const char *msg, char *out, size_t cap)
{
    size_t n = 0;
    if (!syncn_sip_status(msg))
        while (msg[n] && isupper((unsigned char)msg[n]) && n + 1 < cap) {
            out[n] = msg[n];
            n++;
        }
    if (msg[n] != ' ')
        n = 0;
    out[n] = '\0';
}

void syncn_sip_param(const char *value, const char *name, char *out, size_t cap)
{
    out[0] = '\0';
    const char *p = strrchr(value, '>');
    p = p ? p : value;
    const size_t n = strlen(name);
    while ((p = strchr(p, ';'))) {
        p++;
        while (*p == ' ') p++;
        if (strncasecmp(p, name, n) == 0 && p[n] == '=') {
            p += n + 1;
            const size_t len = strcspn(p, "; ,\t");
            if (len < cap) {
                memcpy(out, p, len);
                out[len] = '\0';
            }
            return;
        }
    }
}

void syncn_sip_uri(const char *value, char *out, size_t cap)
{
    const char *a = strchr(value, '<');
    const char *s = a ? a + 1 : value;
    const size_t len = strcspn(s, a ? ">" : "; ,\t");
    out[0] = '\0';
    if (len < cap) {
        memcpy(out, s, len);
        out[len] = '\0';
    }
}

const char *syncn_sip_body(const char *msg)
{
    const char *b = strstr(msg, "\r\n\r\n");
    return b ? b + 4 : "";
}

/* -------------------------------------------------------------------- SDP --- */

bool syncn_sdp_parse(const char *sdp, syncn_sdp *o)
{
    memset(o, 0, sizeof *o);
    o->dtmf_pt = o->audio_pt = o->video_pt = -1;

    char line[512], session_addr[64] = "", media_addr[64] = "";
    int cur = -1;                 /* index of the current m= line        */
    int cur_kind = 0;             /* 1 sound, 2 video, 0 something else  */
    int port = 0;
    bool offered_a = false, offered_u = false;
    int h264[8], n_h264 = 0;
    struct { int pt; char v[384]; } fmtp[8];
    int n_fmtp = 0;

    for (const char *p = sdp; *p; ) {
        const size_t len = strcspn(p, "\r\n");
        const size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
        memcpy(line, p, take);
        line[take] = '\0';
        p += len;
        while (*p == '\r' || *p == '\n') p++;

        char addr[64];
        if (sscanf(line, "c=IN IP4 %63[0-9.]", addr) == 1) {
            if (cur < 0) snprintf(session_addr, sizeof session_addr, "%s", addr);
            else if (cur_kind) snprintf(media_addr, sizeof media_addr, "%s", addr);
        } else if (!strncmp(line, "m=", 2)) {
            char type[16] = "", proto[16] = "";
            int used = 0;
            port = 0;
            cur_kind = 0;
            if (sscanf(line, "m=%15s %d %15s %n", type, &port, proto, &used) < 3 || !used)
                continue;
            if (o->n_media == (int)(sizeof o->media / sizeof o->media[0]))
                return false;     /* an answer must repeat every line */
            cur = o->n_media++;
            snprintf(o->media[cur].type, sizeof o->media[cur].type, "%s", type);
            snprintf(o->media[cur].proto, sizeof o->media[cur].proto, "%s", proto);
            o->media[cur].pt = atoi(line + used);
            const bool plain = !strcmp(proto, "RTP/AVP") || !strcmp(proto, "RTP/AVPF");
            if (plain && !strcmp(type, "audio") && !o->audio_port && port > 0) {
                cur_kind = 1;
                o->audio_port = port;
                /* Static payload types need no rtpmap line. */
                for (char *t = strtok(line + used, " "); t; t = strtok(NULL, " ")) {
                    if (atoi(t) == 8) offered_a = true;
                    if (atoi(t) == 0) offered_u = true;
                }
            } else if (plain && !strcmp(type, "video") && !o->video_port && port > 0) {
                cur_kind = 2;
                o->video_port = port;
            }
        } else if (cur_kind && !strncmp(line, "a=rtpmap:", 9)) {
            int pt = -1;
            char name[32] = "";
            if (sscanf(line, "a=rtpmap:%d %31s", &pt, name) != 2)
                continue;
            if (cur_kind == 1 && !strncasecmp(name, "telephone-event/8000", 20))
                o->dtmf_pt = pt;
            if (cur_kind == 2 && !strncasecmp(name, "H264/", 5) && n_h264 < 8)
                h264[n_h264++] = pt;
        } else if (cur_kind == 2 && !strncmp(line, "a=fmtp:", 7) && n_fmtp < 8) {
            int pt = -1, used = 0;
            if (sscanf(line, "a=fmtp:%d %n", &pt, &used) >= 1 && used) {
                fmtp[n_fmtp].pt = pt;
                snprintf(fmtp[n_fmtp].v, sizeof fmtp[n_fmtp].v, "%.*s",
                         (int)sizeof fmtp[n_fmtp].v - 1, line + used);
                n_fmtp++;
            }
        }
    }

    snprintf(o->addr, sizeof o->addr, "%s", media_addr[0] ? media_addr : session_addr);
    if (!o->addr[0])
        return false;
    o->audio_pt = offered_a ? 8 : offered_u ? 0 : -1;
    if (o->audio_pt < 0)
        o->audio_port = 0;

    /* packetization-mode 1 first: the only mode cameras really send. */
    int best = -1, best_fmtp = -1;
    for (int i = 0; i < n_h264; i++) {
        int f = -1;
        for (int j = 0; j < n_fmtp; j++)
            if (fmtp[j].pt == h264[i]) f = j;
        const bool mode1 = f >= 0 && strstr(fmtp[f].v, "packetization-mode=1");
        if (best < 0 || (mode1 && !(best_fmtp >= 0 && strstr(fmtp[best_fmtp].v, "packetization-mode=1")))) {
            best = h264[i];
            best_fmtp = f;
        }
    }
    o->video_pt = best;
    if (best < 0)
        o->video_port = 0;
    else if (best_fmtp >= 0)
        snprintf(o->video_fmtp, sizeof o->video_fmtp, "%s", fmtp[best_fmtp].v);
    return o->audio_port > 0;
}

static void put(char *out, size_t cap, size_t *n, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void put(char *out, size_t cap, size_t *n, const char *fmt, ...)
{
    if (*n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int r = vsnprintf(out + *n, cap - *n, fmt, ap);
    va_end(ap);
    *n = (r < 0 || (size_t)r >= cap - *n) ? cap : *n + (size_t)r;
}

/* Our own profile, for the answer: sprop is the sender's, never echoed. */
static void put_fmtp(const char *fmtp, int pt, char *out, size_t cap, size_t *n)
{
    char v[384], keep[384] = "";
    snprintf(v, sizeof v, "%s", fmtp);
    for (char *t = strtok(v, ";"); t; t = strtok(NULL, ";")) {
        while (*t == ' ') t++;
        if (!*t || !strncasecmp(t, "sprop-parameter-sets", 20)) continue;
        const size_t k = strlen(keep);
        snprintf(keep + k, sizeof keep - k, "%s%s", k ? ";" : "", t);
    }
    if (keep[0]) put(out, cap, n, "a=fmtp:%d %s\r\n", pt, keep);
}

size_t syncn_sdp_build(const syncn_sdp *offer, const char *ip, int audio_port,
                       int video_port, unsigned version, char *out, size_t cap)
{
    size_t n = 0;
    put(out, cap, &n, "v=0\r\no=syncn 1 %u IN IP4 %s\r\ns=SyncN panel\r\nc=IN IP4 %s\r\nt=0 0\r\n",
        version, ip, ip);

    if (!offer) {
        put(out, cap, &n,
            "m=audio %d RTP/AVP 8 0 101\r\na=rtpmap:8 PCMA/8000\r\na=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\na=ptime:20\r\na=sendrecv\r\n",
            audio_port);
        put(out, cap, &n,
            "m=video %d RTP/AVP 97\r\na=rtpmap:97 H264/90000\r\n"
            "a=fmtp:97 profile-level-id=42e01f;packetization-mode=1\r\na=recvonly\r\n", video_port);
        return n < cap ? n : 0;
    }

    bool audio_done = false, video_done = false;
    for (int i = 0; i < offer->n_media; i++) {
        const char *type = offer->media[i].type, *proto = offer->media[i].proto;
        const bool plain = !strcmp(proto, "RTP/AVP") || !strcmp(proto, "RTP/AVPF");
        if (plain && !strcmp(type, "audio") && !audio_done && offer->audio_port) {
            audio_done = true;
            put(out, cap, &n, "m=audio %d %s %d", audio_port, proto, offer->audio_pt);
            if (offer->dtmf_pt >= 0) put(out, cap, &n, " %d", offer->dtmf_pt);
            put(out, cap, &n, "\r\na=rtpmap:%d %s/8000\r\n", offer->audio_pt,
                offer->audio_pt == 8 ? "PCMA" : "PCMU");
            if (offer->dtmf_pt >= 0)
                put(out, cap, &n, "a=rtpmap:%d telephone-event/8000\r\na=fmtp:%d 0-16\r\n",
                    offer->dtmf_pt, offer->dtmf_pt);
            put(out, cap, &n, "a=ptime:20\r\na=sendrecv\r\n");
        } else if (plain && !strcmp(type, "video") && !video_done && offer->video_port) {
            video_done = true;
            put(out, cap, &n, "m=video %d %s %d\r\na=rtpmap:%d H264/90000\r\n",
                video_port, proto, offer->video_pt, offer->video_pt);
            put_fmtp(offer->video_fmtp, offer->video_pt, out, cap, &n);
            put(out, cap, &n, "a=recvonly\r\n");
        } else {
            put(out, cap, &n, "m=%s 0 %s %d\r\n", type, proto, offer->media[i].pt);
        }
    }
    return n < cap ? n : 0;
}

size_t syncn_sdp_sprop(const char *fmtp, uint8_t *out, size_t cap)
{
    const char *p = strcasestr(fmtp, "sprop-parameter-sets=");
    if (!p) return 0;
    p += 21;
    size_t n = 0;
    while (*p && *p != ';' && *p != ' ') {
        const size_t len = strcspn(p, ",; ");
        char b64[256];
        if (len && len < sizeof b64) {
            memcpy(b64, p, len);
            b64[len] = '\0';
            uint8_t nal[200];
            const int r = syncn_b64_decode(b64, nal, sizeof nal);
            if (r > 0 && n + 4 + (size_t)r <= cap) {
                memcpy(out + n, "\0\0\0\1", 4);
                memcpy(out + n + 4, nal, (size_t)r);
                n += 4 + (size_t)r;
            }
        }
        p += len;
        if (*p == ',') p++;
    }
    return n;
}

/* ------------------------------------------------------------------ sound --- */

static int16_t ulaw_decode(uint8_t u)
{
    u = (uint8_t)~u;
    const int t = (((u & 0x0f) << 3) + 0x84) << ((u & 0x70) >> 4);
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static uint8_t ulaw_encode(int16_t pcm)
{
    int v = pcm;
    const int sign = v < 0 ? 0x80 : 0;
    if (sign) v = -v;
    if (v > 32635) v = 32635;
    v += 0x84;
    int e = 7;
    for (int mask = 0x4000; e > 0 && !(v & mask); mask >>= 1) e--;
    return (uint8_t)~(sign | (e << 4) | ((v >> (e + 3)) & 0x0f));
}

uint8_t syncn_ulaw_to_alaw(uint8_t u) { return syncn_alaw_encode_sample(ulaw_decode(u)); }
uint8_t syncn_alaw_to_ulaw(uint8_t a) { return ulaw_encode(syncn_alaw_decode_sample(a)); }

/* ------------------------------------------------------------------ video --- */

#define MAX_NAL (2u * 1024u * 1024u)

void syncn_h264_rtp_free(syncn_h264_rtp *u)
{
    free(u->buf);
    memset(u, 0, sizeof *u);
}

static bool nal_add(syncn_h264_rtp *u, const void *p, size_t len)
{
    if (u->len + len > MAX_NAL) return false;
    if (u->len + len > u->cap) {
        size_t want = u->cap ? u->cap * 2 : 65536;
        while (want < u->len + len) want *= 2;
        uint8_t *nb = realloc(u->buf, want);
        if (!nb) return false;
        u->buf = nb;
        u->cap = want;
    }
    memcpy(u->buf + u->len, p, len);
    u->len += len;
    return true;
}

static void nal_whole(syncn_h264_rtp *u, const uint8_t *p, size_t len, syncn_nal_cb cb, void *user)
{
    u->len = 0;
    if (nal_add(u, "\0\0\0\1", 4) && nal_add(u, p, len)) {
        u->nals++;
        cb(u->buf, u->len, user);
    }
    u->len = 0;
}

void syncn_h264_rtp_feed(syncn_h264_rtp *u, uint16_t seq, const uint8_t *p, size_t len,
                         syncn_nal_cb cb, void *user)
{
    if (u->have_seq) {
        const int16_t step = (int16_t)(seq - u->seq);
        if (step <= 0 && step > -1000)
            return;                             /* repeated or late */
        if (step != 1) {
            u->gaps++;
            u->lost = true;
            u->in_fu = false;
        }
    }
    u->have_seq = true;
    u->seq = seq;
    if (len < 2)
        return;

    const int type = p[0] & 0x1f;
    if (type != 28)
        u->in_fu = false;

    if (type >= 1 && type <= 23) {
        nal_whole(u, p, len, cb, user);
    } else if (type == 24) {                    /* STAP-A: several small NALs */
        size_t i = 1;
        while (i + 2 <= len) {
            const size_t n = (size_t)p[i] << 8 | p[i + 1];
            i += 2;
            if (!n || i + n > len)
                break;
            nal_whole(u, p + i, n, cb, user);
            i += n;
        }
    } else if (type == 28 && len > 2) {         /* FU-A: one NAL in pieces */
        const bool start = p[1] & 0x80, end = p[1] & 0x40;
        if (start) {
            const uint8_t head = (uint8_t)((p[0] & 0xe0) | (p[1] & 0x1f));
            u->len = 0;
            u->in_fu = nal_add(u, "\0\0\0\1", 4) && nal_add(u, &head, 1);
        }
        if (!u->in_fu)
            return;                             /* its beginning was lost */
        if (!nal_add(u, p + 2, len - 2)) {
            u->in_fu = false;
            u->lost = true;
            return;
        }
        if (end) {
            u->in_fu = false;
            u->nals++;
            cb(u->buf, u->len, user);
            u->len = 0;
        }
    }
}

bool syncn_rtp_parse(const uint8_t *b, size_t len, int *pt, uint16_t *seq,
                     uint32_t *ssrc, const uint8_t **payload, size_t *payload_len)
{
    if (len < 12 || (b[0] >> 6) != 2)
        return false;
    size_t off = 12 + 4u * (b[0] & 0x0f);
    if (b[0] & 0x10) {
        if (off + 4 > len) return false;
        off += 4 + 4u * ((size_t)b[off + 2] << 8 | b[off + 3]);
    }
    size_t end = len;
    if (b[0] & 0x20) {
        if (b[len - 1] == 0 || b[len - 1] > len) return false;
        end -= b[len - 1];
    }
    if (off > end)
        return false;
    *pt = b[1] & 0x7f;
    *seq = (uint16_t)(b[2] << 8 | b[3]);
    *ssrc = (uint32_t)b[8] << 24 | (uint32_t)b[9] << 16 | (uint32_t)b[10] << 8 | b[11];
    *payload = b + off;
    *payload_len = end - off;
    return true;
}
