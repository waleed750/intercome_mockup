#include "syncn/sip.h"
#include "syncn/alaw.h"
#include "syncn/command.h"
#include "syncn/frame.h"
#include "syncn/sip_proto.h"
#include "syncn/util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_SESSIONS       3       /* a call, one ending, one busy caller   */
#define REG_EXPIRES        120
#define REG_REFRESH_MS     45000   /* well inside the expiry: a restarted server knows us soon */
#define REG_RETRY_MS       3000
#define T1_MS              500
#define T2_MS              4000
#define TXN_LIMIT_MS       32000
#define ANSWER_LIMIT_MS    20000   /* a door that never answers our call    */
#define MEDIA_LOST_MS      30000   /* neither sound nor picture: it is gone */
#define PLI_EVERY_MS       1000
#define UNLOCK_SETTLE_MS   400     /* after the answer, before the digit    */
#define UNLOCK_LINGER_MS   600     /* after the digit, before hanging up    */
#define LINK_MAX           (4u * 1024u * 1024u)
#define RTP_PORT_FIRST     42000
#define RTP_PORT_LAST      42400

enum { ST_FREE = 0, ST_RINGING, ST_CALLING, ST_UP, ST_ENDING };

typedef struct {
    int  state;
    bool outgoing, unlock_only;
    uint64_t since;                 /* when this state began                */

    /* dialog */
    char call_id[256], local[384], remote[384], target[256];
    char tag[24];
    unsigned cseq;
    char *invite;                   /* the request a response answers       */

    /* the one request or response being repeated until it is confirmed */
    char  *rep;
    size_t rep_len;
    uint64_t rep_next, rep_until;
    unsigned rep_wait;
    bool  rep_is_answer;            /* our 200, waiting for its ACK         */
    bool  tried_auth, cancel_wanted, cancel_sent, provisional;
    char  branch[40];

    /* media */
    int  a_fd, ac_fd, v_fd, vc_fd, a_port, v_port;
    syncn_sdp sdp;
    unsigned sdp_version;
    struct sockaddr_in a_to, v_to, vc_to;
    uint16_t a_seq;
    uint32_t a_ts, a_ssrc, v_ssrc_theirs;
    bool a_started, v_seen;
    uint64_t a_last_tx, last_rx, next_pli;
    unsigned plis;
    bool have_key;
    bool a_have_seq;
    uint16_t a_seq_in;
    uint8_t a_part[SYNCN_AUDIO_FRAME_BYTES];
    size_t  a_part_len;
    syncn_h264_rtp unpack;
    /* The picture being collected. Everything behind the link expects one whole
     * picture per frame, headers included; this door sends dozens of slices. */
    uint8_t *au;
    size_t  au_len, au_cap;
    uint32_t au_ts;
    bool    au_slices, au_key;      /* has picture data / starts a new chain */
    bool    marker_lies;            /* it is set before the picture ends    */
    uint32_t cut_ts;                /* the picture last ended by a marker   */
    bool    cut;
    uint32_t a_ssrc_in;
    uint64_t rx_other, rx_late, pictures;
    uint64_t rx_audio, rx_video, tx_audio;

    /* digits */
    bool unlock_wanted;
    int  digit_i, digit_step;       /* step -1 = none being sent            */
    uint32_t digit_ts;
    uint64_t digit_next, digits_done;

    /* the call layer's end */
    int link;
    syncn_parser *parser;
    uint8_t *out;
    size_t out_len, out_cap;
} session;

struct syncn_sip {
    syncn_sip_config cfg;
    pthread_t thread;
    atomic_bool stop, registered;
    int  cmd[2];                    /* call layer -> here                   */
    int  in[2];                     /* here -> call layer: incoming sockets */
    int  fd;
    char local_ip[INET_ADDRSTRLEN];
    int  local_port;

    char reg_call_id[48], reg_tag[24], reg_auth[768];
    unsigned reg_cseq;
    uint64_t reg_next;
    bool reg_answered, reg_auth_sent;
    int  reg_failure;               /* last failure said in the log         */

    session s[MAX_SESSIONS];
};

typedef struct { char op; int fd; } command;

/* ---------------------------------------------------------------- helpers --- */

static uint32_t rnd32(void)
{
    uint32_t v;
    if (getrandom(&v, sizeof v, 0) != (ssize_t)sizeof v)
        v = (uint32_t)syncn_now_ms() ^ (uint32_t)getpid();
    return v;
}

static void token(char *out, size_t cap) { snprintf(out, cap, "%08x%08x", rnd32(), rnd32()); }

static void sip_send(syncn_sip *u, const char *msg, size_t len)
{
    /* A refused packet means the server is restarting; repeats cover it. */
    if (send(u->fd, msg, len, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno != ECONNREFUSED &&
        errno != EAGAIN)
        LOG_DBG("sip: send: %s", strerror(errno));
}

/* ------------------------------------------------------- the call layer's end */

static void link_flush(session *s)
{
    size_t off = 0;
    while (s->link >= 0 && off < s->out_len) {
        const ssize_t n = send(s->link, s->out + off, s->out_len - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n <= 0)
            break;
        off += (size_t)n;
    }
    memmove(s->out, s->out + off, s->out_len - off);
    s->out_len -= off;
}

static void link_frame(session *s, syncn_channel ch, const void *p, size_t len)
{
    if (s->link < 0)
        return;
    const size_t need = s->out_len + SYNCN_FRAME_HEADER_SIZE + len;
    if (need > LINK_MAX) {
        if (ch == SYNCN_CH_VIDEO) s->unpack.lost = true;
        return;
    }
    if (need > s->out_cap) {
        size_t cap = s->out_cap ? s->out_cap : 65536;
        while (cap < need) cap *= 2;
        uint8_t *nb = realloc(s->out, cap);
        if (!nb) return;
        s->out = nb;
        s->out_cap = cap;
    }
    syncn_frame_write_header(s->out + s->out_len, ch, (uint32_t)len);
    memcpy(s->out + s->out_len + SYNCN_FRAME_HEADER_SIZE, p, len);
    s->out_len = need;
    link_flush(s);
}

static void link_say(session *s, const char *name)
{
    char json[48];
    const int n = snprintf(json, sizeof json, "{\"command\":\"%s\"}", name);
    link_frame(s, SYNCN_CH_CONTROL, json, (size_t)n);
}

/* The call is over for the call layer. What was sent stays readable there. */
static void link_end(session *s)
{
    if (s->link < 0)
        return;
    link_say(s, "hangup");
    close(s->link);
    s->link = -1;
}

/* ------------------------------------------------------------------ media --- */

static int udp_port(int port)
{
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr = { .s_addr = INADDR_ANY } };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    const int size = 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    syncn_set_nonblock(fd);
    return fd;
}

