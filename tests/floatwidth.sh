#!/usr/bin/env bash
# WIDTH INDEPENDENCE — SPEC §5.1 rule 2, checked rather than asserted.
#
# The float reduction fixes its grouping to LANES = 8, a constant of the
# specification, so that the HARDWARE's vector width becomes an implementation
# detail. AVX2 realises those eight lanes as two 4-wide registers; a build with
# SIMD compiled out realises them as acc[i & 7]. Two different kernels, two
# different instruction mixes, and the same required answer.
#
# So this runs every float test on both binaries and requires BYTE-IDENTICAL output, at every worker count a
# test declares.
#
# Why a separate script rather than a case in run.sh: run.sh checks ONE engine
# against goldens, and this compares TWO engines against each other. Folding it
# in would mean run.sh silently passing whenever the second binary is absent,
# which is the "a configuration that quietly did not run" failure the suite
# already learned once.
#
#   ./build.sh float && ./tests/floatwidth.sh
set -uo pipefail
cd "$(dirname "$0")/.."

A=${A:-./build/trine-float}
B=${B:-./build/trine-float-nosimd}
for exe in "$A" "$B"; do
    if [ ! -x "$exe" ] && [ ! -x "$exe.exe" ]; then
        echo "floatwidth: $exe missing -- run ./build.sh float" >&2
        exit 3
    fi
done

# Both engines must actually HAVE floats. Comparing two integer-only binaries
# would agree perfectly and prove nothing -- the vacuous-pass shape this project
# has already been bitten by twice.
for exe in "$A" "$B"; do
    if [ "$("$exe" caps 2>/dev/null | awk '$1=="float"{print $2}')" != yes ]; then
        echo "floatwidth: $exe reports no float capability" >&2
        exit 3
    fi
done
# And they must not be the same kernel: if SIMD was unavailable at build time
# the two binaries are identical and this script would pass without testing.
if [ "$("$A" caps 2>/dev/null | awk '$1=="simd"{print $2}')" = \
     "$("$B" caps 2>/dev/null | awk '$1=="simd"{print $2}')" ]; then
    echo "floatwidth: WARNING -- both engines report the same simd capability."
    echo "floatwidth: the comparison may be vacuous on this platform."
fi

TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
echo "=== float width independence: $A  vs  $B ==="
for src in tests/conformance/*.tasm; do
    grep -q '^;;needs float' "$src" || continue
    name=$(basename "$src" .tasm)
    flags=$(sed -n 's/^;;flags //p' "$src" | head -1)
    wlist=$(sed -n 's/^;;workers //p' "$src" | head -1)
    [ -n "$wlist" ] || wlist=1
    "$A" asm "$src" -o "$TMP/$name.tbin" >/dev/null 2>&1 || {
        printf '  FAIL  %s (assembly)\n' "$name"; fail=$((fail+1)); continue; }
    bad=0
    for w in $(echo "$wlist" | tr ',' ' '); do
        # shellcheck disable=SC2086
        "$A" run "$TMP/$name.tbin" --dump --workers "$w" $flags > "$TMP/a.$w" 2>&1
        # shellcheck disable=SC2086
        "$B" run "$TMP/$name.tbin" --dump --workers "$w" $flags > "$TMP/b.$w" 2>&1
        if ! diff -q "$TMP/a.$w" "$TMP/b.$w" >/dev/null; then
            printf '  FAIL  %s DIVERGED at %s workers\n' "$name" "$w"
            diff -u "$TMP/a.$w" "$TMP/b.$w" | sed 's/^/      /'
            bad=1; break
        fi
        # and with the split forced, so the comparison does not rest on the dispatcher's threshold
        # shellcheck disable=SC2086
        "$A" run "$TMP/$name.tbin" --dump --workers "$w" --split $flags > "$TMP/a.$w.split" 2>&1
        # shellcheck disable=SC2086
        "$B" run "$TMP/$name.tbin" --dump --workers "$w" --split $flags > "$TMP/b.$w.split" 2>&1
        if ! diff -q "$TMP/a.$w.split" "$TMP/b.$w.split" >/dev/null; then
            printf '  FAIL  %s DIVERGED at %s workers (the split forced)\n' "$name" "$w"
            diff -u "$TMP/a.$w.split" "$TMP/b.$w.split" | sed 's/^/      /'
            bad=1; break
        fi
    done
    if [ "$bad" = 0 ]; then
        printf '  ok    %s (identical at %s workers, SIMD on vs off)\n' "$name" "$wlist"
        pass=$((pass+1))
    else fail=$((fail+1)); fi
done

echo
echo "$pass identical, $fail diverged"
[ "$fail" = 0 ] || exit 1
[ "$pass" -gt 0 ] || { echo "floatwidth: nothing ran -- no float tests found" >&2; exit 3; }
