#include "syncn/call.h"
#include "syncn/fanout.h" /* fanout */
#include "syncn/audio.h"
#include "syncn/ipc.h"
#include "syncn/net.h"
#include "syncn/sip.h"
#include "syncn/util.h"
#include "syncn/video.h"
#include "syncn/h264_tap.h"
#include "syncn/ringer.h"
#include "syncn/talkbuf.h"

#include <stdatomic.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * The door only begins streaming once it has received both the Answer
 * handshake and a StartTalk. The one-second gap on the call path is deliberate
 * and was established by capture; the preview path sends it immediately,
 * without starting audio, purely as a wire trigger — without it, preview video
 * took four to seven seconds to appear.
 */
#define START_TALK_DELAY_MS 1000
#define STATS_INTERVAL_MS   5000

/* A preview refused straight after a call is retried this often, this many
 * times, before the ten-second cadence for an unreachable door takes over. */
#define PREVIEW_RETRY_MS    300
#define PREVIEW_FAST_RETRIES 6
enum { OWNER_NONE, OWNER_PANEL, OWNER_REMOTE };

struct syncn_call {
    syncn_config cfg;
    syncn_screen_info info;
    char alias_buf[SYNCN_STR_MAX];
    char serial_buf[32];
    char local_ip[64];
    char learned_door[64];

    int  listen_fd;
    syncn_responder *responder;
    syncn_ipc *ipc;
    syncn_conn *conn;
    syncn_sip *sip;            /* NULL unless [door] type is sip or both */
    uint64_t next_sip_ms;      /* when to look for the password file again */
    syncn_fanout *fanout; /* fanout */
    uint64_t relay_end_due; /* fanout */
    bool relay_ended; /* fanout: defer teardown until outside parser callbacks */
    syncn_audio *audio;

    syncn_call_state state;
    int owner;
    const char *end_reason;
    const char *ended_reason;
    atomic_bool remote_exclusive;
    bool talk_refused_logged;
    bool  running;
    bool  audio_wanted;        /* false for preview   */
    bool  start_talk_sent;
    bool  audio_failed;   /* reported once, not every loop iteration */
    uint64_t next_audio_retry_ms;
    unsigned audio_retry_count;
    uint64_t start_talk_due_ms;
    uint64_t next_stats_ms;

    FILE *video_dump;
    char  video_dump_path[SYNCN_STR_MAX + 32];
    syncn_video *video;
    syncn_h264_tap *h264_tap;

    /* Idle preview: when to next open one. 0 means as soon as we are idle. */
    uint64_t next_preview_ms;
    bool     preview_is_auto;   /* opened by the daemon, not the user */
    unsigned preview_retries;   /* consecutive previews that got no picture */
    bool         video_warned;   /* "cannot display" said once, not per call */
    /* Per-session, reset on teardown. Cumulative counters across calls make it
     * impossible to tell from a stats line whether the current call is healthy. */
    uint64_t video_frames, video_bytes;

    /* Remote listener and talker (control-socket audio tap). The tap sends the
     * door's sound out; talk replaces the panel microphone on the way to the
     * door. talk_active and the buffer are shared with the audio thread. */
    syncn_talkbuf talk;
    atomic_bool   talk_active;
    uint32_t      tap_seq;
    uint64_t      tap_sent;
};

static const char *door_address(const syncn_call *c);

const char *syncn_call_state_name(syncn_call_state s)
{
    switch (s) {
    case SYNCN_CALL_CONNECTING: return "connecting";
    case SYNCN_CALL_RINGING:    return "ringing";
    case SYNCN_CALL_CONNECTED:  return "connected";
    case SYNCN_CALL_PREVIEW:    return "preview";
    case SYNCN_CALL_IDLE:
    default:                    return "idle";
    }
}

syncn_call_state syncn_call_get_state(const syncn_call *c)
{
    return c ? c->state : SYNCN_CALL_IDLE;
}

/* Push the current state to every attached UI. Called on every transition, and
 * whenever a UI connects or asks — so a UI that starts mid-call shows the call
 * rather than an idle screen. */
static void publish_state(syncn_call *c)
{
    if (!c->ipc)
        return;

    const char *door = door_address(c);
    const char *ended = (c->state == SYNCN_CALL_IDLE) ? c->ended_reason : NULL;
    const char *answered_by =
        (c->state == SYNCN_CALL_PREVIEW) ? "" :
        (c->owner == OWNER_PANEL ? "panel" :
         c->owner == OWNER_REMOTE ? "remote" : "");
    const char *preview_by =
        (c->state == SYNCN_CALL_PREVIEW)
            ? (c->owner == OWNER_REMOTE ? "remote" : "panel")
            : "";
    char line[512];
    snprintf(line, sizeof line,
             "{\"event\":\"state\",\"state\":\"%s\",\"door\":\"%s\","
             "\"muted\":%s,\"audio\":%s,\"video_frames\":%llu,\"preview_auto\":%s,"
             "\"live_view\":%s,\"answered_by\":\"%s\",\"preview_by\":\"%s\"%s%s%s}",
             syncn_call_state_name(c->state),
             door ? door : "",
             (c->audio && syncn_audio_muted(c->audio)) ? "true" : "false",
             syncn_audio_running(c->audio) ? "true" : "false",
             (unsigned long long)c->video_frames,
             c->preview_is_auto ? "true" : "false",
             c->cfg.video_idle_preview ? "true" : "false",
             answered_by,
             preview_by,
             ended ? ",\"ended_reason\":\"" : "",
             ended ? ended : "",
             ended ? "\"" : "");
    syncn_ipc_broadcast(c->ipc, line);
    if (c->state == SYNCN_CALL_IDLE)
        c->ended_reason = NULL;
}

static void set_state(syncn_call *c, syncn_call_state s)
{
    if (c->state == s)
        return;
    LOG_INFO("call: %s -> %s", syncn_call_state_name(c->state), syncn_call_state_name(s));
    const bool was_ringing = (c->state == SYNCN_CALL_RINGING);
    c->state = s;
    /*
     * Busy means "do not call me": ringing, connecting, or in a call. A
     * preview is not that. It is the panel looking at the door, and a visitor
     * pressing the button during it must ring here, not at some other unit.
     * With the old rule the door read deviceBusy:1 in our discovery reply
     * during a preview and never even tried to connect.
     */
    c->info.device_busy = (s == SYNCN_CALL_IDLE || s == SYNCN_CALL_PREVIEW) ? 0 : 1;

    /* The ring follows the state. Starting is here; stopping is also done
     * explicitly by answer() and teardown(), before anything else wants the
     * speaker, because this runs after they have already opened it. */
    if (s == SYNCN_CALL_RINGING && c->cfg.ring)
        syncn_ringer_start(c->cfg.playback_device, c->cfg.ring_gain_db);
    else if (was_ringing)
        syncn_ringer_stop();

    publish_state(c);
}

/* --------------------------------------------------------- media plumbing --- */

/* Runs on the audio thread. Only enqueues — no allocation, no logging. */
static void on_uplink_audio(const uint8_t *alaw, size_t len, void *user)
{
    syncn_call *c = user;
    if (!c->conn)
        return;
    /*
     * A remote person is talking: their frame goes to the door instead of the
     * panel microphone. With none ready, silence -- never the panel microphone,
     * and never nothing, because the door stops sending sound when the uplink
     * stream stops.
     */
    if (atomic_load_explicit(&c->remote_exclusive, memory_order_acquire) || atomic_load_explicit(&c->talk_active, memory_order_acquire)) {
        uint8_t frame[SYNCN_TALK_FRAME];
        if (!syncn_talkbuf_pop(&c->talk, frame))
            memset(frame, 0xD5, sizeof frame);
        syncn_conn_send(c->conn, SYNCN_CH_AUDIO, frame, sizeof frame);
        return;
    }
    syncn_conn_send(c->conn, SYNCN_CH_AUDIO, alaw, len);
}

/* The remote microphone is released: stop swapping and forget what was queued. */
static void talk_stop(syncn_call *c)
{
    atomic_store_explicit(&c->talk_active, false, memory_order_release);
    syncn_talkbuf_request_clear(&c->talk);
}

/* Build a per-session filename from the configured path, so a later call does
 * not destroy an earlier capture. Losing the only recording of a fault to the
 * next test run is a bad way to spend a bench session. */
