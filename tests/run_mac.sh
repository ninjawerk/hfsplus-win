#!/bin/bash
# run_mac.sh <build folder> [seed]: the whole macOS test suite, in parallel, in about a minute.
# Works only on disk images that it creates in a temporary folder.
set -uo pipefail
cd "$(dirname "$0")/.."
B=$1 seed=${2:-1} T=$(mktemp -d)
echo "working in $T"
make(){ n=$1; shift; tests/make_image.sh "$T/$n.img" "$@" || echo "make $n" >>"$T/failed"; }
make mbr 262145 mbr -s -J -v Test & make cs 131072 raw -s -J -v Test & make ci 131072 raw -J -v Test &
make plain 131072 raw -s -v Test & make b512 131072 raw -s -J -b 512 -v Test & make b16k 131072 raw -s -J -b 16384 -v Test &
wait
t(){ name=$1; shift; if "$@" >"$T/$name.log" 2>&1; then echo "ok   $name  $(tail -1 "$T/$name.log")"; else echo "FAIL $name"; tail -15 "$T/$name.log"; echo "$name" >>"$T/failed"; fi; }
stress(){ out=$1 img=$2 s=$3 ops=$4; shift 4
  "$B/stress" "$T/$img.img" "$T/$out.out" "$s" "$ops" --manifest "$T/$out.txt" "$@" && tests/fsck.sh "$T/$out.out" && python3 -I tests/check_mac.py "$T/$out.out" "$T/$out.txt"; }
crash(){ out=$1 img=$2 s=$3 ops=$4 n=$5; shift 5; mkdir "$T/$out"
  "$B/stress" "$T/$img.img" "$T/$out.out" "$s" "$ops" --crash "$n" "$T/$out" "$@" && tests/fsck.sh "$T/$out"/fixed*.img || return 1
  for k in 0 1 2; do python3 -I tests/check_mac.py "$T/$out/raw$k.img" && tests/fsck.sh "$T/$out/raw$k.img" || return 1; done; }
unit(){ "$B/unit" "$T/$1.img" "$T/unit-$1.out" "$T/cut-$1.out" && tests/fsck.sh "$T/unit-$1.out" &&
  python3 -I tests/check_mac.py "$T/cut-$1.out" && tests/fsck.sh "$T/cut-$1.out" && echo "unit tests and recovery by macOS passed"; }
( t unit-mbr unit mbr; t unit-512 unit b512; t unit-ci unit ci; t unit-16k unit b16k; t mixed-mbr stress m1 mbr $((seed+1)) 900; t names-ci stress n1 ci $((seed+2)) 400 --mode names ) &
( t mixed-ci stress m2 ci $((seed+3)) 900; t mixed-plain stress m3 plain $((seed+4)) 500 ) &
( t mixed-512 stress m4 b512 $((seed+5)) 400; t frag-cs stress f1 cs $((seed+6)) 60 --mode frag; t mixed-16k stress m5 b16k $((seed+7)) 500 ) &
( t crash-mbr crash c1 mbr $((seed+8)) 400 8; t crash-512 crash c2 b512 $((seed+9)) 250 6 ) & wait
( t crash-frag crash c3 cs $((seed+10)) 30 5 --mode frag ) & ( t crash-names crash c4 ci $((seed+11)) 300 8 --mode names ) &
( t damage-1 "$B/fuzz" "$T/m1.out" $((seed+12)) 20 ) & ( t damage-2 "$B/fuzz" "$T/f1.out" $((seed+13)) 20 ) & wait
[ ! -e "$T/failed" ] && { rm -rf "${T:?}"; echo "all macOS tests passed"; } || { echo "failed: $(xargs <"$T/failed")"; exit 1; }
