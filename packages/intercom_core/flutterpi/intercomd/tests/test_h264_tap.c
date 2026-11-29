#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "test.h"

#include "syncn/call.h"
#include "syncn/config.h"
#include "syncn/h264_tap.h"
#include "syncn/util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <libgen.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int unix_connect(const char *path)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void pump_tap(syncn_h264_tap *tap, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        struct pollfd fds[8];
        const int n = syncn_h264_tap_poll_fds(tap, fds, 8);
        if (n > 0 && poll(fds, (nfds_t)n, 10) > 0)
            syncn_h264_tap_handle(tap, fds, n);
    }
}

static size_t read_avail(int fd, uint8_t *out, size_t cap, int ms)
{
    size_t got = 0;
    uint64_t end = syncn_now_ms() + (uint64_t)ms;
    while (got < cap) {
        const uint64_t now = syncn_now_ms();
        const int wait = now < end ? (int)(end - now) : 0;
        struct pollfd p = { .fd = fd, .events = POLLIN };
        const int pr = poll(&p, 1, wait);
        if (pr <= 0)
            break;
        const ssize_t r = recv(fd, out + got, cap - got, MSG_DONTWAIT);
        if (r > 0) {
            got += (size_t)r;
            /* Keep draining anything already queued without waiting again. */
            ms = 5;
            end = syncn_now_ms() + 5;
        } else {
            break;
        }
    }
    return got;
}

static bool socket_eof(int fd, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (poll(&p, 1, ms) <= 0)
        return false;
    char buf[16];
    const ssize_t r = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
    return r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
}

/* Fake door TCP server/client helper for full cb_video path testing. */
static int tcp_connect_loopback(int port)
{
    for (int attempt = 0; attempt < 100; attempt++) {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = { .sin_family = AF_INET,
                                 .sin_port = htons((uint16_t)port) };
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0)
            return fd;
        close(fd);
        usleep(20000);
    }
    return -1;
}

static void send_door_frame(int fd, uint8_t marker, const void *payload, size_t len)
{
    uint8_t *buf = malloc(8 + len);
    if (!buf)
        return;
    memset(buf, marker, 4);
    buf[4] = (uint8_t)(len & 0xFF);
    buf[5] = (uint8_t)((len >> 8) & 0xFF);
    buf[6] = (uint8_t)((len >> 16) & 0xFF);
    buf[7] = (uint8_t)((len >> 24) & 0xFF);
    if (len)
        memcpy(buf + 8, payload, len);
    size_t off = 0;
    while (off < 8 + len) {
        const ssize_t w = send(fd, buf + off, (8 + len) - off, MSG_NOSIGNAL);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
    free(buf);
}

typedef struct {
    syncn_call *call;
} tap_call_arg;

static void *tap_call_thread(void *arg)
{
    tap_call_arg *a = arg;
    syncn_call_run(a->call, false);
    return NULL;
}

static int reserve_ephemeral_port(void)
{
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0 };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, (struct sockaddr *)&a, sizeof a);
    socklen_t alen = sizeof a;
    getsockname(s, (struct sockaddr *)&a, &alen);
    const int port = ntohs(a.sin_port);
    close(s);
    return port;
}

static bool find_helper_binary(char *out, size_t cap)
{
    char self[512];
    const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n <= 0)
        return false;
    self[n] = '\0';
    char *dir = dirname(self);
    snprintf(out, cap, "%s/syncn-door-h264", dir);
    return access(out, X_OK) == 0;
}

