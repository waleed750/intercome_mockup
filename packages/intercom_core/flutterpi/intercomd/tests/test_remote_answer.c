#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "test.h"

#include "syncn/audio.h"
#include "syncn/call.h"
#include "syncn/config.h"
#include "syncn/ipc.h"
#include "syncn/ringer.h"
#include "syncn/talkbuf.h"
#include "syncn/util.h"
#include "syncn/video.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/*
 * One answerer per call.
 *
 * A ringing call may be answered on the panel or remotely, never both. These
 * tests drive the real call state machine, the real IPC socket and the real
 * door protocol over loopback; only ALSA, the ringer and the video pipeline
 * are faked, because none of them is what this rule is about.
 *
 * The fake microphone has a deliberately distinctive pattern (0x11). If it is
 * ever seen at the door after a remote answer, the panel microphone leaked
 * into a call it does not own. Remote frames use 0x5A; silence is 0xD5.
 */

#define CAPTURE_BYTE 0x11
#define REMOTE_BYTE  0x5A
#define DOOR_AUDIO_BYTE 0x99
#define PANEL_AUDIO_BYTE 0x77

/* ------------------------------------------------------------- fake audio --- */

static struct {
    pthread_mutex_t mu;
    pthread_t       th;
    bool            thread_started;
    bool            running;
    bool            muted;
    syncn_audio_uplink_cb cb;
    void           *user;
    uint8_t         capture[SYNCN_IPC_AUDIO_BYTES];
    atomic_int      downlink_frames;
} FA = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void *fake_audio_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&FA.mu);
        const bool running = FA.running;
        syncn_audio_uplink_cb cb = FA.cb;
        void *user = FA.user;
        uint8_t frame[SYNCN_IPC_AUDIO_BYTES];
        memcpy(frame, FA.capture, sizeof frame);
        pthread_mutex_unlock(&FA.mu);
        if (!running)
            break;
        if (cb)
            cb(frame, sizeof frame, user);

        struct timespec ts = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

syncn_audio *syncn_audio_start(const syncn_audio_config *cfg,
                               syncn_audio_uplink_cb cb, void *user)
{
    (void)cfg;
    pthread_mutex_lock(&FA.mu);
    FA.cb = cb;
    FA.user = user;
    memset(FA.capture, CAPTURE_BYTE, sizeof FA.capture);
    FA.running = true;
    FA.muted = false;
    atomic_store(&FA.downlink_frames, 0);
    if (!FA.thread_started) {
        pthread_create(&FA.th, NULL, fake_audio_thread, NULL);
        FA.thread_started = true;
    }
    pthread_mutex_unlock(&FA.mu);
    return (syncn_audio *)&FA;
}

void syncn_audio_stop(syncn_audio *a)
{
    (void)a;
    pthread_mutex_lock(&FA.mu);
    const bool was_running = FA.running;
    FA.running = false;
    pthread_mutex_unlock(&FA.mu);
    if (was_running && FA.thread_started) {
        pthread_join(FA.th, NULL);
        FA.thread_started = false;
    }
}

void syncn_audio_push_downlink(syncn_audio *a, const uint8_t *alaw, size_t len)
{
    (void)a;
    (void)alaw;
    (void)len;
    atomic_fetch_add(&FA.downlink_frames, 1);
}

bool syncn_audio_running(const syncn_audio *a)
{
    (void)a;
    pthread_mutex_lock(&FA.mu);
    const bool running = FA.running;
    pthread_mutex_unlock(&FA.mu);
    return running;
}

void syncn_audio_set_mute(syncn_audio *a, bool muted)
{
    (void)a;
    pthread_mutex_lock(&FA.mu);
    FA.muted = muted;
    pthread_mutex_unlock(&FA.mu);
}

bool syncn_audio_muted(const syncn_audio *a)
{
    (void)a;
    pthread_mutex_lock(&FA.mu);
    const bool muted = FA.muted;
    pthread_mutex_unlock(&FA.mu);
    return muted;
}

void syncn_audio_get_stats(const syncn_audio *a, syncn_audio_stats *out)
{
    (void)a;
    memset(out, 0, sizeof *out);
}

void syncn_audio_config_defaults(syncn_audio_config *cfg)
{
    memset(cfg, 0, sizeof *cfg);
}

const char *syncn_denoise_name(syncn_denoise_mode m) { (void)m; return "off"; }
syncn_denoise_mode syncn_denoise_from_name(const char *n) { (void)n; return SYNCN_DENOISE_OFF; }
const char *syncn_duplex_name(syncn_duplex_mode m) { (void)m; return "full"; }
syncn_duplex_mode syncn_duplex_from_name(const char *n) { (void)n; return SYNCN_DUPLEX_FULL; }
const char *syncn_aec_backend_name(syncn_aec_backend b) { (void)b; return "none"; }
syncn_aec_backend syncn_aec_backend_from_name(const char *n) { (void)n; return SYNCN_AEC_NONE; }

