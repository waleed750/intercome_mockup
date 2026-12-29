#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "test.h"

#include "syncn/call.h"
#include "syncn/command.h"
#include "syncn/config.h"
#include "syncn/frame.h"
#include "syncn/sip.h"
#include "syncn/sip_proto.h"
#include "syncn/util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * The SIP door. First its pure half, then the real thing against a small SIP
 * server played by the test over loopback: whole calls, with sound, picture
 * and the unlock digit.
 */

/* ------------------------------------------------------------- pure half --- */

static uint8_t g_nal[8192];
static size_t  g_nal_len;
static int     g_nals;

static void take_nal(const uint8_t *nal, size_t len, void *user)
{
    (void)user;
    g_nals++;
    g_nal_len = len;
    if (len <= sizeof g_nal) memcpy(g_nal, nal, len);
}

static void proto_tests(void)
{
    SUITE("sip: login, messages, SDP, media formats");
    char h[33];
    syncn_md5_hex("", 0, h);
    CHECK(!strcmp(h, "d41d8cd98f00b204e9800998ecf8427e"));
    syncn_md5_hex("12345678901234567890123456789012345678901234567890123456789012345678901234567890", 80, h);
    CHECK(!strcmp(h, "57edf4a22be3c955ac49da2e2107b67a"));

    /* RFC 2617, section 3.5 */
    char a[768];
    CHECK(syncn_sip_digest("Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", "
                           "nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"",
                           "Mufasa", "Circle Of Life", "GET", "/dir/index.html", "0a4f113b", a, sizeof a));
    CHECK(strstr(a, "6629fae49393a05397450978507c4ef1") != NULL);
    CHECK(!syncn_sip_digest("Digest realm=\"r\", nonce=\"n\", algorithm=SHA-256", "u", "p", "M", "u", "c", a, sizeof a));

    const char *m = "INVITE sip:101@h SIP/2.0\r\nv: SIP/2.0/UDP a;branch=1\r\nVia: SIP/2.0/UDP b\r\n"
                    "f: \"x;tag=no\" <sip:100@h;tag=no>;tag=yes\r\nCall-ID: abc\r\n\r\nbody";
    char v[128], p[64];
    CHECK_EQ_INT(syncn_sip_status(m), 0);
    CHECK_EQ_INT(syncn_sip_status("SIP/2.0 407 Auth\r\n\r\n"), 407);
    syncn_sip_method(m, v, sizeof v);
    CHECK(!strcmp(v, "INVITE"));
    CHECK(syncn_sip_header(m, "Via", 1, v, sizeof v) && !strcmp(v, "SIP/2.0/UDP b"));
    CHECK(!syncn_sip_header(m, "Contact", 0, v, sizeof v));
    CHECK(syncn_sip_header(m, "From", 0, v, sizeof v));
    syncn_sip_param(v, "tag", p, sizeof p);
    CHECK(!strcmp(p, "yes"));
    syncn_sip_uri(v, p, sizeof p);
    CHECK(!strcmp(p, "sip:100@h;tag=no"));
    CHECK(!strcmp(syncn_sip_body(m), "body"));

    syncn_sdp s;
    CHECK(syncn_sdp_parse("v=0\r\nc=IN IP4 10.0.0.9\r\nm=audio 4000 RTP/AVP 0 8 101\r\n"
                          "a=rtpmap:101 telephone-event/8000\r\nm=video 4002 RTP/AVP 99\r\n"
                          "a=rtpmap:99 H264/90000\r\na=fmtp:99 packetization-mode=1;sprop-parameter-sets=Z0IAHg==,aM48gA==\r\n", &s));
    CHECK(!strcmp(s.addr, "10.0.0.9"));
    CHECK_EQ_INT(s.audio_pt, 8);
    CHECK_EQ_INT(s.dtmf_pt, 101);
    CHECK_EQ_INT(s.video_port, 4002);
    CHECK_EQ_INT(s.video_pt, 99);
    uint8_t sets[64];
    const size_t n = syncn_sdp_sprop(s.video_fmtp, sets, sizeof sets);
    CHECK_EQ_INT(n, 16);
    CHECK_EQ_MEM(sets, "\0\0\0\1\x67\x42\x00\x1e\0\0\0\1\x68\xce\x3c\x80", 16);
    char out[1500];
    CHECK(syncn_sdp_build(&s, "1.2.3.4", 42000, 42002, 1, out, sizeof out) > 0);
    CHECK(strstr(out, "m=audio 42000 ") && strstr(out, "m=video 42002 RTP/AVP 99"));
    CHECK(syncn_sdp_parse("v=0\r\nc=IN IP4 1.1.1.1\r\nm=audio 4000 RTP/AVP 0\r\n", &s) && s.audio_pt == 0 && s.dtmf_pt == -1 && !s.video_port);
    CHECK(!syncn_sdp_parse("v=0\r\nc=IN IP4 1.1.1.1\r\nm=audio 4000 RTP/AVP 9\r\na=rtpmap:9 G722/8000\r\n", &s));

    CHECK_EQ_INT(syncn_ulaw_to_alaw(0xff), 0xd5);
    CHECK_EQ_INT(syncn_alaw_to_ulaw(0xd5), 0xfe);   /* +8, the smallest step */

    syncn_h264_rtp u;
    memset(&u, 0, sizeof u);
    g_nals = 0;
    syncn_h264_rtp_feed(&u, 65534, (const uint8_t *)"\x78\0\2\x67\x01\0\2\x68\x02", 9, take_nal, NULL);
    CHECK_EQ_INT(g_nals, 2);
    CHECK_EQ_MEM(g_nal, "\0\0\0\1\x68\x02", 6);
    syncn_h264_rtp_feed(&u, 65535, (const uint8_t *)"\x7c\x85" "ab", 4, take_nal, NULL);
    syncn_h264_rtp_feed(&u, 0,     (const uint8_t *)"\x7c\x05" "cd", 4, take_nal, NULL);
    syncn_h264_rtp_feed(&u, 1,     (const uint8_t *)"\x7c\x45" "ef", 4, take_nal, NULL);
    CHECK_EQ_INT(g_nals, 3);
    CHECK_EQ_INT(g_nal_len, 11);
    CHECK_EQ_MEM(g_nal, "\0\0\0\1\x65" "abcdef", 11);
    CHECK(!u.lost);
    /* A hole in the middle: the picture is dropped, not joined wrongly. */
    syncn_h264_rtp_feed(&u, 2, (const uint8_t *)"\x7c\x85" "ab", 4, take_nal, NULL);
    syncn_h264_rtp_feed(&u, 4, (const uint8_t *)"\x7c\x45" "ef", 4, take_nal, NULL);
    CHECK_EQ_INT(g_nals, 3);
    CHECK(u.lost);
    syncn_h264_rtp_free(&u);

    int pt; uint16_t seq; uint32_t ssrc; const uint8_t *pl; size_t pln;
    CHECK(!syncn_rtp_parse((const uint8_t *)"\x80\x08", 2, &pt, &seq, &ssrc, &pl, &pln));
    CHECK(syncn_rtp_parse((const uint8_t *)"\xb1\x88\0\7\0\0\0\0\0\0\0\1" "CCCC" "\0\0\0\1" "XXXX" "hi\0\2", 28, &pt, &seq, &ssrc, &pl, &pln));
    CHECK(pt == 8 && seq == 7 && ssrc == 1 && pln == 2 && !memcmp(pl, "hi", 2));
}

