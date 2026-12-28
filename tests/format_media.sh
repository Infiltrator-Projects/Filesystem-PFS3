#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
for variant in 1 2; do
    for sector in 512 4096; do
        "$1" "$2" "$work/pfs-$variant-$sector.img" "$variant" "$sector"
    done
done