/* An even port for the stream and the next one for its reports. */
static bool udp_pair(int *rtp, int *rtcp, int *port)
{
    const int span = (RTP_PORT_LAST - RTP_PORT_FIRST) / 2;
    const int from = (int)(rnd32() % (uint32_t)span);
    for (int i = 0; i < span; i++) {
        const int p = RTP_PORT_FIRST + ((from + i) % span) * 2;
        if ((*rtp = udp_port(p)) < 0) continue;
        if ((*rtcp = udp_port(p + 1)) < 0) { close(*rtp); *rtp = -1; continue; }
        *port = p;
        return true;
    }
    return false;
}

static bool media_open(session *s)
{
    if (udp_pair(&s->a_fd, &s->ac_fd, &s->a_port) && udp_pair(&s->v_fd, &s->vc_fd, &s->v_port))
        return true;
    LOG_ERR("sip: no free port for sound and video");
    return false;
}

static void picture_add(session *s, const uint8_t *nal, size_t len)
{
    if (s->au_len + len > 1024 * 1024) { s->au_len = 0; s->au_slices = s->au_key = false; return; }
    if (s->au_len + len > s->au_cap) {
        const size_t cap = (s->au_len + len) * 2;
        uint8_t *nb = realloc(s->au, cap);
        if (!nb) return;
        s->au = nb;
        s->au_cap = cap;
    }
    memcpy(s->au + s->au_len, nal, len);
    s->au_len += len;
}

/* The picture is complete. Headers alone wait for the picture they describe. */
static void picture_out(session *s)
{
    if (!s->au_slices)
        return;
    if (s->au_key && !s->have_key) {
        s->have_key = true;
        LOG_INFO("sip: first full picture %llu ms after %s",
                 (unsigned long long)(syncn_now_ms() - s->since),
                 s->state == ST_RINGING ? "the ring" : "the answer");
    }
    s->pictures++;
    link_frame(s, SYNCN_CH_VIDEO, s->au, s->au_len);
    s->au_len = 0;
    s->au_slices = s->au_key = false;
}

static void media_to(session *s)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    inet_pton(AF_INET, s->sdp.addr, &a.sin_addr);
    s->a_to = s->v_to = s->vc_to = a;
    s->a_to.sin_port  = htons((uint16_t)s->sdp.audio_port);
    s->v_to.sin_port  = htons((uint16_t)s->sdp.video_port);
    s->vc_to.sin_port = htons((uint16_t)(s->sdp.video_port + 1));

    uint8_t sets[600];
    const size_t n = syncn_sdp_sprop(s->sdp.video_fmtp, sets, sizeof sets);
    if (n && !s->have_key)
        picture_add(s, sets, n);
}

static void rtp_out(session *s, int pt, bool marker, uint32_t ts, const uint8_t *p, size_t len)
{
    uint8_t b[12 + 320];
    if (len > sizeof b - 12) return;
    b[0] = 0x80;
    b[1] = (uint8_t)((marker ? 0x80 : 0) | pt);
    b[2] = (uint8_t)(s->a_seq >> 8); b[3] = (uint8_t)s->a_seq;
    s->a_seq++;
    for (int i = 0; i < 4; i++) {
        b[4 + i] = (uint8_t)(ts >> (24 - 8 * i));
        b[8 + i] = (uint8_t)(s->a_ssrc >> (24 - 8 * i));
    }
    memcpy(b + 12, p, len);
    sendto(s->a_fd, b, 12 + len, MSG_NOSIGNAL | MSG_DONTWAIT,
           (struct sockaddr *)&s->a_to, sizeof s->a_to);
}

static void audio_out(session *s, const uint8_t *alaw)
{
    if (s->state != ST_UP || !s->sdp.audio_port)
        return;
    const uint64_t now = syncn_now_ms();
    /* The clock keeps running through a silence. */
    const bool gap = !s->a_started || now - s->a_last_tx > 200;
    s->a_ts += (s->a_started && gap) ? (uint32_t)(now - s->a_last_tx) * 8u
                                     : SYNCN_AUDIO_FRAME_SAMPLES;
    s->a_started = true;
    s->a_last_tx = now;
    if (s->digit_step >= 0)
        return;                     /* a digit replaces the sound */
    uint8_t b[SYNCN_AUDIO_FRAME_BYTES];
    for (size_t i = 0; i < sizeof b; i++)
        b[i] = s->sdp.audio_pt == 8 ? alaw[i] : syncn_alaw_to_ulaw(alaw[i]);
    rtp_out(s, s->sdp.audio_pt, gap, s->a_ts, b, sizeof b);
    s->tx_audio++;
}

/* RFC 4733: eight packets of a growing key press, the end said three times. */
#define DIGIT_STEPS 11
static void digits_tick(syncn_sip *u, session *s, uint64_t now)
{
    if (s->state != ST_UP)
        return;
    if (s->unlock_wanted && s->digit_step < 0 && now - s->since >= UNLOCK_SETTLE_MS) {
        s->unlock_wanted = false;
        if (s->sdp.dtmf_pt < 0) {
            LOG_ERR("sip: cannot unlock: the server offers no key presses (telephone-event)");
            s->digits_done = now;
            return;
        }
        s->digit_i = 0;
        s->digit_step = 0;
        s->digit_next = now;
        LOG_INFO("sip: sending the unlock digit");
    }
    while (s->digit_step >= 0 && now >= s->digit_next) {
        const char d = u->cfg.unlock_digits[s->digit_i];
        const int code = d >= '0' && d <= '9' ? d - '0' : d == '*' ? 10 : d == '#' ? 11 : -1;
        if (!d) {
            s->digit_step = -1;
            s->digits_done = now;
            break;
        }
        if (code < 0) { s->digit_i++; continue; }
        if (s->digit_step == 0) {
            if (!s->a_started) { s->a_started = true; s->a_ts = rnd32(); s->a_last_tx = now; }
            s->digit_ts = s->a_ts + (uint32_t)(now - s->a_last_tx) * 8u;
        }
        const int step = s->digit_step;
        const bool end = step >= DIGIT_STEPS - 3;
        const unsigned dur = 160u * (unsigned)((end ? DIGIT_STEPS - 3 : step) + 1);
        const uint8_t ev[4] = { (uint8_t)code, (uint8_t)((end ? 0x80 : 0) | 10),
                                (uint8_t)(dur >> 8), (uint8_t)dur };
        rtp_out(s, s->sdp.dtmf_pt, step == 0, s->digit_ts, ev, sizeof ev);
        s->digit_next += 20;
        if (++s->digit_step == DIGIT_STEPS) {
            s->digit_step = 0;
            s->digit_i++;
            s->digit_next = now + 100;
        }
    }
}

