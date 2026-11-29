#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "syncn/h264_tap.h"
#include "syncn/h264.h"
#include "syncn/util.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define TAP_PARAM_MAX    4096
#define TAP_PENDING_MAX  (4 * 1024 * 1024)

typedef struct {
    int      fd;
    bool     started;       /* saw an SPS (type 7) after connecting        */
    bool     need_keyframe; /* dropped a frame; wait for next SPS or IDR   */
    bool     sent_sps;      /* SPS delivered since the last IDR            */
    bool     sent_pps;      /* PPS delivered since the last IDR            */
    uint8_t *pending;
    size_t   pending_len;
    size_t   pending_off;
    size_t   pending_cap;
} tap_reader;

struct syncn_h264_tap {
    int        listen_fd;
    char       path[108];
    tap_reader readers[SYNCN_H264_TAP_MAX_READERS];
    unsigned   n_readers;
    uint8_t    sps[TAP_PARAM_MAX];
    size_t     sps_len;
    uint8_t    pps[TAP_PARAM_MAX];
    size_t     pps_len;
};

static void reader_close(syncn_h264_tap *tap, int idx)
{
    tap_reader *r = &tap->readers[idx];
    if (r->fd < 0)
        return;
    close(r->fd);
    free(r->pending);
    memset(r, 0, sizeof *r);
    r->fd = -1;
    if (tap->n_readers > 0)
        tap->n_readers--;
}

static bool reader_flush(syncn_h264_tap *tap, int idx)
{
    tap_reader *r = &tap->readers[idx];
    while (r->pending_off < r->pending_len) {
        const ssize_t n = send(r->fd, r->pending + r->pending_off,
                               r->pending_len - r->pending_off,
                               MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            r->pending_off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        } else {
            reader_close(tap, idx);
            return false;
        }
    }
    r->pending_off = 0;
    r->pending_len = 0;
    return true;
}

static bool reader_queue_tail(syncn_h264_tap *tap, int idx,
                              const struct iovec *iov, int iovcnt,
                              size_t skip)
{
    tap_reader *r = &tap->readers[idx];
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++)
        total += iov[i].iov_len;
    if (skip >= total)
        return true;

    const size_t rem = total - skip;
    if (rem > TAP_PENDING_MAX) {
        reader_close(tap, idx);
        return false;
    }
    if (rem > r->pending_cap) {
        uint8_t *buf = realloc(r->pending, rem);
        if (!buf) {
            reader_close(tap, idx);
            return false;
        }
        r->pending = buf;
        r->pending_cap = rem;
    }

    size_t out = 0;
    size_t left = skip;
    for (int i = 0; i < iovcnt; i++) {
        const uint8_t *p = (const uint8_t *)iov[i].iov_base;
        size_t len = iov[i].iov_len;
        if (left >= len) {
            left -= len;
            continue;
        }
        p += left;
        len -= left;
        left = 0;
        memcpy(r->pending + out, p, len);
        out += len;
    }
    r->pending_off = 0;
    r->pending_len = out;
    return true;
}

/*
 * Send 1..3 contiguous buffers as one atomic non-blocking stream write.
 * Returns true if the frame was accepted (fully sent, or partially sent with
 * its remainder queued so the Annex-B byte stream stays aligned), false if the
 * reader is blocked or closed.
 */
static bool reader_send_vecs(syncn_h264_tap *tap, int idx,
                             const struct iovec *iov, int iovcnt)
{
    tap_reader *r = &tap->readers[idx];
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++)
        total += iov[i].iov_len;
    if (total == 0)
        return true;

    struct msghdr msg;
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = (struct iovec *)iov;
    msg.msg_iovlen = (size_t)iovcnt;

    ssize_t n;
    do {
        n = sendmsg(r->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (r->started) {
                r->need_keyframe = true;
                r->sent_sps = false;
                r->sent_pps = false;
            }
            return false;
        }
        reader_close(tap, idx);
        return false;
    }

    if ((size_t)n < total)
        return reader_queue_tail(tap, idx, iov, iovcnt, (size_t)n);
    return true;
}

