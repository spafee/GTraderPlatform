#!/bin/bash
# Unprivileged fallback for hosts without a persistent systemd user manager.
# Install this script alongside the executable and one .conf per watcher.
set -eu
umask 077
cd "$(dirname "$0")"
case ${1:-} in
  ''|*[!a-zA-Z0-9_-]*) exit 2 ;;
esac
name=$1
if [[ ${2:-} != run ]]; then
  exec flock -n -o "$name.lock" /bin/bash ./segment-supervisor.sh "$name" run
fi
echo "$$" >"$name.supervisor"
while true; do
  # One argument per line. Configuration is never executed as shell code.
  mapfile -t args <"$name.conf"
  nice -n 14 ./segment-agent "${args[@]}" </dev/null \
    > >(logger -t "gt-segment-$name") 2>&1 &
  child=$!
  echo "$child" >"$name.pid"
  wait "$child" || true
  sleep 2
done
