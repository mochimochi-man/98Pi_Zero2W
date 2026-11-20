#!/bin/sh
# Verification of the machine after a speed change (PERF_DESIGN.md chapter 6). Run from Git Bash:
#   sh tools/perfcheck.sh [place in WSL, default /var/tmp/98pi_zero2w_perf]
#   A64_FLAGS="-DPC98_FAST16_A64=ON" sh tools/perfcheck.sh ...   (extra CMake options for the AArch64 build)
# Copies the tree to that place, builds x86-64 (build/) and AArch64 (build_a64/, run under qemu-aarch64), then
#   V1  picture hash, sound hash and the final CS:IP of four runs, x86-64 and AArch64 (qemu), against the values below
#   V2  per-frame CPU / memory hash (pc98run --cpuhash) of every run, normal against --ref 1: all lines equal;
#       and the AArch64 build (qemu) against the same --ref 1 lines
#   V3  ctest
# and prints PASS or FAIL with what differed. The board is not touched. Images: /var/tmp/perfsd (WSL), not in the tree.
cd "$(dirname "$0")/.." || exit 1
export MSYS_NO_PATHCONV=1
PLACE="${1:-/var/tmp/98pi_zero2w_perf}"
WSL="wsl -d Ubuntu-24.04 --"

sh tools/sync_wsl.sh "$PLACE" 2>&1 | grep -v 'Failed to translate'

# the reference values (this source, x86-64): "picture sound ip". Taken again after the BIOS change of 2026-11-15
# (the wait for the floppy drives before booting): the pictures stayed, the timing moved by a few clocks
REF_A="b61ed6db 1dbabe05 ffff:1492"
REF_B="3fa99703 a9d5df45 ffff:146a"
REF_C="c85305a3 51de6c31 19ae:1acc"
REF_D="f761f839 34883dd5 0783:9d03"

$WSL bash -s "$PLACE" "$REF_A" "$REF_B" "$REF_C" "$REF_D" "$A64_FLAGS" <<'EOF' 2>&1 | grep -v 'Failed to translate'
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
PLACE="$1"; REF_A="$2"; REF_B="$3"; REF_C="$4"; REF_D="$5"; A64_FLAGS="$6"
IMG=/var/tmp/perfsd
SYSROOT=/var/tmp/98pai_br/out/host/aarch64-buildroot-linux-gnu/sysroot
TOOLCHAIN=/var/tmp/98pai_br/out/host/share/buildroot/toolchainfile.cmake
OUT="$PLACE/chk"
FAIL=0
fail() { echo "FAIL: $*"; FAIL=1; }
cd "$PLACE" || exit 1
rm -rf "$OUT"; mkdir -p "$OUT"
md5_before=$(md5sum "$IMG/FDHDD.NHD" "$IMG/DEMO.HDM" | cut -c1-32 | tr '\n' ' ')

echo "== build x86-64"
cmake -S . -B build -DPC98_LOG=ON >/dev/null && cmake --build build -j8 2>&1 | grep -E 'error|Error' && fail "x86-64 build"
echo "== build AArch64 $A64_FLAGS"
cmake -S . -B build_a64 -DCMAKE_TOOLCHAIN_FILE=$TOOLCHAIN -DCMAKE_BUILD_TYPE=Release -DPC98_LOG=ON -DPC98_FAST16_A64=OFF $A64_FLAGS >/dev/null \
	&& cmake --build build_a64 -j8 --target pc98run 2>&1 | grep -E 'error|Error' && fail "AArch64 build"

# the four runs: name, arguments, reference
KEYS="--key 1500:1f --key 1503:1fu --key 1506:17 --key 1509:17u --key 1512:13 --key 1515:13u --key 1518:1c --key 1521:1cu"
run_args() {
	case "$1" in
	a) echo "--hdd /FDHDD.NHD --frames 1800 --mul 3" ;;
	b) echo "--hdd /FDHDD.NHD --frames 1800 --mul 10 --draw 0" ;;
	c) echo "--fd0 /DEMO.HDM --frames 3600 --mul 3" ;;
	d) echo "--hdd /FDHDD.NHD --frames 2000 --mul 3 $KEYS" ;;
	esac
}
run_ref() { case "$1" in a) echo "$REF_A";; b) echo "$REF_B";; c) echo "$REF_C";; d) echo "$REF_D";; esac; }
# prints "picture sound ip" of a run
result() { grep '^picture' "$1" | awk '{ print $2, $4, $8 }'; }