/* ------------------------------------------------------------ the server --- */

#define PASSWORD "s3cret"
static int  g_sip = -1, g_rtp = -1, g_vid = -1;
static struct sockaddr_in g_peer;          /* the panel's phone            */
static int  g_rtp_port, g_vid_port;
static char g_msg[20000];

static int loop_udp(int *port)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr = { htonl(INADDR_LOOPBACK) } };
    socklen_t l = sizeof a;
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || getsockname(fd, (struct sockaddr *)&a, &l)) return -1;
    *port = ntohs(a.sin_port);
    return fd;
}

/* The next SIP message starting with `want`; others are skipped. */
static bool expect(const char *want, int ms)
{
    const uint64_t end = syncn_now_ms() + (uint64_t)ms;
    for (;;) {
        const int64_t left = (int64_t)(end - syncn_now_ms());
        struct pollfd p = { .fd = g_sip, .events = POLLIN };
        if (left <= 0 || poll(&p, 1, (int)left) <= 0) return false;
        struct sockaddr_in from;
        socklen_t l = sizeof from;
        const ssize_t n = recvfrom(g_sip, g_msg, sizeof g_msg - 1, 0, (struct sockaddr *)&from, &l);
        if (n <= 0) continue;
        g_msg[n] = '\0';
        g_peer = from;
        if (!strncmp(g_msg, want, strlen(want))) return true;
    }
}