/* Ask for a full picture: at the start until one came, and after a loss. */
static void picture_tick(session *s, uint64_t now)
{
    if (!s->sdp.video_port || !s->vc_to.sin_port || now < s->next_pli)
        return;                     /* also while ringing: early picture */
    if (!(s->unpack.lost || (!s->have_key && s->plis < 10)))
        return;
    s->unpack.lost = false;
    s->plis++;
    s->next_pli = now + PLI_EVERY_MS;
    uint8_t b[20] = { 0x80, 201, 0, 1, 0, 0, 0, 0, 0x81, 206, 0, 2 };
    for (int i = 0; i < 4; i++) {
        b[4 + i] = b[12 + i] = (uint8_t)(s->a_ssrc >> (24 - 8 * i));
        b[16 + i] = (uint8_t)(s->v_ssrc_theirs >> (24 - 8 * i));
    }
    sendto(s->vc_fd, b, sizeof b, MSG_NOSIGNAL | MSG_DONTWAIT,
           (struct sockaddr *)&s->vc_to, sizeof s->vc_to);
}

static void on_nal(const uint8_t *nal, size_t len, void *user)
{
    session *s = user;
    const int type = len > 4 ? nal[4] & 0x1f : 0;
    if (type >= 1 && type <= 5) {
        if (s->cut && s->cut_ts == s->au_ts && !s->marker_lies) {
            s->marker_lies = true;
            LOG_INFO("sip: the door marks the end of a picture too early; using its clock instead");
        }
        s->au_slices = true;
        if (type == 5) s->au_key = true;
    }
    picture_add(s, nal, len);
}