static void test_helper_binary(void)
{
    SUITE("syncn-door-h264: copies bytes unchanged and handles exit codes");

    char bin[512];
    CHECK(find_helper_binary(bin, sizeof bin));
    if (!bin[0])
        return;

    /* Missing socket -> exits 1. */
    const pid_t pid_miss = fork();
    if (pid_miss == 0) {
        char *argv[] = { bin, "/tmp/nonexistent-syncn-door-h264.sock", NULL };
        execv(bin, argv);
        _exit(127);
    }
    int st_miss = 0;
    CHECK(waitpid(pid_miss, &st_miss, 0) == pid_miss);
    CHECK(WIFEXITED(st_miss) && WEXITSTATUS(st_miss) == 1);

    /* Copies bytes unchanged from tap socket to stdout, exits 0 on close. */
    char sock_path[108];
    snprintf(sock_path, sizeof sock_path, "/tmp/syncn-helper-test-%d.sock", (int)getpid());
    unlink(sock_path);

    const int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", sock_path);
    CHECK(bind(lfd, (struct sockaddr *)&addr, sizeof addr) == 0);
    CHECK(listen(lfd, 2) == 0);

    int pipefd[2];
    CHECK(pipe(pipefd) == 0);

    const pid_t pid_copy = fork();
    if (pid_copy == 0) {
        close(lfd);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        char *argv[] = { bin, sock_path, NULL };
        execv(bin, argv);
        _exit(127);
    }
    close(pipefd[1]);

    const int cfd = accept(lfd, NULL, NULL);
    CHECK(cfd >= 0);

    uint8_t payload[8192];
    for (size_t i = 0; i < sizeof payload; i++)
        payload[i] = (uint8_t)((i * 31 + 7) & 0xFF);
    payload[0] = 0x00; payload[1] = 0x00; payload[2] = 0x00; payload[3] = 0x01; payload[4] = 0x67;

    size_t sent = 0;
    while (sent < sizeof payload) {
        const ssize_t w = send(cfd, payload + sent, sizeof payload - sent, MSG_NOSIGNAL);
        if (w <= 0)
            break;
        sent += (size_t)w;
    }
    close(cfd);

    uint8_t got[8192];
    size_t got_len = 0;
    while (got_len < sizeof got) {
        const ssize_t r = read(pipefd[0], got + got_len, sizeof got - got_len);
        if (r <= 0)
            break;
        got_len += (size_t)r;
    }
    close(pipefd[0]);

    int st_copy = 0;
    CHECK(waitpid(pid_copy, &st_copy, 0) == pid_copy);
    CHECK(WIFEXITED(st_copy) && WEXITSTATUS(st_copy) == 0);
    CHECK_EQ_INT(got_len, sizeof payload);
    CHECK_EQ_MEM(got, payload, sizeof payload);

    /* Idle socket + SIGTERM -> exits 0. */
    const pid_t pid_term = fork();
    if (pid_term == 0) {
        close(lfd);
        char *argv[] = { bin, sock_path, NULL };
        execv(bin, argv);
        _exit(127);
    }
    const int cfd2 = accept(lfd, NULL, NULL);
    CHECK(cfd2 >= 0);
    usleep(50000);
    kill(pid_term, SIGTERM);
    int st_term = 0;
    CHECK(waitpid(pid_term, &st_term, 0) == pid_term);
    CHECK(WIFEXITED(st_term) && WEXITSTATUS(st_term) == 0);
    close(cfd2);
    close(lfd);
    unlink(sock_path);
}

