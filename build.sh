#!/usr/bin/env bash
# Trine's build. Warnings are errors.
set -euo pipefail
cd "$(dirname "$0")"

CC=${CC:-gcc}
# which compiler, in the object cache's key
CCID="$(command -v "$CC" 2>/dev/null) $("$CC" -dumpmachine 2>/dev/null)"
CFLAGS="-std=c11 -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes
        -Wpointer-arith -Wwrite-strings -O2 -g -ffp-contract=off"
# -ffp-contract=off is in the BASE flags, not the float target's. A compiler
# may fuse a*b+c into one rounding step, which is more accurate and therefore a
# DIFFERENT answer -- and the conformance suite compares bytes across three
# platforms. Putting it here means a float build cannot be produced without it.
# It costs the integer build nothing: there is no float arithmetic to contract.

case "$(uname -s 2>/dev/null || echo Windows)" in
  Linux*)  CFLAGS="$CFLAGS -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700" ;;
  Darwin*) CFLAGS="$CFLAGS -D_DARWIN_C_SOURCE" ;;
esac
OUT=build
SRC="src/ops.c src/image.c src/vm.c src/interp.c src/asm.c src/mem.c src/verb.c src/verb_scan.c src/verb_fuse.c src/vdot.c src/dispatch.c src/learn.c src/many.c src/jit.c src/jit_exit.c src/jit_mem.c src/jit_alloc.c src/jit_span.c src/jit_plan.c src/jit_emit.c src/tasm_seed.c"
# The standard host (SPEC §11): part 1 streams, part 2 files, part 3 serving.
# macOS watches through FSEvents, which lives in CoreServices.
HOST="host/stdhost.c host/sha256.c host/files.c host/serve.c host/listing.c host/watch.c host/watch_mac.c"
case "$(uname -s 2>/dev/null || echo Windows)" in
  Darwin*) HOST="$HOST -framework CoreServices" ;;
esac

mkdir -p "$OUT"

# cc_link records a binary; cc_flush builds them all: each source once per set of flags, into build/obj, and again
# only when it or a header it includes has changed. BUILD_JOBS says how many at a time (default: one a processor).
BUILD_JOBS=${BUILD_JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
CCQ="$OUT/.cc"; rm -rf "$CCQ"; mkdir -p "$CCQ/c" "$CCQ/l"
ncc=0; nlink=0; CCSEEN="
"
flags_key() {   # KEY: a 48-bit hash of the compiler and the flags
    local s="$*" h=5381 i c
    for ((i = 0; i < ${#s}; i++)); do printf -v c '%d' "'${s:i:1}"; h=$(( (h * 33 + c) & 0xFFFFFFFFFFFF )); done
    printf -v KEY '%012x' "$h"
}
dep_stale() {   # OBJECT DEPFILE: true when the object is missing, or a file it was built from is newer or gone
    [ -f "$1" ] && [ -f "$2" ] || return 0
    local line tok
    while read -r line; do
        line=${line%$'\r'}            # MinGW's gcc ends the lines with CR LF
        for tok in $line; do
            case $tok in *: | \\) continue ;; esac
            [ -e "$tok" ] || return 0
            [ "$tok" -nt "$1" ] && return 0
        done
    done < "$2"
    return 1
}
# MinGW's linker writes the time into every program unless told not to, and two builds then differ
NOTIME=
case "$(uname -s 2>/dev/null || echo Windows)" in
    MINGW*|MSYS*|CYGWIN*|Windows*) NOTIME=-Wl,--no-insert-timestamp ;;
esac
cc_link() {     # what `$CC` was given: flags, -o OUT, sources, libraries
    local flags=() srcs=() libs=() out="" a o objs=() fl q prev
    while [ $# -gt 0 ]; do
        a=$1; shift
        case $a in
            -o) out=$1; shift ;;
            -framework) libs+=("$a" "$1"); shift ;;
            -l*) libs+=("$a") ;;
            *.c) srcs+=("$a") ;;
            *) flags+=("$a") ;;
        esac
    done
    printf -v q '%q ' "${flags[@]}"; fl="$CC $q"
    flags_key "$CCID $fl"
    local dir="$OUT/obj/$KEY"
    mkdir -p "$dir"
    if [ -f "$dir/flags" ]; then
        IFS= read -r prev < "$dir/flags" || true
        [ "$prev" = "$fl" ] || { echo "build.sh: $dir was built with other flags; ./build.sh clean" >&2; exit 1; }
    else printf '%s\n' "$fl" > "$dir/flags"; fi
    for a in "${srcs[@]}"; do
        o="$dir/${a//\//_}"; o="${o%.c}.o"
        objs+=("$o")
        case $CCSEEN in *"
