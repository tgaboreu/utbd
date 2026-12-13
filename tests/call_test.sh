#!/bin/sh
# call_test.sh - utbd answers a SIP call; the ticks must arrive on the second
#
#   tests/call_test.sh UTBD
#
# sipsim.py calls utbd on loopback and records the audio with arrival
# times; ticks.py checks that the ticks fall on the UTC second.
#
# CLOCK_STEP_TEST=1 also steps the system clock twice during the call,
# by +20 ms and by +300 ms, and checks that utbd follows.  It changes the
# clock of the machine: run it only on a throwaway machine such as a CI
# runner (it uses sudo and stops NTP).
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later

set -u

UTBD=$(realpath "$1")
T=$(dirname "$(realpath "$0")")
W=$(mktemp -d)
UPID=
FAILED=0

cleanup() {
    [ -n "$UPID" ] && kill "$UPID" 2>/dev/null && wait "$UPID" 2>/dev/null
    rm -rf "$W"
}
trap cleanup EXIT INT TERM

printf '%s\n' "allow = 127.0.0.1" "local_ip = 127.0.0.1" "sip_port = 5375" \
    "call_log = $W/calls" > "$W/utbd.conf"
"$UTBD" -c "$W/utbd.conf" --voice-dir "$W/none" > "$W/utbd.log" 2>&1 &
UPID=$!
sleep 1

# check WINDOW MAX_MEDIAN_MS MAX_ANY_MS LABEL
check() {
    line=$(python3 "$T/ticks.py" "$W/rec.wav" "$1")
    med=$(echo "$line" | sed -n 's/.*median \([-+][0-9.]*\) ms.*/\1/p')
    big=$(echo "$line" | sed -n 's/.*largest \([-+][0-9.]*\) ms.*/\1/p')
    if [ -n "$med" ] && awk -v m="$med" -v b="$big" -v mm="$2" -v mb="$3" \
            'BEGIN { exit !((m < 0 ? -m : m) <= mm && (b < 0 ? -b : b) <= mb) }'; then
        echo "ok   $4: $line"
    else
        echo "FAIL $4: $line"; FAILED=$((FAILED + 1))
    fi
}

step() {        # step the clock by $1 seconds
    sudo date -s "@$(python3 -c "import time; print('%.6f' % (time.time() + $1))")" > /dev/null
}

if [ "${CLOCK_STEP_TEST:-0}" = 1 ]; then
    sudo timedatectl set-ntp false 2>/dev/null
    sudo systemctl stop chrony chronyd systemd-timesyncd 2>/dev/null
    python3 "$T/sipsim.py" call sip:time@127.0.0.1:5375 26 "$W/rec.wav" > "$W/sim.log" 2>&1 &
    SIM=$!
    sleep 7;  step 0.020
    sleep 8;  step 0.300
    wait $SIM || { echo "FAIL call"; cat "$W/sim.log" "$W/utbd.log"; exit 1; }
    check 1-6   3 5 "ticks on the second"
    check 9-14  3 5 "after a +20 ms clock step (silent slip)"
    check 18-25 3 5 "after a +300 ms clock step (realigned)"
else
    python3 "$T/sipsim.py" call sip:time@127.0.0.1:5375 8 "$W/rec.wav" > "$W/sim.log" 2>&1 \
        || { echo "FAIL call"; cat "$W/sim.log" "$W/utbd.log"; exit 1; }
    check 1-7 3 5 "ticks on the second"
    echo "skip clock step test (set CLOCK_STEP_TEST=1 on a throwaway machine)"
fi

# Caller IDs go to the call log only, never to stdout (the journal)
i=0
while ! grep -q "#1 ended" "$W/calls" 2>/dev/null && [ $i -lt 30 ]; do i=$((i + 1)); sleep 0.1; done
if grep -q "#1 answered: from=<recorder> via 127.0.0.1" "$W/calls" &&
   grep -q "#1 ended (remote hangup)" "$W/calls"; then
    echo "ok   call log: caller ID, call number and end"
else
    echo "FAIL call log"; cat "$W/calls"; FAILED=$((FAILED + 1))
fi
if grep -q "Call #1 answered" "$W/utbd.log" && ! grep -q "recorder" "$W/utbd.log"; then
    echo "ok   journal output names the call by number, without caller ID"
else
    echo "FAIL journal output"; cat "$W/utbd.log"; FAILED=$((FAILED + 1))
fi

echo
if [ "$FAILED" -eq 0 ]; then echo "all tests passed"; else echo "$FAILED test(s) FAILED"; fi
[ "$FAILED" -eq 0 ]
