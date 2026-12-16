/*
 * Fuzz test of the scanner: random bytes, mutated real responses and
 * generated hostile JSON, fed in random pieces. Checks that nothing crashes
 * (run it with the address and UB sanitizers) and that every value the
 * callback gets is within bounds.
 *
 *   gcc -O1 -g -fsanitize=address,undefined \
 *       -Icomponents/snapserver_rpc/include test/snapserver_rpc/fuzz_test.c \
 *       -o /tmp/fuzz_test
 *   /tmp/fuzz_test ITERATIONS [SEED_FILE...]
 *
 * Seed files: responses captured from a snapserver, e.g.
 *   printf '{"id":1,"jsonrpc":"2.0","method":"Server.GetStatus"}\n' |
 *       nc -q1 127.0.0.1 1705 > status.json
 *
 * Exit code: 1 if a check failed.
 *
 * Coverage-guided with libFuzzer instead (clang):
 *   clang -O1 -g -fsanitize=fuzzer,address,undefined -DSRPC_LIBFUZZER \
 *       -Icomponents/snapserver_rpc/include test/snapserver_rpc/fuzz_test.c \
 *       -o /tmp/srpc_fuzzer
 *   /tmp/srpc_fuzzer -max_total_time=600 CORPUS_DIR
 */

#include "../../components/snapserver_rpc/snapserver_rpc.c"

static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(void) {
  rng ^= rng << 13;
  rng ^= rng >> 7;
  rng ^= rng << 17;
  return (uint32_t)rng;
}

static long failures;
static long values;

static void fail(const char *what) {
  if (failures++ < 10) {
    printf("FAIL %s\n", what);
  }
}

static const char *const paths[] = {
    "",
    "server.groups.*.clients.*.host.ip",
    "server.groups.*.clients.*.id",
    "server.streams.*.properties.metadata.artist.*",
    "client.config.volume.percent",
    "a.b.c.d.e.f.g.h.i.j.k.l",
    "*.*.*.*.*",
    "0.1.2",
    "major",
};

static void cb(const srpc_scan_t *s, srpc_kind_t kind, const char *v,
               void *ctx) {
  values++;
  if (s->plen < 1 || s->plen > DEPTH) {
    fail("path length out of range");
  }
  if (kind > SRPC_ARRAY_END) {
    fail("unknown kind");
  }
  bool container = kind >= SRPC_OBJECT_START;
  if (container != (v == NULL)) {
    fail("value NULL for a scalar or set for a container");
  }
  if (v != NULL && strlen(v) >= SRPC_VALUE_MAX) {
    fail("value longer than SRPC_VALUE_MAX - 1");
  }
  if (v != NULL) {
    // cleaned: valid UTF-8 without control characters
    char copy[SRPC_VALUE_MAX];
    int n = (int)strlen(v);
    memcpy(copy, v, n + 1);
    if (clean_value(copy, n, false) != n || memcmp(copy, v, n) != 0) {
      fail("value not clean");
    }
    // escaped: no raw control characters or unescaped quotes
    char e[SRPC_VALUE_MAX * 6];
    size_t len = srpc_json_escape(e, sizeof(e), v);
    if (len >= sizeof(e) || strlen(e) != len) {
      fail("escape length");
    }
    for (size_t i = 0; i < len; i++) {
      uint8_t c = (uint8_t)e[i];
      if (c < 0x20 || c == 0x7F) fail("control character after escape");
      if (c == '\\') {
        i++;  // skip the escaped character
      } else if (c == '"') {
        fail("unescaped quote");
      }
    }
  }
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    if (srpc_path_is(s, paths[i])) {
      for (int n = 0; n < MAX_STARS; n++) {
        int idx = srpc_index(s, n);
        if (idx < -1 || idx > 65535) {
          fail("index out of range");
        }
      }
    }
  }
  (void)srpc_method(s);
  (void)srpc_truncated(s);
}

