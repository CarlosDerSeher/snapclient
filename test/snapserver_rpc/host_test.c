/*
 * Runs the JSON-RPC self test (components/snapserver_rpc/srpc_selftest.c)
 * on the PC against a snapserver.
 *
 *   host_test SERVER_IP PORT CLIENT_ID [write]
 *
 * Exit code: number of failed checks.
 */

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snapserver_rpc.h"

int main(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s SERVER_IP PORT CLIENT_ID [write]\n", argv[0]);
    return 100;
  }
  srpc_set_server(inet_addr(argv[1]), (uint16_t)atoi(argv[2]));
  bool write = argc > 4 && strcmp(argv[4], "write") == 0;
  return srpc_selftest_run(argv[3], write);
}
