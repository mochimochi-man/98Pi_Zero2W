#!/bin/sh
# Development: put a freshly built program on the board's card as 98Pi_Zero2W/dev/98pi_zero2w, where the start-up script
# prefers it to the built-in one, and run it. Touches nothing the board boots from.
#   sh tools/push.sh [environment assignments for the program ...]
#   BIN=/var/tmp/other/build_a64/98pi_zero2w sh tools/push.sh ...     (a program built somewhere else in WSL)
export MSYS_NO_PATHCONV=1
SSH="ssh -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@192.168.98.1"
BIN="${BIN:-/var/tmp/98pi_zero2w/build_a64/98pi_zero2w}"
want=$(wsl -d Ubuntu-24.04 -- md5sum $BIN 2>/dev/null | cut -c1-32)
[ ${#want} -eq 32 ] || { echo "push: cannot read $BIN"; exit 1; }
got=$(wsl -d Ubuntu-24.04 -- cat $BIN 2>/dev/null | $SSH "mkdir -p /sd/98Pi_Zero2W/dev && cat > /sd/98Pi_Zero2W/dev/98pi_zero2w.new && md5sum /sd/98Pi_Zero2W/dev/98pi_zero2w.new" | cut -c1-32)
if [ "$got" != "$want" ]; then $SSH "rm -f /sd/98Pi_Zero2W/dev/98pi_zero2w.new"; echo "push: damaged on the way ($got / $want)"; exit 1; fi
$SSH "killall 98pi_zero2w 98pi_zero2w.dev 2>/dev/null; sleep 1; killall -9 98pi_zero2w 98pi_zero2w.dev 2>/dev/null; n=0; while pidof 98pi_zero2w 98pi_zero2w.dev > /dev/null && [ \$n -lt 50 ]; do n=\$((n + 1)); usleep 100000; done; mv /sd/98Pi_Zero2W/dev/98pi_zero2w.new /sd/98Pi_Zero2W/dev/98pi_zero2w && sync && cp /sd/98Pi_Zero2W/dev/98pi_zero2w /tmp/98pi_zero2w.dev && chmod +x /tmp/98pi_zero2w.dev && (env $* /tmp/98pi_zero2w.dev > /tmp/98pi_zero2w.log 2>&1 &) ; sleep 2; pidof 98pi_zero2w.dev > /dev/null && echo 'push: running' || (echo 'push: NOT running'; cat /tmp/98pi_zero2w.log)"
