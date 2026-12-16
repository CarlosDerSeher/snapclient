#!/bin/sh
# The netsim test server (test/netsim/testserver.sh) plus a stream "ctrl"
# that can be controlled: ctrl_plugin.py answers every Stream.Control and
# Stream.SetProperty and logs it to $NETSIM_DIR/ctrl.log. In the foreground.
#
#   test/snapserver_rpc/rpcserver.sh [BUFFER_MS]
set -eu
here=$(dirname "$(readlink -f "$0")")
dir=${NETSIM_DIR:-/tmp/netsim-server}
mkdir -p "$dir"
: > "$dir/ctrl.log"
EXTRA_SOURCE="pipe://$dir/ctrl.fifo?name=ctrl&mode=create&sampleformat=48000:16:2&codec=flac&controlscript=$here/ctrl_plugin.py&controlscriptparams=--log=$dir/ctrl.log" \
    exec "$here/../netsim/testserver.sh" "${1:-750}"
