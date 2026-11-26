#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "test.h"
#include "syncn/ipc.h"
#include "syncn/talkbuf.h"
#include "syncn/util.h"

#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * The remote audio path: base64, the buffer between the control socket and
 * the realtime audio thread, and who may listen and talk. None of it needs a
 * panel; all of it has to be right before a person at a door depends on it.
 */

/* ---------------------------------------------------------------- base64 --- */

static void check_b64(const char *plain, const char *coded)
{
    char out[64];
    const size_t n = syncn_b64_encode((const uint8_t *)plain, strlen(plain), out, sizeof out);
    CHECK_EQ_INT(n, strlen(coded));
    CHECK(strcmp(out, coded) == 0);

    uint8_t back[64];
    const int m = syncn_b64_decode(coded, back, sizeof back);
    CHECK_EQ_INT(m, strlen(plain));
    CHECK(m >= 0 && memcmp(back, plain, (size_t)m) == 0);
}

/* ------------------------------------------------------------- the buffer --- */

static void frame_of(uint8_t *f, uint32_t seq)
{
    for (int i = 0; i < SYNCN_TALK_FRAME; i++)
        f[i] = (uint8_t)(seq + (uint32_t)i);
}

static uint32_t seq_of(const uint8_t *f)
{
    return f[0];
}

typedef struct { syncn_talkbuf *b; int count; atomic_bool done; } producer_arg;

static void *producer(void *p)
{
    producer_arg *a = p;
    uint8_t f[SYNCN_TALK_FRAME];
    for (int i = 0; i < a->count;) {
        frame_of(f, (uint32_t)i);
        if (syncn_talkbuf_push(a->b, f))
            i++;
        else
            usleep(50);
    }
    atomic_store(&a->done, true);
    return NULL;
}

/* --------------------------------------------------------- control socket --- */

typedef struct {
    int talk_on, talk_off, audio_in;
    int remote_gone, remote_answer;
    uint8_t last[SYNCN_IPC_AUDIO_BYTES];
    size_t last_len;
} ctx;

static void on_msg(const syncn_ipc_message *m, void *user)
{
    ctx *c = user;
    if (m->cmd == SYNCN_IPC_CMD_TALK) {
        if (m->flag) c->talk_on++; else c->talk_off++;
    } else if (m->cmd == SYNCN_IPC_CMD_AUDIO_IN) {
        c->audio_in++;
        c->last_len = m->alaw_len;
        memcpy(c->last, m->alaw, m->alaw_len);
    } else if (m->cmd == SYNCN_IPC_CMD_ANSWER_REMOTE) {
        c->remote_answer++;
    } else if (m->cmd == SYNCN_IPC_CMD_REMOTE_GONE) {
        c->remote_gone++;
    }
}

static void pump(syncn_ipc *ipc)
{
    for (int round = 0; round < 3; round++) {
        struct pollfd fds[8];
        const int n = syncn_ipc_poll_fds(ipc, fds, 8);
        if (poll(fds, (nfds_t)n, 50) > 0)
            syncn_ipc_handle(ipc, fds, n);
    }
}

static int connect_to(const char *path)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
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

static void say(int fd, const char *line)
{
    char buf[512];
    const int n = snprintf(buf, sizeof buf, "%s\n", line);
    CHECK(write(fd, buf, (size_t)n) == n);
}

/* What arrived on this client, waiting up to ms. Empty string if nothing. */
static void hear(int fd, char *out, size_t cap, int ms)
{
    out[0] = 0;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (poll(&p, 1, ms) > 0) {
        const ssize_t n = read(fd, out, cap - 1);
        out[n > 0 ? n : 0] = 0;
    }
}

