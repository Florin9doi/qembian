#!/bin/sh
# tools/hosted/pixel/bootloop.sh [N]: on the phone (copy it there), restarts qembian.service N times and reports per boot:
# the home screen (state 104/110) and when, or a reset by the start-up state manager ("the modem resets the phone")
# with the last deaths before it. 2026-11-28: found ~1 boot in 3 resetting (akncapserver start-up race).
# boots N times; per boot: home (state 104/110) or reset ("the modem resets the phone") or timeout
N=${1:-6}
for n in $(seq $N); do
  sudo systemctl restart qembian; sleep 1
  res=timeout
  for i in $(seq 80); do
    if sudo grep -a -q "the modem resets the phone" /run/qembian/phone.log 2>/dev/null; then
      res="RESET at ${i}s: $(sudo grep -a -E 'Killed|Panic' /run/qembian/phone.log | grep -v -i radio | tail -2 | tr '\n' ' ' | cut -c1-150)"; break; fi
    if sudo grep -a -q -E "101f8766/0*46 = (104|110)" /run/qembian/phone.log 2>/dev/null; then res="home ${i}s"; break; fi
    sleep 1
  done
  echo "boot $n: $res"
done