static void tell(const char *msg)
{
    sendto(g_sip, msg, strlen(msg), 0, (struct sockaddr *)&g_peer, sizeof g_peer);
}

static void reply(int code, const char *extra, const char *body)
{
    char o[4096], via[256], from[256], to[256], id[256], cs[64], tag[64];
    syncn_sip_header(g_msg, "Via", 0, via, sizeof via);
    syncn_sip_header(g_msg, "From", 0, from, sizeof from);
    syncn_sip_header(g_msg, "To", 0, to, sizeof to);
    syncn_sip_header(g_msg, "Call-ID", 0, id, sizeof id);
    syncn_sip_header(g_msg, "CSeq", 0, cs, sizeof cs);
    syncn_sip_param(to, "tag", tag, sizeof tag);
    snprintf(o, sizeof o, "SIP/2.0 %d X\r\nVia: %s\r\nFrom: %s\r\nTo: %s%s\r\nCall-ID: %s\r\nCSeq: %s\r\n"
             "Contact: <sip:asterisk@127.0.0.1>\r\n%sContent-Length: %zu\r\n\r\n%s",
             code, via, from, to, tag[0] ? "" : ";tag=srv", id, cs, extra, strlen(body), body);
    tell(o);
}

static void sdp_text(char *o, size_t cap)
{
    snprintf(o, cap, "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
             "m=audio %d RTP/AVP 8 0 101\r\na=rtpmap:101 telephone-event/8000\r\n"
             "m=video %d RTP/AVP 99\r\na=rtpmap:99 H264/90000\r\na=fmtp:99 packetization-mode=1\r\n",
             g_rtp_port, g_vid_port);
}

static void request(const char *method, const char *id, const char *cs, const char *totag, const char *body)
{
    char o[4096];
    snprintf(o, sizeof o, "%s sip:101@127.0.0.1 SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK%s\r\n"
             "From: <sip:100@127.0.0.1>;tag=door\r\nTo: <sip:101@127.0.0.1>%s%s\r\nCall-ID: %s\r\nCSeq: %s\r\n"
             "Contact: <sip:asterisk@127.0.0.1>\r\nContent-Length: %zu\r\n\r\n%s",
             method, id, totag[0] ? ";tag=" : "", totag, id, cs, strlen(body), body);
    tell(o);
}

/* Reads one frame from the call's socket. -2 closed, -1 nothing in time. */
static int link_frame_in(int fd, uint8_t *p, size_t cap, size_t *len)
{
    uint8_t h[SYNCN_FRAME_HEADER_SIZE];
    struct pollfd q = { .fd = fd, .events = POLLIN };
    if (poll(&q, 1, 2000) <= 0) return -1;
    if (recv(fd, h, sizeof h, MSG_WAITALL) != (ssize_t)sizeof h) return -2;
    const int ch = h[0];
    const uint32_t n = h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
    if (n > cap || recv(fd, p, n, MSG_WAITALL) != (ssize_t)n) return -2;
    *len = n;
    return ch;
}

static bool link_command(int fd, const char *name)
{
    uint8_t b[8192];
    size_t n;
    int ch;
    while ((ch = link_frame_in(fd, b, sizeof b - 1, &n)) >= 0) {
        if (ch != SYNCN_CH_CONTROL) continue;
        b[n] = '\0';
        return strstr((char *)b, name) != NULL;
    }
    return false;
}

static void link_send(int fd, syncn_outbound_cmd cmd)
{
    uint8_t b[128];
    const size_t n = syncn_command_frame(cmd, b, sizeof b);
    CHECK(send(fd, b, n, MSG_NOSIGNAL) == (ssize_t)n);
}