void suite_audio_tap(void)
{
    SUITE("audio tap: base64 matches the standard");
    {
        check_b64("", "");
        check_b64("f", "Zg==");
        check_b64("fo", "Zm8=");
        check_b64("foo", "Zm9v");
        check_b64("foob", "Zm9vYg==");
        check_b64("fooba", "Zm9vYmE=");
        check_b64("foobar", "Zm9vYmFy");

        uint8_t in[SYNCN_IPC_AUDIO_BYTES], back[SYNCN_IPC_AUDIO_BYTES];
        char text[512];
        for (int i = 0; i < SYNCN_IPC_AUDIO_BYTES; i++)
            in[i] = (uint8_t)(i * 7 + 3);
        CHECK(syncn_b64_encode(in, sizeof in, text, sizeof text) == 216);
        CHECK_EQ_INT(syncn_b64_decode(text, back, sizeof back), SYNCN_IPC_AUDIO_BYTES);
        CHECK_EQ_MEM(back, in, sizeof in);
    }

    SUITE("audio tap: base64 refuses what it should");
    {
        uint8_t out[8];
        char small[4];
        CHECK_EQ_INT(syncn_b64_decode("Zm9v!A==", out, sizeof out), -1);   /* bad character */
        CHECK_EQ_INT(syncn_b64_decode("Zg==Zg==", out, sizeof out), -1);   /* data after padding */
        CHECK_EQ_INT(syncn_b64_decode("Zm9vYmFyZm9v", out, 4), -1);        /* output too small */
        CHECK_EQ_INT((long long)syncn_b64_encode((const uint8_t *)"foo", 3, small, sizeof small), 0);
    }

    SUITE("audio tap: the buffer hands frames over in order");
    {
        syncn_talkbuf b;
        syncn_talkbuf_init(&b);
        uint8_t f[SYNCN_TALK_FRAME], out[SYNCN_TALK_FRAME];

        CHECK(!syncn_talkbuf_pop(&b, out));            /* empty: silence */
        CHECK_EQ_INT(atomic_load(&b.silence), 1);

        for (uint32_t i = 0; i < 5; i++) {
            frame_of(f, i);
            CHECK(syncn_talkbuf_push(&b, f));
        }
        for (uint32_t i = 0; i < 5; i++) {
            CHECK(syncn_talkbuf_pop(&b, out));
            CHECK_EQ_INT(seq_of(out), i);
            frame_of(f, i);
            CHECK_EQ_MEM(out, f, SYNCN_TALK_FRAME);
        }
        CHECK(!syncn_talkbuf_pop(&b, out));
    }

    SUITE("audio tap: a full buffer drops the newest, and says so");
    {
        syncn_talkbuf b;
        syncn_talkbuf_init(&b);
        uint8_t f[SYNCN_TALK_FRAME];
        for (uint32_t i = 0; i < SYNCN_TALK_CAP; i++) {
            frame_of(f, i);
            CHECK(syncn_talkbuf_push(&b, f));
        }
        frame_of(f, 99);
        CHECK(!syncn_talkbuf_push(&b, f));
        CHECK_EQ_INT(atomic_load(&b.overflow), 1);
    }

    SUITE("audio tap: after a stall the oldest frames are skipped");
    {
        syncn_talkbuf b;
        syncn_talkbuf_init(&b);
        uint8_t f[SYNCN_TALK_FRAME], out[SYNCN_TALK_FRAME];
        for (uint32_t i = 0; i < 12; i++) {
            frame_of(f, i);
            syncn_talkbuf_push(&b, f);
        }
        /* 12 waiting, keep 8: the first frame out is number 4. */
        CHECK(syncn_talkbuf_pop(&b, out));
        CHECK_EQ_INT(seq_of(out), 12 - SYNCN_TALK_KEEP);
        CHECK_EQ_INT(atomic_load(&b.stale), 12 - SYNCN_TALK_KEEP);
    }

    SUITE("audio tap: clearing forgets what was waiting");
    {
        syncn_talkbuf b;
        syncn_talkbuf_init(&b);
        uint8_t f[SYNCN_TALK_FRAME], out[SYNCN_TALK_FRAME];
        for (uint32_t i = 0; i < 6; i++) {
            frame_of(f, i);
            syncn_talkbuf_push(&b, f);
        }
        syncn_talkbuf_request_clear(&b);
        CHECK(!syncn_talkbuf_pop(&b, out));
        frame_of(f, 50);
        syncn_talkbuf_push(&b, f);
        CHECK(syncn_talkbuf_pop(&b, out));
        CHECK_EQ_INT(seq_of(out), 50);
    }

    SUITE("audio tap: two threads never see a torn or reordered frame");
    {
        syncn_talkbuf b;
        syncn_talkbuf_init(&b);
        producer_arg arg = { &b, 20000, false };
        pthread_t t;
        pthread_create(&t, NULL, producer, &arg);

        uint8_t out[SYNCN_TALK_FRAME], ref[SYNCN_TALK_FRAME];
        int got = 0, torn = 0, backwards = 0;
        int last = -1;
        for (;;) {
            if (!syncn_talkbuf_pop(&b, out)) {
                if (atomic_load(&arg.done))
                    break;
                usleep(20);
                continue;
            }
            got++;
            frame_of(ref, seq_of(out));
            if (memcmp(ref, out, sizeof ref) != 0)
                torn++;
            /* seq_of is one byte, so compare modulo 256 and allow skips. */
            if (last >= 0 && (int)((seq_of(out) - (uint32_t)last) & 0xFF) > 200)
                backwards++;
            last = (int)seq_of(out);
        }
        pthread_join(t, NULL);
        CHECK(got > 100);
        CHECK_EQ_INT(torn, 0);
        CHECK_EQ_INT(backwards, 0);
    }

    SUITE("audio tap: only subscribers hear the door");
    {
        char path[108];
        snprintf(path, sizeof path, "/tmp/syncn_tap_test_%d.sock", (int)getpid());
        ctx c;
        memset(&c, 0, sizeof c);
        syncn_ipc *ipc = syncn_ipc_start(path, on_msg, &c);
        CHECK(ipc != NULL);
        if (ipc) {
            const int a = connect_to(path), b = connect_to(path);
            CHECK(a >= 0 && b >= 0);
            pump(ipc);
            CHECK_EQ_INT(syncn_ipc_audio_client_count(ipc), 0);

            say(a, "{\"cmd\":\"subscribe_audio\"}");
            pump(ipc);
            CHECK_EQ_INT(syncn_ipc_audio_client_count(ipc), 1);

            uint8_t frame[SYNCN_IPC_AUDIO_BYTES];
            for (int i = 0; i < SYNCN_IPC_AUDIO_BYTES; i++)
                frame[i] = (uint8_t)(255 - i);
            syncn_ipc_broadcast_audio(ipc, 7, frame, sizeof frame);

            char got[2048], none[2048];
            hear(a, got, sizeof got, 200);
            hear(b, none, sizeof none, 100);
            CHECK(strstr(got, "\"event\":\"audio\"") != NULL);
            CHECK(strstr(got, "\"seq\":7") != NULL);
            CHECK_EQ_INT(none[0], 0);

            const char *q = strstr(got, "\"alaw\":\"");
            uint8_t back[SYNCN_IPC_AUDIO_BYTES] = {0};
            char text[400] = {0};
            if (q) {
                sscanf(q + 8, "%399[^\"]", text);
                CHECK_EQ_INT(syncn_b64_decode(text, back, sizeof back), SYNCN_IPC_AUDIO_BYTES);
                CHECK_EQ_MEM(back, frame, sizeof frame);
            } else {
                CHECK(q != NULL);
            }

            /* The subscriber leaving stops the stream. */
            close(a);
            pump(ipc);
            CHECK_EQ_INT(syncn_ipc_audio_client_count(ipc), 0);
            close(b);
            syncn_ipc_stop(ipc);
        }
    }

    SUITE("audio tap: one talker at a time, and only the talker's sound counts");
    {
        char path[108];
        snprintf(path, sizeof path, "/tmp/syncn_talk_test_%d.sock", (int)getpid());
        ctx c;
        memset(&c, 0, sizeof c);
        syncn_ipc *ipc = syncn_ipc_start(path, on_msg, &c);
        CHECK(ipc != NULL);
        if (ipc) {
            const int a = connect_to(path), b = connect_to(path);
            pump(ipc);

            uint8_t frame[SYNCN_IPC_AUDIO_BYTES];
            char text[400], line[512];
            for (int i = 0; i < SYNCN_IPC_AUDIO_BYTES; i++)
                frame[i] = (uint8_t)(i ^ 0x5A);
            syncn_b64_encode(frame, sizeof frame, text, sizeof text);
            snprintf(line, sizeof line, "{\"cmd\":\"audio_in\",\"alaw\":\"%s\"}", text);

            say(a, line);                       /* nobody holds talk yet */
            pump(ipc);
            CHECK_EQ_INT(c.audio_in, 0);

            say(a, "{\"cmd\":\"talk\",\"value\":true}");
            pump(ipc);
            CHECK_EQ_INT(c.talk_on, 1);

            say(b, "{\"cmd\":\"talk\",\"value\":true}");   /* second one is refused */
            pump(ipc);
            CHECK_EQ_INT(c.talk_on, 1);
            say(b, line);                                   /* and cannot inject sound */
            pump(ipc);
            CHECK_EQ_INT(c.audio_in, 0);
            say(b, "{\"cmd\":\"talk\",\"value\":false}");  /* nor stop the real talker */
            pump(ipc);
            CHECK_EQ_INT(c.talk_off, 0);

            say(a, line);
            pump(ipc);
            CHECK_EQ_INT(c.audio_in, 1);
            CHECK_EQ_INT(c.last_len, SYNCN_IPC_AUDIO_BYTES);
            CHECK_EQ_MEM(c.last, frame, sizeof frame);

            say(a, "{\"cmd\":\"audio_in\",\"alaw\":\"AAAA\"}");   /* 3 bytes: not a frame */
            say(a, "{\"cmd\":\"audio_in\"}");                    /* no sound at all */
            pump(ipc);
            CHECK_EQ_INT(c.audio_in, 1);

            /* The talker's connection dropping hands the microphone back. */
            close(a);
            pump(ipc);
            CHECK_EQ_INT(c.talk_off, 1);

            /* Now the other client may talk, and a finished call releases it. */
            say(b, "{\"cmd\":\"talk\",\"value\":true}");
            pump(ipc);
            CHECK_EQ_INT(c.talk_on, 2);
            syncn_ipc_release_talk(ipc);
            char told[512];
            hear(b, told, sizeof told, 200);
            CHECK(strstr(told, "\"event\":\"talk\"") != NULL);
            say(b, line);
            pump(ipc);
            CHECK_EQ_INT(c.audio_in, 1);        /* released: its sound no longer counts */

            close(b);
            syncn_ipc_stop(ipc);
        }
    }

    SUITE("audio tap: remote answer owns audio and disconnect notifies call");
    {
        char path[108];
        snprintf(path, sizeof path, "/tmp/syncn-ipc-remote-%ld.sock", (long)getpid());
        ctx c = {0};
        syncn_ipc *ipc = syncn_ipc_start(path, on_msg, &c);
        CHECK(ipc != NULL);
        if (ipc) {
            int a = connect_to(path);
            CHECK(a >= 0);
            pump(ipc);
            say(a, "{\"cmd\":\"answer_remote\"}");
            pump(ipc);
            CHECK_EQ_INT(c.remote_answer, 1);
            CHECK_EQ_INT(syncn_ipc_remote_owner(ipc), 0);
            CHECK_EQ_INT(syncn_ipc_audio_client_count(ipc), 1);
            int b = connect_to(path);
            CHECK(b >= 0);
            pump(ipc);
            say(b, "{\"cmd\":\"talk\",\"value\":true}");
            pump(ipc);
            CHECK_EQ_INT(c.talk_on, 0);
            close(a);
            pump(ipc);
            CHECK_EQ_INT(c.remote_gone, 1);
            CHECK_EQ_INT(syncn_ipc_remote_owner(ipc), -1);
            close(b);
            syncn_ipc_stop(ipc);
        }
    }
}
