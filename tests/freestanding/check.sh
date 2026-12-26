#!/bin/sh
# Compile src/ freestanding and list what it imports. Usage: check.sh CC OUTDIR SOURCE...
# Proof that the library needs nothing from a C library but memcpy, memmove, memset and memcmp, and no host
# header but stdint.h, stddef.h and stdbool.h: only the compiler's own headers and string.h next to this
# script are in reach. Run by "make freestanding".
cc=$1
out=$2
shift 2
here=$(dirname "$0")
# Where the compiler keeps its own headers: Clang and GCC are asked differently.
dir=$("$cc" -print-resource-dir 2>/dev/null) && inc=$dir/include || inc=$("$cc" -print-file-name=include)
mkdir -p "$out" || exit 1
for src in "$@"; do
    obj=$out/$(basename "$src" .c).o
    "$cc" -std=c11 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -fno-pie -nostdinc -isystem "$inc" \
        -I"$here" -I"$here/../../include" -I"$(dirname "$src")" -c "$src" -o "$obj" || exit 1
done
# Symbols the objects want, minus the ones they define themselves.
nm -u "$out"/*.o | grep -v ':' | sed 's/^ *U *//; s/^_//' | grep . | sort -u > "$out/wanted"
nm -g "$out"/*.o | awk '$2 ~ /^[TDSBR]$/ { sub(/^_/, "", $3); print $3 }' | sort -u > "$out/have"
comm -23 "$out/wanted" "$out/have" > "$out/imports"
echo "senfs freestanding build: the library imports: $(tr '\n' ' ' < "$out/imports")"
if grep -qvxE 'memcpy|memmove|memset|memcmp' "$out/imports"; then
    echo "senfs freestanding build: unexpected import"
    exit 1
fi