#ifdef SRPC_LIBFUZZER
// first byte: piece size and mode; the rest is fed in pieces of that size
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) {
    return 0;
  }
  int piece = 1 + (data[0] & 0x7F);
  bool listen = data[0] & 0x80;
  srpc_scan_t s;
  srpc_error_t err;
  scan_init(&s, listen, 1, cb, NULL, &err);
  for (size_t pos = 1; pos < size && !s.done && !s.overflow; pos += piece) {
    size_t k = size - pos < (size_t)piece ? size - pos : (size_t)piece;
    scan_feed(&s, (const char *)data + pos, (int)k);
    if (s.depth > DEPTH || s.strLen >= SRPC_VALUE_MAX ||
        s.litLen >= sizeof(s.lit)) {
      __builtin_trap();
    }
  }
  for (const char *m = err.message; *m; m++) {
    if ((unsigned char)*m < 0x20) {
      __builtin_trap();
    }
  }
  if (failures) {
    __builtin_trap();
  }
  return 0;
}
#else  // the generators and main()

static long done, overflows;

// --- inputs ------------------------------------------------------------------

#define MAX_IN 65536
static char in[MAX_IN];

static const char *const samples[] = {
    "{\"id\":1,\"jsonrpc\":\"2.0\",\"result\":{\"major\":2,\"minor\":0,"
    "\"patch\":0}}\n",
    "{\"error\":{\"code\":-32601,\"message\":\"Method not found\"},\"id\":1,"
    "\"jsonrpc\":\"2.0\"}\n",
    "{\"jsonrpc\":\"2.0\",\"method\":\"Client.OnVolumeChanged\",\"params\":"
    "{\"id\":\"00:21:6a:7d:74:fc\",\"volume\":{\"muted\":false,\"percent\":"
    "74}}}\n",
    "{\"jsonrpc\":\"2.0\",\"method\":\"Stream.OnProperties\",\"params\":{"
    "\"id\":"
    "\"s\",\"properties\":{\"metadata\":{\"artist\":[\"A\\u00e4\",\"\\ud83d"
    "\\ude00\"],\"title\":\"x\"},\"canControl\":true}}}\n",
    "{\"id\":1,\"jsonrpc\":\"2.0\",\"result\":\"ok\"}\n",
    "[{\"id\":1,\"result\":1},{\"id\":2,\"result\":2}]\n",
};

static int seeds_n;
static char *seeds[64];
static int seed_len[64];

static void add_seed(const char *p, int n) {
  if (seeds_n < 64) {
    seeds[seeds_n] = malloc(n);
    memcpy(seeds[seeds_n], p, n);
    seed_len[seeds_n++] = n;
  }
}

static int gen_random(void) {
  int n = rnd() % 2048;
  for (int i = 0; i < n; i++) {
    // mostly JSON's own characters, so the scanner gets deep into states
    static const char alpha[] = "{}[]\",:\\u0123456789abcdefABCDEF -tnrl\n";
    in[i] = (rnd() % 4) ? alpha[rnd() % (sizeof(alpha) - 1)] : (char)rnd();
  }
  return n;
}

static int gen_mutated(void) {
  int k = rnd() % seeds_n;
  int n = seed_len[k] < MAX_IN / 2 ? seed_len[k] : MAX_IN / 2;
  memcpy(in, seeds[k], n);
  int edits = 1 + rnd() % 8;
  for (int e = 0; e < edits && n > 0; e++) {
    int pos = rnd() % n;
    switch (rnd() % 6) {
      case 0:  // flip a bit
        in[pos] ^= (char)(1 << (rnd() % 8));
        break;
      case 1:  // random byte
        in[pos] = (char)rnd();
        break;
      case 2: {  // delete a run
        int len = 1 + rnd() % 64;
        if (pos + len > n) len = n - pos;
        memmove(in + pos, in + pos + len, n - pos - len);
        n -= len;
        break;
      }
      case 3: {  // duplicate a run
        int len = 1 + rnd() % 256;
        if (pos + len > n) len = n - pos;
        if (n + len < MAX_IN) {
          memmove(in + pos + len, in + pos, n - pos);
          n += len;
        }
        break;
      }
      case 4: {  // insert JSON tokens
        static const char *const tok[] = {
            "{",       "[", "}", "]",    "\"",          "\\",       "\\u",
            "\\ud83d", ",", ":", "null", "\"result\":", "\"id\":1,"};
        const char *t = tok[rnd() % (sizeof(tok) / sizeof(tok[0]))];
        int len = (int)strlen(t);
        if (n + len < MAX_IN) {
          memmove(in + pos + len, in + pos, n - pos);
          memcpy(in + pos, t, len);
          n += len;
        }
        break;
      }
      default:  // truncate
        n = pos;
    }
  }
  return n;
}

