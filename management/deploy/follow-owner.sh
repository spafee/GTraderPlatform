#!/usr/bin/env bash
# Linux. Follow only the selected process and its matching replica. The
# caller supplies SSH transport on stdout. Never start or signal the owner.
set -euo pipefail
umask 077
[[ $# == 2 && $1 =~ ^[1-9][0-9]*$ ]] || { echo "usage: $0 PID /absolute/path/to/archive-feed" >&2; exit 2; }
pid=$1
feed=$2
[[ $feed == /* && -x $feed ]]
owner=/proc/$pid
start=$(stat -Lc '%d:%i' "$owner")
for ((i=0; i<300; i++)); do
  [[ $(stat -Lc '%d:%i' "$owner") == "$start" ]]
  for fd in "$owner"/fd/*; do
    path=$(readlink "$fd" || true)
    [[ $path == /tmp/gtrader-group-*/daily-replica && "$fd" -ef "$path" ]] || continue
    dir=${path%/*}
    for other in "$owner"/fd/*; do
      if [[ "$other" -ef "$dir/daily" && "$other" -ef "$fd" ]]; then exit 1; fi
      if [[ "$other" -ef "$dir/daily" && $(stat -Lc '%d:%i' "$owner") == "$start" ]]; then
        exec nice -n 19 ionice -c 3 "$feed" follow "$dir"
      fi
    done
  done
  sleep 0.1
done
echo 'paired archives unavailable for selected process' >&2
exit 1
