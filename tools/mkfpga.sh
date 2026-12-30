#!/usr/bin/env sh
#-----------------------------------------------------------------------------
# Copyright (C) Proxmark3 contributors. See AUTHORS.md for details.
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# See LICENSE.txt for the text of the license.
#-----------------------------------------------------------------------------
# Embed the original Xilinx containers so the client can validate each role.
set -eu
export LC_ALL=C
out=$1
shift
tmp=$out.$$
trap 'rm -f "$tmp" "$tmp.od"' EXIT
for image do
    name=${image##*/}
    printf 'static const uint8_t %s[] = {\n' "${name%.bit}"
    od -An -v -tu1 "$image" > "$tmp.od"
    sed 's/[0-9][0-9]*/&,/g' "$tmp.od"
    printf '};\n'
done > "$tmp"
mv "$tmp" "$out"