static void rtp_in(session *s, int fd, bool video)
{
    uint8_t b[2048];
    for (int k = 0; k < 256; k++) {
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        const ssize_t n = recvfrom(fd, b, sizeof b, MSG_DONTWAIT, (struct sockaddr *)&from, &flen);
        if (n <= 0)
            return;
        /* Only the server: the port is open to the whole network. */
        if (from.sin_addr.s_addr != s->a_to.sin_addr.s_addr &&
            from.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
            continue;
        int pt;
        uint16_t seq;
        uint32_t ssrc;
        const uint8_t *p;
        size_t len;
        /* While it rings only the picture is taken: nobody listens in yet. */
        if (!(s->state == ST_UP || (s->state == ST_RINGING && video)) || !syncn_rtp_parse(b, (size_t)n, &pt, &seq, &ssrc, &p, &len))
            continue;
        if (video) {
            if (pt != s->sdp.video_pt) continue;
            s->last_rx = syncn_now_ms();
            if (s->v_seen && ssrc != s->v_ssrc_theirs) s->unpack.have_seq = false;
            s->v_seen = true;
            s->v_ssrc_theirs = ssrc;
            s->rx_video++;
            const uint32_t ts = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
            if (ts != s->au_ts) {
                picture_out(s);
                s->au_ts = ts;
                s->cut = false;
            }
            syncn_h264_rtp_feed(&s->unpack, seq, p, len, on_nal, s);
            if ((b[1] & 0x80) && s->au_slices && !s->marker_lies) {
                picture_out(s);
                s->cut = true;
                s->cut_ts = ts;
            }
            continue;
        }
        s->last_rx = syncn_now_ms();
        if (pt != 8 && pt != 0) { s->rx_other++; continue; }
        if (ssrc != s->a_ssrc_in) s->a_have_seq = false;
        s->a_ssrc_in = ssrc;
        if (s->a_have_seq) {
            const int16_t step = (int16_t)(seq - s->a_seq_in);
            if (step <= 0 && step > -100) { s->rx_late++; continue; }   /* repeated or late */
        }
        s->a_have_seq = true;
        s->a_seq_in = seq;
        s->rx_audio++;
        for (size_t i = 0; i < len; i++) {
            s->a_part[s->a_part_len++] = pt == 8 ? p[i] : syncn_ulaw_to_alaw(p[i]);
            if (s->a_part_len == sizeof s->a_part) {
                link_frame(s, SYNCN_CH_AUDIO, s->a_part, sizeof s->a_part);
                s->a_part_len = 0;
            }
        }
    }
}

static void drain(int fd)
{
    char b[2048];
    while (recv(fd, b, sizeof b, MSG_DONTWAIT) > 0) { }
}

/* --------------------------------------------------------------- sessions --- */

static void repeat_stop(session *s)
{
    free(s->rep);
    s->rep = NULL;
    s->rep_is_answer = false;
}

static void repeat_start(syncn_sip *u, session *s, const char *msg, size_t len, bool answer)
{
    repeat_stop(s);
    sip_send(u, msg, len);
    s->rep = malloc(len);
    if (!s->rep) return;
    memcpy(s->rep, msg, len);
    s->rep_len = len;
    s->rep_wait = T1_MS;
    s->rep_next = syncn_now_ms() + T1_MS;
    s->rep_until = syncn_now_ms() + TXN_LIMIT_MS;
    s->rep_is_answer = answer;
}

static session *session_new(syncn_sip *u)
{
    for (int i = 0; i < MAX_SESSIONS; i++) {
        session *s = &u->s[i];
        if (s->state != ST_FREE)
            continue;
        memset(s, 0, sizeof *s);
        s->a_fd = s->ac_fd = s->v_fd = s->vc_fd = s->link = -1;
        s->digit_step = -1;
        s->a_ssrc = rnd32();
        s->a_seq = (uint16_t)rnd32();
        s->a_ts = rnd32();
        s->cseq = 1;
        token(s->tag, sizeof s->tag);
        return s;
    }
    return NULL;
}

static void media_close(session *s)
{
    int *fds[] = { &s->a_fd, &s->ac_fd, &s->v_fd, &s->vc_fd };
    for (int i = 0; i < 4; i++) {
        if (*fds[i] >= 0) close(*fds[i]);
        *fds[i] = -1;
    }
}

static void session_free(session *s)
{
    link_end(s);
    if (s->rx_audio || s->rx_video || s->tx_audio)
        LOG_INFO("sip: media: sound in=%llu (late=%llu other=%llu) out=%llu, video in=%llu packets, %llu parts, %llu pictures, %llu gaps",
                 (unsigned long long)s->rx_audio, (unsigned long long)s->rx_late, (unsigned long long)s->rx_other,
                 (unsigned long long)s->tx_audio, (unsigned long long)s->rx_video, (unsigned long long)s->unpack.nals,
                 (unsigned long long)s->pictures, (unsigned long long)s->unpack.gaps);
    media_close(s);
    repeat_stop(s);
    syncn_h264_rtp_free(&s->unpack);
    syncn_parser_free(s->parser);
    free(s->out);
    free(s->au);
    free(s->invite);
    memset(s, 0, sizeof *s);
}

static void set_state(session *s, int st)
{
    s->state = st;
    s->since = syncn_now_ms();
}

/* ------------------------------------------------------- building messages --- */

static size_t build_response(syncn_sip *u, const char *req, const char *tag, int code,
                             const char *reason, const char *sdp, char *out, size_t cap)
{
    size_t n = (size_t)snprintf(out, cap, "SIP/2.0 %d %s\r\n", code, reason);
    char v[1024];
    for (int i = 0; i < 8 && syncn_sip_header(req, "Via", i, v, sizeof v); i++)
        n += (size_t)snprintf(out + n, cap - n, "Via: %s\r\n", v);
    static const char *const copy[] = { "From", "Call-ID", "CSeq" };
    for (int i = 0; i < 3; i++)
        if (syncn_sip_header(req, copy[i], 0, v, sizeof v))
            n += (size_t)snprintf(out + n, cap - n, "%s: %s\r\n", copy[i], v);
    if (syncn_sip_header(req, "To", 0, v, sizeof v)) {
        char has[64];
        syncn_sip_param(v, "tag", has, sizeof has);
        if (has[0] || !tag) n += (size_t)snprintf(out + n, cap - n, "To: %s\r\n", v);
        else                n += (size_t)snprintf(out + n, cap - n, "To: %s;tag=%s\r\n", v, tag);
    }
    n += (size_t)snprintf(out + n, cap - n,
                          "Contact: <sip:%s@%s:%d>\r\nAllow: INVITE, ACK, BYE, CANCEL, OPTIONS, INFO, UPDATE\r\n"
                          "User-Agent: SyncN panel\r\n", u->cfg.user, u->local_ip, u->local_port);
    if (sdp && *sdp)
        n += (size_t)snprintf(out + n, cap - n, "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n%s",
                              strlen(sdp), sdp);
    else
        n += (size_t)snprintf(out + n, cap - n, "Content-Length: 0\r\n\r\n");
    return n < cap ? n : 0;
}

/* The longest message: 8 Via of 1 kB, the headers and an SDP. */
#define MSG_CAP 16384

static void respond(syncn_sip *u, const char *req, const char *tag, int code, const char *reason)
{
    char out[MSG_CAP];
    const size_t n = build_response(u, req, tag, code, reason, NULL, out, sizeof out);
    if (n) sip_send(u, out, n);
}

static size_t build_request(syncn_sip *u, session *s, const char *method, unsigned cseq,
                            const char *branch, const char *auth, const char *sdp,
                            char *out, size_t cap)
{
    const int n = snprintf(out, cap,
        "%s %s SIP/2.0\r\nVia: SIP/2.0/UDP %s:%d;rport;branch=%s\r\nMax-Forwards: 70\r\n"
        "From: %s\r\nTo: %s\r\nCall-ID: %s\r\nCSeq: %u %s\r\nContact: <sip:%s@%s:%d>\r\n"
        "User-Agent: SyncN panel\r\n%s%s%s%sContent-Length: %zu\r\n\r\n%s",
        method, s->target, u->local_ip, u->local_port, branch, s->local, s->remote, s->call_id,
        cseq, method, u->cfg.user, u->local_ip, u->local_port,
        auth ? auth : "", auth ? "\r\n" : "",
        sdp ? "Content-Type: application/sdp\r\n" : "",
        !strcmp(method, "INVITE") ? "Allow: INVITE, ACK, BYE, CANCEL, OPTIONS, INFO, UPDATE\r\n" : "",
        sdp ? strlen(sdp) : (size_t)0, sdp ? sdp : "");
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

static void new_branch(session *s)
{
    char t[24];
    token(t, sizeof t);
    snprintf(s->branch, sizeof s->branch, "z9hG4bK%s", t);
}

static void send_ack(syncn_sip *u, session *s, bool success)
{
    char out[MSG_CAP], branch[40];
    snprintf(branch, sizeof branch, "%s", s->branch);
    if (success) snprintf(branch, sizeof branch, "z9hG4bK%08x%08x", rnd32(), rnd32());
    const size_t n = build_request(u, s, "ACK", s->cseq, branch, NULL, NULL, out, sizeof out);
    if (n) sip_send(u, out, n);
}

static void send_bye(syncn_sip *u, session *s)
{
    char out[MSG_CAP];
    link_end(s);
    media_close(s);
    new_branch(s);
    s->cseq++;
    const size_t n = build_request(u, s, "BYE", s->cseq, s->branch, NULL, NULL, out, sizeof out);
    set_state(s, ST_ENDING);
    if (n) repeat_start(u, s, out, n, false);   /* else the tick frees it */
}

static void send_cancel(syncn_sip *u, session *s)
{
    char out[MSG_CAP];
    s->cancel_sent = true;
    const size_t n = build_request(u, s, "CANCEL", s->cseq, s->branch, NULL, NULL, out, sizeof out);
    if (n) sip_send(u, out, n);
}

static void send_invite(syncn_sip *u, session *s, const char *auth)
{
    char sdp[1500], out[MSG_CAP];
    if (!syncn_sdp_build(NULL, u->local_ip, s->a_port, s->v_port, ++s->sdp_version, sdp, sizeof sdp))
        return;
    new_branch(s);
    const size_t n = build_request(u, s, "INVITE", s->cseq, s->branch, auth, sdp, out, sizeof out);
    if (n) repeat_start(u, s, out, n, false);
}

/* ---------------------------------------------------------------- actions --- */

static void answer(syncn_sip *u, session *s)
{
    if (s->state != ST_RINGING)
        return;
    char sdp[1500], out[MSG_CAP];
    if (!s->sdp_version) s->sdp_version = 1;
    if (!syncn_sdp_build(&s->sdp, u->local_ip, s->a_port, s->v_port, s->sdp_version, sdp, sizeof sdp))
        return;
    const size_t n = build_response(u, s->invite, s->tag, 200, "OK", sdp, out, sizeof out);
    if (!n) return;
    set_state(s, ST_UP);
    s->last_rx = s->since;
    media_to(s);
    repeat_start(u, s, out, n, true);
    LOG_INFO("sip: answered (sound %s, video %s, keys %s)", s->sdp.audio_pt == 8 ? "A-law" : "u-law",
             s->sdp.video_port ? "H.264" : "none", s->sdp.dtmf_pt >= 0 ? "yes" : "no");
}

/* Our side ends it, whatever it was doing. */
static void hang_up(syncn_sip *u, session *s, int refuse_code)
{
    switch (s->state) {
    case ST_RINGING: {
        char out[MSG_CAP];
        const size_t n = build_response(u, s->invite, s->tag, refuse_code,
                                        refuse_code == 486 ? "Busy Here" : "Decline",
                                        NULL, out, sizeof out);
        link_end(s);
        media_close(s);
        set_state(s, ST_ENDING);
        if (n) repeat_start(u, s, out, n, true);
        break;
    }
    case ST_CALLING:
        link_end(s);
        if (s->cancel_wanted) break;
        s->cancel_wanted = true;
        if (s->provisional) send_cancel(u, s);
        s->since = syncn_now_ms();
        break;
    case ST_UP:
        send_bye(u, s);
        break;
    default:
        break;
    }
}

static bool start_call(syncn_sip *u, int link, bool unlock_only)
{
    session *s = session_new(u);
    if (!s) { if (link >= 0) close(link); return false; }
    s->outgoing = true;
    s->unlock_only = s->unlock_wanted = unlock_only;
    s->link = link;
    set_state(s, ST_CALLING);
    s->parser = syncn_parser_new(0);
    if (!s->parser || !media_open(s)) { session_free(s); return false; }
    char id[24];
    token(id, sizeof id);
    snprintf(s->call_id, sizeof s->call_id, "%s@syncn", id);
    snprintf(s->local, sizeof s->local, "<sip:%s@%s>;tag=%s", u->cfg.user, u->cfg.server, s->tag);
    snprintf(s->remote, sizeof s->remote, "<sip:%s@%s>", u->cfg.door, u->cfg.server);
    snprintf(s->target, sizeof s->target, "sip:%s@%s:%d", u->cfg.door, u->cfg.server, u->cfg.port);
    LOG_INFO("sip: calling the door%s", unlock_only ? " to unlock it" : "");
    send_invite(u, s, NULL);
    return true;
}

typedef struct { syncn_sip *u; session *s; } link_ctx;

static bool is_cmd(const uint8_t *p, size_t len, syncn_outbound_cmd cmd)
{
    size_t n;
    const char *want = syncn_command_payload(cmd, &n);
    return want && n == len && !memcmp(p, want, n);
}

static int on_link_frame(syncn_channel ch, const uint8_t *p, size_t len, void *user)
{
    link_ctx *x = user;
    session *s = x->s;
    if (ch == SYNCN_CH_AUDIO) {
        if (len == SYNCN_AUDIO_FRAME_BYTES) audio_out(s, p);
        return 0;
    }
    if (ch != SYNCN_CH_CONTROL)
        return 0;
    if (is_cmd(p, len, SYNCN_OUT_ANSWER_PLAIN)) {
        answer(x->u, s);            /* nothing to do when we called */
    } else if (is_cmd(p, len, SYNCN_OUT_OPEN_DOOR)) {
        /* Digits need an open call, so unlocking while it rings answers it. */
        s->unlock_wanted = true;
        answer(x->u, s);
    } else if (is_cmd(p, len, SYNCN_OUT_HANGUP)) {
        hang_up(x->u, s, 603);
        return 1;
    } else if (is_cmd(p, len, SYNCN_OUT_DEVICE_BUSY)) {
        hang_up(x->u, s, 486);
        return 1;
    }
    return 0;
}

static void link_in(syncn_sip *u, session *s)
{
    uint8_t b[16384];
    while (s->link >= 0) {
        const ssize_t n = recv(s->link, b, sizeof b, MSG_DONTWAIT);
        if (n > 0) {
            link_ctx x = { u, s };
            if (syncn_parser_feed(s->parser, b, (size_t)n, on_link_frame, &x) != 0)
                return;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        close(s->link);             /* the call layer closed it */
        s->link = -1;
        hang_up(u, s, 603);
        return;
    }
}

/* --------------------------------------------------------------- requests --- */

static session *find(syncn_sip *u, const char *msg)
{
    char id[256];
    if (!syncn_sip_header(msg, "Call-ID", 0, id, sizeof id))
        return NULL;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (u->s[i].state != ST_FREE && !strcmp(u->s[i].call_id, id))
            return &u->s[i];
    return NULL;
}

/* Ringing with our media addresses (183): a door that supports early media
 * sends its picture now, so the visitor is seen before the answer. The answer
 * repeats the same addresses. */
static void ask_early_picture(syncn_sip *u, session *s)
{
    char sdp[1500], out[MSG_CAP];
    if (!s->sdp.video_port ||
        !syncn_sdp_build(&s->sdp, u->local_ip, s->a_port, s->v_port, ++s->sdp_version, sdp, sizeof sdp))
        return;
    const size_t n = build_response(u, s->invite, s->tag, 183, "Session Progress", sdp, out, sizeof out);
    if (!n) return;
    media_to(s);
    sip_send(u, out, n);
}

static void on_invite(syncn_sip *u, const char *msg)
{
    syncn_sdp sdp;
    session *s = find(u, msg);
    if (s) {
        char to[384], tag[64];
        syncn_sip_header(msg, "To", 0, to, sizeof to);
        syncn_sip_param(to, "tag", tag, sizeof tag);
        if (!tag[0]) {                          /* the first INVITE, repeated */
            if (s->state == ST_RINGING) respond(u, msg, s->tag, 180, "Ringing");
            return;                             /* an answer repeats by itself */
        }
        if (s->state != ST_UP) return;
        const char *body = syncn_sip_body(msg);
        if (*body) {
            if (!syncn_sdp_parse(body, &sdp)) { respond(u, msg, NULL, 488, "Not Acceptable Here"); return; }
            s->sdp = sdp;
            media_to(s);
        }
        char mine[1500], out[MSG_CAP];
        if (!syncn_sdp_build(&s->sdp, u->local_ip, s->a_port, s->v_port, ++s->sdp_version, mine, sizeof mine))
            return;
        const size_t n = build_response(u, msg, NULL, 200, "OK", mine, out, sizeof out);
        if (n) repeat_start(u, s, out, n, true);
        return;
    }

    respond(u, msg, NULL, 100, "Trying");
    if (!syncn_sdp_parse(syncn_sip_body(msg), &sdp)) {
        LOG_WARN("sip: a call without sound we can play was refused");
        respond(u, msg, "x", 488, "Not Acceptable Here");
        return;
    }
    s = session_new(u);
    if (!s) { respond(u, msg, "x", 486, "Busy Here"); return; }

    int pair[2] = { -1, -1 };
    char contact[384], v[384];
    s->sdp = sdp;
    s->invite = strdup(msg);
    s->parser = syncn_parser_new(0);
    const bool ok = s->invite && s->parser &&
        syncn_sip_header(msg, "Call-ID", 0, s->call_id, sizeof s->call_id) &&
        syncn_sip_header(msg, "From", 0, s->remote, sizeof s->remote) &&
        syncn_sip_header(msg, "To", 0, v, sizeof v) &&
        syncn_sip_header(msg, "Contact", 0, contact, sizeof contact) &&
        media_open(s) && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0;
    set_state(s, ST_RINGING);
    if (!ok) {
        respond(u, msg, "x", 500, "Server Error");
        session_free(s);
        return;
    }
    snprintf(s->local, sizeof s->local, "%.340s;tag=%s", v, s->tag);
    syncn_sip_uri(contact, s->target, sizeof s->target);
    syncn_set_nonblock(pair[0]);
    s->link = pair[0];
    if (write(u->in[1], &pair[1], sizeof pair[1]) != (ssize_t)sizeof pair[1]) {
        close(pair[1]);
        hang_up(u, s, 486);
        return;
    }
    respond(u, msg, s->tag, 180, "Ringing");
    link_say(s, "call");
    ask_early_picture(u, s);
    LOG_INFO("sip: the door calls (sound %s, video %s, keys %s)", sdp.audio_pt == 8 ? "A-law" : "u-law",
             sdp.video_port ? "H.264" : "none", sdp.dtmf_pt >= 0 ? "yes" : "no");
    if (sdp.video_port)
        LOG_INFO("sip: the door's video: %s", sdp.video_fmtp[0] ? sdp.video_fmtp : "(no parameters)");
}

static void on_request(syncn_sip *u, const char *msg, const char *method)
{
    session *s = find(u, msg);

    if (!strcmp(method, "INVITE")) { on_invite(u, msg); return; }
    if (!strcmp(method, "ACK")) {
        if (s && s->rep_is_answer) {
            repeat_stop(s);
            if (s->state == ST_ENDING) session_free(s);
        }
        return;
    }
    if (!strcmp(method, "CANCEL")) {
        respond(u, msg, s ? s->tag : "x", 200, "OK");
        if (s && s->state == ST_RINGING) {
            LOG_INFO("sip: the door stopped ringing");
            char out[MSG_CAP];
            const size_t n = build_response(u, s->invite, s->tag, 487, "Request Terminated", NULL, out, sizeof out);
            link_end(s);
            media_close(s);
            set_state(s, ST_ENDING);
            if (n) repeat_start(u, s, out, n, true);
        }
        return;
    }
    if (!strcmp(method, "BYE")) {
        respond(u, msg, NULL, s ? 200 : 481, s ? "OK" : "Call Does Not Exist");
        if (s) {
            LOG_INFO("sip: the door hung up");
            session_free(s);
        }
        return;
    }
    if (!strcmp(method, "OPTIONS") || !strcmp(method, "INFO") || !strcmp(method, "UPDATE") ||
        !strcmp(method, "NOTIFY")) {
        if (s && s->state == ST_UP && !strcmp(method, "UPDATE") && *syncn_sip_body(msg)) {
            syncn_sdp sdp;
            char mine[1500], out[MSG_CAP];
            if (syncn_sdp_parse(syncn_sip_body(msg), &sdp)) {
                s->sdp = sdp;
                media_to(s);
                size_t n = syncn_sdp_build(&s->sdp, u->local_ip, s->a_port, s->v_port, ++s->sdp_version, mine, sizeof mine);
                if (n && (n = build_response(u, msg, NULL, 200, "OK", mine, out, sizeof out)))
                    sip_send(u, out, n);
                return;
            }
            respond(u, msg, NULL, 488, "Not Acceptable Here");
            return;
        }
        respond(u, msg, "x", 200, "OK");
        return;
    }
    respond(u, msg, "x", 405, "Method Not Allowed");
}

/* -------------------------------------------------------------- responses --- */

static bool auth_header(syncn_sip *u, const char *msg, int code, const char *method,
                        const char *uri, char *out, size_t cap)
{
    char challenge[768], cnonce[24], value[768];
    token(cnonce, sizeof cnonce);
    if (!syncn_sip_header(msg, code == 401 ? "WWW-Authenticate" : "Proxy-Authenticate", 0,
                          challenge, sizeof challenge) ||
        !syncn_sip_digest(challenge, u->cfg.user, u->cfg.password, method, uri, cnonce, value, sizeof value))
        return false;
    const int n = snprintf(out, cap, "%s: %s", code == 401 ? "Authorization" : "Proxy-Authorization", value);
    return n > 0 && (size_t)n < cap;
}

static void send_register(syncn_sip *u)
{
    char out[MSG_CAP];
    const int n = snprintf(out, sizeof out,
        "REGISTER sip:%s:%d SIP/2.0\r\nVia: SIP/2.0/UDP %s:%d;rport;branch=z9hG4bK%08x%08x\r\n"
        "Max-Forwards: 70\r\nFrom: <sip:%s@%s>;tag=%s\r\nTo: <sip:%s@%s>\r\nCall-ID: %s\r\n"
        "CSeq: %u REGISTER\r\nContact: <sip:%s@%s:%d>\r\nExpires: %d\r\nUser-Agent: SyncN panel\r\n"
        "%s%sContent-Length: 0\r\n\r\n",
        u->cfg.server, u->cfg.port, u->local_ip, u->local_port, rnd32(), rnd32(),
        u->cfg.user, u->cfg.server, u->reg_tag, u->cfg.user, u->cfg.server, u->reg_call_id,
        ++u->reg_cseq, u->cfg.user, u->local_ip, u->local_port, REG_EXPIRES,
        u->reg_auth, u->reg_auth[0] ? "\r\n" : "");
    if (n > 0 && (size_t)n < sizeof out)
        sip_send(u, out, (size_t)n);
}

static void registered(syncn_sip *u, bool yes, int why)
{
    if (yes) {
        if (!atomic_exchange(&u->registered, true))
            LOG_INFO("sip: connected to the SIP server as %s", u->cfg.user);
        u->reg_failure = 0;
        return;
    }
    if (atomic_exchange(&u->registered, false) || u->reg_failure != why) {
        if (why == 401)     LOG_ERR("sip: the SIP server refused the password of %s", u->cfg.user);
        else if (why == -1) LOG_WARN("sip: the SIP server does not answer; trying again");
        else                LOG_WARN("sip: the SIP server refused to register us (%d)", why);
    }
    u->reg_failure = why;
}

static void on_register_reply(syncn_sip *u, const char *msg, int code)
{
    char cs[64];
    if (!syncn_sip_header(msg, "CSeq", 0, cs, sizeof cs) || (unsigned)strtoul(cs, NULL, 10) != u->reg_cseq ||
        code < 200)
        return;
    const uint64_t now = syncn_now_ms();
    u->reg_answered = true;
    if ((code == 401 || code == 407) && !u->reg_auth_sent) {
        char uri[96];
        snprintf(uri, sizeof uri, "sip:%s:%d", u->cfg.server, u->cfg.port);
        if (auth_header(u, msg, code, "REGISTER", uri, u->reg_auth, sizeof u->reg_auth)) {
            u->reg_auth_sent = true;
            u->reg_answered = false;
            u->reg_next = now + REG_RETRY_MS;
            send_register(u);
            return;
        }
    }
    u->reg_auth[0] = '\0';          /* every refresh asks for a new challenge */
    if (code / 100 == 2) {
        registered(u, true, 0);
        u->reg_next = now + REG_REFRESH_MS;
    } else {
        registered(u, false, code == 407 ? 401 : code);
        u->reg_next = now + REG_RETRY_MS;
    }
}

static void on_response(syncn_sip *u, const char *msg, int code)
{
    char cs[64], id[256];
    if (!syncn_sip_header(msg, "CSeq", 0, cs, sizeof cs) ||
        !syncn_sip_header(msg, "Call-ID", 0, id, sizeof id))
        return;
    if (strstr(cs, "REGISTER")) {
        if (!strcmp(id, u->reg_call_id)) on_register_reply(u, msg, code);
        return;
    }
    session *s = find(u, msg);
    if (!s || (unsigned)strtoul(cs, NULL, 10) != s->cseq)
        return;
    if (strstr(cs, "BYE")) {
        if (code >= 200) session_free(s);
        return;
    }
    if (!strstr(cs, "INVITE") || !s->outgoing)
        return;

    if (code < 200) {
        s->provisional = true;
        repeat_stop(s);
        if (s->cancel_wanted && !s->cancel_sent) send_cancel(u, s);
        return;
    }
    if (code < 300) {
        char v[384];
        if (syncn_sip_header(msg, "To", 0, v, sizeof v)) snprintf(s->remote, sizeof s->remote, "%s", v);
        if (syncn_sip_header(msg, "Contact", 0, v, sizeof v)) syncn_sip_uri(v, s->target, sizeof s->target);
        send_ack(u, s, true);
        if (s->state != ST_CALLING) return;     /* a repeat: it lost our ACK */
        repeat_stop(s);
        syncn_sdp sdp;
        const bool usable = syncn_sdp_parse(syncn_sip_body(msg), &sdp);
        if (s->cancel_wanted || !usable) {
            if (!usable) LOG_WARN("sip: the door answered without sound we can play");
            send_bye(u, s);
            return;
        }
        s->sdp = sdp;
        set_state(s, ST_UP);
        s->last_rx = s->since;
        media_to(s);
        LOG_INFO("sip: the door answered (sound %s, video %s, keys %s)",
                 sdp.audio_pt == 8 ? "A-law" : "u-law", sdp.video_port ? "H.264" : "none",
                 sdp.dtmf_pt >= 0 ? "yes" : "no");
        return;
    }

    /* Refused: confirm it, with the door's tag, on the same transaction. */
    char to[384], keep[384];
    snprintf(keep, sizeof keep, "%s", s->remote);
    if (syncn_sip_header(msg, "To", 0, to, sizeof to)) snprintf(s->remote, sizeof s->remote, "%s", to);
    send_ack(u, s, false);
    snprintf(s->remote, sizeof s->remote, "%s", keep);
    if (s->state != ST_CALLING)
        return;
    repeat_stop(s);
    char auth[800];
    if ((code == 401 || code == 407) && !s->tried_auth && !s->cancel_wanted &&
        auth_header(u, msg, code, "INVITE", s->target, auth, sizeof auth)) {
        s->tried_auth = true;
        s->provisional = false;
        s->cseq++;
        send_invite(u, s, auth);
        return;
    }
    LOG_WARN("sip: the door did not take the call (%d)", code);
    session_free(s);
}

/* ----------------------------------------------------------------- thread --- */

static void sip_in(syncn_sip *u)
{
    static _Thread_local char b[65536];
    for (int k = 0; k < 64; k++) {
        const ssize_t n = recv(u->fd, b, sizeof b - 1, MSG_DONTWAIT);
        if (n < 0 && errno == ECONNREFUSED) continue;
        if (n <= 0) return;
        b[n] = '\0';
        const int code = syncn_sip_status(b);
        if (code) { on_response(u, b, code); continue; }
        char method[16];
        syncn_sip_method(b, method, sizeof method);
        if (method[0]) on_request(u, b, method);
    }
}

static void session_tick(syncn_sip *u, session *s, uint64_t now)
{
    if (s->rep && now >= s->rep_next) {
        if (now >= s->rep_until) {
            LOG_WARN("sip: no reply from the SIP server; the call ends");
            const bool answered = s->state == ST_UP;
            repeat_stop(s);
            if (answered) send_bye(u, s);
            else          session_free(s);
            return;
        }
        sip_send(u, s->rep, s->rep_len);
        s->rep_wait = s->rep_wait * 2 > T2_MS ? T2_MS : s->rep_wait * 2;
        s->rep_next = now + s->rep_wait;
    }
    if (s->state == ST_CALLING && now - s->since > (s->cancel_wanted ? 5000 : ANSWER_LIMIT_MS)) {
        if (s->cancel_wanted) { session_free(s); return; }
        LOG_WARN("sip: the door did not answer");
        hang_up(u, s, 603);
        return;
    }
    if (s->state == ST_ENDING && now - s->since > 8000) { session_free(s); return; }
    picture_tick(s, now);
    if (s->state != ST_UP)
        return;
    digits_tick(u, s, now);
    if (s->unlock_only && s->digits_done && now - s->digits_done > UNLOCK_LINGER_MS) {
        send_bye(u, s);
        return;
    }
    if (now - s->last_rx > MEDIA_LOST_MS && !s->unlock_only) {
        LOG_WARN("sip: nothing from the door for %d s; the call ends", MEDIA_LOST_MS / 1000);
        send_bye(u, s);
    }
}

static void *run(void *arg)
{
    syncn_sip *u = arg;
    while (!atomic_load(&u->stop)) {
        struct pollfd p[2 + MAX_SESSIONS * 5];
        struct { session *s; int kind; } who[2 + MAX_SESSIONS * 5];
        int n = 0;
        p[n++] = (struct pollfd){ .fd = u->fd, .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = u->cmd[0], .events = POLLIN };
        bool busy = false;
        for (int i = 0; i < MAX_SESSIONS; i++) {
            session *s = &u->s[i];
            if (s->state == ST_FREE) continue;
            busy = true;
            const int fds[5] = { s->link, s->a_fd, s->ac_fd, s->v_fd, s->vc_fd };
            for (int k = 0; k < 5; k++) {
                if (fds[k] < 0) continue;
                who[n].s = s;
                who[n].kind = k;
                p[n++] = (struct pollfd){ .fd = fds[k],
                    .events = (short)(POLLIN | (k == 0 && s->out_len ? POLLOUT : 0)) };
            }
        }
        if (poll(p, (nfds_t)n, busy ? 10 : 200) < 0 && errno != EINTR)
            break;

        /* Media first: a hang-up below may close these sockets. */
        for (int i = 2; i < n; i++) {
            session *s = who[i].s;
            if (!p[i].revents || s->state == ST_FREE) continue;
            switch (who[i].kind) {
            case 0: if (p[i].revents & POLLOUT) link_flush(s);
                    if (p[i].revents & ~POLLOUT) link_in(u, s);
                    break;
            case 1: if (s->a_fd == p[i].fd) rtp_in(s, p[i].fd, false); break;
            case 3: if (s->v_fd == p[i].fd) rtp_in(s, p[i].fd, true);  break;
            default: if (p[i].fd == s->ac_fd || p[i].fd == s->vc_fd) drain(p[i].fd); break;
            }
        }
        if (p[0].revents) sip_in(u);
        if (p[1].revents & POLLIN) {
            command c;
            while (read(u->cmd[0], &c, sizeof c) == (ssize_t)sizeof c)
                if (c.op == 'd' || c.op == 'u') start_call(u, c.fd, c.op == 'u');
        }

        const uint64_t now = syncn_now_ms();
        if (now >= u->reg_next) {
            if (u->reg_cseq && !u->reg_answered) registered(u, false, -1);
            u->reg_answered = u->reg_auth_sent = false;
            u->reg_auth[0] = '\0';
            u->reg_next = now + REG_RETRY_MS;
            send_register(u);
        }
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (u->s[i].state != ST_FREE) session_tick(u, &u->s[i], now);
    }

    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (u->s[i].state == ST_FREE) continue;
        hang_up(u, &u->s[i], 603);
        if (u->s[i].state != ST_FREE) session_free(&u->s[i]);
    }
    return NULL;
}

/* -------------------------------------------------------------- interface --- */

syncn_sip *syncn_sip_start(const syncn_sip_config *cfg)
{
    syncn_sip *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->cfg = *cfg;
    u->fd = u->cmd[0] = u->cmd[1] = u->in[0] = u->in[1] = -1;

    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)cfg->port) };
    struct sockaddr_in me;
    socklen_t mlen = sizeof me;
    if (inet_pton(AF_INET, cfg->server, &a.sin_addr) != 1 ||
        (u->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 ||
        /* Connected: the kernel drops anything that is not from the server. */
        connect(u->fd, (struct sockaddr *)&a, sizeof a) < 0 ||
        getsockname(u->fd, (struct sockaddr *)&me, &mlen) < 0 ||
        pipe(u->cmd) < 0 || pipe(u->in) < 0) {
        LOG_ERR("sip: cannot start with server %s:%d: %s", cfg->server, cfg->port, strerror(errno));
        goto fail;
    }
    for (int i = 0; i < 2; i++) { syncn_set_nonblock(u->cmd[i]); syncn_set_nonblock(u->in[i]); }
    inet_ntop(AF_INET, &me.sin_addr, u->local_ip, sizeof u->local_ip);
    u->local_port = ntohs(me.sin_port);
    token(u->reg_call_id, sizeof u->reg_call_id);
    token(u->reg_tag, sizeof u->reg_tag);
    if (pthread_create(&u->thread, NULL, run, u) != 0) {
        LOG_ERR("sip: cannot start its thread");
        goto fail;
    }
    return u;
fail:
    if (u->fd >= 0) close(u->fd);
    for (int i = 0; i < 2; i++) {
        if (u->cmd[i] >= 0) close(u->cmd[i]);
        if (u->in[i] >= 0) close(u->in[i]);
    }
    free(u);
    return NULL;
}

