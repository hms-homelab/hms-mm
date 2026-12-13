/* The AirSense 11's spool pull, checked on the host.
 *
 *   cc -Wall -Wextra -I miner/main miner/test/host/test_as11_pull.c \
 *      miner/main/as11_pull.c -o /tmp/t && /tmp/t
 */
#include <stdio.h>
#include <string.h>

#include "as11_pull.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void test_compose(void)
{
    char t[200];
    CHECK(as11_req_compose_pull(6, 3, 0, t, sizeof(t)) > 0);
    CHECK(strcmp(t, "{\"id\":6,\"jsonrpc\":\"1.0\",\"method\":\"PullSpoolFragments\",\"params\":"
                    "{\"maxFragmentSize\":2808,\"maxNotifications\":0,\"spoolId\":3}}") == 0);
    CHECK(as11_req_compose_pull(9, 16, AS11_SPOOL_WINDOW, t, sizeof(t)) > 0);
    CHECK(strcmp(t, "{\"id\":9,\"jsonrpc\":\"1.0\",\"method\":\"PullSpoolFragments\",\"params\":"
                    "{\"maxFragmentSize\":2808,\"maxNotifications\":4,\"spoolId\":16}}") == 0);
    CHECK(as11_req_compose_pull(9, 16, -3, t, sizeof(t)) > 0 && strstr(t, "\"maxNotifications\":0,"));
    /* a buffer too small composes nothing, never a cut call */
    CHECK(as11_req_compose_pull(9, 16, 4, t, 20) == 0 && t[0] == '\0');
}

static void test_replies(void)
{
    int32_t c;
    CHECK(!as11_req_reply_error("{\"id\":5,\"jsonrpc\":\"1.0\",\"result\":{\"spoolId\":3}}", &c) && c == 0);
    CHECK(as11_req_reply_spool_id("{\"id\":5,\"jsonrpc\":\"1.0\",\"result\":{\"spoolId\":3}}") == 3);
    CHECK(as11_req_reply_error("{\"id\":5,\"jsonrpc\":\"1.0\",\"error\":{\"code\":-32602,\"message\":\"Invalid Params\"}}", &c)
          && c == -32602);
    CHECK(as11_req_reply_spool_id("{\"id\":5,\"error\":{\"code\":-11002}}") == -1);
    /* an "error": inside a result's text is not the reply's error */
    CHECK(!as11_req_reply_error("{\"id\":5,\"jsonrpc\":\"1.0\",\"result\":{\"note\":\"\\\"error\\\":\"}}", &c));
    CHECK(as11_req_reply_error(NULL, &c) && c == 0);
    CHECK(as11_req_reply_error("{\"id\":5}", &c) && c == 0);
    CHECK(as11_req_reply_spool_id("{\"id\":5,\"result\":{}}") == -1);
}

static void test_pacing(void)
{
    as11_pace_t p;
    CHECK(AS11_SPOOL_WINDOW >= 1 && AS11_SPOOL_WINDOW <= 6);   /* inside the host's buffers */
    as11_pace_begin(&p, 4);
    /* fragments 0..3: the 4th completes the window, the next pull is due */
    CHECK(!as11_pace_due(&p, 1, false));
    CHECK(!as11_pace_due(&p, 2, false));
    CHECK(!as11_pace_due(&p, 3, false));
    CHECK(as11_pace_due(&p, 4, false));
    CHECK(!as11_pace_due(&p, 4, false));   /* once per window */
    CHECK(!as11_pace_due(&p, 7, false));
    CHECK(as11_pace_due(&p, 8, false));
    /* a terminal fragment never asks for more, even on a boundary */
    CHECK(!as11_pace_due(&p, 12, true));
    /* a 128-fragment page (one 6.25 Hz page of ~65 KB) takes 32 pulls */
    as11_pace_begin(&p, AS11_SPOOL_WINDOW);
    int pulls = 1;
    for (int seq = 1; seq <= 128; seq++) if (as11_pace_due(&p, seq, seq == 128)) pulls++;
    printf("  pacing: a 128-fragment page in %d pulls of %d\n", pulls, AS11_SPOOL_WINDOW);
    CHECK(pulls == 128 / AS11_SPOOL_WINDOW);
    /* unpaced (n 0): never due, the old single pull */
    as11_pace_begin(&p, 0);
    for (int seq = 1; seq < 200; seq++) CHECK(!as11_pace_due(&p, seq, false));
    as11_pace_begin(&p, -2);
    CHECK(!as11_pace_due(&p, 4, false));
}

int main(void)
{
    test_compose();
    test_replies();
    test_pacing();
    if (fails) { printf("test_as11_pull: %d FAILED\n", fails); return 1; }
    printf("test_as11_pull: all passed\n");
    return 0;
}