syncn_h264_tap *syncn_h264_tap_start(const char *path)
{
    if (!path || !*path)
        return NULL;

    struct sockaddr_un addr;
    if (strlen(path) >= sizeof addr.sun_path) {
        LOG_WARN("h264_tap: path too long: %s", path);
        return NULL;
    }

    syncn_h264_tap *tap = calloc(1, sizeof *tap);
    if (!tap)
        return NULL;
    snprintf(tap->path, sizeof tap->path, "%s", path);
    for (int i = 0; i < SYNCN_H264_TAP_MAX_READERS; i++)
        tap->readers[i].fd = -1;

    tap->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (tap->listen_fd < 0) {
        LOG_WARN("h264_tap: socket: %s", strerror(errno));
        free(tap);
        return NULL;
    }

    unlink(tap->path);

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", tap->path);

    if (bind(tap->listen_fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        LOG_WARN("h264_tap: bind %s: %s", tap->path, strerror(errno));
        close(tap->listen_fd);
        free(tap);
        return NULL;
    }

    chmod(tap->path, 0660);

    if (listen(tap->listen_fd, 4) < 0) {
        LOG_WARN("h264_tap: listen %s: %s", tap->path, strerror(errno));
        close(tap->listen_fd);
        unlink(tap->path);
        free(tap);
        return NULL;
    }

    syncn_set_nonblock(tap->listen_fd);
    LOG_INFO("h264_tap: listening on %s", tap->path);
    return tap;
}

void syncn_h264_tap_stop(syncn_h264_tap *tap)
{
    if (!tap)
        return;
    for (int i = 0; i < SYNCN_H264_TAP_MAX_READERS; i++)
        reader_close(tap, i);
    if (tap->listen_fd >= 0)
        close(tap->listen_fd);
    unlink(tap->path);
    free(tap);
}

int syncn_h264_tap_poll_fds(syncn_h264_tap *tap, struct pollfd *out, int max)
{
    if (!tap || !out || max <= 0)
        return 0;

    int n = 0;
    out[n].fd = tap->listen_fd;
    out[n].events = POLLIN;
    out[n].revents = 0;
    n++;

    for (int i = 0; i < SYNCN_H264_TAP_MAX_READERS && n < max; i++) {
        const tap_reader *r = &tap->readers[i];
        if (r->fd < 0)
            continue;
        out[n].fd = r->fd;
        out[n].events = POLLIN | (r->pending_off < r->pending_len ? POLLOUT : 0);
        out[n].revents = 0;
        n++;
    }
    return n;
}

void syncn_h264_tap_handle(syncn_h264_tap *tap, const struct pollfd *fds, int count)
{
    if (!tap || !fds || count <= 0)
        return;

    for (int i = 0; i < count; i++) {
        if (fds[i].revents == 0)
            continue;

        if (fds[i].fd == tap->listen_fd) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            for (;;) {
                const int fd = accept(tap->listen_fd, NULL, NULL);
                if (fd < 0)
                    break;

                int slot = -1;
                for (int k = 0; k < SYNCN_H264_TAP_MAX_READERS; k++) {
                    if (tap->readers[k].fd < 0) {
                        slot = k;
                        break;
                    }
                }
                if (slot < 0) {
                    LOG_DBG("h264_tap: refusing reader, %d already connected",
                            SYNCN_H264_TAP_MAX_READERS);
                    close(fd);
                    continue;
                }

                syncn_set_nonblock(fd);
                tap->readers[slot].fd = fd;
                tap->readers[slot].started = false;
                tap->readers[slot].need_keyframe = false;
                tap->readers[slot].sent_sps = false;
                tap->readers[slot].sent_pps = false;
                tap->readers[slot].pending_off = 0;
                tap->readers[slot].pending_len = 0;
                tap->n_readers++;
            }
            continue;
        }

        for (int k = 0; k < SYNCN_H264_TAP_MAX_READERS; k++) {
            if (tap->readers[k].fd != fds[i].fd)
                continue;

            if (fds[i].revents & POLLOUT) {
                if (!reader_flush(tap, k))
                    break;
            }
            if (fds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                reader_close(tap, k);
                break;
            }
            if (fds[i].revents & POLLIN) {
                char drain[256];
                const ssize_t r = recv(tap->readers[k].fd, drain, sizeof drain,
                                       MSG_DONTWAIT);
                if (r == 0 || (r < 0 && errno != EAGAIN &&
                               errno != EWOULDBLOCK && errno != EINTR))
                    reader_close(tap, k);
            }
            break;
        }
    }
}

