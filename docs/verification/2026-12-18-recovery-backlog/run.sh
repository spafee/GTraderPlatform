#!/bin/bash
set -eo pipefail
echo 'trial,orders,capacity,minimum,status,pending,protected,restore_us,ready_us,new_order_us,peak_rss,queued,verified'
for n in 2 1024 1168 1170 1172 16384; do
  sizes=(4096)
  if [ "$n" = 16384 ]; then sizes+=(24575 24576 24581 32768 32769 57343 57344 57348 57349 65536); fi
  for cap in "${sizes[@]}";do
    for trial in 1 2 3;do
      printf '%s,' "$trial"
      ./scale "$n" "$cap"
    done
  done
done
for cap in 24576 32769 57349;do
  printf '4,'
  VERIFY_ALL=1 ./scale 16384 "$cap"
done