/* ----------------------------------------------------------- fake ringer --- */

bool syncn_ringer_start(const char *device, float gain_db) { (void)device; (void)gain_db; return true; }
void syncn_ringer_stop(void) { }
bool syncn_ringer_active(void) { return false; }

/* ------------------------------------------------------------ fake video --- */

bool syncn_video_available(void) { return false; }
const char *syncn_video_unavailable_reason(void) { return "test build"; }
syncn_video *syncn_video_create(const syncn_video_config *cfg,
                                syncn_video_sink sink,
                                syncn_video_reset_cb on_reset, void *user)
{
    (void)cfg; (void)sink; (void)on_reset; (void)user;
    return NULL;
}
void syncn_video_destroy(syncn_video *v) { (void)v; }
void syncn_video_feed(syncn_video *v, const uint8_t *payload, size_t len) { (void)v; (void)payload; (void)len; }
unsigned syncn_video_pump(syncn_video *v) { (void)v; return 0; }
bool syncn_video_recycle(syncn_video *v, uint64_t id) { (void)v; (void)id; return false; }
void syncn_video_consumer_gone(syncn_video *v) { (void)v; }
void syncn_video_reset(syncn_video *v) { (void)v; }
void syncn_video_format_stats(const syncn_video *v, char *out, size_t cap)
{
    (void)v;
    if (out && cap)
        out[0] = '\0';
}

/* ------------------------------------------------------------- fake door --- */

#define DOOR_MAX_AUDIO   8192
#define DOOR_MAX_CONTROL 64

typedef struct {
    int             fd;
    pthread_t       th;
    pthread_mutex_t mu;
    bool            stop;
    int             naudio;
    uint8_t         audio[DOOR_MAX_AUDIO][SYNCN_IPC_AUDIO_BYTES];
    int             ncontrol;
    char            control[DOOR_MAX_CONTROL][160];
} door;

static ssize_t read_exact(int fd, void *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        const ssize_t r = recv(fd, (char *)buf + got, n - got, 0);
        if (r <= 0)
            return got ? (ssize_t)got : r;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static void *door_reader(void *arg)
{
    door *d = arg;
    for (;;) {
        pthread_mutex_lock(&d->mu);
        const bool stop = d->stop;
        pthread_mutex_unlock(&d->mu);
        if (stop)
            break;

        uint8_t hdr[8];
        if (read_exact(d->fd, hdr, sizeof hdr) != (ssize_t)sizeof hdr)
            break;
        const uint8_t marker = hdr[0];
        if (hdr[1] != marker || hdr[2] != marker || hdr[3] != marker)
            break;   /* a stream this test cannot resynchronise is a failure */
        const uint32_t len = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                             ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
        if (len > 65535)
            break;

        uint8_t payload[65535];
        if (len && read_exact(d->fd, payload, len) != (ssize_t)len)
            break;

        pthread_mutex_lock(&d->mu);
        if (marker == 0xCC && len == SYNCN_IPC_AUDIO_BYTES) {
            if (d->naudio < DOOR_MAX_AUDIO) {
                memcpy(d->audio[d->naudio], payload, SYNCN_IPC_AUDIO_BYTES);
                d->naudio++;
            }
        } else if (marker == 0xAA && d->ncontrol < DOOR_MAX_CONTROL) {
            const size_t n = len < sizeof d->control[0] - 1 ? len : sizeof d->control[0] - 1;
            memcpy(d->control[d->ncontrol], payload, n);
            d->control[d->ncontrol][n] = '\0';
            d->ncontrol++;
        }
        pthread_mutex_unlock(&d->mu);
    }
    return NULL;
}

static door *door_connect(int port)
{
    door *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    pthread_mutex_init(&d->mu, NULL);
    d->fd = -1;

    for (int attempt = 0; attempt < 100; attempt++) {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = { .sin_family = AF_INET,
                                 .sin_port = htons((uint16_t)port) };
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
            d->fd = fd;
            break;
        }
        close(fd);
        usleep(20000);
    }
    if (d->fd < 0) {
        pthread_mutex_destroy(&d->mu);
        free(d);
        return NULL;
    }
    pthread_create(&d->th, NULL, door_reader, d);
    return d;
}

typedef struct {
    int  listen_fd;
    int  port;
    door *accepted;
    pthread_t th;
} door_srv;

static void *door_accept_thread(void *arg)
{
    door_srv *s = arg;
    const int fd = accept(s->listen_fd, NULL, NULL);
    if (fd >= 0) {
        door *d = calloc(1, sizeof *d);
        if (d) {
            pthread_mutex_init(&d->mu, NULL);
            d->fd = fd;
            pthread_create(&d->th, NULL, door_reader, d);
            s->accepted = d;
        } else {
            close(fd);
        }
    }
    return NULL;
}