static void session_dump_path(const syncn_call *c, char *out, size_t cap)
{
    const char *base = c->cfg.video_dump_path;
    const char *dot  = strrchr(base, '.');
    const size_t stem_len = dot ? (size_t)(dot - base) : strlen(base);

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);

    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);

    snprintf(out, cap, "%.*s-%s%s", (int)stem_len, base, stamp,
             dot ? dot : ".h264");
}

/* ------------------------------------------------------------- video out --- */

/*
 * Hand a converted frame to the interface.
 *
 * The descriptor travels by SCM_RIGHTS, which duplicates it — the pool keeps
 * its own and the interface gets an independent handle to the same memory. The
 * id is how it comes back: the interface imports once per id, caches the
 * framebuffer, and returns the buffer with {"cmd":"frame_done","id":N} when it
 * has been scanned out.
 *
 * Returning false means nobody took it, and the pipeline puts the buffer
 * straight back rather than losing it to a consumer that was never told.
 */
static bool cb_frame(const syncn_frame_buffer *buf, uint64_t pts_us, void *user)
{
    syncn_call *c = user;

    if (!c->ipc || syncn_ipc_video_client_count(c->ipc) == 0)
        return false;

    char line[256];
    snprintf(line, sizeof line,
             "{\"event\":\"frame\",\"id\":%llu,\"width\":%u,\"height\":%u,"
             "\"stride\":%u,\"size\":%zu,\"format\":\"BGRA8888\",\"pts_us\":%llu}\n",
             (unsigned long long)buf->id, buf->width, buf->height,
             buf->stride, buf->size, (unsigned long long)pts_us);

    return syncn_ipc_send_fd(c->ipc, line, buf->fd);
}

/*
 * The geometry changed, so any framebuffer the interface imported for an
 * earlier id describes memory of the wrong size. Ids are never reused, so an
 * interface that ignores this cannot draw the wrong buffer — it only keeps a
 * cache it will never hit again.
 */
static void cb_video_reset(unsigned width, unsigned height, void *user)
{
    syncn_call *c = user;
    if (!c->ipc)
        return;

    char line[128];
    snprintf(line, sizeof line,
             "{\"event\":\"video_reset\",\"width\":%u,\"height\":%u}\n",
             width, height);
    syncn_ipc_broadcast(c->ipc, line);
}

/* The interface is gone and may be holding buffers it will never return. It
 * keeps its own descriptors, so the memory outlives us reclaiming the slots. */
static void cb_ui_gone(unsigned remaining, void *user)
{
    syncn_call *c = user;
    (void)remaining;
    if (c->video)
        syncn_video_consumer_gone(c->video);
}

static void start_video_pipeline(syncn_call *c)
{
    if (c->video)
        return;

    if (!syncn_video_available()) {
        if (!c->video_warned) {
            c->video_warned = true;
            LOG_WARN("video: cannot be displayed — %s. The call proceeds with "
                     "audio; set [video] present=file to keep the stream.",
                     syncn_video_unavailable_reason());
        }
        return;
    }

    const syncn_video_config vc = { .buffers = 0, .fast_output = true };
    c->video = syncn_video_create(&vc, cb_frame, cb_video_reset, c);
    if (!c->video && !c->video_warned) {
        c->video_warned = true;
        LOG_ERR("video: the display pipeline could not be started");
    }
}

static void stop_video_pipeline(syncn_call *c)
{
    if (!c->video)
        return;

    char line[512];
    syncn_video_format_stats(c->video, line, sizeof line);
    LOG_INFO("%s", line);

    syncn_video_destroy(c->video);
    c->video = NULL;

    if (c->ipc)
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"video_stopped\"}\n");
}

static void open_video_dump(syncn_call *c)
{
    if (c->video_dump)
        return;

    if (strcmp(c->cfg.video_present, "file") != 0) {
        /* 'drm' is the display path and is handled by the pipeline, not here.
         * Anything else means the stream is received and thrown away, which is
         * not obvious from the config file alone — so say it out loud. */
        if (strcmp(c->cfg.video_present, "drm") != 0)
            LOG_WARN("video: present=%s displays and saves nothing — video is "
                     "being received and discarded. Use present=drm to show it "
                     "or present=file to keep it.", c->cfg.video_present);
        return;
    }
    session_dump_path(c, c->video_dump_path, sizeof c->video_dump_path);

    c->video_dump = fopen(c->video_dump_path, "wb");
    if (c->video_dump)
        LOG_INFO("video: writing the door's H.264 stream to %s", c->video_dump_path);
    else
        LOG_WARN("video: cannot open %s: %s", c->video_dump_path, strerror(errno));
}

/*
 * Everything that has to happen when the door's stream starts arriving.
 *
 * Called from three places — an incoming call, a dialled call, and preview —
 * because in all three the picture should already be there by the time anyone
 * looks at the screen. Both halves are independent: a display path that cannot
 * start must not cost us the capture, which is how faults get diagnosed after
 * the fact.
 */
static void video_session_start(syncn_call *c)
{
    open_video_dump(c);
    if (strcmp(c->cfg.video_present, "drm") == 0)
        start_video_pipeline(c);
}

static void close_video_dump(syncn_call *c)
{
    if (!c->video_dump)
        return;
    fclose(c->video_dump);
    c->video_dump = NULL;
    LOG_INFO("video: %llu frames, %llu bytes written to %s",
             (unsigned long long)c->video_frames, (unsigned long long)c->video_bytes,
             c->video_dump_path);
}

/* ----------------------------------------------------------- audio start --- */

static void audio_start(syncn_call *c)
{
    if (c->audio || !c->audio_wanted)
        return;

    syncn_audio_config ac;
    syncn_audio_config_defaults(&ac);
    ac.capture_device   = c->cfg.capture_device;
    ac.playback_device  = c->cfg.playback_device;
    ac.aec              = syncn_aec_backend_from_name(c->cfg.aec);
    ac.aec_tail_ms      = c->cfg.aec_tail_ms;
    ac.aec_delay_ms     = c->cfg.aec_delay_ms;
    ac.duplex           = syncn_duplex_from_name(c->cfg.duplex_mode);
    ac.capture_channels = c->cfg.capture_channels;
    ac.mic_channels = c->cfg.mic_channels[0] ? c->cfg.mic_channels : NULL;
    ac.ref_channels = c->cfg.ref_channels;
    ac.aec_reference = c->cfg.aec_reference;
    ac.capture_channel  = c->cfg.capture_channel;
    ac.highpass_hz      = c->cfg.highpass_hz;
    ac.mic_gain_db      = c->cfg.mic_gain_db;
    ac.speaker_gain_db  = c->cfg.speaker_gain_db;
    ac.gate_threshold_dbfs = c->cfg.gate_threshold_dbfs;
    ac.gate_hangover_ms    = c->cfg.gate_hangover_ms;
    ac.uplink_ceiling_dbfs = c->cfg.uplink_ceiling_dbfs;
    ac.uplink_release_ms   = c->cfg.uplink_release_ms;
    ac.uplink_noise_floor_dbfs   = c->cfg.uplink_noise_floor_dbfs;
    ac.downlink_noise_floor_dbfs = c->cfg.downlink_noise_floor_dbfs;
    ac.uplink_noise_hangover_ms   = c->cfg.uplink_noise_hangover_ms;
    ac.downlink_noise_hangover_ms = c->cfg.downlink_noise_hangover_ms;
    ac.noise_release_ms   = c->cfg.noise_release_ms;
    ac.comfort_noise_dbfs = c->cfg.comfort_noise_dbfs;
    ac.near_priority_db   = c->cfg.near_priority_db;
    ac.denoise            = syncn_denoise_from_name(c->cfg.denoise);
    ac.denoise_downlink   = syncn_denoise_from_name(c->cfg.denoise_downlink);
    ac.denoise_wet        = (float)c->cfg.denoise_wet / 100.0f;
    ac.aec_denoise        = c->cfg.aec_denoise;
    ac.aec_noise_suppress_db = c->cfg.aec_noise_suppress_db;
    ac.aec_echo_suppress_db        = c->cfg.aec_echo_suppress_db;
    ac.aec_echo_suppress_active_db = c->cfg.aec_echo_suppress_active_db;
    ac.webrtc_ns_level = c->cfg.webrtc_ns_level;
    ac.webrtc_agc      = c->cfg.webrtc_agc;
    ac.webrtc_gain_db  = c->cfg.webrtc_gain_db;
    ac.return_cancel      = c->cfg.return_cancel;
    ac.return_tail_ms     = c->cfg.return_tail_ms;
    ac.return_noise_suppress_db = c->cfg.return_noise_suppress_db;
    ac.return_echo_db     = c->cfg.return_echo_db;
    ac.hold_floor_dbfs    = c->cfg.hold_floor_dbfs;
    ac.hold_loud_dbfs     = c->cfg.hold_loud_dbfs;
    ac.lowpass_hz         = c->cfg.lowpass_hz;
    ac.downlink_highpass_hz = c->cfg.downlink_highpass_hz;
    ac.presence_hz        = c->cfg.presence_hz;
    ac.presence_db        = c->cfg.presence_db;
    ac.jitter_target_ms = c->cfg.jitter_target_ms;

    c->audio = syncn_audio_start(&ac, on_uplink_audio, c);
    if (!c->audio) {
        LOG_ERR("call: audio failed to start — the call will be video only");
        c->next_audio_retry_ms = syncn_now_ms() + 500;
        c->audio_retry_count++;
    } else {
        c->next_audio_retry_ms = 0;
        c->audio_retry_count = 0;
        c->audio_failed = false;
    }
}