echo "== V1 hashes"
for w in a b c d; do
	want=$(run_ref $w)
	$PLACE/build/pc98run --root $IMG $(run_args $w) > "$OUT/x86_$w.txt" 2>&1
	got=$(result "$OUT/x86_$w.txt")
	if [ "$got" = "$want" ]; then echo "  x86-64   $w: $got ok"; else fail "V1 x86-64 $w: got '$got' want '$want'"; fi
done
for w in a b c d; do
	want=$(run_ref $w)
	qemu-aarch64 -L $SYSROOT $PLACE/build_a64/pc98run --root $IMG $(run_args $w) > "$OUT/a64_$w.txt" 2>&1
	got=$(result "$OUT/a64_$w.txt")
	if [ "$got" = "$want" ]; then echo "  AArch64  $w: $got ok"; else fail "V1 AArch64 $w: got '$got' want '$want'"; fi
done

echo "== V2 per-frame CPU and memory hashes, normal against --ref 1"
for w in a b c d; do
	$PLACE/build/pc98run --root $IMG $(run_args $w) --cpuhash "$OUT/fast_$w.h" > /dev/null 2>&1
	$PLACE/build/pc98run --root $IMG $(run_args $w) --ref 1 --cpuhash "$OUT/ref_$w.h" > "$OUT/ref_$w.txt" 2>&1
	if cmp -s "$OUT/fast_$w.h" "$OUT/ref_$w.h"; then
		echo "  $w: $(wc -l < "$OUT/fast_$w.h") frames equal"
	else
		line=$(cmp "$OUT/fast_$w.h" "$OUT/ref_$w.h" | sed -n 's/.*line \([0-9]*\).*/\1/p')
		[ -z "$line" ] && line="(length differs: $(wc -l < "$OUT/fast_$w.h") / $(wc -l < "$OUT/ref_$w.h") lines)"
		fail "V2 $w: first different frame $((line - 1)) (0-based); fast: $(sed -n "${line}p" "$OUT/fast_$w.h")"
		echo "                                           ref : $(sed -n "${line}p" "$OUT/ref_$w.h")"
	fi
	got=$(result "$OUT/ref_$w.txt"); want=$(run_ref $w)
	[ "$got" = "$want" ] || fail "V2 $w: --ref 1 gives '$got' want '$want'"
	qemu-aarch64 -L $SYSROOT $PLACE/build_a64/pc98run --root $IMG $(run_args $w) --cpuhash "$OUT/a64fast_$w.h" > /dev/null 2>&1
	if cmp -s "$OUT/a64fast_$w.h" "$OUT/ref_$w.h"; then
		echo "  $w: AArch64 equal too"
	else
		line=$(cmp "$OUT/a64fast_$w.h" "$OUT/ref_$w.h" | sed -n 's/.*line \([0-9]*\).*/\1/p')
		[ -z "$line" ] && line="(length differs)"
		fail "V2 AArch64 $w: first different frame $((line - 1)) (0-based); a64: $(sed -n "${line}p" "$OUT/a64fast_$w.h")"
		echo "                                           ref : $(sed -n "${line}p" "$OUT/ref_$w.h")"
	fi
done

echo "== V3 ctest"
(cd build && ctest 2>&1 | grep -E "tests passed|Failed")
(cd build && ctest >/dev/null 2>&1) || fail "V3 ctest"

md5_after=$(md5sum "$IMG/FDHDD.NHD" "$IMG/DEMO.HDM" | cut -c1-32 | tr '\n' ' ')
[ "$md5_before" = "$md5_after" ] || fail "the work images changed during the runs"
if [ $FAIL = 0 ]; then echo PASS; else echo FAIL; exit 1; fi
EOF