static int incoming(syncn_sip *s)
{
    struct pollfd p = { .fd = syncn_sip_incoming_fd(s), .events = POLLIN };
    return poll(&p, 1, 2000) > 0 ? syncn_sip_take_incoming(s) : -1;
}

static void media_to_panel(int fd, int port, const uint8_t *p, size_t n)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr = { htonl(INADDR_LOOPBACK) } };
    sendto(fd, p, n, 0, (struct sockaddr *)&a, sizeof a);
}

static void video(int port, uint8_t seq, int ts, bool marker, const char *nal, size_t n)
{
    uint8_t p[64] = { 0x80, (uint8_t)(99 | (marker ? 0x80 : 0)), 0, seq, 0, 0, (uint8_t)(ts >> 8), (uint8_t)ts, 0, 0, 0, 5 };
    memcpy(p + 12, nal, n);
    media_to_panel(g_vid, port, p, 12 + n);
}

/* True once an end-of-digit packet for "1" arrived on the sound stream. */
static bool digit_one(void)
{
    uint8_t b[400];
    const uint64_t end = syncn_now_ms() + 3000;
    while (syncn_now_ms() < end) {
        struct pollfd p = { .fd = g_rtp, .events = POLLIN };
        if (poll(&p, 1, 200) <= 0) continue;
        const ssize_t n = recv(g_rtp, b, sizeof b, 0);
        if (n == 16 && (b[1] & 0x7f) == 101 && b[12] == 1 && (b[13] & 0x80)) return true;
    }
    return false;
}