static void audio_stop(syncn_call *c)
{
    if (!c->audio)
        return;
    syncn_audio_stop(c->audio);
    c->audio = NULL;
}

/* -------------------------------------------------------------- handshake --- */

static void send_answer_sequence(syncn_call *c)
{
    const syncn_outbound_cmd *seq = syncn_answer_sequence();
    for (int i = 0; i < SYNCN_ANSWER_FRAME_COUNT; i++)
        syncn_conn_send_command(c->conn, seq[i]);
    LOG_INFO("call: Answer handshake sent (%d frames, all three spellings)",
             SYNCN_ANSWER_FRAME_COUNT);
}

static void schedule_start_talk(syncn_call *c, bool immediate)
{
    c->start_talk_sent    = false;
    c->start_talk_due_ms  = syncn_now_ms() + (immediate ? 0 : START_TALK_DELAY_MS);
}

/* ------------------------------------------------------------- teardown ---- */

static void teardown(syncn_call *c, const char *why, const char *default_reason)
{
    if (c->state == SYNCN_CALL_IDLE && !c->conn) {
        c->owner = OWNER_NONE;
        c->end_reason = NULL;
        c->ended_reason = NULL;
        c->talk_refused_logged = false;
        atomic_store_explicit(&c->remote_exclusive, false, memory_order_release);
        syncn_ipc_clear_remote_owner(c->ipc);
        return;
    }

    const bool was_call = (c->state == SYNCN_CALL_RINGING ||
                           c->state == SYNCN_CALL_CONNECTING ||
                           c->state == SYNCN_CALL_CONNECTED);
    const char *ended = NULL;
    if (was_call && default_reason)
        ended = c->end_reason ? c->end_reason : default_reason;
    c->end_reason = NULL;

    syncn_fanout_end(c->fanout); /* fanout */
    LOG_INFO("call: tearing down (%s)", why);
    syncn_ringer_stop();

    /*
     * When to look at the door again.
     *
     * After a call: now. The interface keeps the call's last frame on screen
     * until the preview's first one arrives, so every millisecond here is a
     * frozen picture, not a blank one -- and the door has taken a redial the
     * instant after a hang-up every time we have tried.
     *
     * After a preview that showed nothing: it was refused, most likely by a
     * door still finishing the previous call. Try again in a moment, a few
     * times, before falling back to the slow cadence.
     *
     * After a preview the door dropped: soon; the gap is the only cost.
     * After the user stopping one by hand: a good while, or the button does
     * nothing.
     */
    if (c->cfg.video_idle_preview) {
        const uint64_t now = syncn_now_ms();
        if (c->state != SYNCN_CALL_PREVIEW || c->video_frames > 0)
            c->preview_retries = 0;

        if (c->state != SYNCN_CALL_PREVIEW)
            c->next_preview_ms = now;
        else if (!c->preview_is_auto)
            c->next_preview_ms = now + 30000;
        else if (c->video_frames == 0 && c->preview_retries < PREVIEW_FAST_RETRIES) {
            c->preview_retries++;
            c->next_preview_ms = now + PREVIEW_RETRY_MS;
        } else
            c->next_preview_ms = now + 1500;
    }
    c->preview_is_auto = false;

    talk_stop(c);
    c->owner = OWNER_NONE;
    c->talk_refused_logged = false;
    atomic_store_explicit(&c->remote_exclusive, false, memory_order_release);
    syncn_ipc_clear_remote_owner(c->ipc);
    syncn_ipc_release_talk(c->ipc);
    audio_stop(c);
    c->audio_wanted = false;
    c->next_audio_retry_ms = 0;
    c->audio_retry_count = 0;
    stop_video_pipeline(c);
    close_video_dump(c);
    syncn_h264_tap_reset_stream(c->h264_tap);
    c->video_frames = 0;
    c->video_bytes  = 0;

    if (c->conn) {
        syncn_conn_close(c->conn);
        c->conn = NULL;
    }
    c->relay_ended = false; c->relay_end_due = 0; /* fanout */
    c->start_talk_sent = false;
    c->audio_failed    = false;
    c->ended_reason = ended;
    set_state(c, SYNCN_CALL_IDLE);
    c->ended_reason = NULL;
}

/* ---------------------------------------------------- connection callbacks --- */

static void cb_control(syncn_inbound_cmd cmd, const char *raw, size_t len, void *user)
{
    syncn_call *c = user;
    /* fanout: opening controls are copied from the first frame onward. */
    syncn_fanout_frame(c->fanout, SYNCN_CH_CONTROL, raw, len);
    if (syncn_fanout_active(c->fanout) && syncn_fanout_winner(c->fanout) > 0) {
        if (cmd == SYNCN_IN_HANGUP) c->relay_ended = true;
        return;
    }

    switch (cmd) {
    case SYNCN_IN_CALL:
        if (c->state == SYNCN_CALL_IDLE || c->state == SYNCN_CALL_CONNECTING) {
            LOG_INFO("call: *** INCOMING CALL from %s ***", syncn_conn_peer(c->conn));
            LOG_INFO("call: press 'a' to answer, 'h' to reject");
            set_state(c, SYNCN_CALL_RINGING);
            if (c->ipc) {
                char line[256];
                snprintf(line, sizeof line,
                         "{\"event\":\"incoming_call\",\"door\":\"%s\"}",
                         syncn_conn_peer(c->conn));
                syncn_ipc_broadcast(c->ipc, line);
            }
            /* Video starts ringing, before the user answers, so the picture is
             * already there the moment they accept. */
            video_session_start(c);
        }
        break;

    case SYNCN_IN_GET_CALL_INFO:
        /* The door re-asks mid-call. Answer with the whole sequence again,
         * verbatim — a partial reply is not accepted by every firmware. */
        if (c->state == SYNCN_CALL_CONNECTED) {
            LOG_INFO("call: door asked getCallInfo — re-sending the Answer sequence");
            send_answer_sequence(c);
        }
        break;

    case SYNCN_IN_HANGUP:
        LOG_INFO("call: the door hung up");
        if (!c->end_reason)
            c->end_reason = (c->state == SYNCN_CALL_RINGING) ? "timeout" : "door-hangup";
        c->relay_ended = true; /* fanout: parser still owns c->conn */
        break;

    case SYNCN_IN_UNKNOWN:
    default:
        break; /* ignored, by design */
    }
}

static void cb_audio(const uint8_t *alaw, size_t len, void *user)
{
    syncn_call *c = user;
    syncn_fanout_frame(c->fanout, SYNCN_CH_AUDIO, alaw, len); /* fanout */
    if (c->audio && !atomic_load_explicit(&c->remote_exclusive, memory_order_acquire))
        syncn_audio_push_downlink(c->audio, alaw, len);
    /* The same frame, for remote listeners. Runs on the thread that owns the
     * control sockets, and does nothing unless someone subscribed. */
    if (c->owner == OWNER_REMOTE && c->ipc && syncn_ipc_audio_client_count(c->ipc) > 0) {
        syncn_ipc_broadcast_audio(c->ipc, c->tap_seq++, alaw, len);
        c->tap_sent++;
    }
}

