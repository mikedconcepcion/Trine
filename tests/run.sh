#!/usr/bin/env bash
# Trine test runner.
#
#   tests/conformance/*.tasm   assemble, run, compare the dump to .expected
#                              (an optional first-line `;;flags ...` supplies
#                               run flags, e.g. --max-steps)
#   tests/asmfail/*.tasm       must FAIL to assemble, with .experr appearing
#                              in the message — a rejection that says the
#                              wrong thing is a failed test
#   tests/reach/*.tasm         assemble, compare `trine reach` to .expected
#   tests/test_loader          the hostile-image suite
#   tests/test_serving         listing, WAIT and WATCH, request by request
#   tests/test_watch           a watch whose granted directory is moved, deleted or replaced
#   tests/test_log             the run log, version 2, request by request
#   tests/test_image           image version 4: relative targets, sections, exports
#   tests/test_budget          budgets exact under the JIT, resumable, verbs cost work
#   tests/test_refs            free blocks oldest-first, the reuse bounds, sizes, reserved range
#   tests/test_many            run many: every item once, results as serial, stable workers
#   tests/test_lend            lent memory: reads everywhere, readonly writes, writable lends, interpreted = compiled
#   tests/test_valias          a verb whose operands overlap gives the same trap and
#                              memory serially and at 1, 2, 4 and 12 workers, or traps verb-alias; and its chaos
#                              build
#   tests/test_edges           a memory size that is not a multiple of 8 is refused; a pool one of
#                              whose threads does not start comes back smaller and works
#   tests/test_place           a paged region's parts start pages; added code moves no older door
#   tests/test_short           a small constant and a small step count in their short forms
#   tests/test_onepass         the compile in one pass: the first buffer's size decides nothing
#   tests/test_lists           the list of failure jumps grows as it fills; a refused build stops at once
#   tests/test_nomem           the compiler with each of its allocations failing in turn
#   tests/test_lendhost        the standard host on a lend: READ, ARG and a replay never write read-only lent
#                              bytes
#   tests/test_asm             trine_assemble (the assembler written in Trine) = the C reference: threads, short err
#   tests/serving/*.tasm       run with a producer that keeps the pipe open
#   tests/hostio/move.sh       Linux: a watched directory moved out of the grant is watched no longer
#
# Expected outputs are worked out by hand or by a separate model, never captured from the engine.
set -uo pipefail
cd "$(dirname "$0")/.."

# Byte-oriented, everywhere: the suite compares bytes and must not depend on the locale.
export LC_ALL=C LANG=C

TRINE=${TRINE:-./build/trine}
LOADER=${LOADER:-./build/test_loader}
SERVING=${SERVING:-./build/test_serving}
WATCH=${WATCH:-./build/test_watch}
RUNLOG=${RUNLOG:-./build/test_log}
IMAGE=${IMAGE:-./build/test_image}
BUDGET=${BUDGET:-./build/test_budget}
REFS=${REFS:-./build/test_refs}
MANY=${MANY:-./build/test_many}
LEND=${LEND:-./build/test_lend}
LENDHOST=${LENDHOST:-./build/test_lendhost}
PLACE=${PLACE:-./build/test_place}
SHORT=${SHORT:-./build/test_short}
ONEPASS=${ONEPASS:-./build/test_onepass}
LISTS=${LISTS:-./build/test_lists}
NOMEM=${NOMEM:-./build/test_nomem}
VALIAS=${VALIAS:-./build/test_valias}       # its chaos build is run with it
EDGES=${EDGES:-./build/test_edges}
ASMT=${ASMT:-./build/test_asm}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

pass=0; fail=0
red()   { printf '\033[31m%s\033[0m' "$1"; }
green() { printf '\033[32m%s\033[0m' "$1"; }