static void call_tests(void)
{
    SUITE("sip: whole calls against a server");
    int port;
    g_sip = loop_udp(&port);
    g_rtp = loop_udp(&g_rtp_port);
    g_vid = loop_udp(&g_vid_port);
    CHECK(g_sip >= 0 && g_rtp >= 0 && g_vid >= 0);

    syncn_sip_config c = { .server = "127.0.0.1", .port = port, .user = "101",
                           .password = PASSWORD, .door = "100", .unlock_digits = "1" };
    syncn_sip *s = syncn_sip_start(&c);
    CHECK(s != NULL);
    if (!s) return;

    /* Login */
    CHECK(expect("REGISTER ", 2000));
    CHECK(syncn_sip_dial(s) == -1);
    reply(401, "WWW-Authenticate: Digest realm=\"asterisk\",nonce=\"n1\",algorithm=MD5,qop=\"auth\"\r\n", "");
    CHECK(expect("REGISTER ", 2000));
    CHECK(strstr(g_msg, "Authorization: Digest") && !strstr(g_msg, PASSWORD));
    reply(200, "", "");
    for (int i = 0; i < 100 && !syncn_sip_registered(s); i++) usleep(10000);
    CHECK(syncn_sip_registered(s));

    char sdp[1024], tag[64], to[256];
    uint8_t b[8192];
    size_t n = 0;
    syncn_sdp mine;
    sdp_text(sdp, sizeof sdp);

    /* The door rings, is answered, both sides talk, it unlocks, it hangs up. */
    request("INVITE", "in1", "7 INVITE", "", sdp);
    CHECK(expect("SIP/2.0 180", 2000));
    int link = incoming(s);
    CHECK(link >= 0);
    CHECK(link_command(link, "call"));
    /* The picture comes while it still rings; the visitor's sound does not. */
    CHECK(expect("SIP/2.0 183", 2000));
    CHECK(syncn_sdp_parse(syncn_sip_body(g_msg), &mine));
    const int early_audio = mine.audio_port, early_video = mine.video_port;
    uint8_t hush[172] = { 0x80, 8, 0, 0 };
    media_to_panel(g_rtp, mine.audio_port, hush, sizeof hush);
    usleep(50000);
    video(mine.video_port, 0, 50, true, "\x65\x77", 2);
    CHECK(link_frame_in(link, b, sizeof b, &n) == SYNCN_CH_VIDEO && n == 6);
    link_send(link, SYNCN_OUT_ANSWER_PLAIN);
    CHECK(expect("SIP/2.0 200", 2000));
    CHECK(syncn_sdp_parse(syncn_sip_body(g_msg), &mine));
    CHECK(mine.audio_pt == 8 && mine.video_pt == 99 && mine.dtmf_pt == 101);
    CHECK(mine.audio_port == early_audio && mine.video_port == early_video);
    syncn_sip_header(g_msg, "To", 0, to, sizeof to);
    syncn_sip_param(to, "tag", tag, sizeof tag);
    CHECK(tag[0] != '\0');
    CHECK(expect("SIP/2.0 200", 2000));                     /* repeated until the ACK */
    request("ACK", "in1", "7 ACK", tag, "");

    uint8_t rtp[172] = { 0x80, 8, 0, 1 };
    memset(rtp + 12, 0x99, 160);
    media_to_panel(g_rtp, mine.audio_port, rtp, sizeof rtp);
    CHECK_EQ_INT(link_frame_in(link, b, sizeof b, &n), SYNCN_CH_AUDIO);
    CHECK(n == 160 && b[0] == 0x99);
    /* Headers and two slices of one picture reach the decoder as one frame. */
    video(mine.video_port, 1, 100, false, "\x67\x42", 2);
    video(mine.video_port, 2, 100, false, "\x68\xce", 2);
    video(mine.video_port, 3, 100, false, "\x65\x88", 2);
    video(mine.video_port, 4, 100, true,  "\x65\x11", 2);
    CHECK_EQ_INT(link_frame_in(link, b, sizeof b, &n), SYNCN_CH_VIDEO);
    CHECK_EQ_INT(n, 24);
    CHECK_EQ_MEM(b, "\0\0\0\1\x67\x42\0\0\0\1\x68\xce\0\0\0\1\x65\x88\0\0\0\1\x65\x11", 24);
    /* A door that marks every slice: noticed once, then cut by its clock. */
    video(mine.video_port, 5, 200, true, "\x41\x01", 2);
    video(mine.video_port, 6, 200, true, "\x41\x02", 2);
    video(mine.video_port, 7, 300, true, "\x41\x03", 2);
    video(mine.video_port, 8, 300, true, "\x41\x04", 2);
    video(mine.video_port, 9, 400, true, "\x41\x05", 2);
    CHECK(link_frame_in(link, b, sizeof b, &n) == SYNCN_CH_VIDEO && n == 6);
    CHECK(link_frame_in(link, b, sizeof b, &n) == SYNCN_CH_VIDEO && n == 6);
    CHECK(link_frame_in(link, b, sizeof b, &n) == SYNCN_CH_VIDEO && n == 12);
    CHECK_EQ_MEM(b, "\0\0\0\1\x41\x03\0\0\0\1\x41\x04", 12);

    uint8_t f[SYNCN_FRAME_HEADER_SIZE + 160];
    syncn_frame_write_header(f, SYNCN_CH_AUDIO, 160);
    memset(f + SYNCN_FRAME_HEADER_SIZE, 0x5a, 160);
    CHECK(send(link, f, sizeof f, 0) == (ssize_t)sizeof f);
    struct pollfd p = { .fd = g_rtp, .events = POLLIN };
    CHECK(poll(&p, 1, 2000) > 0);
    CHECK_EQ_INT(recv(g_rtp, b, sizeof b, 0), 172);
    CHECK((b[1] & 0x7f) == 8 && b[12] == 0x5a && b[171] == 0x5a);

    link_send(link, SYNCN_OUT_OPEN_DOOR);
    CHECK(digit_one());
    request("BYE", "in1", "8 BYE", tag, "");
    CHECK(expect("SIP/2.0 200", 2000));
    CHECK(link_command(link, "hangup"));
    close(link);

    /* The visitor walks away. */
    request("INVITE", "in2", "1 INVITE", "", sdp);
    CHECK(expect("SIP/2.0 180", 2000));
    link = incoming(s);
    CHECK(link_command(link, "call"));
    request("CANCEL", "in2", "1 CANCEL", "", "");
    CHECK(expect("SIP/2.0 487", 2000));
    request("ACK", "in2", "1 ACK", "x", "");
    CHECK(link_command(link, "hangup"));
    close(link);

    /* Declined, and busy. */
    request("INVITE", "in3", "1 INVITE", "", sdp);
    link = incoming(s);
    CHECK(link >= 0);
    link_send(link, SYNCN_OUT_HANGUP);
    CHECK(expect("SIP/2.0 603", 2000));
    request("ACK", "in3", "1 ACK", "x", "");
    close(link);
    request("INVITE", "in4", "1 INVITE", "", sdp);
    link = incoming(s);
    link_send(link, SYNCN_OUT_DEVICE_BUSY);
    CHECK(expect("SIP/2.0 486", 2000));
    request("ACK", "in4", "1 ACK", "x", "");
    close(link);

    /* We call the door; the server asks for the password; we hang up. */
    link = syncn_sip_dial(s);
    CHECK(link >= 0);
    CHECK(expect("INVITE sip:100@", 2000));
    reply(401, "WWW-Authenticate: Digest realm=\"asterisk\",nonce=\"n2\",algorithm=MD5,qop=\"auth\"\r\n", "");
    CHECK(expect("ACK ", 2000));
    CHECK(expect("INVITE sip:100@", 2000));
    CHECK(strstr(g_msg, "Authorization: Digest") != NULL);
    CHECK(syncn_sdp_parse(syncn_sip_body(g_msg), &mine) && mine.video_port);
    reply(180, "", "");
    reply(200, "Content-Type: application/sdp\r\n", sdp);
    CHECK(expect("ACK ", 2000));
    media_to_panel(g_rtp, mine.audio_port, rtp, sizeof rtp);
    CHECK_EQ_INT(link_frame_in(link, b, sizeof b, &n), SYNCN_CH_AUDIO);
    close(link);
    CHECK(expect("BYE ", 2000));
    reply(200, "", "");

    /* Hung up before the door answered. */
    link = syncn_sip_dial(s);
    CHECK(expect("INVITE sip:100@", 2000));
    char invite[sizeof g_msg];
    memcpy(invite, g_msg, sizeof invite);
    reply(180, "", "");
    usleep(50000);
    close(link);
    CHECK(expect("CANCEL ", 2000));
    reply(200, "", "");
    memcpy(g_msg, invite, sizeof invite);
    reply(487, "", "");
    CHECK(expect("ACK ", 2000));

    /* The door is offline: the call layer sees its socket close. */
    link = syncn_sip_dial(s);
    CHECK(expect("INVITE sip:100@", 2000));
    reply(480, "", "");
    CHECK(link_command(link, "hangup"));
    close(link);

    /* Unlock with no call on. */
    CHECK(syncn_sip_unlock(s));
    CHECK(expect("INVITE sip:100@", 2000));
    reply(200, "Content-Type: application/sdp\r\n", sdp);
    CHECK(digit_one());
    CHECK(expect("BYE ", 3000));
    reply(200, "", "");

    syncn_sip_stop(s);
    close(g_sip); close(g_rtp); close(g_vid);
}

