/*
 * The SIP door: this panel's phone on the panel's own SIP server (Asterisk).
 *
 * It registers, takes the door's calls and calls the door, on a thread of its
 * own. Each call reaches the call layer as a socket that carries the same
 * frames as the direct door connection (frame.h): "call" and "hangup"
 * commands, 160 byte A-law frames, one NAL unit per video frame. So ringing,
 * echo cancelling, decoding, remote answering and followers need not know
 * which kind of door it is.
 */
#ifndef SYNCN_SIP_H
#define SYNCN_SIP_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char server[64];        /* IPv4 of the SIP server, 127.0.0.1           */
    int  port;              /* 5060                                        */
    char user[32];          /* this panel, 101                             */
    char password[128];     /* never logged                                */
    char door[32];          /* the door's extension, 100                   */
    char unlock_digits[8];  /* sent in the call to open the door, "1"      */
} syncn_sip_config;

typedef struct syncn_sip syncn_sip;

syncn_sip *syncn_sip_start(const syncn_sip_config *cfg);
void       syncn_sip_stop(syncn_sip *s);

/* Readable when the door calls; take_incoming then returns the call's socket,
 * or -1. The caller owns it. */
int  syncn_sip_incoming_fd(const syncn_sip *s);
int  syncn_sip_take_incoming(syncn_sip *s);

/* Call the door. Returns at once with the call's socket (-1 on failure); it
 * closes when the door does not answer. */
int  syncn_sip_dial(syncn_sip *s);

/* Open the door with no call on: calls it, sends the digits, hangs up. */
bool syncn_sip_unlock(syncn_sip *s);

bool syncn_sip_registered(const syncn_sip *s);

#ifdef __cplusplus
}
#endif
#endif /* SYNCN_SIP_H */