static bool door_srv_start(door_srv *s)
{
    memset(s, 0, sizeof *s);
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0)
        return false;
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = 0,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(s->listen_fd, (struct sockaddr *)&a, sizeof a) != 0 ||
        listen(s->listen_fd, 4) != 0) {
        close(s->listen_fd);
        s->listen_fd = -1;
        return false;
    }
    socklen_t len = sizeof a;
    getsockname(s->listen_fd, (struct sockaddr *)&a, &len);
    s->port = ntohs(a.sin_port);
    pthread_create(&s->th, NULL, door_accept_thread, s);
    return true;
}

static door *door_srv_wait(door_srv *s)
{
    pthread_join(s->th, NULL);
    close(s->listen_fd);
    s->listen_fd = -1;
    return s->accepted;
}

static void door_send_control(door *d, const char *json)
{
    const size_t len = strlen(json);
    uint8_t buf[8 + 256];
    if (len > sizeof buf - 8)
        return;
    memset(buf, 0xAA, 4);
    buf[4] = (uint8_t)(len & 0xFF);
    buf[5] = (uint8_t)((len >> 8) & 0xFF);
    buf[6] = (uint8_t)((len >> 16) & 0xFF);
    buf[7] = (uint8_t)((len >> 24) & 0xFF);
    memcpy(buf + 8, json, len);
    send(d->fd, buf, 8 + len, MSG_NOSIGNAL);
}

static void door_send_audio(door *d, uint8_t value)
{
    uint8_t frame[SYNCN_IPC_AUDIO_BYTES];
    memset(frame, value, sizeof frame);
    uint8_t buf[8 + SYNCN_IPC_AUDIO_BYTES];
    memset(buf, 0xCC, 4);
    const uint32_t len = SYNCN_IPC_AUDIO_BYTES;
    buf[4] = (uint8_t)(len & 0xFF);
    buf[5] = (uint8_t)((len >> 8) & 0xFF);
    buf[6] = (uint8_t)((len >> 16) & 0xFF);
    buf[7] = (uint8_t)((len >> 24) & 0xFF);
    memcpy(buf + 8, frame, sizeof frame);
    send(d->fd, buf, sizeof buf, MSG_NOSIGNAL);
}

static int door_audio_count(door *d)
{
    pthread_mutex_lock(&d->mu);
    const int n = d->naudio;
    pthread_mutex_unlock(&d->mu);
    return n;
}

/* True when every uplink frame is the all-silence frame or the all-remote one. */
static bool door_audio_only_silence_or_remote(door *d)
{
    bool ok = true;
    pthread_mutex_lock(&d->mu);
    for (int i = 0; i < d->naudio && ok; i++) {
        bool silence = true, remote = true;
        for (int k = 0; k < SYNCN_IPC_AUDIO_BYTES; k++) {
            if (d->audio[i][k] != 0xD5) silence = false;
            if (d->audio[i][k] != REMOTE_BYTE) remote = false;
        }
        if (!silence && !remote)
            ok = false;
    }
    pthread_mutex_unlock(&d->mu);
    return ok;
}

/* True when at least one whole uplink frame is made of `value`. */
static bool door_saw_audio(door *d, uint8_t value)
{
    bool seen = false;
    pthread_mutex_lock(&d->mu);
    for (int i = 0; i < d->naudio && !seen; i++) {
        bool all = true;
        for (int k = 0; k < SYNCN_IPC_AUDIO_BYTES; k++)
            if (d->audio[i][k] != value) { all = false; break; }
        seen = all;
    }
    pthread_mutex_unlock(&d->mu);
    return seen;
}

static bool door_saw_control(door *d, const char *needle)
{
    bool seen = false;
    pthread_mutex_lock(&d->mu);
    for (int i = 0; i < d->ncontrol && !seen; i++)
        seen = strstr(d->control[i], needle) != NULL;
    pthread_mutex_unlock(&d->mu);
    return seen;
}

static void door_close(door *d)
{
    if (!d)
        return;
    pthread_mutex_lock(&d->mu);
    d->stop = true;
    pthread_mutex_unlock(&d->mu);
    shutdown(d->fd, SHUT_RDWR);
    pthread_join(d->th, NULL);
    close(d->fd);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

/* ---------------------------------------------------------- IPC test client --- */

typedef struct {
    int    fd;
    char   buf[65536];
    size_t len;
} ipc_rd;

static int ipc_connect(const char *path)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void ipc_say(int fd, const char *line)
{
    char buf[1024];
    const int n = snprintf(buf, sizeof buf, "%s\n", line);
    if (n > 0)
        send(fd, buf, (size_t)n, MSG_NOSIGNAL);
}

static bool ipc_line(ipc_rd *r, char *out, size_t cap, int ms)
{
    for (;;) {
        char *nl = memchr(r->buf, '\n', r->len);
        if (nl) {
            size_t n = (size_t)(nl - r->buf);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, r->buf, n);
            out[n] = '\0';
            const size_t used = (size_t)(nl - r->buf) + 1;
            memmove(r->buf, r->buf + used, r->len - used);
            r->len -= used;
            return true;
        }
        if (r->len == sizeof r->buf)
            return false;
        struct pollfd p = { .fd = r->fd, .events = POLLIN };
        if (poll(&p, 1, ms) <= 0)
            return false;
        const ssize_t n = recv(r->fd, r->buf + r->len,
                               sizeof r->buf - r->len, 0);
        if (n <= 0)
            return false;
        r->len += (size_t)n;
    }
}

