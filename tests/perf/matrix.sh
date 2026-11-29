#!/usr/bin/env bash
# The bench cases, for one build: matrix.sh <build> <label>
B=$1; L=$2; cd "$(dirname "$0")"
run() { python3 bench.py --build "$B" --label "$L" "$@" || echo "FAILED $*" >&2; }
for lay in 1 2x2 3x3 4x4 2+8; do for n in 4 9 16; do run --inputs $n --layouts $lay; done; done
run --inputs 16 --layouts 4x4 --preview off
run --inputs 16 --layouts 1 --preview off
run --inputs 4 --layouts 2x2,1,2x2,1
run --inputs 4 --layouts 2x2,1,2x2,1 --preview off
run --inputs 16 --layouts 4x4,4x4,4x4,4x4
run --inputs 16 --layouts 4x4,4x4,4x4,4x4 --preview off
run --inputs 16 --layouts 2+8,2+8,2+8,2+8
run --inputs 16 --layouts 1,1,1,1
run --inputs 16 --layouts 2x2 --format 960x540p50
run --inputs 16 --layouts 4x4 --format 960x540p50
run --inputs 16 --layouts 1 --format 960x540p50
run --inputs 0 --layouts 4x4
run --inputs 0 --layouts 4x4,4x4,4x4,4x4
run --inputs 0 --layouts 4x4 --preview off
run --inputs 1 --layouts 1
run --inputs 0 --layouts 1
run --inputs 0 --layouts 1 --format 960x540p50
run --inputs 0 --layouts 1,1 --formats 1920x1080p50,960x540p50
run --inputs 0 --layouts 1,1,1,1
echo MATRIX-DONE
