set -eo pipefail
: "${root:?}" "${before:?}" "${after:?}"
for t in before after;do
 if [ "$t" = before ];then src="$before";else src="$after";fi
 (cd "$src"
 c++ -std=c++20 -O3 -Wall -Wextra -Wpedantic -Werror -DNDEBUG \
    -Iapplications/ems/src -Iapplications/ems/include -Iruntime/include \
    "$root/pack_probe.cpp" applications/ems/src/gro2_packed_history_v1.cpp \
    applications/ems/src/gro2_frame_v1.cpp runtime/src/journal_replay_v1.cpp \
    runtime/src/journal_file_io_v1.cpp -o "$root/probe-$t")
done
cd "$root"
for t in before after; do
 ./probe-"$t" 1 "$t.packed" > "$t.warmup"
done
cmp before.packed after.packed
if command -v sha256sum >/dev/null;then sha256sum before.packed after.packed probe-before probe-after pack_probe.cpp >pack.sha256
else shasum -a 256 before.packed after.packed probe-before probe-after pack_probe.cpp >pack.sha256;fi
for i in 1 2 3 4 5 6;do
 if test $((i%2)) = 1;then order='before after';else order='after before'; fi
 for t in $order;do
  ./probe-"$t" 3 >"pack-$i-$t.jsonl"
 done
done
head -2 pack.sha256
wc -l pack-*.jsonl | tail -1