static bool ipc_expect(ipc_rd *r, const char *needle, int ms)
{
    const uint64_t end = syncn_now_ms() + (uint64_t)ms;
    char line[1024];
    while (syncn_now_ms() <= end) {
        if (ipc_line(r, line, sizeof line, 50) && strstr(line, needle))
            return true;
    }
    return false;
}

/* True when one line contains both needles. State lines carry the state and
 * the answerer together, so two separate ipc_expect calls would consume the
 * line on the first match and then wait forever for the second. */
static bool ipc_expect_both(ipc_rd *r, const char *a, const char *b, int ms)
{
    const uint64_t end = syncn_now_ms() + (uint64_t)ms;
    char line[1024];
    while (syncn_now_ms() <= end) {
        if (ipc_line(r, line, sizeof line, 50) &&
            strstr(line, a) && strstr(line, b))
            return true;
    }
    return false;
}

/* Drain for `ms`; false if any line contained `needle`. */
static bool ipc_absent(ipc_rd *r, const char *needle, int ms)
{
    const uint64_t end = syncn_now_ms() + (uint64_t)ms;
    char line[1024];
    while (syncn_now_ms() <= end) {
        if (ipc_line(r, line, sizeof line, 30) && strstr(line, needle))
            return false;
    }
    return true;
}

static void ipc_close(int fd)
{
    if (fd >= 0)
        close(fd);
}

/* --------------------------------------------------------------- harness --- */

static int free_port(void)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = 0,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    bind(fd, (struct sockaddr *)&a, sizeof a);
    socklen_t len = sizeof a;
    getsockname(fd, (struct sockaddr *)&a, &len);
    close(fd);
    return ntohs(a.sin_port);
}

typedef struct {
    syncn_call *call;
    pthread_t   th;
    char        ipc_path[108];
    int         port;
} harness;

static void *call_thread(void *arg)
{
    syncn_call_run(arg, false);
    return NULL;
}

static bool harness_start_with_door_port(harness *h, int door_port)
{
    memset(h, 0, sizeof *h);
    h->port = free_port();
    snprintf(h->ipc_path, sizeof h->ipc_path, "/tmp/syncn-ra-%d.sock",
             (int)getpid());
    setenv("SYNCN_IPC_PATH", h->ipc_path, 1);

    syncn_config cfg;
    syncn_config_defaults(&cfg);
    cfg.listen_port = h->port;
    cfg.door_port   = door_port > 0 ? door_port : h->port;
    cfg.ring        = false;
    cfg.video_idle_preview = false;
    snprintf(cfg.video_present, sizeof cfg.video_present, "none");
    snprintf(cfg.door_address, sizeof cfg.door_address, "127.0.0.1");
    cfg.panels_enabled = false;

    h->call = syncn_call_create(&cfg);
    if (!h->call)
        return false;
    pthread_create(&h->th, NULL, call_thread, h->call);
    return true;
}

static bool harness_start(harness *h)
{
    return harness_start_with_door_port(h, 0);
}

static void harness_stop(harness *h)
{
    if (h->call) {
        syncn_call_stop(h->call);
        pthread_join(h->th, NULL);
        syncn_call_destroy(h->call);
        h->call = NULL;
    }
    unsetenv("SYNCN_IPC_PATH");
}

/* Answer a ringing call on the panel and wait for the state event. */
static void door_call(door *d)
{
    door_send_control(d, "{\"command\":\"Call\"}");
}

static void remote_frame_line(char *out, size_t cap, uint8_t value)
{
    uint8_t frame[SYNCN_IPC_AUDIO_BYTES];
    char b64[512];
    memset(frame, value, sizeof frame);
    syncn_b64_encode(frame, sizeof frame, b64, sizeof b64);
    snprintf(out, cap, "{\"cmd\":\"audio_in\",\"alaw\":\"%s\"}", b64);
}

/* ---------------------------------------------------------------- the suite --- */

