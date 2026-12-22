#!/bin/sh
# Runs on the host before the container is created (initializeCommand).
# Writes .env for docker-compose.yml: the first serial port found and its group,
# so the container user can open it whatever the distribution calls the group
# (dialout, uucp, ...). Without a board the port falls back to /dev/null.
dir=$(dirname "$0")
port=/dev/null
gid=0
for p in /dev/ttyUSB* /dev/ttyACM*; do
  if [ -c "$p" ]; then
    port=$p
    gid=$(stat -c %g "$p")
    break
  fi
done
printf 'TTYUSB_DEVICE=%s\nTTYUSB_GID=%s\n' "$port" "$gid" > "$dir/.env"