static void cb_video(const uint8_t *nal, size_t len, void *user)
{
    syncn_call *c = user;
    syncn_fanout_frame(c->fanout, SYNCN_CH_VIDEO, nal, len); /* fanout */
    c->video_frames++;
    c->video_bytes += len;

    /* Both, independently. A capture is how a fault gets diagnosed after the
     * fact, and the display path must never be the reason there is no
     * recording of one. */
    if (c->video_dump)
        fwrite(nal, 1, len, c->video_dump);

    if (c->video)
        syncn_video_feed(c->video, nal, len);

    if (c->h264_tap)
        syncn_h264_tap_feed(c->h264_tap, nal, len);
}

static void cb_closed(const char *reason, void *user)
{
    syncn_call *c = user;
    (void)reason;
    /* Do not tear down from inside the callback — the connection object is
     * still in use further up the stack. The loop notices and cleans up. */
    c->state = (c->state == SYNCN_CALL_IDLE) ? SYNCN_CALL_IDLE : c->state;
}

static const syncn_conn_callbacks CONN_CB = {
    .on_control = cb_control,
    .on_audio   = cb_audio,
    .on_video   = cb_video,
    .on_closed  = cb_closed,
};

/* ----------------------------------------------------------------- actions --- */

static const char *door_address(const syncn_call *c)
{
    if (!strcmp(c->cfg.door_type, "sip"))
        return "SIP";
    /* fanout: effective address follows the elected master in memory. */
    if (c->cfg.panels_enabled && syncn_peers_role() == 2)
        return syncn_peers_master_ip();
    if (c->cfg.door_address[0])
        return c->cfg.door_address;
    if (c->learned_door[0])
        return c->learned_door;
    return NULL;
}

/* A connection to the door, whichever kind it is. */
static syncn_conn *open_door_link(syncn_call *c, const char *addr)
{
    if (c->sip && (!strcmp(c->cfg.door_type, "sip") || syncn_sip_registered(c->sip))) {
        const int fd = syncn_sip_dial(c->sip);
        return fd < 0 ? NULL : syncn_conn_adopt(fd, "the SIP door", &CONN_CB, c);
    }
    return syncn_conn_dial(addr, c->cfg.door_port, 5000, &CONN_CB, c);
}

bool syncn_call_dial(syncn_call *c)
{
    if (c->state == SYNCN_CALL_PREVIEW && c->owner == OWNER_REMOTE) {
        LOG_INFO("call: panel taking over remote preview as a call");
        talk_stop(c);
        c->owner = OWNER_PANEL;
        c->preview_is_auto = false;
        c->talk_refused_logged = false;
        atomic_store_explicit(&c->remote_exclusive, false, memory_order_release);
        syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_release_talk(c->ipc);
        c->audio_wanted = true;
        video_session_start(c);
        audio_start(c);
        set_state(c, SYNCN_CALL_CONNECTED);
        return true;
    }
    if (c->state != SYNCN_CALL_IDLE) {
        LOG_WARN("call: already %s", syncn_call_state_name(c->state));
        return false;
    }
    const char *addr = door_address(c);
    if (!addr) {
        LOG_ERR("call: no door address. Set [door] address in the config, or wait "
                "for the door to broadcast so we can learn it.");
        return false;
    }

    c->conn = open_door_link(c, addr);
    if (!c->conn)
        return false;

    set_state(c, SYNCN_CALL_CONNECTING);
    c->audio_wanted = true;
    send_answer_sequence(c);
    video_session_start(c);
    schedule_start_talk(c, false);
    audio_start(c);
    set_state(c, SYNCN_CALL_CONNECTED);
    return true;
}

bool syncn_call_preview(syncn_call *c)
{
    if (c->state != SYNCN_CALL_IDLE) {
        LOG_WARN("call: already %s", syncn_call_state_name(c->state));
        return false;
    }
    const char *addr = door_address(c);
    if (!addr) {
        LOG_ERR("call: no door address for preview");
        return false;
    }

    c->conn = open_door_link(c, addr);
    if (!c->conn)
        return false;

    c->audio_wanted = false;
    send_answer_sequence(c);
    video_session_start(c);
    /* Immediately, and without starting audio: it is a wire trigger, not a
     * request to talk. */
    schedule_start_talk(c, true);
    set_state(c, SYNCN_CALL_PREVIEW);
    return true;
}

static bool syncn_call_preview_remote(syncn_call *c)
{
    if (c->state == SYNCN_CALL_PREVIEW) {
        if (c->owner == OWNER_REMOTE)
            return true;
        if (c->preview_is_auto) {
            c->preview_is_auto = false;
            c->owner = OWNER_REMOTE;
            publish_state(c);
            return true;
        }
        LOG_WARN("call: remote preview refused; panel preview already active");
        if (c->owner != OWNER_REMOTE)
            syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"preview_refused\",\"reason\":\"already previewing\"}");
        return false;
    }
    if (c->state != SYNCN_CALL_IDLE) {
        LOG_WARN("call: remote preview refused; already %s", syncn_call_state_name(c->state));
        if (c->owner != OWNER_REMOTE)
            syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"preview_refused\",\"reason\":\"busy\"}");
        return false;
    }
    const char *addr = door_address(c);
    if (!addr) {
        LOG_ERR("call: no door address for remote preview");
        syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"preview_refused\",\"reason\":\"no door address\"}");
        return false;
    }

    c->conn = open_door_link(c, addr);
    if (!c->conn) {
        syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"preview_refused\",\"reason\":\"dial failed\"}");
        return false;
    }

    c->owner = OWNER_REMOTE;
    c->preview_is_auto = false;
    c->audio_wanted = false;
    send_answer_sequence(c);
    video_session_start(c);
    schedule_start_talk(c, true);
    set_state(c, SYNCN_CALL_PREVIEW);
    return true;
}

static bool syncn_call_dial_remote(syncn_call *c)
{
    if (c->state == SYNCN_CALL_CONNECTED && c->owner == OWNER_REMOTE)
        return true;

    if (c->state == SYNCN_CALL_PREVIEW) {
        c->preview_is_auto = false;
        atomic_store_explicit(&c->remote_exclusive, true, memory_order_release);
        c->owner = OWNER_REMOTE;
        c->talk_refused_logged = false;
        c->audio_wanted = true;
        audio_start(c);
        LOG_INFO("call: remote call started from preview; panel speaker and microphone are off");
        set_state(c, SYNCN_CALL_CONNECTED);
        return true;
    }

    if (c->state != SYNCN_CALL_IDLE) {
        LOG_WARN("call: remote call refused; already %s", syncn_call_state_name(c->state));
        if (c->owner != OWNER_REMOTE)
            syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"answer_refused\",\"reason\":\"busy\"}");
        return false;
    }

    const char *addr = door_address(c);
    if (!addr) {
        LOG_ERR("call: no door address for remote call");
        syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"answer_refused\",\"reason\":\"no door address\"}");
        return false;
    }

    c->conn = open_door_link(c, addr);
    if (!c->conn) {
        syncn_ipc_clear_remote_owner(c->ipc);
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"answer_refused\",\"reason\":\"dial failed\"}");
        return false;
    }

    atomic_store_explicit(&c->remote_exclusive, true, memory_order_release);
    c->owner = OWNER_REMOTE;
    c->talk_refused_logged = false;
    set_state(c, SYNCN_CALL_CONNECTING);
    c->audio_wanted = true;
    send_answer_sequence(c);
    video_session_start(c);
    schedule_start_talk(c, false);
    audio_start(c);
    LOG_INFO("call: dialed remotely; panel speaker and microphone are off");
    set_state(c, SYNCN_CALL_CONNECTED);
    return true;
}

void syncn_call_answer(syncn_call *c)
{
    if (c->state != SYNCN_CALL_RINGING) {
        LOG_WARN("call: nothing is ringing");
        return;
    }
    if (!syncn_fanout_local_answer(c->fanout)) return; /* fanout */
    c->owner = OWNER_PANEL;
    /* The ringer holds the speaker. It has to have let go before the audio
     * engine opens the device, and stop() returns only once it has. */
    syncn_ringer_stop();

    c->audio_wanted = true;
    send_answer_sequence(c);
    schedule_start_talk(c, false);
    audio_start(c);
    set_state(c, SYNCN_CALL_CONNECTED);
}