static void *run_call(void *c)
{
    syncn_call_run(c, false);
    return NULL;
}

static bool becomes(syncn_call *c, syncn_call_state want)
{
    for (int i = 0; i < 300 && syncn_call_get_state(c) != want; i++) usleep(10000);
    if (syncn_call_get_state(c) != want) printf("    state is %s\n", syncn_call_state_name(syncn_call_get_state(c)));
    return syncn_call_get_state(c) == want;
}

/* The same server, now behind the real call layer: [door] type = sip | both. */
static void call_layer_tests(const char *type)
{
    char name[64], secrets[64], ipc[64], sdp[1024], to[256], tag[64];
    snprintf(name, sizeof name, "sip: the call layer, [door] type = %s", type);
    SUITE(name);
    int port, other;
    g_sip = loop_udp(&port);
    g_rtp = loop_udp(&g_rtp_port);
    g_vid = loop_udp(&g_vid_port);
    close(loop_udp(&other));
    sdp_text(sdp, sizeof sdp);
    snprintf(secrets, sizeof secrets, "/tmp/syncn-sip-%d.secrets", (int)getpid());
    snprintf(ipc, sizeof ipc, "/tmp/syncn-sip-%d.sock", (int)getpid());
    setenv("SYNCN_IPC_PATH", ipc, 1);
    syncn_config cfg;
    syncn_config_defaults(&cfg);
    CHECK(!strcmp(cfg.door_type, "direct"));
    snprintf(cfg.door_type, sizeof cfg.door_type, "%s", type);
    snprintf(cfg.sip_secrets, sizeof cfg.sip_secrets, "%s", secrets);
    snprintf(cfg.video_present, sizeof cfg.video_present, "none");
    cfg.sip_port = port;
    cfg.listen_port = other;
    cfg.ring = false;
    cfg.video_idle_preview = false;
    cfg.panels_enabled = false;
    syncn_call *c = syncn_call_create(&cfg);
    CHECK(c != NULL);
    if (!c) return;
    pthread_t th;
    pthread_create(&th, NULL, run_call, c);

    /* The old door's port is open only while both kinds are allowed. */
    const int t = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)other),
                             .sin_addr = { htonl(INADDR_LOOPBACK) } };
    CHECK((connect(t, (struct sockaddr *)&a, sizeof a) == 0) == !strcmp(type, "both"));
    close(t);

    /* On a new panel the password file comes after the daemon. */
    CHECK(!expect("REGISTER ", 200));
    FILE *f = fopen(secrets, "w");
    CHECK(f != NULL);
    if (f) {
        fputs("DOOR_PASSWORD=other\nPANEL_PASSWORD=" PASSWORD "\n", f);
        fclose(f);
    }
    CHECK(expect("REGISTER ", 7000));
    reply(200, "", "");
    usleep(300000);

    /* Look at the door, then the bell rings during it: the call wins. */
    CHECK(syncn_call_preview(c));
    CHECK(expect("INVITE sip:100@", 2000));
    reply(200, "Content-Type: application/sdp\r\n", sdp);
    CHECK(expect("ACK ", 2000));
    CHECK(becomes(c, SYNCN_CALL_PREVIEW));
    request("INVITE", "cl1", "1 INVITE", "", sdp);
    CHECK(expect("BYE ", 2000));
    reply(200, "", "");
    CHECK(becomes(c, SYNCN_CALL_RINGING));
    syncn_call_answer(c);
    CHECK(expect("SIP/2.0 200", 2000));
    syncn_sip_header(g_msg, "To", 0, to, sizeof to);
    syncn_sip_param(to, "tag", tag, sizeof tag);
    request("ACK", "cl1", "1 ACK", tag, "");
    CHECK(becomes(c, SYNCN_CALL_CONNECTED));

    /* A second caller is told we are busy, and our call goes on. */
    request("INVITE", "cl2", "1 INVITE", "", sdp);
    CHECK(expect("SIP/2.0 486", 2000));
    request("ACK", "cl2", "1 ACK", "x", "");
    CHECK(syncn_call_get_state(c) == SYNCN_CALL_CONNECTED);

    syncn_call_unlock(c);
    CHECK(digit_one());
    syncn_call_hangup(c);
    CHECK(expect("BYE ", 2000));
    reply(200, "", "");
    CHECK(becomes(c, SYNCN_CALL_IDLE));

    /* The visitor gives up. */
    request("INVITE", "cl3", "1 INVITE", "", sdp);
    CHECK(becomes(c, SYNCN_CALL_RINGING));
    request("CANCEL", "cl3", "1 CANCEL", "", "");
    CHECK(expect("SIP/2.0 487", 2000));
    request("ACK", "cl3", "1 ACK", "x", "");
    CHECK(becomes(c, SYNCN_CALL_IDLE));

    /* Unlock from idle, and a call to the door it does not take. */
    syncn_call_unlock(c);
    CHECK(expect("INVITE sip:100@", 2000));
    reply(200, "Content-Type: application/sdp\r\n", sdp);
    CHECK(digit_one());
    CHECK(expect("BYE ", 3000));
    reply(200, "", "");
    CHECK(syncn_call_dial(c));
    CHECK(expect("INVITE sip:100@", 2000));
    reply(480, "", "");
    CHECK(expect("ACK ", 2000));
    CHECK(becomes(c, SYNCN_CALL_IDLE));

    syncn_call_stop(c);
    pthread_join(th, NULL);
    syncn_call_destroy(c);
    unsetenv("SYNCN_IPC_PATH");
    unlink(secrets);
    close(g_sip); close(g_rtp); close(g_vid);
}

void suite_sip_proto(void)
{
    proto_tests();
    call_tests();
    call_layer_tests("sip");
    call_layer_tests("both");
}
