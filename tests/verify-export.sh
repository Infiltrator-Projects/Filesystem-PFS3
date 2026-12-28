#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Use the same checksum-pinned tools as independent-image.sh. These are
# test tools only. No external code is linked into the standalone module.
set -euo pipefail
tools=$(realpath "$1")
format=$(realpath "$2")
module=$(realpath "$3")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cli="$tools/hst.imager"
"$format" "$module" "$work/partition.hdf" 1 4096
"$cli" blank disk.img 160mb
"$cli" rdb init disk.img
"$cli" rdb fs import disk.img "$tools/pfs3aio.lha" --dos-type PDS3 --name pfs3aio
"$cli" rdb part import partition.hdf disk.img DH0 PDS3 --bootable
mkdir extracted
"$cli" fs copy disk.img/rdb/DH0/PROOF extracted
"$cli" fs copy disk.img/rdb/DH0/BOOT/TOOLS/NESTED extracted
python3 - <<'PY'
from pathlib import Path
expected = bytearray((i * 19 + 3) & 255 for i in range(1025))
expected[511:514] = bytes([51, 4, 77])
expected[0] = ord('P')
if Path('extracted/PROOF').read_bytes() != expected:
    raise SystemExit("Independent PFS1 recovery readback mismatch")
if Path('extracted/NESTED').read_bytes() != expected:
    raise SystemExit("Independent nested PFS1 file mismatch")
print("Root and nested 1025-byte files matched through Hst Imager")
PY