static void syncn_call_answer_remote(syncn_call *c)
{
    if (c->state != SYNCN_CALL_RINGING) {
        LOG_WARN("call: remote answer refused; nothing is ringing");
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"answer_refused\",\"reason\":\"nothing is ringing\"}");
        syncn_ipc_clear_remote_owner(c->ipc);
        return;
    }
    if (!syncn_fanout_local_answer(c->fanout)) {
        syncn_ipc_broadcast(c->ipc, "{\"event\":\"answer_refused\",\"reason\":\"another panel answered\"}");
        syncn_ipc_clear_remote_owner(c->ipc);
        return;
    }
    syncn_ringer_stop();
    atomic_store_explicit(&c->remote_exclusive, true, memory_order_release);
    c->owner = OWNER_REMOTE;
    c->talk_refused_logged = false;
    c->audio_wanted = true;
    send_answer_sequence(c);
    schedule_start_talk(c, false);
    audio_start(c);
    LOG_INFO("call: answered remotely; panel speaker and microphone are off");
    set_state(c, SYNCN_CALL_CONNECTED);
}

static void call_hangup_with_reason(syncn_call *c, const char *reason)
{
    if (syncn_fanout_active(c->fanout) && syncn_fanout_winner(c->fanout) > 0) return; /* fanout */
    if (c->state == SYNCN_CALL_IDLE) {
        LOG_WARN("call: no call in progress");
        return;
    }
    if (!c->end_reason)
        c->end_reason = reason;
    if (c->conn)
        syncn_conn_send_command(c->conn, SYNCN_OUT_HANGUP);
    c->relay_ended = true; /* fanout: flush terminal command before close */
    syncn_fanout_end(c->fanout);
}

void syncn_call_hangup(syncn_call *c)
{
    if (syncn_fanout_active(c->fanout) && syncn_fanout_winner(c->fanout) > 0) return; /* fanout */
    call_hangup_with_reason(c, "panel-hangup");
}

void syncn_call_unlock(syncn_call *c)
{
    if (syncn_fanout_active(c->fanout) && syncn_fanout_winner(c->fanout) != 0) return; /* fanout */
    if (c->conn) {
        /* Ride the socket we already have. */
        syncn_conn_send_command(c->conn, SYNCN_OUT_OPEN_DOOR);
        LOG_INFO("call: OpenDoor sent on the active connection");
        return;
    }

    /*
     * Standalone unlock: no call, no open socket. Open a short-lived blocking
     * connection, send the handshake then OpenDoor, and close. It never enters
     * the call state machine — this is a fire-and-forget command.
     */
    if (c->sip && (!strcmp(c->cfg.door_type, "sip") || syncn_sip_registered(c->sip))) {
        syncn_sip_unlock(c->sip);
        return;
    }
    const char *addr = door_address(c);
    if (!addr) {
        LOG_ERR("call: no door address to unlock");
        return;
    }

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        LOG_ERR("call: socket: %s", strerror(errno));
        return;
    }
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port   = htons((uint16_t)c->cfg.door_port) };
    if (inet_pton(AF_INET, addr, &a.sin_addr) != 1) {
        LOG_ERR("call: bad door address '%s'", addr);
        close(fd);
        return;
    }

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        LOG_ERR("call: connect to door for unlock: %s", strerror(errno));
        close(fd);
        return;
    }

    uint8_t buf[512];
    size_t n = 0;
    const syncn_outbound_cmd *seq = syncn_answer_sequence();
    for (int i = 0; i < SYNCN_ANSWER_FRAME_COUNT; i++)
        n += syncn_command_frame(seq[i], buf + n, sizeof buf - n);
    n += syncn_command_frame(SYNCN_OUT_OPEN_DOOR, buf + n, sizeof buf - n);

    if (send(fd, buf, n, MSG_NOSIGNAL) == (ssize_t)n)
        LOG_INFO("call: standalone unlock sent to %s", addr);
    else
        LOG_ERR("call: standalone unlock failed: %s", strerror(errno));

    close(fd);
}

void syncn_call_toggle_mute(syncn_call *c)
{
    if (!c->audio) {
        LOG_WARN("call: audio is not running");
        return;
    }
    syncn_audio_set_mute(c->audio, !syncn_audio_muted(c->audio));
}

static void ipc_command(const syncn_ipc_message *msg, void *user)
{
    syncn_call *c = user;

    switch (msg->cmd) {
    case SYNCN_IPC_CMD_ANSWER:        syncn_call_answer(c);  break;
    case SYNCN_IPC_CMD_ANSWER_REMOTE: syncn_call_answer_remote(c); break;
    case SYNCN_IPC_CMD_REMOTE_GONE:
        if (c->owner == OWNER_REMOTE) {
            LOG_INFO("call: remote answerer left, hanging up");
            call_hangup_with_reason(c, "remote-left");
        }
        break;
    case SYNCN_IPC_CMD_CALL:           syncn_call_dial(c);           break;
    case SYNCN_IPC_CMD_CALL_REMOTE:    syncn_call_dial_remote(c);    break;
    case SYNCN_IPC_CMD_PREVIEW_START:  syncn_call_preview(c);        break;
    case SYNCN_IPC_CMD_PREVIEW_REMOTE: syncn_call_preview_remote(c); break;
    case SYNCN_IPC_CMD_UNLOCK:         syncn_call_unlock(c);         break;

    case SYNCN_IPC_CMD_REJECT:
    case SYNCN_IPC_CMD_HANGUP:
    case SYNCN_IPC_CMD_PREVIEW_STOP:
        /* Reject, hang up and stop-preview are the same wire action: tell the
         * door we are done and tear the connection down. */
        if (msg->cmd == SYNCN_IPC_CMD_PREVIEW_STOP &&
            c->owner == OWNER_REMOTE && c->ipc &&
            msg->client_index != syncn_ipc_remote_owner(c->ipc)) {
            break;
        }
        if (msg->cmd == SYNCN_IPC_CMD_HANGUP &&
            c->owner == OWNER_REMOTE && c->ipc &&
            msg->client_index == syncn_ipc_remote_owner(c->ipc))
            call_hangup_with_reason(c, "remote-hangup");
        else
            syncn_call_hangup(c);
        break;

    case SYNCN_IPC_CMD_SET_MUTE:
        if (c->audio) {
            syncn_audio_set_mute(c->audio, msg->flag);
            publish_state(c);
        }
        break;

    case SYNCN_IPC_CMD_FRAME_DONE:
        /* The interface has scanned this buffer out. Until it says so the
         * buffer cannot be written again without tearing, and the pool has
         * only a few — so a UI that stops sending these stops the picture,
         * visibly and with a log line, rather than wedging the daemon. */
        if (c->video)
            syncn_video_recycle(c->video, msg->id);
        break;

    case SYNCN_IPC_CMD_GET_STATE:
        publish_state(c);
        break;

    case SYNCN_IPC_CMD_TALK:
        if (c->owner != OWNER_REMOTE) {
            if (!c->talk_refused_logged) {
                LOG_WARN("call: remote talk refused because the call was answered on the panel");
                c->talk_refused_logged = true;
            }
            syncn_ipc_broadcast(c->ipc, "{\"event\":\"talk\",\"active\":false,\"reason\":\"answered on the panel\"}");
            break;
        }
        if (msg->client_index != syncn_ipc_remote_owner(c->ipc)) break;
        /* The IPC layer already decided who may talk. Starting also forgets
         * any frames left over from an earlier talker. */
        if (msg->flag) {
            syncn_talkbuf_request_clear(&c->talk);
            atomic_store_explicit(&c->talk_active, true, memory_order_release);
            LOG_INFO("call: a remote microphone now speaks to the door");
            syncn_ipc_broadcast(c->ipc, "{\"event\":\"talk\",\"active\":true}");
        } else {
            talk_stop(c);
            LOG_INFO("call: the panel microphone is back");
            syncn_ipc_broadcast(c->ipc, "{\"event\":\"talk\",\"active\":false}");
        }
        break;

    case SYNCN_IPC_CMD_AUDIO_IN:
        /* Only the connection that answered remotely may put sound on the
         * wire, and only while it holds talk. The IPC layer already refuses
         * other talkers; this is the second check, so a stale talk owner can
         * never slip the panel microphone in through the back door. */
        if (atomic_load_explicit(&c->talk_active, memory_order_acquire) &&
            msg->client_index == syncn_ipc_remote_owner(c->ipc) &&
            msg->alaw_len == SYNCN_TALK_FRAME)
            syncn_talkbuf_push(&c->talk, msg->alaw);
        break;

    case SYNCN_IPC_CMD_SUBSCRIBE_AUDIO:
    case SYNCN_IPC_CMD_SUBSCRIBE_VIDEO:
        break; /* handled inside the IPC layer */

    case SYNCN_IPC_CMD_UNKNOWN:
    default:
        break;
    }
}

