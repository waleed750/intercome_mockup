/* SPDX-License-Identifier: MIT */
/*
 * WebRTC audio processing (AEC3 echo canceller, AGC2 gain, noise
 * suppression) behind a small C interface, for aec = webrtc.
 *
 * Why: on the T10P the panel speaker reaches its own microphone array far
 * louder than the person in front of it. Speex's linear canceller plus its
 * residual suppressor could not remove that without also removing the
 * talker (2026-11-10 bench calls: the visitor heard himself at -30 dB of
 * suppression, and the panel voice went quiet). AEC3 is built for exactly a
 * loudspeaker next to the microphone.
 *
 * Adapted from the 2026-09-17 wrapper for the old panel (intercom_core
 * commit b6ea326, flutterpi/src/syncn_intercom_aec3.cpp).
 *
 * Frames are the daemon's 20 ms; APM wants 10 ms, so each call runs two
 * halves. 8 kHz mono only. Not thread-safe across one instance's capture and
 * render calls from different threads unless the caller orders them; the
 * daemon calls both from its single audio thread.
 */
#ifndef SYNCN_AEC_WEBRTC_H
#define SYNCN_AEC_WEBRTC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct syncn_wapm syncn_wapm;

typedef struct {
    int   ns_level;        /* 0 off, 1 low, 2 moderate, 3 high, 4 very high */
    bool  agc_adaptive;    /* AGC2 adaptive digital gain                     */
    float fixed_gain_db;   /* AGC2 fixed digital gain, 0..50                 */
    bool  high_pass;       /* APM's own high-pass filter                     */
} syncn_wapm_config;

/* NULL on failure (rate other than 8000/16000, or the library refused). */
syncn_wapm *syncn_wapm_create(int rate, const syncn_wapm_config *cfg);
void        syncn_wapm_destroy(syncn_wapm *w);

/* The loudspeaker signal (or the hardware loopback of it), one 20 ms frame. */
bool syncn_wapm_render(syncn_wapm *w, const int16_t *far, size_t samples);

/* The microphone, one 20 ms frame, processed in place. delay_ms is the
 * render-to-capture delay hint; AEC3 refines it itself. */
bool syncn_wapm_capture(syncn_wapm *w, int16_t *near_end, size_t samples, int delay_ms);

#ifdef __cplusplus
}
#endif

#endif
