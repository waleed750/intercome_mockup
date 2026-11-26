#include "test.h"
#include "syncn/fanout.h"
#include "syncn/command.h"
#include <errno.h>
#include <stdlib.h>
typedef struct {
    uint64_t now;
    int next, closed[32], blocked[32], eof[32], partial;
    size_t bytes[32];
    uint8_t in[32][512], out[32][4096];
    size_t ilen[32], olen[32];
    int door_frames, unlocks, hangups;
} fake;
static int dial(void *u, const char *ip, int port)
{ fake *f = u; (void)ip; CHECK_EQ_INT(port, 8189); return ++f->next; }
static ssize_t transmit(void *u, int fd, const void *p, size_t n)
{
    fake *f = u;
    if (f->blocked[fd]) { errno = EAGAIN; return -1; }
    if (f->partial && n > 3) n = 3;
    f->bytes[fd] += n;
    if (f->olen[fd] + n <= sizeof f->out[fd]) { memcpy(f->out[fd] + f->olen[fd], p, n); f->olen[fd] += n; }
    return (ssize_t)n;
}
static ssize_t receive(void *u, int fd, void *p, size_t n)
{
    fake *f = u;
    if (f->eof[fd]) return 0;
    if (!f->ilen[fd]) { errno = EAGAIN; return -1; }
    if (n > f->ilen[fd]) n = f->ilen[fd];
    memcpy(p, f->in[fd], n); memmove(f->in[fd], f->in[fd]+n, f->ilen[fd]-n); f->ilen[fd]-=n;
    return (ssize_t)n;
}
static void shut(void *u, int fd) { ((fake *)u)->closed[fd]++; }
static uint64_t now(void *u) { return ((fake *)u)->now; }
static bool door(void *u, syncn_channel ch, const void *p, size_t n)
{
    fake *f = u; f->door_frames++;
    if (ch == SYNCN_CH_CONTROL) {
        size_t size; const char *s = syncn_command_payload(SYNCN_OUT_OPEN_DOOR, &size);
        if (size == n && !memcmp(s, p, n)) f->unlocks++;
        if (syncn_command_parse(p, n) == SYNCN_IN_HANGUP) f->hangups++;
    }
    return true;
}
static void command(fake *f, int fd, syncn_outbound_cmd cmd)
{ f->ilen[fd] = syncn_command_frame(cmd, f->in[fd], sizeof f->in[fd]); }
static syncn_fanout *make(fake *f)
{
    const syncn_fanout_ops_t ops = {dial, transmit, receive, shut, now};
    return syncn_fanout_create(&ops, f, door, f);
}
void suite_fanout(void)
{
    SUITE("fanout injected I/O");
    fake f = {0}; syncn_fanout *r = make(&f); CHECK(r != NULL);
    syncn_peer_t peers[2] = {{.ip="127.0.0.3"}, {.ip="127.0.0.4"}};
    syncn_fanout_begin(r, peers, 2, 8189);
    const char opening[] = "{\"command\":\"Call\"}";
    syncn_fanout_frame(r, SYNCN_CH_CONTROL, opening, sizeof opening-1);
    syncn_fanout_tick(r);
    CHECK(f.olen[1] > 8); CHECK_EQ_INT(f.olen[1], f.olen[2]);
    CHECK(!memcmp(f.out[1]+8, opening, sizeof opening-1));
    command(&f, 2, SYNCN_OUT_OPEN_DOOR); syncn_fanout_tick(r); CHECK_EQ_INT(f.unlocks, 0);
    /* Both answers are available in the same I/O pass; one linearized winner. */
    command(&f, 1, SYNCN_OUT_ANSWER_PLAIN); command(&f, 2, SYNCN_OUT_ANSWER_PLAIN);
    syncn_fanout_tick(r); CHECK_EQ_INT(syncn_fanout_winner(r), 1);
    CHECK(!syncn_fanout_local_answer(r)); CHECK(f.closed[2]);
    command(&f, 1, SYNCN_OUT_OPEN_DOOR); syncn_fanout_tick(r); CHECK_EQ_INT(f.unlocks, 1);
    syncn_fanout_end(r); syncn_fanout_tick(r); CHECK(f.closed[1]);
    syncn_fanout_destroy(r);

    memset(&f, 0, sizeof f); r = make(&f); syncn_fanout_begin(r, peers, 2, 8189);
    CHECK(syncn_fanout_local_answer(r)); command(&f, 1, SYNCN_OUT_ANSWER_PLAIN);
    syncn_fanout_tick(r); CHECK_EQ_INT(syncn_fanout_winner(r), 0); CHECK_EQ_INT(f.door_frames, 0);
    CHECK(f.closed[1] && f.closed[2]); syncn_fanout_destroy(r);

    /* Slow peer never holds up another; connection timeout uses fake time. */
    memset(&f, 0, sizeof f); r = make(&f); syncn_fanout_begin(r, peers, 2, 8189);
    f.blocked[1] = 1;
    uint8_t *large = calloc(1, 700000); CHECK(large != NULL);
    syncn_fanout_frame(r, SYNCN_CH_VIDEO, large, 700000); syncn_fanout_tick(r);
    syncn_fanout_frame(r, SYNCN_CH_VIDEO, large, 700000); syncn_fanout_tick(r);
    CHECK(!f.closed[1]); CHECK(!f.closed[2]);
    f.now = 1000; syncn_fanout_tick(r); CHECK(f.closed[1]); CHECK(!f.closed[2]);
    free(large); syncn_fanout_destroy(r);

    /* Established slow follower drops a whole frame, preserving the stream. */
    memset(&f, 0, sizeof f); r = make(&f); syncn_fanout_begin(r, peers, 2, 8189);
    syncn_fanout_frame(r, SYNCN_CH_CONTROL, opening, sizeof opening-1); syncn_fanout_tick(r);
    size_t prefix = f.bytes[1]; f.blocked[1] = 1;
    large = calloc(1, 700000); CHECK(large != NULL);
    syncn_fanout_frame(r, SYNCN_CH_VIDEO, large, 700000); syncn_fanout_tick(r);
    syncn_fanout_frame(r, SYNCN_CH_VIDEO, large, 700000); syncn_fanout_tick(r);
    CHECK_EQ_INT(f.bytes[2] - prefix, 1400016);
    f.blocked[1] = 0; syncn_fanout_tick(r);
    CHECK_EQ_INT(f.bytes[1] - prefix, 700008);
    /* Winner disconnect ends the door call; loser disconnect does not. */
    command(&f, 1, SYNCN_OUT_ANSWER_PLAIN); syncn_fanout_tick(r);
    f.eof[1] = 1; syncn_fanout_tick(r);
    CHECK_EQ_INT(f.hangups, 1); CHECK(!syncn_fanout_active(r));
    free(large); syncn_fanout_destroy(r);

    /* Partial sends preserve framing, terminal hangup follows queued bytes. */
    memset(&f, 0, sizeof f); r = make(&f); syncn_fanout_begin(r, peers, 1, 8189); f.partial = 1;
    syncn_fanout_frame(r, SYNCN_CH_CONTROL, opening, sizeof opening-1); syncn_fanout_tick(r);
    syncn_fanout_end(r); for (int i=0; i<100; i++) syncn_fanout_tick(r);
    CHECK(f.closed[1]); CHECK(!memcmp(f.out[1]+8, opening, sizeof opening-1));
    syncn_fanout_destroy(r);

    memset(&f, 0, sizeof f); r = make(&f);
    CHECK(syncn_fanout_preview(r, 1)); CHECK(!syncn_fanout_preview(r, 2));
    command(&f, 1, SYNCN_OUT_OPEN_DOOR); syncn_fanout_tick(r); CHECK_EQ_INT(f.unlocks, 1);
    command(&f, 1, SYNCN_OUT_HANGUP); syncn_fanout_tick(r); CHECK_EQ_INT(f.hangups, 1);
    syncn_fanout_end(r); syncn_fanout_tick(r); syncn_fanout_destroy(r);
}
#ifdef SYNCN_SOCKET_FREE_TEST_MAIN
int syncn_tests_run, syncn_tests_failed;
const char *syncn_current_suite = "";
void suite_peers(void);
int main(void)
{
    suite_peers(); suite_fanout();
    printf("%d checks, %d failed\n", syncn_tests_run, syncn_tests_failed);
    return syncn_tests_failed != 0;
}
#endif