/* fanout: only the winning endpoint reaches this callback. */
static bool relay_to_door(void *u, syncn_channel ch, const void *p, size_t n)
{
    syncn_call *c = u;
    bool ok = syncn_conn_send(c->conn, ch, p, n);
    if (ch == SYNCN_CH_CONTROL && syncn_command_parse(p, n) == SYNCN_IN_HANGUP)
        c->relay_ended = true;
    return ok;
}

/* ------------------------------------------------------------- lifecycle --- */

/* The panel's own SIP password: PANEL_PASSWORD=... in a private file. */
static bool sip_password(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    char line[256];
    bool ok = false;
    while (!ok && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!strncmp(line, "PANEL_PASSWORD=", 15) && line[15])
            ok = (size_t)snprintf(out, cap, "%s", line + 15) < cap;
    }
    fclose(f);
    return ok;
}

static void sip_start(syncn_call *c)
{
    syncn_sip_config sc;
    memset(&sc, 0, sizeof sc);
    snprintf(sc.server, sizeof sc.server, "%s", c->cfg.sip_server);
    snprintf(sc.user, sizeof sc.user, "%s", c->cfg.sip_user);
    snprintf(sc.door, sizeof sc.door, "%s", c->cfg.sip_door);
    snprintf(sc.unlock_digits, sizeof sc.unlock_digits, "%s", c->cfg.sip_unlock_digits);
    sc.port = c->cfg.sip_port;
    if (!sip_password(c->cfg.sip_secrets, sc.password, sizeof sc.password)) {
        /* A new panel makes the file after we start: keep looking. */
        if (!c->next_sip_ms)
            LOG_WARN("sip: no PANEL_PASSWORD in %s yet; the SIP door cannot ring this panel", c->cfg.sip_secrets);
        c->next_sip_ms = syncn_now_ms() + 5000;
        return;
    }
    c->sip = syncn_sip_start(&sc);
    memset(&sc, 0, sizeof sc);
}

syncn_call *syncn_call_create(const syncn_config *cfg)
{
    syncn_call *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->cfg = *cfg;

    syncn_screen_info_init(&c->info);
    c->info.appid    = c->cfg.appid;
    c->info.group_ip = c->cfg.group_ip;
    if (c->cfg.serial[0]) {
        c->info.serial = c->cfg.serial;
    } else if (syncn_local_mac_hex(c->serial_buf, sizeof c->serial_buf)) {
        /* The door's own indoor units identify themselves by MAC — the unit at
         * .160 advertises "fa72a237a18d". A blank serial is not a neutral
         * default: it is an indoor unit with no identity, which is the leading
         * suspicion for why this door accepts our call and then plays nothing.
         * Derive one rather than ship a blank. */
        c->info.serial = c->serial_buf;
        LOG_INFO("call: serial derived from MAC: %s", c->serial_buf);
    } else {
        c->info.serial = c->cfg.serial;
        LOG_WARN("call: no serial configured and no MAC found — advertising a blank serial");
    }

    if (c->cfg.alias[0]) {
        c->info.alias = c->cfg.alias;
    } else {
        /* Blank alias means "use the hostname" — one less thing to commission. */
        if (gethostname(c->alias_buf, sizeof c->alias_buf) != 0)
            snprintf(c->alias_buf, sizeof c->alias_buf, "SyncN Panel");
        c->info.alias = c->alias_buf;
    }

    if (syncn_local_ipv4(c->local_ip, sizeof c->local_ip)) {
        c->info.local_ip = c->local_ip;
        LOG_INFO("call: panel address %s", c->local_ip);
    } else {
        LOG_WARN("call: no local IPv4 found — the discovery reply will omit ip/localIp");
    }

    c->listen_fd = -1;
    if (strcmp(c->cfg.door_type, "sip") != 0) {
        c->listen_fd = syncn_listen_tcp(c->cfg.listen_port ? c->cfg.listen_port : c->cfg.door_port);
        if (c->listen_fd < 0) {
            free(c);
            return NULL;
        }

        c->responder = syncn_responder_start(&c->info);
        if (!c->responder)
            LOG_WARN("call: discovery responder unavailable — the door may not find us");
    }
    if (strcmp(c->cfg.door_type, "direct") != 0)
        sip_start(c);

    /* Not fatal: with no control socket the daemon still takes calls, it just
     * has no user interface attached. SYNCN_IPC_PATH exists for the test
     * harnesses, which must not depend on a writable /run; production leaves
     * it unset and gets the default path. */
    const char *ipc_path = getenv("SYNCN_IPC_PATH");
    c->ipc = syncn_ipc_start(ipc_path && *ipc_path ? ipc_path : NULL,
                             ipc_command, c);
    if (!c->ipc)
        LOG_WARN("call: no control socket — the UI will not be able to connect");
    else
        syncn_ipc_set_disconnect_handler(c->ipc, cb_ui_gone);

    if (c->cfg.video_h264_tap[0])
        c->h264_tap = syncn_h264_tap_start(c->cfg.video_h264_tap);

    /* fanout: discovery lifecycle stays with the call owner. */
    if (cfg->panels_enabled) {
        syncn_peers_start(cfg);
        c->fanout = syncn_fanout_create(syncn_fanout_net_ops(), NULL, relay_to_door, c);
    }
    return c;
}

void syncn_call_destroy(syncn_call *c)
{
    if (!c)
        return;
    teardown(c, "shutting down", NULL);
    if (c->listen_fd >= 0)
        close(c->listen_fd);
    syncn_sip_stop(c->sip);
    syncn_fanout_destroy(c->fanout); /* fanout */
    if (c->cfg.panels_enabled) syncn_peers_stop(); /* fanout */
    syncn_h264_tap_stop(c->h264_tap);
    syncn_ipc_stop(c->ipc);
    syncn_responder_stop(c->responder);
    free(c);
}

void syncn_call_stop(syncn_call *c) { if (c) c->running = false; }

/* The SIP door calls. Same rules as a direct one: it ends a preview, and is
 * told "busy" during a call. */
static void accept_sip(syncn_call *c)
{
    int fd;
    while ((fd = syncn_sip_take_incoming(c->sip)) >= 0) {
        if (c->conn && c->state == SYNCN_CALL_PREVIEW) {
            LOG_INFO("call: the SIP door calls during a preview — ending the preview to take the call");
            teardown(c, "call arriving during preview", NULL);
            c->next_preview_ms = 0;
        }
        if (c->conn) {
            uint8_t buf[128];
            const size_t n = syncn_command_frame(SYNCN_OUT_DEVICE_BUSY, buf, sizeof buf);
            send(fd, buf, n, MSG_NOSIGNAL);
            close(fd);
            continue;
        }
        c->conn = syncn_conn_adopt(fd, "the SIP door", &CONN_CB, c);
        syncn_peer_t followers[SYNCN_FANOUT_MAX];
        const int count = c->cfg.panels_enabled ? syncn_peers_followers(followers, SYNCN_FANOUT_MAX) : 0;
        if (c->conn && c->fanout && syncn_peers_role() == 1)
            syncn_fanout_begin(c->fanout, followers, count, c->cfg.listen_port ? c->cfg.listen_port : c->cfg.door_port);
    }
}

