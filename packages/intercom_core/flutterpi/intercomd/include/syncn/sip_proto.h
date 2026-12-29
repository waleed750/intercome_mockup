/*
 * The pure half of the SIP door: messages, digest login, SDP, µ-law and the
 * H.264 unpacker. No sockets and no clock, so all of it is unit tested.
 */
#ifndef SYNCN_SIP_PROTO_H
#define SYNCN_SIP_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- digest --- */

void syncn_md5_hex(const void *data, size_t len, char out[33]);

/* Builds the value of an Authorization header from a WWW-Authenticate or
 * Proxy-Authenticate value. False when the challenge is not MD5 digest. */
bool syncn_sip_digest(const char *challenge, const char *user, const char *password,
                      const char *method, const char *uri, const char *cnonce,
                      char *out, size_t cap);

/* --------------------------------------------------------------- messages --- */

/* Header value by name (long form; the compact form is matched too), trimmed.
 * `index` picks one of several (Via). False when there is none. */
bool syncn_sip_header(const char *msg, const char *name, int index, char *out, size_t cap);
/* Status of a response, 0 for a request. */
int  syncn_sip_status(const char *msg);
/* Method of a request ("" for a response). */
void syncn_sip_method(const char *msg, char *out, size_t cap);
/* Value of ;name=value in a header value (not inside <...>), "" when absent. */
void syncn_sip_param(const char *value, const char *name, char *out, size_t cap);
/* The URI inside <...>, or the bare URI. */
void syncn_sip_uri(const char *value, char *out, size_t cap);
/* Start of the body, or "" . */
const char *syncn_sip_body(const char *msg);

/* -------------------------------------------------------------------- SDP --- */

typedef struct {
    char addr[64];         /* where the other side wants media           */
    int  audio_port;       /* 0 = no usable sound                        */
    int  audio_pt;         /* 8 A-law or 0 µ-law                         */
    int  dtmf_pt;          /* telephone-event, -1 when not offered       */
    int  video_port;       /* 0 = no H.264 video                         */
    int  video_pt;
    char video_fmtp[384];  /* as offered, without "a=fmtp:NN "           */
    /* Order and payload types of the media lines, so an answer can repeat them. */
    int  n_media;
    struct { char type[16]; char proto[16]; int pt; } media[6];
} syncn_sdp;

/* False when there is no sound this panel can handle. */
bool syncn_sdp_parse(const char *sdp, syncn_sdp *out);

/* An answer to `offer`, or our own offer when it is NULL. Returns the length. */
size_t syncn_sdp_build(const syncn_sdp *offer, const char *ip, int audio_port,
                       int video_port, unsigned version, char *out, size_t cap);

/* SPS and PPS from sprop-parameter-sets, as Annex-B. Returns the length. */
size_t syncn_sdp_sprop(const char *fmtp, uint8_t *out, size_t cap);

/* ------------------------------------------------------------------ sound --- */

uint8_t syncn_ulaw_to_alaw(uint8_t u);
uint8_t syncn_alaw_to_ulaw(uint8_t a);

/* ------------------------------------------------------------------ video --- */

/* One NAL unit, Annex-B with its start code. */
typedef void (*syncn_nal_cb)(const uint8_t *nal, size_t len, void *user);

typedef struct {
    uint8_t *buf;
    size_t   len, cap;
    bool     in_fu;        /* a fragmented NAL is being joined            */
    bool     have_seq;
    uint16_t seq;          /* the last packet                             */
    bool     lost;         /* set on a gap; the owner asks for a key frame */
    uint64_t nals, gaps;
} syncn_h264_rtp;

void syncn_h264_rtp_free(syncn_h264_rtp *u);
/* RFC 6184 single NAL, STAP-A and FU-A. `payload` is without the RTP header. */
void syncn_h264_rtp_feed(syncn_h264_rtp *u, uint16_t seq, const uint8_t *payload,
                         size_t len, syncn_nal_cb cb, void *user);

/* Payload of an RTP packet (header, CSRC, extension and padding removed).
 * False when it is not a valid RTP packet. */
bool syncn_rtp_parse(const uint8_t *pkt, size_t len, int *pt, uint16_t *seq,
                     uint32_t *ssrc, const uint8_t **payload, size_t *payload_len);

#ifdef __cplusplus
}
#endif
#endif /* SYNCN_SIP_PROTO_H */
