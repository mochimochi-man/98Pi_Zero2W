#!/bin/sh
# Copy this tree to the WSL build place (run from Git Bash; G: is not mounted in WSL).
#   sh tools/sync_wsl.sh [destination in WSL, default /var/tmp/98pi_zero2w]
cd "$(dirname "$0")/.." || exit 1
DST="${1:-/var/tmp/98pi_zero2w}"
tar cf - --exclude=.git --exclude=build --exclude='build_*' . | wsl -d Ubuntu-24.04 -- sh -c "mkdir -p '$DST' && cd '$DST' && tar xmf -"
