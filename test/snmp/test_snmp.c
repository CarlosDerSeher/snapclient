/*
 * Runs the BER code of ui_snmp.c on the PC behind a plain UDP socket, so that
 * the net-snmp tools can query it. See run.sh.
 */
#include <arpa/inet.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../../components/ui_http_server/ui_snmp.c"

struct netconn *lwipNetconn = (void *)1;
void sc_get_volume(int *volume, bool *muted) { *volume = -1; *muted = true; }
uint32_t ui_live_dropouts(void) { return 4000000000u; }
int ui_live_rssi(void) { return -61; }
void player_get_buffer_fill(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
  *a = 40; *b = 60; *c = 20000; *d = 70000;
}

int main(void) {
  strcpy(community, "test");
  strcpy(host_name, "amped");
  strcpy(description, "Snapclient test");
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(1161),
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (bind(s, (void *)&a, sizeof(a)) != 0) return 1;
  for (;;) {
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    uint8_t in[2000];
    ssize_t n = recvfrom(s, in, sizeof(in), 0, (void *)&from, &fl);
    if (n < 0) return 1;
    // exact sizes on the heap: the sanitizer finds any access beyond them
    uint8_t *req = malloc(n ? n : 1), *out = malloc(ANSWER_MAX);
    memcpy(req, in, n);
    size_t len = answer((reader_t){req, req + n}, out, ANSWER_MAX);
    if (len) sendto(s, out, len, 0, (void *)&from, fl);
    free(req);
    free(out);
  }
}
