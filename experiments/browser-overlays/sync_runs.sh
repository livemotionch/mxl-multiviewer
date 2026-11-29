#!/bin/bash
# Sync runs only: browser.py with probe=1 while scenario.py changes tally and layouts.
# URL base and output dir as arguments, so it also runs from another machine's browser
# (the scenario then runs on the VM over ssh: SCENARIO="ssh ubuntu@host ...").
cd "$(dirname "$0")"
P=${P:-~/venv/bin/python}
B=${1:-http://127.0.0.1:8080/}; R=${2:-$HOME/results/browser}; SECS=${SECS:-40}
SCENARIO=${SCENARIO:-"$P scenario.py"}
mkdir -p $R
for V in ${VARIANTS:-"align=1" "align=0"}; do
  $SCENARIO script --seconds $((SECS + 12)) --out /tmp/script.json &
  $P browser.py --url "$B?probe=1&$V${EXTRA:+&$EXTRA}" --seconds $SECS --warmup 4 --out "$R/sync-$V${TAG:+-$TAG}.json" >> $R/sync.txt
  wait
done