// hostile on purpose: deep nesting, huge strings, long keys, many elements
static int gen_hostile(void) {
  int n = snprintf(in, MAX_IN, "{\"id\":1,\"jsonrpc\":\"2.0\",\"result\":");
  switch (rnd() % 5) {
    case 0: {  // nesting
      int d = rnd() % 40;
      for (int i = 0; i < d && n < MAX_IN - 8; i++) {
        n += snprintf(in + n, MAX_IN - n, (rnd() & 1) ? "{\"k\":" : "[");
      }
      n += snprintf(in + n, MAX_IN - n, "1");
      break;
    }
    case 1: {  // long string with escapes
      in[n++] = '"';
      int len = rnd() % 20000;
      for (int i = 0; i < len && n < MAX_IN - 16; i++) {
        switch (rnd() % 6) {
          case 0:
            n += snprintf(in + n, MAX_IN - n, "\\u%04x", rnd() & 0xFFFF);
            break;
          case 1:
            n += snprintf(in + n, MAX_IN - n, "\\ud8%02x\\udc%02x",
                          rnd() & 0xFF, rnd() & 0xFF);
            break;
          case 2:
            in[n++] = (char)(0x80 | (rnd() & 0x7F));
            break;
          default:
            in[n++] = 'a' + rnd() % 26;
        }
      }
      in[n++] = '"';
      break;
    }
    case 2: {  // long key
      n += snprintf(in + n, MAX_IN - n, "{\"");
      int len = rnd() % 20000;
      for (int i = 0; i < len && n < MAX_IN - 8; i++) in[n++] = 'k';
      n += snprintf(in + n, MAX_IN - n, "\":1}");
      break;
    }
    case 3: {  // many elements
      in[n++] = '[';
      int len = rnd() % 30000;
      for (int i = 0; i < len && n < MAX_IN - 8; i++) {
        in[n++] = '0';
        in[n++] = ',';
      }
      in[n++] = '0';
      in[n++] = ']';
      break;
    }
    default: {  // long number literal
      int len = rnd() % 200;
      for (int i = 0; i < len && n < MAX_IN - 8; i++) in[n++] = '9';
    }
  }
  n += snprintf(in + n, MAX_IN - n, "}\n");
  return n < MAX_IN ? n : MAX_IN;
}

int main(int argc, char **argv) {
  long iterations = argc > 1 ? atol(argv[1]) : 100000;
  for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
    add_seed(samples[i], (int)strlen(samples[i]));
  }
  for (int a = 2; a < argc; a++) {
    FILE *f = fopen(argv[a], "rb");
    if (f == NULL) continue;
    static char buf[MAX_IN];
    int n = (int)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    add_seed(buf, n);
  }

  for (long it = 0; it < iterations; it++) {
    int n;
    switch (rnd() % 3) {
      case 0:
        n = gen_random();
        break;
      case 1:
        n = gen_mutated();
        break;
      default:
        n = gen_hostile();
    }
    srpc_scan_t s;
    srpc_error_t err;
    bool listen = rnd() & 1;
    scan_init(&s, listen, 1, cb, NULL, &err);
    int pos = 0;
    while (pos < n && !s.done && !s.overflow) {
      int k = 1 + rnd() % 300;
      if (pos + k > n) k = n - pos;
      scan_feed(&s, in + pos, k);
      pos += k;
      if (s.depth > DEPTH) fail("depth above DEPTH");
      if (s.strLen >= SRPC_VALUE_MAX) fail("strLen out of range");
      if (s.litLen >= sizeof(s.lit)) fail("litLen out of range");
    }
    if (strlen(err.message) >= sizeof(err.message)) fail("error message");
    for (const char *m = err.message; *m; m++) {
      if ((unsigned char)*m < 0x20) fail("control character in message");
    }
    done += s.done;
    overflows += s.overflow;
  }
  printf(
      "%ld inputs, %ld values, %ld responses complete, %ld too deep, "
      "%ld failed\n",
      iterations, values, done, overflows, failures);
  return failures != 0;
}
#endif