static void accept_pending(syncn_call *c)
{
    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        const int fd = accept(c->listen_fd, (struct sockaddr *)&peer, &plen);
        if (fd < 0)
            return;

        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);

        /* fanout: known followers request exclusive preview/call proxying. */
        syncn_peer_t followers[SYNCN_FANOUT_MAX];
        int count = c->cfg.panels_enabled ? syncn_peers_followers(followers, SYNCN_FANOUT_MAX) : 0;
        bool known = false;
        for (int i = 0; i < count; i++) if (!strcmp(followers[i].ip, ip)) known = true;
        if (known) {
            if (!c->conn && !syncn_fanout_active(c->fanout)) {
                const char *door = door_address(c);
                int upstream = door ? syncn_fanout_net_ops()->connect(NULL, door, c->cfg.door_port) : -1;
                if (upstream >= 0) c->conn = syncn_conn_adopt(upstream, door, &CONN_CB, c);
                if (c->conn && syncn_fanout_preview(c->fanout, fd)) {
                    set_state(c, SYNCN_CALL_PREVIEW);
                    continue;
                }
                if (c->conn) { syncn_conn_close(c->conn); c->conn = NULL; }
            }
            uint8_t busy[256];
            size_t n = syncn_command_frame(SYNCN_OUT_DEVICE_BUSY, busy, sizeof busy);
            n += syncn_command_frame(SYNCN_OUT_HANGUP, busy + n, sizeof busy - n);
            syncn_fanout_net_ops()->send(NULL, fd, busy, n);
            syncn_fanout_net_ops()->close(NULL, fd);
            continue;
        }

        if (c->conn && c->state == SYNCN_CALL_PREVIEW) {
            /*
             * The door is calling while we are watching it. A call beats a
             * look: drop the preview session and take the call on this new
             * connection, which then rings exactly as it would from idle.
             */
            LOG_INFO("call: door connected from %s during a preview — ending the preview to take the call", ip);
            teardown(c, "call arriving during preview", NULL);
            c->next_preview_ms = 0;
        }

        if (c->conn) {
            /*
             * A second door while we are busy. Tell it so and drop the socket
             * immediately — leaving it open would have it waiting for media
             * that is never coming.
             */
            LOG_INFO("call: second connection from %s while busy — sending deviceBusy", ip);
            uint8_t buf[128];
            const size_t n = syncn_command_frame(SYNCN_OUT_DEVICE_BUSY, buf, sizeof buf);
            send(fd, buf, n, MSG_NOSIGNAL);
            close(fd);
            continue;
        }

        LOG_INFO("call: door connected from %s", ip);
        if (!c->learned_door[0])
            snprintf(c->learned_door, sizeof c->learned_door, "%s", ip);

        char peer_name[64];
        snprintf(peer_name, sizeof peer_name, "%s:%u", ip, (unsigned)ntohs(peer.sin_port));
        c->conn = syncn_conn_adopt(fd, peer_name, &CONN_CB, c);
        /* fanout: connect asynchronously before reading any opening frames. */
        if (c->conn && c->fanout && syncn_peers_role() == 1)
            syncn_fanout_begin(c->fanout, followers, count, c->cfg.listen_port ? c->cfg.listen_port : c->cfg.door_port);
    }
}

static void report_stats(syncn_call *c)
{
    syncn_conn_stats ns;
    memset(&ns, 0, sizeof ns);
    if (c->conn)
        syncn_conn_get_stats(c->conn, &ns);

    syncn_audio_stats as;
    syncn_audio_get_stats(c->audio, &as);

    LOG_INFO("stats: %s owner=%s | net in=%llu out=%llu drop=%llu resync=%llu outbox=%u",
             syncn_call_state_name(c->state),
             c->owner == OWNER_PANEL ? "panel" : c->owner == OWNER_REMOTE ? "remote" : "none",
             (unsigned long long)ns.frames_in, (unsigned long long)ns.frames_out,
             (unsigned long long)ns.dropped_frames, (unsigned long long)ns.resyncs,
             ns.outbox_depth);

    if (c->video) {
        /* On its own line and in full. A frozen picture is diagnosed by which
         * counter is moving: au climbing with shown flat and buffer= rising
         * means the interface stopped returning buffers, which is a different
         * fault from decoded staying at zero. */
        char vline[512];
        syncn_video_format_stats(c->video, vline, sizeof vline);
        LOG_INFO("stats: %s", vline);
    }

    if (c->audio)
        LOG_INFO("stats: audio ticks=%llu rx=%llu under=%llu drop=%llu "
                 "xrun c/p=%llu/%llu late=%llu cpu=%.0f/%.0f%% jitter=%u(%llu trimmed) gated=%llu near_won=%llu spk_muted=%llu echo=%llu ret=%.0f/%.0fdB(%llu) held=%llu "
                 "aec=%s out/far=%.3f duplex=%s mic=%.1fdBFS(%s) near=%.1fdBFS uplink=%.1fdBFS far=%.1fdBFS(raw %.1f) clip=%llu sat=%llu lim=%llu ng_up=%llu ng_dn=%llu",
                 (unsigned long long)as.ticks,
                 (unsigned long long)as.downlink_received,
                 (unsigned long long)as.downlink_underruns,
                 (unsigned long long)as.downlink_dropped,
                 (unsigned long long)as.xruns_capture,
                 (unsigned long long)as.xruns_playback,
                 (unsigned long long)as.late_resyncs,
                 (double)as.cpu_avg_pct, (double)as.cpu_max_pct,
                 as.jitter_depth, (unsigned long long)as.downlink_trimmed, (unsigned long long)as.gated_ticks,
                 (unsigned long long)as.near_won_ticks,
                 (unsigned long long)as.speaker_muted_ticks,
                 (unsigned long long)as.echo_muted_ticks,
                 (double)as.return_total_db, (double)as.return_linear_db,
                 (unsigned long long)as.return_judged,
                 (unsigned long long)as.held_ticks,
                 syncn_aec_backend_name(as.aec_backend), (double)as.aec_residual,
                 syncn_duplex_name(as.duplex),
                 (double)as.mic_dbfs, syncn_channel_mode_name(as.capture_channel),
                 (double)as.near_dbfs, (double)as.uplink_dbfs, (double)as.far_dbfs,
                 (double)as.far_raw_dbfs,
                 (unsigned long long)as.clipped_samples,
                 (unsigned long long)as.saturated_samples,
                 (unsigned long long)as.limited_samples,
                 (unsigned long long)as.uplink_ng_frames,
                 (unsigned long long)as.downlink_ng_frames);

    if (c->tap_sent || atomic_load_explicit(&c->talk.pushed, memory_order_relaxed))
        LOG_INFO("stats: remote audio: to listeners sent=%llu | from talker in=%llu used=%llu "
                 "silence=%llu overflow=%llu stale=%llu",
                 (unsigned long long)c->tap_sent,
                 (unsigned long long)atomic_load_explicit(&c->talk.pushed, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&c->talk.popped, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&c->talk.silence, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&c->talk.overflow, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&c->talk.stale, memory_order_relaxed));

    if (c->video_frames)
        LOG_INFO("stats: video %llu NALs, %llu bytes",
                 (unsigned long long)c->video_frames, (unsigned long long)c->video_bytes);

    if (c->ipc) {
        char line[512];
        snprintf(line, sizeof line,
                 "{\"event\":\"stats\",\"state\":\"%s\",\"audio_rx\":%llu,"
                 "\"audio_ticks\":%llu,\"underruns\":%llu,\"xruns\":%llu,"
                 "\"aec\":\"%s\",\"residual\":%.3f,\"duplex\":\"%s\","
                 "\"video_frames\":%llu,\"net_drop\":%llu,\"mic_dbfs\":%.1f}",
                 syncn_call_state_name(c->state),
                 (unsigned long long)as.downlink_received,
                 (unsigned long long)as.ticks,
                 (unsigned long long)as.downlink_underruns,
                 (unsigned long long)(as.xruns_capture + as.xruns_playback),
                 syncn_aec_backend_name(as.aec_backend), (double)as.aec_residual,
                 syncn_duplex_name(as.duplex),
                 (unsigned long long)c->video_frames,
                 (unsigned long long)ns.dropped_frames,
                 (double)as.mic_dbfs);
        syncn_ipc_broadcast(c->ipc, line);
    }
}