void syncn_h264_tap_feed(syncn_h264_tap *tap, const uint8_t *nal, size_t len)
{
    if (!tap || !nal || len == 0)
        return;

    syncn_nal stack_nals[32];
    syncn_nal *nals = stack_nals;
    const size_t total_nals = syncn_h264_split(nal, len, NULL, 0);
    if (total_nals == 0)
        return;
    if (total_nals > 32) {
        nals = calloc(total_nals, sizeof *nals);
        if (!nals)
            return;
    }
    const size_t n = syncn_h264_split(nal, len, nals, total_nals);

    bool has_sps = false;
    bool has_pps = false;
    bool has_pps_from_sps = false;
    bool has_idr = false;
    const uint8_t *first_sps = NULL;

    for (size_t i = 0; i < n; i++) {
        if (nals[i].type == SYNCN_NAL_SPS) {
            if (!has_sps)
                first_sps = nals[i].data;
            has_sps = true;
            if (nals[i].len <= sizeof tap->sps) {
                memcpy(tap->sps, nals[i].data, nals[i].len);
                tap->sps_len = nals[i].len;
            }
        } else if (nals[i].type == SYNCN_NAL_PPS) {
            has_pps = true;
            if (has_sps)
                has_pps_from_sps = true;
            if (nals[i].len <= sizeof tap->pps) {
                memcpy(tap->pps, nals[i].data, nals[i].len);
                tap->pps_len = nals[i].len;
            }
        } else if (nals[i].type == SYNCN_NAL_IDR) {
            has_idr = true;
        }
    }

    if (nals != stack_nals)
        free(nals);

    for (int k = 0; k < SYNCN_H264_TAP_MAX_READERS; k++) {
        tap_reader *r = &tap->readers[k];
        if (r->fd < 0)
            continue;

        if (!reader_flush(tap, k))
            continue;
        if (r->pending_off < r->pending_len) {
            if (r->started) {
                r->need_keyframe = true;
                r->sent_sps = false;
                r->sent_pps = false;
            }
            continue;
        }

        const bool was_started = r->started;
        if (!was_started) {
            if (!has_sps)
                continue;
            r->started = true;
            r->need_keyframe = false;
        } else if (r->need_keyframe) {
            if (!has_sps && !has_idr)
                continue;
            r->need_keyframe = false;
        }

        const uint8_t *body = (!was_started && first_sps) ? first_sps : nal;
        const size_t body_len = (size_t)((nal + len) - body);
        const bool pps_in_body = (!was_started && first_sps) ? has_pps_from_sps : has_pps;

        struct iovec iov[3];
        int iovcnt = 0;

        if (has_idr) {
            const bool sps_ok = has_sps || r->sent_sps;
            const bool pps_ok = pps_in_body || r->sent_pps;
            if (!sps_ok && tap->sps_len > 0) {
                iov[iovcnt].iov_base = tap->sps;
                iov[iovcnt].iov_len = tap->sps_len;
                iovcnt++;
            }
            if (!pps_ok && tap->pps_len > 0) {
                iov[iovcnt].iov_base = tap->pps;
                iov[iovcnt].iov_len = tap->pps_len;
                iovcnt++;
            }
        }
        iov[iovcnt].iov_base = (void *)body;
        iov[iovcnt].iov_len = body_len;
        iovcnt++;

        if (reader_send_vecs(tap, k, iov, iovcnt)) {
            if (has_idr) {
                r->sent_sps = false;
                r->sent_pps = false;
            } else {
                if (has_sps)
                    r->sent_sps = true;
                if (pps_in_body)
                    r->sent_pps = true;
            }
        }
    }
}

void syncn_h264_tap_reset_stream(syncn_h264_tap *tap)
{
    if (!tap)
        return;
    for (int k = 0; k < SYNCN_H264_TAP_MAX_READERS; k++) {
        tap_reader *r = &tap->readers[k];
        if (r->fd < 0 || !r->started)
            continue;
        r->need_keyframe = true;
        r->sent_sps = false;
        r->sent_pps = false;
    }
}

unsigned syncn_h264_tap_reader_count(const syncn_h264_tap *tap)
{
    return tap ? tap->n_readers : 0;
}