void syncn_sip_stop(syncn_sip *u)
{
    if (!u) return;
    atomic_store(&u->stop, true);
    pthread_join(u->thread, NULL);
    int fd;
    while (read(u->in[0], &fd, sizeof fd) == (ssize_t)sizeof fd) close(fd);
    close(u->fd);
    for (int i = 0; i < 2; i++) { close(u->cmd[i]); close(u->in[i]); }
    free(u);
}

int syncn_sip_incoming_fd(const syncn_sip *u) { return u ? u->in[0] : -1; }

int syncn_sip_take_incoming(syncn_sip *u)
{
    int fd;
    return u && read(u->in[0], &fd, sizeof fd) == (ssize_t)sizeof fd ? fd : -1;
}

int syncn_sip_dial(syncn_sip *u)
{
    int pair[2];
    if (!u || !syncn_sip_registered(u)) {
        LOG_ERR("sip: not connected to the SIP server; cannot call the door");
        return -1;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
        return -1;
    syncn_set_nonblock(pair[0]);
    const command c = { 'd', pair[0] };
    if (write(u->cmd[1], &c, sizeof c) != (ssize_t)sizeof c) {
        close(pair[0]);
        close(pair[1]);
        return -1;
    }
    return pair[1];
}

bool syncn_sip_unlock(syncn_sip *u)
{
    if (!u || !syncn_sip_registered(u)) {
        LOG_ERR("sip: not connected to the SIP server; cannot unlock");
        return false;
    }
    const command c = { 'u', -1 };
    return write(u->cmd[1], &c, sizeof c) == (ssize_t)sizeof c;
}

bool syncn_sip_registered(const syncn_sip *u) { return u && atomic_load(&u->registered); }