static void handle_key(syncn_call *c, int ch)
{
    switch (ch) {
    case 'c': syncn_call_dial(c);        break;
    case 'p': syncn_call_preview(c);     break;
    case 'a': syncn_call_answer(c);      break;
    case 'h': syncn_call_hangup(c);      break;
    case 'u': syncn_call_unlock(c);      break;
    case 'm': syncn_call_toggle_mute(c); break;
    case 's': report_stats(c);           break;
    case 'q': syncn_call_stop(c);        break;
    case '?':
        LOG_INFO("keys: c=call  p=preview  a=answer  h=hangup  u=unlock  "
                 "m=mute  s=stats  q=quit");
        break;
    default:
        break;
    }
}

void syncn_call_run(syncn_call *c, bool interactive)
{
    c->running = true;
    c->next_stats_ms = syncn_now_ms() + STATS_INTERVAL_MS;

    if (interactive)
        LOG_INFO("keys: c=call  p=preview  a=answer  h=hangup  u=unlock  "
                 "m=mute  s=stats  q=quit");

    while (c->running) {
        struct pollfd pfd[12 + SYNCN_IPC_MAX_CLIENTS];
        int n = 0;

        const int idx_listen = n;
        pfd[n].fd = c->listen_fd; pfd[n].events = POLLIN; pfd[n].revents = 0; n++;

        int idx_sip = -1;
        if (c->sip) {
            idx_sip = n;
            pfd[n].fd = syncn_sip_incoming_fd(c->sip);
            pfd[n].events = POLLIN; pfd[n].revents = 0; n++;
        }

        int idx_resp = -1;
        if (c->responder) {
            idx_resp = n;
            pfd[n].fd = syncn_responder_fd(c->responder);
            pfd[n].events = POLLIN; pfd[n].revents = 0; n++;
        }

        int idx_conn = -1;
        if (c->conn) {
            idx_conn = n;
            pfd[n].fd = syncn_conn_fd(c->conn);
            pfd[n].events = syncn_conn_events(c->conn);
            pfd[n].revents = 0; n++;
        }

        int idx_stdin = -1;
        if (interactive) {
            idx_stdin = n;
            pfd[n].fd = 0; pfd[n].events = POLLIN; pfd[n].revents = 0; n++;
        }

        const int idx_ipc = n;
        const int n_ipc = syncn_ipc_poll_fds(c->ipc, pfd + n,
                                             (int)(sizeof pfd / sizeof pfd[0]) - n);
        n += n_ipc;

        const int idx_tap = n;
        const int n_tap = syncn_h264_tap_poll_fds(c->h264_tap, pfd + n,
                                                  (int)(sizeof pfd / sizeof pfd[0]) - n);
        n += n_tap;

        if (!c->sip && c->next_sip_ms && syncn_now_ms() >= c->next_sip_ms)
            sip_start(c);

        /* Short timeout: the StartTalk deadline is a one-second target and the
         * outbox needs draining promptly. */
        const int pr = poll(pfd, (nfds_t)n, 20);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            LOG_ERR("call: poll: %s", strerror(errno));
            break;
        }

        if (pfd[idx_listen].revents & POLLIN)
            accept_pending(c);

        if (idx_sip >= 0 && (pfd[idx_sip].revents & POLLIN))
            accept_sip(c);

        if (idx_resp >= 0 && (pfd[idx_resp].revents & POLLIN))
            syncn_responder_handle(c->responder, c->learned_door, sizeof c->learned_door);

        if (idx_conn >= 0 && pfd[idx_conn].revents) {
            if (!syncn_conn_handle(c->conn, pfd[idx_conn].revents))
                teardown(c, "connection lost",
                         c->state == SYNCN_CALL_RINGING ? "timeout" : "door-hangup");
        }

        if (n_ipc > 0)
            syncn_ipc_handle(c->ipc, pfd + idx_ipc, n_ipc);

        if (n_tap > 0)
            syncn_h264_tap_handle(c->h264_tap, pfd + idx_tap, n_tap);

        if (idx_stdin >= 0 && (pfd[idx_stdin].revents & POLLIN)) {
            char buf[64];
            const ssize_t rn = read(0, buf, sizeof buf);
            for (ssize_t i = 0; i < rn; i++)
                handle_key(c, buf[i]);
        }

        /* fanout: one bounded I/O pass per follower, then stop the local ring
         * when a remote endpoint wins without releasing the door connection. */
        syncn_fanout_tick(c->fanout);
        if (syncn_fanout_active(c->fanout) && syncn_fanout_winner(c->fanout) > 0 &&
            c->state == SYNCN_CALL_RINGING) {
            syncn_ringer_stop(); audio_stop(c); c->audio_wanted = false;
            set_state(c, SYNCN_CALL_CONNECTED);
        }
        if (c->relay_ended) {
            /* fanout: allow the terminal frame to drain before closing. */
            if (!c->relay_end_due) c->relay_end_due = syncn_now_ms() + 1000;
            syncn_conn_stats st; syncn_conn_get_stats(c->conn, &st);
            if (!st.outbox_depth || syncn_now_ms() >= c->relay_end_due)
                teardown(c, "remote hangup",
                         c->state == SYNCN_CALL_RINGING ? "timeout" : "door-hangup");
        }

        /*
         * Convert and publish whatever the decoder has ready.
         *
         * Every pass, unconditionally, and it never blocks: with nothing ready
         * it returns immediately, and with the interface holding every buffer
         * it drops the frame rather than waiting. Putting it here rather than
         * on its own thread is deliberate — video has no hard deadline the way
         * audio does, and a path with no locks has no locks to get wrong.
         */
        if (c->video)
            syncn_video_pump(c->video);

        /* The send-stuck detector. */
        if (c->conn && !syncn_conn_tick(c->conn))
            teardown(c, "send stalled", "door-hangup");

        /* StartTalk, once the delay has elapsed. */
        if (c->conn && !c->start_talk_sent && c->start_talk_due_ms &&
            syncn_now_ms() >= c->start_talk_due_ms &&
            (c->state == SYNCN_CALL_CONNECTED || c->state == SYNCN_CALL_PREVIEW)) {
            syncn_conn_send_command(c->conn, SYNCN_OUT_START_TALK);
            c->start_talk_sent = true;
            LOG_INFO("call: StartTalk sent — the door should begin streaming now");
        }

        /* An engine that has died mid-call must reach the UI, or the user
         * talks to nobody and blames the door. */
        if (c->audio && !syncn_audio_running(c->audio) && !c->audio_failed) {
            c->audio_failed = true;
            LOG_ERR("call: the audio engine has stopped — the call continues "
                    "with video only");
            publish_state(c);
            /* Release the failed ALSA handles before the retry. Without this,
             * audio_start() sees a non-NULL engine and silently refuses to
             * recreate it for the remainder of the call. */
            syncn_audio_stop(c->audio);
            c->audio = NULL;
            c->next_audio_retry_ms = syncn_now_ms() + 500;
            c->audio_retry_count++;
        }

        /* ALSA can still be busy for a short interval after the previous
         * session closes. Retry a failed audio open while the call remains
         * connected instead of permanently accepting a video-only call. */
        if (c->audio_wanted &&
            c->state == SYNCN_CALL_CONNECTED && !c->audio &&
            syncn_now_ms() >= c->next_audio_retry_ms &&
            c->audio_retry_count < 6) {
            LOG_WARN("call: retrying audio start (%u/6)", c->audio_retry_count + 1);
            audio_start(c);
            if (c->audio)
                publish_state(c);
        }

        if (syncn_now_ms() >= c->next_stats_ms) {
            c->next_stats_ms = syncn_now_ms() + STATS_INTERVAL_MS;
            if (c->state != SYNCN_CALL_IDLE)
                report_stats(c);
        }

        /* Idle preview: the door's picture on screen whenever nothing else is
         * happening. A failed dial right after a call is retried in a moment
         * (the door may still be closing the last session); one with no
         * address yet, or a door that stays unreachable, backs off ten
         * seconds rather than hammering. */
        if (c->cfg.video_idle_preview && c->state == SYNCN_CALL_IDLE && !c->conn &&
            syncn_now_ms() >= c->next_preview_ms) {
            if (syncn_call_preview(c)) {
                c->preview_is_auto = true;
                publish_state(c);
            } else if (c->preview_retries < PREVIEW_FAST_RETRIES) {
                c->preview_retries++;
                c->next_preview_ms = syncn_now_ms() + PREVIEW_RETRY_MS;
            } else {
                c->next_preview_ms = syncn_now_ms() + 10000;
            }
        }
    }

    teardown(c, "stopping", NULL);
}