$o
"*) continue ;; esac
        CCSEEN="$CCSEEN$o
"
        if dep_stale "$o" "$o.d"; then
            ncc=$((ncc+1))
            printf '%s -MMD -MF %q -c %q -o %q && mv -f %q %q && mv -f %q %q\n' "$fl" "$o.d.$$" "$a" "$o.$$" \
                "$o.d.$$" "$o.d" "$o.$$" "$o" > "$CCQ/c/$ncc.sh"
        fi
    done
    nlink=$((nlink+1))
    printf -v q '%q ' "${objs[@]}" ${libs[@]+"${libs[@]}"}
    printf '%s %s -o %q %s\n' "$fl" "$NOTIME" "$out" "$q" > "$CCQ/l/$nlink.sh"
}
cc_flush() {    # compile what is out of date, then link, each all at once; fails when anything failed
    local rc=0
    [ "$nlink" -gt 0 ] || return 0
    if [ "$ncc" -gt 0 ]; then ls "$CCQ"/c/*.sh | xargs -n 1 -P "$BUILD_JOBS" bash || rc=1; fi
    if [ "$rc" = 0 ] && [ "$nlink" -gt 0 ]; then ls "$CCQ"/l/*.sh | xargs -n 1 -P "$BUILD_JOBS" bash || rc=1; fi
    rm -rf "$CCQ"; mkdir -p "$CCQ/c" "$CCQ/l"; ncc=0; nlink=0; CCSEEN="
"
    return $rc
}

case "${1:-all}" in
  all|release)
    cc_link $CFLAGS -o "$OUT/trine" $SRC $HOST src/main.c -lpthread -lm
    for t in loader serving watch log image budget refs many lend lendhost place short onepass lists valias; do
        cc_link $CFLAGS -o "$OUT/test_$t" $SRC $HOST tests/test_$t.c -lpthread -lm
    done
    # the compiler with each of its allocations failing in turn; a pool one of whose threads does not start;
    # and overlapping verb operands with the dispatcher choosing at random
    cc_link $CFLAGS -DTRINE_TEST_ALLOC_FAIL -o "$OUT/test_nomem" $SRC $HOST tests/test_nomem.c -lpthread -lm
    cc_link $CFLAGS -DTRINE_TEST_THREAD_FAIL -o "$OUT/test_edges" $SRC $HOST tests/test_edges.c -lpthread -lm
    cc_link $CFLAGS -DTRINE_DISPATCH_CHAOS -o "$OUT/test_valias-chaos" $SRC $HOST tests/test_valias.c -lpthread -lm
    # the assembler (written in Trine) against a reference in C
    cc_link $CFLAGS -o "$OUT/test_asm" $SRC tests/asm_ref.c tests/test_asm.c -lpthread -lm
    ;;
  lib)
    # The engine as a static library: every source but the standard host (host/*.c) and the command line
    # (src/main.c). Link with: -Isrc build/libtrine.a -lpthread -lm
    mkdir -p "$OUT/obj"
    for f in $SRC; do $CC $CFLAGS -c "$f" -o "$OUT/obj/$(basename "${f%.c}").o"; done
    rm -f "$OUT/libtrine.a"
    ${AR:-ar} rcs "$OUT/libtrine.a" "$OUT"/obj/*.o
    ;;
  api)
    # trine.h is the API: a whole embedder's session through the public headers alone, then probes that each
    # name one internal thing, which must be visible in trine_int.h and not in trine.h.
    cc_link $CFLAGS -o "$OUT/public_api" $SRC $HOST tests/public_api.c -lpthread -lm
    cc_flush
    "$OUT/public_api"
    $CC $CFLAGS -fsyntax-only -DPROBE=0 tests/public_leak.c
    leaks=0
    for p in 1:T_OP 2:OP_HOST 3:TR_LEN 4:TH_GEN 5:trine_deref 6:TrineSave 7:TRINE_MAGIC \
             8:TrineJitCtx 9:trine_alloc_pool 10:TrineVM 11:TrineImage 12:TrineMem; do
      n=${p%%:*}; name=${p#*:}
      if ! $CC $CFLAGS -fsyntax-only -DINTERNAL -DPROBE="$n" tests/public_leak.c; then
        echo "  FAIL  probe $n ($name) does not compile even against trine_int.h"; leaks=1
      elif $CC $CFLAGS -fsyntax-only -DPROBE="$n" tests/public_leak.c 2> "$OUT/leak.err"; then
        echo "  FAIL  $name is visible through trine.h"; leaks=1
      elif ! grep -q "$name" "$OUT/leak.err"; then
        echo "  FAIL  probe $n was rejected, but not over $name:"; cat "$OUT/leak.err"; leaks=1
      else
        echo "  ok    $name stays internal"
      fi
    done
    [ "$leaks" = 0 ]
    ;;
  float)
    # Floating point is optional and off by default. An integer-only engine refuses an image that uses it when
    # the image is loaded; `trine caps` says which engine you have.
    cc_link $CFLAGS -DTRINE_FLOAT -o "$OUT/trine-float" $SRC $HOST src/main.c -lpthread -lm
    cc_link $CFLAGS -DTRINE_FLOAT -o "$OUT/test_loader-float" $SRC $HOST tests/test_loader.c -lpthread -lm
    # The same with SIMD compiled out: tests/floatwidth.sh requires identical bytes from both.
    cc_link $CFLAGS -DTRINE_FLOAT -DTRINE_NO_SIMD -o "$OUT/trine-float-nosimd" $SRC $HOST src/main.c -lpthread -lm
    # A deliberately wrong engine (it sums per worker): the determinism tests must FAIL on it.
    cc_link $CFLAGS -DTRINE_FLOAT -DTRINE_FLOAT_UNSAFE_REDUCE -o "$OUT/trine-float-badreduce" $SRC $HOST src/main.c \
        -lpthread -lm
    ;;
  fuzz)
    # The differential fuzzers: interpreter against compiler, on mutated programs and on allocator sequences.
    cc_link $CFLAGS -o "$OUT/fuzz" $SRC tests/fuzz.c -lpthread -lm
    cc_link $CFLAGS -o "$OUT/fuzz_pool" $SRC tests/fuzz_pool.c -lpthread -lm
    ;;
  ubtrap)
    # Every undefined operation in the C compiles to an illegal instruction. Needs no runtime library.
    UB="-fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-sanitize-recover=all"
    cc_link $CFLAGS $UB -o "$OUT/trine-ub" $SRC $HOST src/main.c -lpthread -lm
    cc_link $CFLAGS $UB -o "$OUT/test_loader-ub" $SRC $HOST tests/test_loader.c -lpthread -lm
    ;;
  san)
    # AddressSanitizer and UBSan. MSYS2/MinGW ships no runtime for them: use Linux or macOS.
    SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
    if ! printf 'int main(void){return 0;}\n' | $CC $SAN -xc - -o "$OUT/.santest" 2>/dev/null; then
        echo "build.sh: this toolchain has no sanitizer runtime; run 'san' on Linux or macOS" >&2
        rm -f "$OUT/.santest"
        exit 3
    fi
    rm -f "$OUT/.santest"
    cc_link $CFLAGS $SAN -o "$OUT/trine-san" $SRC $HOST src/main.c -lpthread -lm
    cc_link $CFLAGS $SAN -o "$OUT/test_loader-san" $SRC $HOST tests/test_loader.c -lpthread -lm
    cc_link $CFLAGS $SAN -o "$OUT/fuzz-san" $SRC tests/fuzz.c -lpthread -lm
    cc_link $CFLAGS $SAN -o "$OUT/fuzz_pool-san" $SRC tests/fuzz_pool.c -lpthread -lm
    ;;
  tasm)
    # The assembler written in Trine (src/asm), assembled by its previous build, the seed in src/tasm_seed.c. If
    # the bytes changed, the seed is rewritten and ./build.sh must run again.
    sh tools/tbuild.sh tasm "$OUT" || exit 1
    {
      printf '/* GENERATED by `./build.sh tasm`: the assembler written in Trine (the files in src/asm), as it assembles\n'
      printf ' * itself. Do not edit: change src/asm and run `./build.sh tasm`, then `./build.sh`. */\n'
      printf '#include <stddef.h>\n#include <stdint.h>\n\nconst uint8_t trine_tasm_seed[] = {\n'
      od -An -v -tu1 "$OUT/tasm.tbin" |
          awk '{ for (i = 1; i <= NF; i++) { printf "%s,", $i; if (++c % 32 == 0) printf "\n" } }
               END { if (c % 32) printf "\n" }'
      printf '};\nconst size_t trine_tasm_seed_len = sizeof trine_tasm_seed;\n'
    } > "$OUT/tasm_seed.c"
    if ! cmp -s "$OUT/tasm_seed.c" src/tasm_seed.c; then
      cp "$OUT/tasm_seed.c" src/tasm_seed.c
      echo "build.sh tasm: src/tasm_seed.c rewritten; run ./build.sh, then ./build.sh tasm again for the fixed point"
    fi
    ;;
  exe)
    # The builder of native executables (Windows PE, Linux ELF), written in Trine: build/texe.tbin.
    sh tools/tbuild.sh exe "$OUT" || exit 1
    ;;
  exegen)
    GD=${GEN_OUT:-src/exe}      # where the four files go
    $CC $CFLAGS -o "$OUT/gen_optab" tools/exegen/gen_optab.c src/ops.c \
        && "$OUT/gen_optab" | tr -d '\r' > "$GD/optab.tasm"     # Windows' stdout writes CRLF
    # the opcode facts of the JIT written in Trine, from the C JIT's predicates (src/jit, not src/exe)
    $CC $CFLAGS -DTRINE_FLOAT -o "$OUT/gen_opfacts" tools/jitgen/gen_opfacts.c \
        && "$OUT/gen_opfacts" | tr -d '\r' > "${GEN_OUT:-src/jit}/opfacts.tasm"
    # the executables' stubs, Windows' and Linux's, assembled once (GNU as) into data; the table
    # (from t_data on) is left out, the builder writes it.
    stubgen() {     # $1 the source's name in tools/exegen, $2 the data item, $3 the generated file
      as --64 -I tools/exegen -o "$OUT/$1.o" "tools/exegen/$1.s" &&
        objcopy -O binary -j .text "$OUT/$1.o" "$OUT/$1.bin" || exit 1
      n=$(nm "$OUT/$1.o" | awk '$3 == "t_data" { print $1 }'); n=$((0x$n))       # GNU awk's strtonum is not everywhere
      { printf '; GENERATED by ./build.sh exegen from tools/exegen/%s.s (GNU as): the stub'"'"'s code, %s' "$1" "$n"
        printf ' bytes; the\n; builder writes its table after it (src/exe/stub.tasm).\n.data %s\n' "$2"
        head -c "$n" "$OUT/$1.bin" | od -An -v -tu1 \
          | awk '{ printf ".byte"; for (i = 1; i <= NF; i++) printf "%s%s", (i > 1 ? "," : " "), $i; printf "\n" }'
      } > "$3"
    }
    stubgen stub st_tpl "$GD/stubbin.tasm"
    stubgen stub_linux st_tple "$GD/stubelf.tasm"
    as --64 -I tools/exegen -o "$OUT/imports.o" tools/exegen/imports.s &&            # the imports
      objcopy -O binary -j .text "$OUT/imports.o" "$OUT/imports.bin" || exit 1
    n=$(nm "$OUT/imports.o" | awk '$3 == "idir" { print $1 }'); n=$((0x$n))
    { printf '; GENERATED by ./build.sh exegen from tools/exegen/imports.s (GNU as): the imports, at RVA 0x1000;
'
      printf '; pe_impd: the address table'"'"'s bytes (the directory follows it, 40 bytes).
.data pe_imp
'
      od -An -v -tu1 "$OUT/imports.bin" \
        | awk '{ printf ".byte"; for (i = 1; i <= NF; i++) printf "%s%s", (i > 1 ? "," : " "), $i; printf "\n" }'
      printf '.data pe_impd
.i64 %s
' "$n"
    } > "$GD/peimp.tasm"
    ;;
  clean)
    rm -rf "$OUT"
    ;;
  *)
    echo "usage: build.sh [all|lib|api|float|fuzz|ubtrap|san|tasm|exe|exegen|clean]" >&2; exit 1 ;;
esac
cc_flush
