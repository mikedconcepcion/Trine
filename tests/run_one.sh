#!/usr/bin/env bash
# one test, for tests/run.sh to run many at once.
#
#   tests/run_one.sh tests/{conformance,asmfail,reach}/NAME.tasm
#
# Writes $RES/KIND.NAME: a first line "STATUS GATE" (STATUS ok, FAIL or skip; GATE gate when the file ran as a
# determinism gate, gskip when a gate was skipped for a capability, else -), then the lines tests/run.sh prints
# for it, in the order it prints them. The checks are run.sh's own, moved here unchanged; run.sh counts and prints.
# Each test has its own files under $TMP (KIND.NAME.*), so no two tests share one.
set -uo pipefail
export LC_ALL=C LANG=C
src=$1
name=${src##*/}; name=${name%.tasm}
kind=${src%/*}; kind=${kind##*/}
out="$RES/$kind.$name"
red()   { printf '\033[31m%s\033[0m' "$1"; }
green() { printf '\033[32m%s\033[0m' "$1"; }

# An assembler rejection: the file must FAIL to assemble, with .experr in the message.
if [ "$kind" = asmfail ]; then
    t="$TMP/a.$name"
    want=$(cat "tests/asmfail/$name.experr")
    {
    if "$TRINE" asm "$src" -o "$t.tbin" > "$t.err" 2>&1; then
        echo "FAIL -"; red "  FAIL"; echo " $name assembled but should have been rejected"
    elif grep -qF "$want" "$t.err"; then
        echo "ok -"; green "  ok  "; echo " $name"
    else
        echo "FAIL -"; red "  FAIL"; echo " $name rejected with the wrong reason"
        echo "      want substring: $want"
        echo "      got:            $(cat "$t.err")"
    fi
    } > "$out"
    exit 0
fi
# Reach: `trine reach` against .expected.
if [ "$kind" = reach ]; then
    t="$TMP/r.$name"
    {
    if ! "$TRINE" asm "$src" -o "$t.tbin" > "$t.aerr" 2>&1; then
        echo "FAIL -"; red "  FAIL"; echo " $name (assembly)"; sed 's/^/      /' "$t.aerr"
    else
        "$TRINE" reach "$t.tbin" > "$t.out" 2>&1
        if diff -u "tests/reach/$name.expected" "$t.out" > "$t.diff" 2>&1; then
            echo "ok -"; green "  ok  "; echo " $name"
        else
            echo "FAIL -"; red "  FAIL"; echo " $name"; sed 's/^/      /' "$t.diff"
        fi
    fi
    } > "$out"
    exit 0
fi

exp="tests/conformance/$name.expected"
TMP="$TMP/c"    # the conformance files' prefix: $TMP/c.NAME.*

# The directives, read with one grep instead of a sed per directive: on Windows a process costs tens of
# milliseconds, and the suite's 214 files are read in every configuration. The first ;;flags, ;;workers and
# ;;stdin line wins, as `sed -n s/^;;X //p | head -1` chose before; ;;needs matches as a prefix, as grep did.
flags=""; wlist=""; stdin_file=""; nfloat=0; nint=0; fset=0; wset=0; sset=0
while IFS= read -r l; do
    case $l in
        ";;flags "*)          [ $fset = 0 ] && { flags=${l#;;flags }; fset=1; } ;;
        ";;workers "*)        [ $wset = 0 ] && { wlist=${l#;;workers }; wset=1; } ;;
        ";;stdin "*)          [ $sset = 0 ] && { stdin_file=${l#;;stdin }; sset=1; } ;;
    esac
    case $l in ";;needs float"*)   nfloat=1 ;; esac
    case $l in ";;needs integer"*) nint=1 ;; esac
done < <(grep '^;;' "$src" 2>/dev/null)

{
# A test that needs a capability this engine lacks is SKIPPED OUT LOUD and counted separately (see tests/run.sh).
if [ $nfloat = 1 ] && [ "$HAVE_FLOAT" != yes ]; then
    [ -n "$wlist" ] && echo "skip gskip" || echo "skip -"
    printf '  skip  %s (needs float; this engine is integer-only)\n' "$name"
    exit 0
fi
if [ $nint = 1 ] && [ "$HAVE_FLOAT" = yes ]; then
    [ -n "$wlist" ] && echo "skip gskip" || echo "skip -"
    printf '  skip  %s (needs integer; this engine has float)\n' "$name"
    exit 0
fi
if ! "$TRINE" asm "$src" -o "$TMP.$name.tbin" > "$TMP.$name.aerr" 2>&1; then
    echo "FAIL -"; red "  FAIL"; echo " $name (assembly)"; sed 's/^/      /' "$TMP.$name.aerr"
    exit 0
fi
# A ;;workers list: run at each worker count and require IDENTICAL outputs (a determinism gate), then the
# hand-computed expectation when there is one.
if [ -n "$wlist" ]; then
    first=""; ok=1; body=""
    # each count twice, as the dispatcher chooses and with the split forced (`--split`). Whether a
    # verb is split is a threshold the dispatcher measures at run time: left to it alone, a busy machine (or a
    # quantity under the threshold) ran every count on one thread and the gate said "identical" of nothing.
    for w in $(echo "$wlist" | tr ',' ' '); do
        for how in "" --split; do
            o="$TMP.$name.w$w${how#-}"
            # shellcheck disable=SC2086
            "$TRINE" run "$TMP.$name.tbin" --dump --workers "$w" $how $flags > "$o" 2> "$o.err"
            if [ -z "$first" ]; then first="$o"
            elif ! diff -q "$first" "$o" >/dev/null; then
                body=$(red "  FAIL"; echo " $name DIVERGED at $w workers${how:+ (the split forced)}"
                       diff -u "$first" "$o" | sed 's/^/      /')
                ok=0; break 2
            fi
        done
    done
    if [ "$ok" = 1 ] && [ -f "$exp" ] && ! diff -q "$first" "$exp" >/dev/null; then
        body=$(red "  FAIL"; echo " $name (identical at $wlist workers, but not as expected)"
               diff -u "$exp" "$first" | sed 's/^/      /')
        ok=0
    fi
    if [ "$ok" = 1 ]; then echo "ok gate"; green "  ok  "; echo " $name (identical at $wlist workers)"
    else echo "FAIL gate"; printf '%s\n' "$body"; fi
    exit 0
fi
# Standard input: a file named by `;;stdin FILE` (next to the test), else empty.
[ -n "$stdin_file" ] && stdin_file="tests/conformance/$stdin_file" || stdin_file=/dev/null
# shellcheck disable=SC2086
"$TRINE" run "$TMP.$name.tbin" --dump $flags < "$stdin_file" > "$TMP.$name.out" 2> "$TMP.$name.err"
if diff -u "$exp" "$TMP.$name.out" > "$TMP.$name.diff" 2>&1; then
    echo "ok -"; green "  ok  "; echo " $name"
else
    echo "FAIL -"; red "  FAIL"; echo " $name"; sed 's/^/      /' "$TMP.$name.diff"
fi
} > "$out"