# How many files DECLARE themselves determinism gates, counted straight from
# the corpus rather than from the parse that just failed us. gates_run is
# incremented where a gate actually executes as one; the two are compared at
# the end. Fixing the locale fixes today's cause -- this catches the next one,
# whatever it is: a renamed directive, a moved file, a parse that returns empty.
gates_declared=$(grep -lF ';;workers' tests/conformance/*.tasm 2>/dev/null | wc -l | tr -d ' ')
gates_run=0
gates_skipped=0
skipped=0
# Ask the engine what it has rather than inferring it from a load failure.
HAVE_FLOAT=$("$TRINE" caps 2>/dev/null | awk '$1=="float"{print $2}')

# the spec check reads only the sources, so it runs beside everything else; its result is read where
# it was printed before.
bash tests/spec_check.sh > "$TMP/spec.out" 2>&1 &
spec_pid=$!

echo "=== loader (hostile images) ==="
if "$LOADER" > "$TMP/loader.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/loader.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " loader suite"; sed 's/^/      /' "$TMP/loader.out"
    fail=$((fail+1))
fi

echo
echo "=== conformance ==="
# the test files (conformance, assembler rejections, reach) run at once, JOBS at a time (default: one
# per processor), each by tests/run_one.sh with its own files; the results are read back in the order the serial
# loops printed them, so the output is the same. The checks themselves moved there unchanged. JOBS=1 runs them
# one after another.
JOBS=${JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
RES="$TMP/res"; mkdir -p "$RES"
export TRINE TMP RES HAVE_FLOAT
printf '%s\0' tests/conformance/*.tasm tests/asmfail/*.tasm tests/reach/*.tasm |
    xargs -0 -n 1 -P "$JOBS" bash tests/run_one.sh
collect() {   # KIND, then the files: print each result and count it
    local kind=$1 src name st gate l; shift
    for src in "$@"; do
        name=${src##*/}; name=${name%.tasm}
        # A file the runner left no result for is a failure, never a silent pass.
        if [ ! -s "$RES/$kind.$name" ]; then
            red "  FAIL"; echo " $name (no result from tests/run_one.sh)"; fail=$((fail+1)); continue
        fi
        { read -r st gate
          while IFS= read -r l || [ -n "$l" ]; do printf '%s\n' "$l"; done; } < "$RES/$kind.$name"
        case $st in ok) pass=$((pass+1)) ;; skip) skipped=$((skipped+1)) ;; *) fail=$((fail+1)) ;; esac
        case $gate in gate) gates_run=$((gates_run+1)) ;; gskip) gates_skipped=$((gates_skipped+1)) ;; esac
    done
}
collect conformance tests/conformance/*.tasm

echo
echo "=== assembler rejections ==="
collect asmfail tests/asmfail/*.tasm

echo
echo "=== reach ==="
collect reach tests/reach/*.tasm

echo
echo "=== serving ==="
if "$SERVING" > "$TMP/serving.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/serving.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " serving suite"; sed 's/^/      /' "$TMP/serving.out"
    fail=$((fail+1))
fi
"$WATCH" "$TMP/watch" > "$TMP/watch.out" 2>&1; rc=$?
case "$rc $(tail -1 "$TMP/watch.out")" in
    "0 refused") echo "  skip watch: a watched directory cannot be moved here"; skipped=$((skipped+1)) ;;
    0*) green "  ok  "; echo "watch, the grant moved: $(tail -1 "$TMP/watch.out")"; pass=$((pass+1))
        grep note "$TMP/watch.out" ;;
    *) red "  FAIL"; echo " watch, the grant moved"; sed 's/^/      /' "$TMP/watch.out"; fail=$((fail+1)) ;;
esac
if "$RUNLOG" > "$TMP/runlog.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/runlog.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " run-log suite"; sed 's/^/      /' "$TMP/runlog.out"
    fail=$((fail+1))
fi
if "$IMAGE" > "$TMP/image.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/image.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " image suite"; sed 's/^/      /' "$TMP/image.out"
    fail=$((fail+1))
fi
if "$BUDGET" > "$TMP/budget.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/budget.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " budget suite"; sed 's/^/      /' "$TMP/budget.out"
    fail=$((fail+1))
fi
if "$MANY" > "$TMP/many.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/many.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " run many"; sed 's/^/      /' "$TMP/many.out"
    fail=$((fail+1))
fi
if "$LEND" > "$TMP/lend.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/lend.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " lent memory"; sed 's/^/      /' "$TMP/lend.out"
    fail=$((fail+1))
fi
if "$PLACE" > "$TMP/place.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/place.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " a paged region's layout"; sed 's/^/      /' "$TMP/place.out"
    fail=$((fail+1))
fi
if "$SHORT" > "$TMP/short.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/short.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the short forms"; sed 's/^/      /' "$TMP/short.out"
    fail=$((fail+1))
fi
if "$ONEPASS" > "$TMP/onepass.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/onepass.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the compile in one pass"; sed 's/^/      /' "$TMP/onepass.out"
    fail=$((fail+1))
fi
if "$LISTS" > "$TMP/lists.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/lists.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the build's lists and its refusal"; sed 's/^/      /' "$TMP/lists.out"
    fail=$((fail+1))
fi
if "$NOMEM" > "$TMP/nomem.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/nomem.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the build with each allocation failing"; sed 's/^/      /' "$TMP/nomem.out"
    fail=$((fail+1))
fi
if "$LENDHOST" > "$TMP/lendhost.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/lendhost.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the standard host and lent memory"; sed 's/^/      /' "$TMP/lendhost.out"
    fail=$((fail+1))
fi
for v in "$VALIAS" "$VALIAS-chaos"; do      # a verb whose operands overlap
    if "$v" > "$TMP/valias.out" 2>&1; then
        green "  ok  "; echo "$(tail -1 "$TMP/valias.out") (${v##*/})"; pass=$((pass+1))
    else
        red "  FAIL"; echo " a verb whose operands overlap (${v##*/})"; sed 's/^/      /' "$TMP/valias.out"
        fail=$((fail+1))
    fi
