/*
 * Scanner edge cases that a snapserver doesn't produce on its own: \u
 * escapes, input split at every byte, a notification before the response,
 * an error without an id, too deep nesting, cut values.
 *
 *   gcc -Icomponents/snapserver_rpc/include test/snapserver_rpc/scan_test.c
 *
 * Exit code: number of failed checks.
 */

#include "../../components/snapserver_rpc/snapserver_rpc.c"

static int failed;

#define CHECK(cond)                                   \
  do {                                                \
    if (cond) {                                       \
      printf("ok   %s\n", #cond);                     \
    } else {                                          \
      printf("FAIL %s (line %d)\n", #cond, __LINE__); \
      failed++;                                       \
    }                                                 \
  } while (0)

typedef struct {
  char name[SRPC_VALUE_MAX];
  char tags[3][SRPC_VALUE_MAX];
  char last[SRPC_VALUE_MAX];
  bool nameTruncated, ended;
  int values, starts, idx, lastIdx;
  char method[32];
} got_t;

static void cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
               void *ctx) {
  got_t *g = ctx;
  copy_str(g->method, sizeof(g->method), srpc_method(s));
  if (kind == SRPC_OBJECT_START || kind == SRPC_ARRAY_START) {
    g->starts++;
    return;
  }
  if (kind == SRPC_OBJECT_END && srpc_path_is(s, "")) {
    g->ended = true;
  }
  if (v == NULL) {
    return;
  }
  g->values++;
  copy_str(g->last, sizeof(g->last), v);
  if (srpc_path_is(s, "a.name")) {
    copy_str(g->name, sizeof(g->name), v);
    g->nameTruncated = srpc_truncated(s);
  } else if (srpc_path_is(s, "a.tags.*")) {
    int i = srpc_index(s, 0);
    g->lastIdx = i;
    if (i >= 0 && i < 3) {
      copy_str(g->tags[i], sizeof(g->tags[i]), v);
    }
  } else if (srpc_path_is(s, "a.tags.1")) {
    g->idx = 1;
  }
}

// the a.name of one response with id 1
static const char *name_of(const char *nameJson) {
  static got_t g;
  static srpc_error_t e;
  srpc_scan_t s;
  char msg[512];
  memset(&g, 0, sizeof(g));
  snprintf(msg, sizeof(msg), "{\"id\":1,\"result\":{\"a\":{\"name\":%s}}}",
           nameJson);
  scan_init(&s, false, 1, cb, &g, &e);
  scan_feed(&s, msg, (int)strlen(msg));
  return s.done ? g.name : "(not done)";
}

// valid UTF-8 (RFC 3629)
static bool utf8_ok(const char *p) {
  const unsigned char *u = (const unsigned char *)p;
  while (*u) {
    int n = *u < 0x80             ? 0
            : (*u & 0xE0) == 0xC0 ? 1
            : (*u & 0xF0) == 0xE0 ? 2
            : (*u & 0xF8) == 0xF0 ? 3
                                  : -1;
    if (n < 0) return false;
    u++;
    while (n--) {
      if ((*u & 0xC0) != 0x80) return false;
      u++;
    }
  }
  return true;
}

static void feed_bytewise(srpc_scan_t *s, const char *msg) {
  for (const char *p = msg; *p && !s->done; p++) {
    scan_feed(s, p, 1);
  }
}

int main(void) {
  srpc_scan_t s;
  got_t g;
  srpc_error_t e;

  // escapes and \u, fed one byte at a time, after a notification
  const char *msgs =
      "{\"jsonrpc\":\"2.0\",\"method\":\"Client.OnNameChanged\","
      "\"params\":{\"a\":{\"name\":\"ignored\"}}}\n"
      "{\"id\":7,\"jsonrpc\":\"2.0\",\"result\":{\"a\":{"
      "\"name\":\"q\\\"b\\\\s\\/n\\n\\u00fc\\u2603\","
      "\"tags\":[\"x\",\"y\",\"z\"],\"n\":-12.5e3,\"t\":true,\"z\":null}}}\n";
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 7, cb, &g, &e);
  feed_bytewise(&s, msgs);
  CHECK(s.done && !s.isError);
  CHECK(strcmp(g.name, "q\"b\\s/n?\xc3\xbc\xe2\x98\x83") == 0);
  CHECK(strcmp(g.tags[0], "x") == 0 && strcmp(g.tags[2], "z") == 0);
  CHECK(g.values == 7);  // name, 3 tags, n, t, z: not the notification's
  CHECK(strcmp(g.last, "null") == 0);
  CHECK(g.ended);
  CHECK(g.method[0] == '\0');

  // a response for another id is skipped
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 8, cb, &g, &e);
  feed_bytewise(&s, msgs);
  CHECK(!s.done && g.values == 0);

  // error without an id
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 9, cb, &g, &e);
  feed_bytewise(&s,
                "{\"error\":{\"code\":-32700,\"message\":\"Parse error\"},"
                "\"id\":null,\"jsonrpc\":\"2.0\"}\n");
  CHECK(s.done && s.isError && s.error->code == -32700);
  CHECK(strcmp(s.error->message, "Parse error") == 0);

  // a long value is cut and says so; keys of any length still match
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 1, cb, &g, &e);
  char longmsg[512];
  snprintf(longmsg, sizeof(longmsg),
           "{\"id\":1,\"result\":{\"a\":{\"aVeryLongKeyNameThatIsLongerThan"
           "AnyBuffer\":1,\"name\":\"%0100d\"}}}",
           0);
  scan_feed(&s, longmsg, (int)strlen(longmsg));
  CHECK(s.done && g.nameTruncated && strlen(g.name) == SRPC_VALUE_MAX - 1);

  // too deep
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 1, cb, &g, &e);
  const char *deep = "{\"id\":1,\"result\":[[[[[[[[[[[[1]]]]]]]]]]]]}";
  scan_feed(&s, deep, (int)strlen(deep));
  CHECK(s.overflow && !s.done);

  // notifications: method known, params reported
  memset(&g, 0, sizeof(g));
  scan_init(&s, true, 0, cb, &g, &e);
  feed_bytewise(&s, msgs);
  CHECK(strcmp(g.method, "Client.OnNameChanged") == 0);
  CHECK(strcmp(g.name, "ignored") == 0);

  // surrogate pairs: an emoji, also split across feeds
  CHECK(strcmp(name_of("\"\\ud83d\\ude00\""), "\xf0\x9f\x98\x80") == 0);
  CHECK(strcmp(name_of("\"a\\uD834\\uDD1Eb\""),
               "a\xf0\x9d\x84\x9e"
               "b") == 0);
  // halves without their partner become U+FFFD
  CHECK(strcmp(name_of("\"\\ud83dx\""), "\xef\xbf\xbdx") == 0);
  CHECK(strcmp(name_of("\"\\ude00\""), "\xef\xbf\xbd") == 0);
  CHECK(strcmp(name_of("\"\\ud83d\""), "\xef\xbf\xbd") == 0);
  CHECK(strcmp(name_of("\"\\ud83d\\n\""), "\xef\xbf\xbd?") == 0);
  CHECK(strcmp(name_of("\"\\ud83d\\ud83d\\ude00\""),
               "\xef\xbf\xbd\xf0\x9f\x98\x80") == 0);
  // bad hex digits count as 0, never more than 4 digits
  CHECK(strcmp(name_of("\"\\u00zz!\""), "?!") == 0);  // \u0000
  CHECK(utf8_ok(name_of("\"\\uzzzz\"")));

  // a cut value never ends inside a UTF-8 sequence
  {
    char j[300] = "\"";
    for (int i = 0; i < 40; i++) strcat(j, "\xc3\xbc");  // 80 bytes
    strcat(j, "\"");
    const char *n = name_of(j);
    CHECK(utf8_ok(n) && strlen(n) == 62);
    char k[300] = "\"x";
    for (int i = 0; i < 30; i++) strcat(k, "\xe2\x98\x83");  // 1 + 90 bytes
    strcat(k, "\"");
    n = name_of(k);
    CHECK(utf8_ok(n) && strlen(n) == 61);
    char m[300] = "\"";
    for (int i = 0; i < 20; i++) strcat(m, "\\ud83d\\ude00");  // 80 bytes
    strcat(m, "\"");
    n = name_of(m);
    CHECK(utf8_ok(n) && strlen(n) == 60);
  }

  // control characters, escaped or raw, become '?', also NUL
  CHECK(strcmp(name_of("\"ab\\u0000cd\""), "ab?cd") == 0);
  CHECK(strcmp(name_of("\"\x1b[2J\\u001b[31m\\n\\t\x7f\""), "?[2J?[31m???") ==
        0);
  CHECK(strcmp(name_of("\"\\u009b2J\""),
               "?"
               "?2J") == 0);  // C1 CSI
  // bytes that aren't valid UTF-8
  CHECK(strcmp(name_of("\"a\x80"
                       "b\""),
               "a?b") == 0);                                    // stray
  CHECK(strcmp(name_of("\"\xc0\xaf\""), "??") == 0);            // overlong
  CHECK(strcmp(name_of("\"\xe0\x80\xaf\""), "???") == 0);       // overlong
  CHECK(strcmp(name_of("\"\xed\xa0\x80\""), "???") == 0);       // surrogate
  CHECK(strcmp(name_of("\"\xf4\x90\x80\x80\""), "????") == 0);  // > U+10FFFF
  CHECK(strcmp(name_of("\"\xe2\x98x\""), "??x") == 0);          // incomplete
  CHECK(strcmp(name_of("\"\xe2\x98\""), "??") == 0);  // incomplete, not cut
  CHECK(strcmp(name_of("\"\xff\xfe\""), "??") == 0);
  CHECK(strcmp(name_of("\"\xf4\x8f\xbf\xbf \xc3\xbc\""),
               "\xf4\x8f\xbf\xbf \xc3\xbc") == 0);  // valid stays
  // literals too
  CHECK(strcmp(name_of("1\x1b"
                       "2"),
               "1?2") == 0);
  CHECK(strcmp(name_of("tru\xc3"), "tru?") == 0);

  // srpc_json_escape
  {
    char out[16];
    CHECK(srpc_json_escape(out, sizeof(out), "a\"b\\c") == 7 &&
          strcmp(out, "a\\\"b\\\\c") == 0);
    CHECK(srpc_json_escape(out, sizeof(out), "\x01\n\x7f") == 18 &&
          strcmp(out, "") == 0);  // needs 18 + 1
    char big[32];
    CHECK(srpc_json_escape(big, sizeof(big), "\x01\n\x7f") == 18 &&
          strcmp(big, "\\u0001\\u000a\\u007f") == 0);
    CHECK(srpc_json_escape(out, 4, "abc") == 3 && strcmp(out, "abc") == 0);
    CHECK(srpc_json_escape(out, 3, "abc") == 3 && strcmp(out, "") == 0);
    CHECK(srpc_json_escape(out, 4, "ab\"") == 4 && strcmp(out, "") == 0);
    CHECK(srpc_json_escape(NULL, 0, "x\"") == 3);
    CHECK(srpc_json_escape(out, sizeof(out), "\xc3\xbc") == 2 &&
          strcmp(out, "\xc3\xbc") == 0);
  }

  // array indices past 127 and past 65535
  {
    static char big[700000];
    int pos =
        snprintf(big, sizeof(big), "{\"id\":1,\"result\":{\"a\":{\"tags\":[");
    for (int i = 0; i < 70000; i++) {
      big[pos++] = '1';
      big[pos++] = ',';
    }
    pos += snprintf(big + pos, sizeof(big) - pos, "1]}}}");
    memset(&g, 0, sizeof(g));
    scan_init(&s, false, 1, cb, &g, &e);
    scan_feed(&s, big, 300 * 2 + 30);
    CHECK(g.lastIdx > 127);
    scan_feed(&s, big + 300 * 2 + 30, pos - (300 * 2 + 30));
    CHECK(s.done && g.lastIdx == 65535);
  }

  // control characters in an error message don't reach the log
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 1, cb, &g, &e);
  const char *esc =
      "{\"error\":{\"code\":1,\"message\":\"a\\u001b[31mb\\nc\"},\"id\":1}";
  scan_feed(&s, esc, (int)strlen(esc));
  CHECK(s.done && strcmp(e.message, "a?[31mb?c") == 0);

  // garbage around and between messages
  memset(&g, 0, sizeof(g));
  scan_init(&s, false, 3, cb, &g, &e);
  const char *junk =
      "]]}}xyz\"unterminated\n{\"id\":3,\"result\":{\"a\":{\"name\":\"ok\"}}}";
  scan_feed(&s, junk, (int)strlen(junk));
  CHECK(!s.overflow);

  printf("%d failed\n", failed);
  return failed;
}
