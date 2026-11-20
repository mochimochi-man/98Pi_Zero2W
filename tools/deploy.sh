#!/bin/sh
# Development: put the files Buildroot made (WSL, /var/tmp/98pai_br/out/images/sdcard) on the board's SD card over
# the USB network and restart the board.   sh tools/deploy.sh [file ...]   (default: the root file system only)
# A file replaces the one on the card only after its checksum on the card matches; any mismatch stops everything
# before the restart.
export MSYS_NO_PATHCONV=1	# Git Bash would rewrite the /var/... arguments into Windows paths
SSH="ssh -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@192.168.98.1"
SRC=/var/tmp/98pai_br/out/images/sdcard
[ $# -eq 0 ] && set -- rootfs.cpio.gz
for f in "$@"; do
	want=$(wsl -d Ubuntu-24.04 -- md5sum "$SRC/$f" 2>/dev/null | cut -c1-32)
	if [ ${#want} -ne 32 ] || [ "$want" = d41d8cd98f00b204e9800998ecf8427e ]; then
		echo "deploy: cannot read $SRC/$f - nothing changed"; exit 1
	fi
	got=$(wsl -d Ubuntu-24.04 -- cat "$SRC/$f" 2>/dev/null | $SSH "cat > /sd/$f.new && md5sum /sd/$f.new" | cut -c1-32)
	if [ "$got" != "$want" ]; then
		$SSH "rm -f /sd/$f.new"
		echo "deploy: $f arrived damaged ($got, expected $want) - the card keeps the old file"; exit 1
	fi
	$SSH "mv /sd/$f.new /sd/$f" || exit 1
	echo "deploy: $f ok"
done
$SSH 'killall 98pi_zero2w 98pi_zero2w.dev 2>/dev/null; sleep 1; sync; umount /sd; reboot'
