#include "syncn/fanout.h"
#include "syncn/command.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#define QUEUE_MAX (1024u * 1024u)
typedef struct {
    int fd, id;
    syncn_parser *parser;
    uint8_t *queue;
    size_t len, sent;
    uint64_t deadline;
    bool connected, closing, abort;
    struct syncn_fanout *owner;
} follower;
struct syncn_fanout {
    syncn_fanout_ops_t ops;
    void *io, *user;
    syncn_fanout_door_fn door;
    follower peers[SYNCN_FANOUT_MAX];
    int winner;
    bool active;
};
static void drop(follower *p)
{
    if (p->fd >= 0) p->owner->ops.close(p->owner->io, p->fd);
    p->fd = -1;
    syncn_parser_free(p->parser); p->parser = NULL;
    free(p->queue); p->queue = NULL; p->len = p->sent = 0;
}
static bool queue(follower *p, syncn_channel ch, const void *data, size_t len)
{
    if (p->fd < 0 || len > QUEUE_MAX - 8 || p->len - p->sent > QUEUE_MAX - 8 - len) return false;
    size_t pending = p->len - p->sent;
    uint8_t *q = malloc(pending + 8 + len);
    if (!q) return false;
    if (pending) memcpy(q, p->queue + p->sent, pending);
    syncn_frame_write_header(q + pending, ch, (uint32_t)len);
    if (len) memcpy(q + pending + 8, data, len);
    free(p->queue); p->queue = q; p->sent = 0; p->len = pending + 8 + len;
    return true;
}
static void hangup(follower *p)
{
    /* Never cut a partially transmitted frame. If a slow endpoint cannot
     * queue the terminal control frame, disconnect it instead. */
    size_t n; const char *s = syncn_command_payload(SYNCN_OUT_HANGUP, &n);
    if (!queue(p, SYNCN_CH_CONTROL, s, n)) p->abort = true;
    p->closing = true;
    p->deadline = p->owner->ops.now(p->owner->io) + 1000;
}
static bool claim(syncn_fanout *f, int id)
{
    if (!f->active) return true;
    if (f->winner >= 0) return f->winner == id;
    f->winner = id;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++)
        if (f->peers[i].fd >= 0 && f->peers[i].id != id) hangup(&f->peers[i]);
    return true;
}
static int incoming(syncn_channel ch, const uint8_t *data, size_t len, void *u)
{
    follower *p = u; syncn_fanout *f = p->owner;
    if (!f->active || p->closing) return 0;
    bool answer = false, allowed = ch == SYNCN_CH_AUDIO;
    if (ch == SYNCN_CH_CONTROL) {
        cJSON *root = cJSON_ParseWithLength((const char *)data, len);
        cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "command");
        if (!cmd) cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
        if (cJSON_IsString(cmd)) {
            answer = !strcasecmp(cmd->valuestring, "Answer");
            allowed = answer || !strcasecmp(cmd->valuestring, "StartTalk") ||
                !strcasecmp(cmd->valuestring, "OpenDoor") || !strcasecmp(cmd->valuestring, "HangUp");
        }
        cJSON_Delete(root);
    }
    if (answer && !claim(f, p->id)) { hangup(p); return 0; }
    if (allowed && f->winner == p->id) f->door(f->user, ch, data, len);
    return 0;
}
syncn_fanout *syncn_fanout_create(const syncn_fanout_ops_t *ops, void *io, syncn_fanout_door_fn door, void *u)
{
    if (!ops || !ops->connect || !ops->send || !ops->recv || !ops->close || !ops->now || !door) return NULL;
    syncn_fanout *f = calloc(1, sizeof *f); if (!f) return NULL;
    f->ops = *ops; f->io = io; f->door = door; f->user = u; f->winner = -1;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++) { f->peers[i].fd = -1; f->peers[i].owner = f; f->peers[i].id = i + 1; }
    return f;
}
void syncn_fanout_destroy(syncn_fanout *f)
{
    if (!f) return;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++) drop(&f->peers[i]);
    free(f);
}
void syncn_fanout_begin(syncn_fanout *f, const syncn_peer_t *peers, int n, int port)
{
    if (!f) return;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++) drop(&f->peers[i]);
    f->active = true; f->winner = -1;
    for (int i = 0; i < n && i < SYNCN_FANOUT_MAX; i++) {
        follower *p = &f->peers[i];
        p->fd = f->ops.connect(f->io, peers[i].ip, port);
        p->connected = p->closing = p->abort = false; p->deadline = f->ops.now(f->io) + 1000;
        if (p->fd >= 0 && !(p->parser = syncn_parser_new(65536))) drop(p);
    }
}
bool syncn_fanout_preview(syncn_fanout *f, int fd)
{
    if (!f || f->active) return false;
    syncn_fanout_begin(f, NULL, 0, 0);
    follower *p = &f->peers[0]; p->fd = fd; p->connected = true;
    p->parser = syncn_parser_new(65536);
    if (!p->parser) { p->fd = -1; f->active = false; return false; }
    f->winner = 1; return true;
}
void syncn_fanout_frame(syncn_fanout *f, syncn_channel ch, const void *data, size_t len)
{
    if (!f || !f->active) return;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++) {
        follower *p = &f->peers[i];
        if (!p->closing && (f->winner < 0 || f->winner == p->id)) {
            if (!queue(p, ch, data, len) && ch == SYNCN_CH_CONTROL && p->fd >= 0) drop(p);
        }
    }
}
void syncn_fanout_end(syncn_fanout *f)
{
    if (!f || !f->active) return;
    f->active = false;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++) if (f->peers[i].fd >= 0) hangup(&f->peers[i]);
}
bool syncn_fanout_local_answer(syncn_fanout *f) { return !f || claim(f, 0); }
int syncn_fanout_winner(const syncn_fanout *f) { return f ? f->winner : -1; }
bool syncn_fanout_active(const syncn_fanout *f) { return f && f->active; }
static bool pending(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOTCONN; }
void syncn_fanout_tick(syncn_fanout *f)
{
    if (!f) return;
    for (int i = 0; i < SYNCN_FANOUT_MAX; i++) {
        follower *p = &f->peers[i];
        if (p->fd < 0) continue;
        bool failed = p->abort;
        if (!failed && p->sent < p->len) {
            ssize_t n = f->ops.send(f->io, p->fd, p->queue + p->sent, p->len - p->sent);
            if (n > 0) { p->sent += (size_t)n; p->connected = true; }
            else if (!n || !pending()) failed = true;
        }
        if (!failed && !p->closing) {
            uint8_t buf[8192];
            ssize_t n = f->ops.recv(f->io, p->fd, buf, sizeof buf);
            if (n > 0) { p->connected = true; if (syncn_parser_feed(p->parser, buf, (size_t)n, incoming, p)) failed = true; }
            else if (!n || !pending()) failed = true;
        }
        if ((!p->connected || p->closing) && f->ops.now(f->io) >= p->deadline) failed = true;
        if (p->closing && p->sent == p->len) failed = true;
        if (failed) {
            bool winner = f->active && f->winner == p->id;
            drop(p);
            if (winner) {
                size_t n; const char *s = syncn_command_payload(SYNCN_OUT_HANGUP, &n);
                f->door(f->user, SYNCN_CH_CONTROL, s, n); syncn_fanout_end(f);
            }
        }
    }
}