void suite_remote_answer(void)
{
    SUITE("remote answer: refused when nothing is ringing, state unchanged");
    {
        harness h;
        CHECK(harness_start(&h));
        if (!h.call)
            return;

        const int remote_fd = ipc_connect(h.ipc_path);
        CHECK(remote_fd >= 0);
        ipc_rd remote = { .fd = remote_fd, .len = 0 };
        CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));   /* greeting */

        ipc_say(remote_fd, "{\"cmd\":\"answer_remote\"}");
        CHECK(ipc_expect(&remote, "\"event\":\"answer_refused\"", 1500));
        ipc_say(remote_fd, "{\"cmd\":\"get_state\"}");
        CHECK(ipc_expect_both(&remote, "\"state\":\"idle\"", "\"answered_by\":\"\"", 1500));
        CHECK(ipc_absent(&remote, "\"state\":\"connected\"", 200));

        /* A refused answer must not leave a stale remote owner behind: the
         * same connection can answer the next call. */
        door *d = door_connect(h.port);
        CHECK(d != NULL);
        if (d) {
            door_call(d);
            CHECK(ipc_expect(&remote, "\"state\":\"ringing\"", 2000));

            ipc_say(remote_fd, "{\"cmd\":\"answer_remote\"}");
            CHECK(ipc_expect_both(&remote, "\"state\":\"connected\"", "\"answered_by\":\"remote\"", 2500));

            /* The panel speaker must stay silent even while the door talks. */
            for (int i = 0; i < 5; i++)
                door_send_audio(d, DOOR_AUDIO_BYTE);
            usleep(300000);
            CHECK_EQ_INT(atomic_load(&FA.downlink_frames), 0);

            /* And the panel microphone must never reach the door. */
            usleep(200000);
            CHECK(door_audio_count(d) > 0);
            CHECK(door_audio_only_silence_or_remote(d));
            CHECK(!door_saw_audio(d, CAPTURE_BYTE));

            /* The remote owner may talk; its frames do reach the door. */
            ipc_say(remote_fd, "{\"cmd\":\"talk\",\"value\":true}");
            CHECK(ipc_expect(&remote, "\"event\":\"talk\",\"active\":true", 1500));
            char line[1024];
            remote_frame_line(line, sizeof line, REMOTE_BYTE);
            for (int i = 0; i < 40; i++) {
                ipc_say(remote_fd, line);
                usleep(20000);
            }
            usleep(200000);
            CHECK(door_saw_audio(d, REMOTE_BYTE));
            CHECK(door_audio_only_silence_or_remote(d));
            CHECK(!door_saw_audio(d, CAPTURE_BYTE));

            /* The remote owner leaving hangs the call up: the door hears
             * HangUp and the state returns to idle with no answerer. */
            ipc_close(remote_fd);
            CHECK(door_saw_control(d, "HangUp") ||
                  (usleep(1500000), door_saw_control(d, "HangUp")));
            ipc_rd gone = { .fd = -1, .len = 0 };
            (void)gone;
            door_close(d);
        }

        /* Observe the idle transition on a fresh connection. */
        const int obs_fd = ipc_connect(h.ipc_path);
        CHECK(obs_fd >= 0);
        ipc_rd obs = { .fd = obs_fd, .len = 0 };
        CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"", "\"answered_by\":\"\"", 2500));
        ipc_close(obs_fd);

        harness_stop(&h);
    }

    SUITE("panel answer: no remote sound, no remote talk, panel microphone live");
    {
        harness h;
        CHECK(harness_start(&h));
        if (!h.call)
            return;

        const int obs_fd = ipc_connect(h.ipc_path);
        CHECK(obs_fd >= 0);
        ipc_rd obs = { .fd = obs_fd, .len = 0 };
        CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));      /* greeting */
        ipc_say(obs_fd, "{\"cmd\":\"subscribe_audio\"}");

        door *d = door_connect(h.port);
        CHECK(d != NULL);
        if (d) {
            door_call(d);
            CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 2000));

            ipc_say(obs_fd, "{\"cmd\":\"answer\"}");
            CHECK(ipc_expect_both(&obs, "\"state\":\"connected\"", "\"answered_by\":\"panel\"", 2500));

            /* The panel speaker plays the door: downlink still happens. */
            for (int i = 0; i < 5; i++)
                door_send_audio(d, PANEL_AUDIO_BYTE);
            usleep(300000);
            CHECK(atomic_load(&FA.downlink_frames) > 0);

            /* But nothing is streamed to remote listeners on a panel call. */
            CHECK(ipc_absent(&obs, "\"event\":\"audio\"", 400));

            /* Remote talk is refused, with a reason the page can show. */
            ipc_say(obs_fd, "{\"cmd\":\"talk\",\"value\":true}");
            CHECK(ipc_expect_both(&obs, "\"event\":\"talk\",\"active\":false",
                                  "\"reason\":\"answered on the panel\"", 1500));

            /* The panel microphone (0x11) is what the door hears. */
            usleep(300000);
            CHECK(door_saw_audio(d, CAPTURE_BYTE));

            ipc_say(obs_fd, "{\"cmd\":\"hangup\"}");
            CHECK(door_saw_control(d, "HangUp") ||
                  (usleep(1500000), door_saw_control(d, "HangUp")));
            CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"", "\"answered_by\":\"\"", 2500));
            door_close(d);
        }

        ipc_close(obs_fd);
        harness_stop(&h);
    }

    SUITE("end reason: door-hangup");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                door_call(d);
                CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 2000));

                ipc_say(obs_fd, "{\"cmd\":\"answer\"}");
                CHECK(ipc_expect(&obs, "\"state\":\"connected\"", 2500));

                door_send_control(d, "{\"command\":\"HangUp\"}");
                CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"door-hangup\"", 2500));
                door_close(d);
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }
    }

    SUITE("end reason: timeout");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                door_call(d);
                CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 2000));

                /* Door gives up while still ringing, with no reject/hangup from any client. */
                door_close(d);
                CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"timeout\"", 2500));
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }
    }

    SUITE("end reason: panel-hangup");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int panel_fd = ipc_connect(h.ipc_path);
            CHECK(panel_fd >= 0);
            ipc_rd panel = { .fd = panel_fd, .len = 0 };
            CHECK(ipc_expect(&panel, "\"event\":\"state\"", 1000));

            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(remote_fd >= 0);
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));
            CHECK(ipc_expect(&panel, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                /* Non-owner panel client hangs up a remotely answered call. */
                door_call(d);
                CHECK(ipc_expect(&panel, "\"state\":\"ringing\"", 2000));
                ipc_say(remote_fd, "{\"cmd\":\"answer_remote\"}");
                CHECK(ipc_expect_both(&panel, "\"state\":\"connected\"",
                                      "\"answered_by\":\"remote\"", 2500));

                ipc_say(panel_fd, "{\"cmd\":\"hangup\"}");
                CHECK(ipc_expect_both(&panel, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"panel-hangup\"", 2500));
                door_close(d);
            }

            /* Panel rejects a ringing call. */
            door *d2 = door_connect(h.port);
            CHECK(d2 != NULL);
            if (d2) {
                door_call(d2);
                CHECK(ipc_expect(&panel, "\"state\":\"ringing\"", 2000));
                ipc_say(panel_fd, "{\"cmd\":\"reject\"}");
                CHECK(ipc_expect_both(&panel, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"panel-hangup\"", 2500));
                door_close(d2);
            }

            ipc_close(remote_fd);
            ipc_close(panel_fd);
            harness_stop(&h);
        }
    }

    SUITE("end reason: remote-hangup");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(remote_fd >= 0);
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                door_call(d);
                CHECK(ipc_expect(&remote, "\"state\":\"ringing\"", 2000));

                ipc_say(remote_fd, "{\"cmd\":\"answer_remote\"}");
                CHECK(ipc_expect_both(&remote, "\"state\":\"connected\"",
                                      "\"answered_by\":\"remote\"", 2500));

                ipc_say(remote_fd, "{\"cmd\":\"hangup\"}");
                CHECK(ipc_expect_both(&remote, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"remote-hangup\"", 2500));
                door_close(d);
            }
            ipc_close(remote_fd);
            harness_stop(&h);
        }
    }

    SUITE("end reason: remote-left");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));

            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(remote_fd >= 0);
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                door_call(d);
                CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 2000));

                ipc_say(remote_fd, "{\"cmd\":\"answer_remote\"}");
                CHECK(ipc_expect_both(&obs, "\"state\":\"connected\"",
                                      "\"answered_by\":\"remote\"", 2500));

                ipc_close(remote_fd);
                CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"remote-left\"", 2500));
                door_close(d);
            } else {
                ipc_close(remote_fd);
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }
    }

    SUITE("end reason: later get_state has no ended_reason");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                door_call(d);
                CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 2000));

                ipc_say(obs_fd, "{\"cmd\":\"answer\"}");
                CHECK(ipc_expect(&obs, "\"state\":\"connected\"", 2500));

                door_send_control(d, "{\"command\":\"HangUp\"}");
                CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"door-hangup\"", 2500));
                CHECK(ipc_absent(&obs, "\"state\":\"idle\"", 150));

                ipc_say(obs_fd, "{\"cmd\":\"get_state\"}");
                char line[1024];
                bool got_clean_idle = false;
                const uint64_t end = syncn_now_ms() + 1500;
                while (syncn_now_ms() <= end) {
                    if (ipc_line(&obs, line, sizeof line, 50) &&
                        strstr(line, "\"event\":\"state\"") &&
                        strstr(line, "\"state\":\"idle\"")) {
                        got_clean_idle = (strstr(line, "ended_reason") == NULL);
                        break;
                    }
                }
                CHECK(got_clean_idle);
                door_close(d);
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }
    }

    SUITE("ringing call stays ringing after 35 s without input");
    {
        harness h;
        CHECK(harness_start(&h));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));

            door *d = door_connect(h.port);
            CHECK(d != NULL);
            if (d) {
                door_call(d);
                CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 2000));

                /* Wait 35 s with no input: nothing should end the ringing call. */
                CHECK(ipc_absent(&obs, "\"state\":\"idle\"", 35200));

                ipc_say(obs_fd, "{\"cmd\":\"get_state\"}");
                CHECK(ipc_expect(&obs, "\"state\":\"ringing\"", 1500));
                door_close(d);
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }
    }

    SUITE("remote preview: preview_by:remote, unlock works, non-owner stop ignored, owner stop -> idle");
    {
        door_srv ds;
        CHECK(door_srv_start(&ds));
        harness h;
        CHECK(harness_start_with_door_port(&h, ds.port));
        if (h.call) {
            const int panel_fd = ipc_connect(h.ipc_path);
            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(panel_fd >= 0 && remote_fd >= 0);
            ipc_rd panel = { .fd = panel_fd, .len = 0 };
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&panel, "\"event\":\"state\"", 1000));
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));

            ipc_say(remote_fd, "{\"cmd\":\"preview_remote\"}");
            door *d = door_srv_wait(&ds);
            CHECK(d != NULL);
            if (d) {
                CHECK(ipc_expect_both(&remote, "\"state\":\"preview\"",
                                      "\"preview_by\":\"remote\"", 2500));
                ipc_say(remote_fd, "{\"cmd\":\"get_state\"}");
                CHECK(ipc_expect_both(&remote, "\"answered_by\":\"\"",
                                      "\"preview_by\":\"remote\"", 1000));

                /* Remote owner may unlock during preview. */
                ipc_say(remote_fd, "{\"cmd\":\"unlock\"}");
                CHECK(door_saw_control(d, "OpenDoor") ||
                      (usleep(300000), door_saw_control(d, "OpenDoor")));

                /* Non-owner preview_stop must not stop remote preview. */
                ipc_say(panel_fd, "{\"cmd\":\"preview_stop\"}");
                CHECK(ipc_absent(&remote, "\"state\":\"idle\"", 250));

                /* Owner preview_stop returns to idle cleanly. */
                ipc_say(remote_fd, "{\"cmd\":\"preview_stop\"}");
                CHECK(door_saw_control(d, "HangUp") ||
                      (usleep(1000000), door_saw_control(d, "HangUp")));
                CHECK(ipc_expect_both(&remote, "\"state\":\"idle\"",
                                      "\"preview_by\":\"\"", 2500));
                door_close(d);
            }
            ipc_close(remote_fd);
            ipc_close(panel_fd);
            harness_stop(&h);
        }
    }

    SUITE("remote preview: owner disconnect stops preview");
    {
        door_srv ds;
        CHECK(door_srv_start(&ds));
        harness h;
        CHECK(harness_start_with_door_port(&h, ds.port));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0 && remote_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));

            ipc_say(remote_fd, "{\"cmd\":\"preview_remote\"}");
            door *d = door_srv_wait(&ds);
            CHECK(d != NULL);
            if (d) {
                CHECK(ipc_expect_both(&obs, "\"state\":\"preview\"",
                                      "\"preview_by\":\"remote\"", 2500));

                ipc_close(remote_fd);
                CHECK(door_saw_control(d, "HangUp") ||
                      (usleep(1000000), door_saw_control(d, "HangUp")));
                CHECK(ipc_expect(&obs, "\"state\":\"idle\"", 2500));
                door_close(d);
            } else {
                ipc_close(remote_fd);
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }
    }

    SUITE("remote call_remote from preview and from idle: answered_by:remote, remote-left");
    {
        /* 1. Upgrade from remote preview via call_remote. */
        door_srv ds;
        CHECK(door_srv_start(&ds));
        harness h;
        CHECK(harness_start_with_door_port(&h, ds.port));
        if (h.call) {
            const int obs_fd = ipc_connect(h.ipc_path);
            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(obs_fd >= 0 && remote_fd >= 0);
            ipc_rd obs = { .fd = obs_fd, .len = 0 };
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&obs, "\"event\":\"state\"", 1000));
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));

            ipc_say(remote_fd, "{\"cmd\":\"preview_remote\"}");
            door *d = door_srv_wait(&ds);
            CHECK(d != NULL);
            if (d) {
                CHECK(ipc_expect_both(&remote, "\"state\":\"preview\"",
                                      "\"preview_by\":\"remote\"", 2500));

                ipc_say(remote_fd, "{\"cmd\":\"call_remote\"}");
                CHECK(ipc_expect_both(&remote, "\"state\":\"connected\"",
                                      "\"answered_by\":\"remote\"", 2500));
                CHECK(ipc_expect_both(&obs, "\"state\":\"connected\"",
                                      "\"answered_by\":\"remote\"", 2500));

                /* Remote audio works and panel mic/speaker stay quiet. */
                for (int i = 0; i < 5; i++)
                    door_send_audio(d, DOOR_AUDIO_BYTE);
                usleep(250000);
                CHECK_EQ_INT(atomic_load(&FA.downlink_frames), 0);

                ipc_say(remote_fd, "{\"cmd\":\"talk\",\"value\":true}");
                CHECK(ipc_expect(&remote, "\"event\":\"talk\",\"active\":true", 1500));
                char line[1024];
                remote_frame_line(line, sizeof line, REMOTE_BYTE);
                for (int i = 0; i < 30; i++) {
                    ipc_say(remote_fd, line);
                    usleep(20000);
                }
                usleep(200000);
                CHECK(door_saw_audio(d, REMOTE_BYTE));
                CHECK(door_audio_only_silence_or_remote(d));
                CHECK(!door_saw_audio(d, CAPTURE_BYTE));

                ipc_close(remote_fd);
                CHECK(ipc_expect_both(&obs, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"remote-left\"", 2500));
                door_close(d);
            } else {
                ipc_close(remote_fd);
            }
            ipc_close(obs_fd);
            harness_stop(&h);
        }

        /* 2. Direct call_remote from idle -> hangup -> remote-hangup. */
        door_srv ds2;
        CHECK(door_srv_start(&ds2));
        harness h2;
        CHECK(harness_start_with_door_port(&h2, ds2.port));
        if (h2.call) {
            const int remote_fd = ipc_connect(h2.ipc_path);
            CHECK(remote_fd >= 0);
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));

            ipc_say(remote_fd, "{\"cmd\":\"call_remote\"}");
            door *d2 = door_srv_wait(&ds2);
            CHECK(d2 != NULL);
            if (d2) {
                CHECK(ipc_expect_both(&remote, "\"state\":\"connected\"",
                                      "\"answered_by\":\"remote\"", 2500));
                ipc_say(remote_fd, "{\"cmd\":\"hangup\"}");
                CHECK(ipc_expect_both(&remote, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"remote-hangup\"", 2500));
                door_close(d2);
            }
            ipc_close(remote_fd);
            harness_stop(&h2);
        }
    }

    SUITE("panel take-over during remote preview: call upgrades to panel");
    {
        door_srv ds;
        CHECK(door_srv_start(&ds));
        harness h;
        CHECK(harness_start_with_door_port(&h, ds.port));
        if (h.call) {
            const int panel_fd = ipc_connect(h.ipc_path);
            const int remote_fd = ipc_connect(h.ipc_path);
            CHECK(panel_fd >= 0 && remote_fd >= 0);
            ipc_rd panel = { .fd = panel_fd, .len = 0 };
            ipc_rd remote = { .fd = remote_fd, .len = 0 };
            CHECK(ipc_expect(&panel, "\"event\":\"state\"", 1000));
            CHECK(ipc_expect(&remote, "\"event\":\"state\"", 1000));

            ipc_say(remote_fd, "{\"cmd\":\"preview_remote\"}");
            door *d = door_srv_wait(&ds);
            CHECK(d != NULL);
            if (d) {
                CHECK(ipc_expect_both(&remote, "\"state\":\"preview\"",
                                      "\"preview_by\":\"remote\"", 2500));

                /* Panel takes over via cmd:call. */
                ipc_say(panel_fd, "{\"cmd\":\"call\"}");
                CHECK(ipc_expect_both(&panel, "\"state\":\"connected\"",
                                      "\"answered_by\":\"panel\"", 2500));
                CHECK(ipc_expect_both(&remote, "\"state\":\"connected\"",
                                      "\"answered_by\":\"panel\"", 2500));

                /* Panel mic reaches door; remote disconnect does not hang up panel call. */
                usleep(250000);
                CHECK(door_saw_audio(d, CAPTURE_BYTE));
                ipc_close(remote_fd);
                CHECK(ipc_absent(&panel, "\"state\":\"idle\"", 300));

                ipc_say(panel_fd, "{\"cmd\":\"hangup\"}");
                CHECK(ipc_expect_both(&panel, "\"state\":\"idle\"",
                                      "\"ended_reason\":\"panel-hangup\"", 2500));
                door_close(d);
            } else {
                ipc_close(remote_fd);
            }
            ipc_close(panel_fd);
            harness_stop(&h);
        }
    }

    SUITE("panel preview reports preview_by:panel");
    {
        door_srv ds;
        CHECK(door_srv_start(&ds));
        harness h;
        CHECK(harness_start_with_door_port(&h, ds.port));
        if (h.call) {
            const int panel_fd = ipc_connect(h.ipc_path);
            CHECK(panel_fd >= 0);
            ipc_rd panel = { .fd = panel_fd, .len = 0 };
            CHECK(ipc_expect(&panel, "\"event\":\"state\"", 1000));

            ipc_say(panel_fd, "{\"cmd\":\"preview_start\"}");
            door *d = door_srv_wait(&ds);
            CHECK(d != NULL);
            if (d) {
                CHECK(ipc_expect_both(&panel, "\"state\":\"preview\"",
                                      "\"preview_by\":\"panel\"", 2500));
                ipc_say(panel_fd, "{\"cmd\":\"preview_stop\"}");
                CHECK(ipc_expect_both(&panel, "\"state\":\"idle\"",
                                      "\"preview_by\":\"\"", 2500));
                door_close(d);
            }
            ipc_close(panel_fd);
            harness_stop(&h);
        }
    }
}
