#!/bin/sh
# Speed on the board: three runs of pc98run, three times each, the best "M clocks/s" of each, checked against the
# reference hashes (tools/perfcheck.sh has them too), and one line added to PERF_LOG.md.
#   sh tools/perfbench.sh /var/tmp/98pi_zero2w_perf/build_a64/pc98run "what was changed"
# The program is a pc98run built for AArch64 in WSL. Steps: stop the emulator (killall 98pi_zero2w.dev 98pi_zero2w) -> put pc98run and the
# two work images in /tmp/pbench on the board (md5 checked) -> run -> remove /tmp/pbench -> start the emulator again as
# PC98_MUTE=1 /tmp/98pi_zero2w.dev. Boot files, reboot, poweroff and the USB set-up are not touched (DEVNOTES.md).
# Only one job may use the board at a time.
cd "$(dirname "$0")/.." || exit 1
export MSYS_NO_PATHCONV=1
BIN="${1:?usage: sh tools/perfbench.sh WSL_PATH_OF_AARCH64_pc98run \"description\"}"
DESC="${2:-(no description)}"
IMGDIR=/var/tmp/perfsd
WSL="wsl -d Ubuntu-24.04 --"
SSH="ssh -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@192.168.98.1"
T=/tmp/pbench

# "picture sound ip" of the runs of this source (x86-64 = AArch64 = board)
REF_A="b61ed6db 1dbabe05 ffff:14cb"
REF_B="3fa99703 a9d5df45 0783:2cc0"
REF_C="c85305a3 ca63349d 19ae:1acc"

restart() {
	$SSH "rm -rf $T; killall 98pi_zero2w.dev 98pi_zero2w 2>/dev/null; sleep 1; (env PC98_MUTE=1 /tmp/98pi_zero2w.dev > /tmp/98pi_zero2w.log 2>&1 &); sleep 2; pidof 98pi_zero2w.dev > /dev/null && echo 'perfbench: emulator running again' || echo 'perfbench: emulator NOT running'"
}
die() { echo "perfbench: $*"; restart; exit 1; }

# put a WSL file on the board and check it
send() {	# WSL path, board path
	want=$($WSL md5sum "$1" | cut -c1-32)
	[ ${#want} -eq 32 ] || die "cannot read $1"
	got=$($WSL cat "$1" | $SSH "cat > $2 && md5sum $2" | cut -c1-32)
	[ "$got" = "$want" ] || die "$1 damaged on the way ($got / $want)"
}

$SSH "killall 98pi_zero2w.dev 98pi_zero2w 2>/dev/null; sleep 1; killall -9 98pi_zero2w.dev 98pi_zero2w 2>/dev/null; rm -rf $T; mkdir -p $T" || die "no connection"
send "$BIN" $T/pc98run
send $IMGDIR/FDHDD.NHD $T/FDHDD.NHD
send $IMGDIR/DEMO.HDM $T/DEMO.HDM
$SSH "chmod +x $T/pc98run"

best_a=0; best_b=0; best_c=0; check=ok
bench() {	# name, arguments, reference ; sets best_<name>
	name=$1; args=$2; want=$3; best=0
	for i in 1 2 3; do
		out=$($SSH "cd $T && ./pc98run --root $T $args 2>&1")
		speed=$(echo "$out" | sed -n 's/.* \([0-9.]*\) M clocks\/s.*/\1/p' | head -1)
		got=$(echo "$out" | awk '/^picture/ { print $2, $4, $8 }')
		[ "$got" = "$want" ] || { check="DIFFERENT($name: $got)"; echo "perfbench: $name hashes '$got' want '$want'"; }
		echo "perfbench: $name run $i: $speed M clocks/s"
		best=$(echo "$best $speed" | awk '{ print ($2 > $1) ? $2 : $1 }')
	done
	eval "best_$name=$best"
}
bench a "--hdd /FDHDD.NHD --frames 1800 --mul 3" "$REF_A"
bench b "--hdd /FDHDD.NHD --frames 1800 --mul 10 --draw 0" "$REF_B"
bench c "--fd0 /DEMO.HDM --frames 3600 --mul 3" "$REF_C"

echo "| $(date +%Y-%m-%d) | $DESC | $best_a | $best_b | $best_c | $check |" >> PERF_LOG.md
echo "perfbench: a $best_a  b $best_b  c $best_c M clocks/s  hashes $check"
restart
