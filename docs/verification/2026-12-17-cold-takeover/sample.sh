#!/bin/bash
set -eo pipefail
echo version,trial,mode,orders,issuer_alloc_bytes,restore_alloc_bytes,restore_us,before_peak_bytes,restore_peak_bytes,total_peak_bytes
for round in {1..10}; do
  phases='old new'; modes='full numbered'
  if ((round % 2 == 0)); then phases='new old'; fi
  if ((round % 4 >= 2)); then modes='numbered full'; fi
  for mode in $modes; do for phase in $phases; do
    printf '%s,' "$phase"
    "$@" "./$phase/test" "$mode" "$round"
  done; done
done
