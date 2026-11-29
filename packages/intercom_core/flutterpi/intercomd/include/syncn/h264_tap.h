/*
 * Raw Annex-B H.264 Unix socket tap for external readers (e.g. go2rtc).
 *
 * Fans out the door's incoming NAL units from cb_video without touching the
 * panel's DRM decode path or ever blocking the door loop.
 */
#ifndef SYNCN_H264_TAP_H
#define SYNCN_H264_TAP_H

#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYNCN_H264_TAP_DEFAULT_PATH "/run/syncn/intercomd-h264.sock"
#define SYNCN_H264_TAP_MAX_READERS  2

typedef struct syncn_h264_tap syncn_h264_tap;

/* NULL or empty path disables the tap and returns NULL. */
syncn_h264_tap *syncn_h264_tap_start(const char *path);
void            syncn_h264_tap_stop(syncn_h264_tap *tap);

/* Append listen_fd and active reader fds to a poll set. Returns count added. */
int  syncn_h264_tap_poll_fds(syncn_h264_tap *tap, struct pollfd *out, int max);
void syncn_h264_tap_handle(syncn_h264_tap *tap, const struct pollfd *fds, int count);

/* Feed one cb_video payload (one or more Annex-B NAL units). Never blocks. */
void syncn_h264_tap_feed(syncn_h264_tap *tap, const uint8_t *nal, size_t len);

/* Mark connected readers to wait for the next SPS or IDR on the next stream. */
void syncn_h264_tap_reset_stream(syncn_h264_tap *tap);

unsigned syncn_h264_tap_reader_count(const syncn_h264_tap *tap);

#ifdef __cplusplus
}
#endif
#endif /* SYNCN_H264_TAP_H */
