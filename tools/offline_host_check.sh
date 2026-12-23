#!/bin/sh
# Read-only. Run from the project, never select a different machine on failure.
set -eu
case "${1:-}" in
  primary|secondary) role=$1 ;;
  *) echo "Usage: $0 primary|secondary" >&2; exit 2 ;;
esac
host=$(git config --local --get "gtrader.test$role")
case "$host" in
  ''|-*|*[!a-zA-Z0-9_.-]*) echo "Expected an SSH alias" >&2; exit 2 ;;
esac
echo "$role  $host"
exec ssh -o StrictHostKeyChecking=yes -o ConnectTimeout=10 "$host" 'bash -s' <<'REMOTE'
set -eu
uname -sm
free -m
cat /proc/loadavg
vmstat 1 2 | tail -1
df -h /tmp
if [ -r /sys/fs/cgroup/cgroup.controllers ]; then
    root=/sys/fs/cgroup
    group=$(awk -F: '$1=="0"{print $3}' /proc/self/cgroup)
    pair="memory.max memory.current"
else
    root=/sys/fs/cgroup/memory
    group=$(awk -F: '$2 ~ /(^|,)memory(,|$)/{print $3}' /proc/self/cgroup)
    pair="memory.limit_in_bytes memory.usage_in_bytes"
fi
case "$group" in
    /*) ;;
    *) echo "Cannot determine memory cgroup" >&2; exit 1 ;;
esac
path=$root${group%/}
while :; do
    for name in $pair; do
        if [ "$path" = "$root" ] && [ ! -e "$path/$name" ]; then continue; fi
        value=$(cat "$path/$name")
        echo "$path/$name $value"
    done
    [ "$path" != "$root" ] || break
    path=${path%/*}
done
if [ -d /opt/rh/gcc-toolset-13/root/usr/bin ]; then
    export PATH=/opt/rh/gcc-toolset-13/root/usr/bin:$PATH
fi
for tool in g++ cmake python3; do
    if command -v "$tool" >/dev/null; then "$tool" --version | head -1
    else echo "$tool unavailable"; fi
done
REMOTE