void suite_h264_tap(void)
{
    test_helper_binary();

    SUITE("h264 tap: config defaults and disabled when empty");
    {
        syncn_config cfg;
        syncn_config_defaults(&cfg);
        CHECK(strcmp(cfg.video_h264_tap, "/run/syncn/intercomd-h264.sock") == 0);

        char conf_path[128];
        snprintf(conf_path, sizeof conf_path, "/tmp/syncn-tap-cfg-%d.conf", (int)getpid());
        FILE *f = fopen(conf_path, "w");
        CHECK(f != NULL);
        if (f) {
            fprintf(f, "[video]\nh264_tap =\n");
            fclose(f);
            CHECK(syncn_config_load(&cfg, conf_path));
            CHECK(cfg.video_h264_tap[0] == '\0');
            unlink(conf_path);
        }
        CHECK(syncn_h264_tap_start("") == NULL);
        CHECK(syncn_h264_tap_start(NULL) == NULL);
    }

    SUITE("h264 tap: exact copy from SPS, cached SPS/PPS on bare IDR, mid-stream wait, max 2");
    {
        char tap_path[108];
        snprintf(tap_path, sizeof tap_path, "/tmp/syncn-tap-%d.sock", (int)getpid());
        syncn_h264_tap *tap = syncn_h264_tap_start(tap_path);
        CHECK(tap != NULL);

        struct stat st;
        CHECK(stat(tap_path, &st) == 0);
        CHECK_EQ_INT(st.st_mode & 0777, 0660);

        const uint8_t sps[] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F };
        const uint8_t pps[] = { 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80 };
        const uint8_t idr[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };
        const uint8_t psl[] = { 0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x11 };

        uint8_t kf[sizeof sps + sizeof pps + sizeof idr];
        memcpy(kf, sps, sizeof sps);
        memcpy(kf + sizeof sps, pps, sizeof pps);
        memcpy(kf + sizeof sps + sizeof pps, idr, sizeof idr);

        const int r1 = unix_connect(tap_path);
        CHECK(r1 >= 0);
        pump_tap(tap, 3);
        CHECK_EQ_INT(syncn_h264_tap_reader_count(tap), 1);

        /* P-slice before any SPS -> reader 1 gets nothing. */
        syncn_h264_tap_feed(tap, psl, sizeof psl);
        uint8_t buf[512];
        CHECK_EQ_INT(read_avail(r1, buf, sizeof buf, 30), 0);

        /* SPS+PPS+IDR -> reader 1 receives exact copy. */
        syncn_h264_tap_feed(tap, kf, sizeof kf);
        const size_t n1 = read_avail(r1, buf, sizeof buf, 100);
        CHECK_EQ_INT(n1, sizeof kf);
        CHECK_EQ_MEM(buf, kf, sizeof kf);

        /* Reader 2 connects mid-stream -> gets nothing on P-slice or bare IDR. */
        const int r2 = unix_connect(tap_path);
        CHECK(r2 >= 0);
        pump_tap(tap, 3);
        CHECK_EQ_INT(syncn_h264_tap_reader_count(tap), 2);

        /* Third reader is refused immediately. */
        const int r3 = unix_connect(tap_path);
        CHECK(r3 >= 0);
        pump_tap(tap, 3);
        CHECK(socket_eof(r3, 100));
        close(r3);
        CHECK_EQ_INT(syncn_h264_tap_reader_count(tap), 2);

        /* P-slice -> r1 gets it, r2 still waiting for SPS. */
        syncn_h264_tap_feed(tap, psl, sizeof psl);
        CHECK_EQ_INT(read_avail(r1, buf, sizeof buf, 100), sizeof psl);
        CHECK_EQ_MEM(buf, psl, sizeof psl);
        CHECK_EQ_INT(read_avail(r2, buf, sizeof buf, 30), 0);

        /* Bare IDR (no SPS/PPS) -> r1 gets cached SPS+PPS+IDR, r2 still waiting for SPS. */
        syncn_h264_tap_feed(tap, idr, sizeof idr);
        CHECK_EQ_INT(read_avail(r1, buf, sizeof buf, 100), sizeof kf);
        CHECK_EQ_MEM(buf, kf, sizeof kf);
        CHECK_EQ_INT(read_avail(r2, buf, sizeof buf, 30), 0);

        /* Next SPS+PPS+IDR -> r2 now starts cleanly at SPS. */
        syncn_h264_tap_feed(tap, kf, sizeof kf);
        CHECK_EQ_INT(read_avail(r1, buf, sizeof buf, 100), sizeof kf);
        CHECK_EQ_INT(read_avail(r2, buf, sizeof buf, 100), sizeof kf);
        CHECK_EQ_MEM(buf, kf, sizeof kf);

        close(r1);
        close(r2);
        syncn_h264_tap_stop(tap);
        struct stat after;
        CHECK(stat(tap_path, &after) != 0);
    }

    SUITE("h264 tap: stalled reader never slows door path; tap off in call");
    {
        /* Tap off creates no socket. */
        char absent_path[108];
        snprintf(absent_path, sizeof absent_path, "/tmp/syncn-tap-off-%d.sock", (int)getpid());
        unlink(absent_path);

        syncn_config cfg_off;
        syncn_config_defaults(&cfg_off);
        cfg_off.listen_port = reserve_ephemeral_port();
        cfg_off.door_port = cfg_off.listen_port;
        cfg_off.video_idle_preview = false;
        cfg_off.video_h264_tap[0] = '\0';
        unsetenv("SYNCN_IPC_PATH");

        syncn_call *c_off = syncn_call_create(&cfg_off);
        CHECK(c_off != NULL);
        if (c_off) {
            struct stat st;
            CHECK(stat(absent_path, &st) != 0);
            syncn_call_destroy(c_off);
        }

        /* Real call + fake door + one stalled reader + one live reader. */
        char tap_path[108];
        char ipc_path[108];
        snprintf(tap_path, sizeof tap_path, "/tmp/syncn-tap-live-%d.sock", (int)getpid());
        snprintf(ipc_path, sizeof ipc_path, "/tmp/syncn-tap-ipc-%d.sock", (int)getpid());
        unlink(tap_path);
        unlink(ipc_path);
        setenv("SYNCN_IPC_PATH", ipc_path, 1);

        syncn_config cfg;
        syncn_config_defaults(&cfg);
        cfg.listen_port = reserve_ephemeral_port();
        cfg.door_port = cfg.listen_port;
        cfg.video_idle_preview = false;
        cfg.ring = false;
        snprintf(cfg.video_h264_tap, sizeof cfg.video_h264_tap, "%s", tap_path);

        syncn_call *call = syncn_call_create(&cfg);
        CHECK(call != NULL);
        if (call) {
            tap_call_arg arg = { .call = call };
            pthread_t th;
            pthread_create(&th, NULL, tap_call_thread, &arg);

            const int ipc_fd = unix_connect(ipc_path);
            CHECK(ipc_fd >= 0);

            const int stalled_fd = unix_connect(tap_path);
            const int active_fd = unix_connect(tap_path);
            CHECK(stalled_fd >= 0 && active_fd >= 0);
            /* Shrink stalled socket rcvbuf so backpressure triggers quickly. */
            int small_buf = 4096;
            setsockopt(stalled_fd, SOL_SOCKET, SO_RCVBUF, &small_buf, sizeof small_buf);

            const int door_fd = tcp_connect_loopback(cfg.listen_port);
            CHECK(door_fd >= 0);
            if (door_fd >= 0) {
                const char *ring_cmd = "{\"command\":\"Call\"}";
                send_door_frame(door_fd, 0xAA, ring_cmd, strlen(ring_cmd));
                usleep(40000);

                /* Send 100 frames (~16 KB each = 1.6 MB) while stalled_fd never reads. */
                uint8_t frame[16384];
                memset(frame, 0x22, sizeof frame);
                frame[0] = 0x00; frame[1] = 0x00; frame[2] = 0x00; frame[3] = 0x01; frame[4] = 0x67;
                frame[5] = 0x42; frame[6] = 0x00; frame[7] = 0x1F;
                frame[8] = 0x00; frame[9] = 0x00; frame[10] = 0x00; frame[11] = 0x01; frame[12] = 0x68;
                frame[13] = 0xCE;
                frame[14] = 0x00; frame[15] = 0x00; frame[16] = 0x00; frame[17] = 0x01; frame[18] = 0x65;

                const uint64_t t0 = syncn_now_ms();
                size_t active_bytes = 0;
                for (int i = 0; i < 100; i++) {
                    if (i == 1) {
                        /* P-slice payload for frames 1..99 (no PPS/IDR start codes) */
                        memset(frame, 0x22, sizeof frame);
                        frame[0] = 0x00; frame[1] = 0x00; frame[2] = 0x00; frame[3] = 0x01; frame[4] = 0x41;
                    }
                    send_door_frame(door_fd, 0xBB, frame, sizeof frame);
                    uint8_t drain[32768];
                    active_bytes += read_avail(active_fd, drain, sizeof drain, 15);
                }
                const uint64_t elapsed = syncn_now_ms() - t0;
                /* Drain any remaining bytes on active_fd. */
                for (int r = 0; r < 10 && active_bytes < 100 * sizeof frame; r++) {
                    uint8_t drain[32768];
                    const size_t n = read_avail(active_fd, drain, sizeof drain, 50);
                    if (n == 0)
                        break;
                    active_bytes += n;
                }
                CHECK(elapsed < 4000);
                CHECK_EQ_INT(active_bytes, 100 * sizeof frame);

                /* Confirm all 100 frames reached the call / screen path via IPC state. */
                const char *gs = "{\"cmd\":\"get_state\"}\n";
                CHECK(write(ipc_fd, gs, strlen(gs)) == (ssize_t)strlen(gs));
                char ipc_buf[4096];
                size_t ipc_len = 0;
                bool saw_100 = false;
                const uint64_t deadline = syncn_now_ms() + 1500;
                while (syncn_now_ms() < deadline && !saw_100) {
                    struct pollfd p = { .fd = ipc_fd, .events = POLLIN };
                    if (poll(&p, 1, 50) > 0) {
                        const ssize_t rr = recv(ipc_fd, ipc_buf + ipc_len,
                                                sizeof ipc_buf - 1 - ipc_len, 0);
                        if (rr > 0) {
                            ipc_len += (size_t)rr;
                            ipc_buf[ipc_len] = '\0';
                            if (strstr(ipc_buf, "\"video_frames\":100"))
                                saw_100 = true;
                        }
                    }
                }
                CHECK(saw_100);
                close(door_fd);
            }

            if (stalled_fd >= 0) close(stalled_fd);
            if (active_fd >= 0) close(active_fd);
            if (ipc_fd >= 0) close(ipc_fd);
            syncn_call_stop(call);
            pthread_join(th, NULL);
            syncn_call_destroy(call);
        }
        unsetenv("SYNCN_IPC_PATH");
        unlink(tap_path);
        unlink(ipc_path);
    }
}