done
if "$EDGES" > "$TMP/edges.out" 2>&1; then    # the embedding API's edges
    green "  ok  "; echo "$(tail -1 "$TMP/edges.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the embedding API's edges"; sed 's/^/      /' "$TMP/edges.out"
    fail=$((fail+1))
fi
if "$ASMT" tests/conformance/*.tasm tests/asmfail/*.tasm > "$TMP/asm.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/asm.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " the assembler"; sed 's/^/      /' "$TMP/asm.out"
    fail=$((fail+1))
fi
if wait "$spec_pid"; then
    green "  ok  "; echo "$(tail -1 "$TMP/spec.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " spec check"; sed 's/^/      /' "$TMP/spec.out"
    fail=$((fail+1))
fi
if "$REFS" > "$TMP/refs.out" 2>&1; then
    green "  ok  "; echo "$(tail -1 "$TMP/refs.out")"; pass=$((pass+1))
else
    red "  FAIL"; echo " refs suite"; sed 's/^/      /' "$TMP/refs.out"
    fail=$((fail+1))
fi
# A pipe that stays open is what a file on stdin cannot show: whether READ answers
# with what has arrived, and whether WAIT wakes when it does.
piped() {   # name, then the producer's shell command
    local name=$1 src="tests/serving/$1.tasm"; shift
    if ! "$TRINE" asm "$src" -o "$TMP/$name.tbin" > "$TMP/$name.aerr" 2>&1; then
        red "  FAIL"; echo " $name (assembly)"; sed 's/^/      /' "$TMP/$name.aerr"
        fail=$((fail+1)); return
    fi
    local flags
    flags=$(sed -n 's/^;;flags //p' "$src" | head -1)
    # a producer outliving the run gets a broken pipe: expected
    # shellcheck disable=SC2086
    sh -c "$*" 2>/dev/null | "$TRINE" run "$TMP/$name.tbin" --dump $flags > "$TMP/$name.out" 2> "$TMP/$name.err"
    if diff -u "tests/serving/$name.expected" "$TMP/$name.out" > "$TMP/$name.diff" 2>&1; then
        green "  ok  "; echo " $name"; pass=$((pass+1))
    else
        red "  FAIL"; echo " $name"; sed 's/^/      /' "$TMP/$name.diff"
        fail=$((fail+1))
    fi
}
piped short_read "printf 'hello\n'; sleep 2; printf 'world\n'"
piped wait_stdin "sleep 1; printf x"
# What a watch names once directories have moved, and once a name's middle became a link. WSL 1 does
# not let a watched directory be moved: there it is not shown.
moves() {   # $1 what it shows, $2 STEPS for tests/hostio/move.sh, $3 its lines
    got=$("$TRINE" asm tests/hostio/wat.tasm -o "$TMP/wat.tbin" && STEPS=$2 HELPER='' sh tests/hostio/move.sh \
          "$TMP/move" "$TRINE" run "$TMP/wat.tbin" --grant "dir:$TMP/move/g" --grant stdin --grant stdout | tr '\n' '|')
    case "$got" in
        "$3")      green "  ok  "; echo " watch: $1"; pass=$((pass+1)) ;;
        "refused|") echo "  skip watch: a watched directory cannot be moved here"; skipped=$((skipped+1)) ;;
        *)         red "  FAIL"; echo " watch: $1: $got"; fail=$((fail+1)) ;;
    esac
}
if [ "$(uname -s)" = Linux ] && command -v mkfifo > /dev/null 2>&1; then
    moves "a directory moved away is watched no longer" move \
        "moved: mv|outside: *no*|within: a z|renamed: z/b/N|linked: e|behind: *no*|lost: *|after: *no*|"
    moves "nothing behind a link is watched" links "out: p p/s|past: *no*|in: r r/s t|kept: q/s/N|"
    moves "the grant's parent away and back between two reads" round "round: *|heard: N|"
    moves "a directory away and back into a new one" twice "twice: T T/a a|heard: T/a/N|"
fi

echo
# A gate that did not run is not a gate that passed. Every count above can be
# green while the determinism gates -- the only evidence that Dispatch's choice
# of strategy cannot change a result -- quietly did not execute, because the
# directive that makes a file a gate is read by a parse that can come back
# empty. So the corpus is counted independently and the two must agree.
if [ "$gates_declared" -eq 0 ]; then
    red "  FAIL"
    echo " determinism gates: NONE DECLARED"
    echo "      the corpus scan found no ;;workers directive at all, so the"
    echo "      equality check below would be vacuously true. Caught by its own"
    echo "      teeth-test: 0 == 0 passed while nothing had been verified."
    fail=$((fail+1))
elif [ $((gates_run + gates_skipped)) -ne "$gates_declared" ]; then
    red "  FAIL"
    echo " determinism gates: $gates_declared declared, $gates_run ran," \
         "$gates_skipped skipped for capability"
    echo "      a ;;workers directive was not honoured -- the suite ran those"
    echo "      files as ordinary output checks, which proves nothing about"
    echo "      worker-count independence. Do not trust a pass from this run."
    fail=$((fail+1))
else
    if [ "$gates_skipped" -gt 0 ]; then
        green "  ok  "
        echo " determinism gates: $gates_run ran, $gates_skipped skipped" \
             "for capability, $gates_declared declared"
    else
        green "  ok  "; echo " determinism gates: $gates_run/$gates_declared ran as gates"
    fi
fi

if [ "$skipped" -gt 0 ]; then
    echo "$pass passed, $fail failed, $skipped skipped (capability absent)"
else
    echo "$pass passed, $fail failed"
fi
[ "$fail" -eq 0 ]
