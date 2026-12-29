#!/usr/bin/env bash
# SPEC.md against the code. Every fact the two both state is compared here, in both directions (each code fact
# is in the spec, and the spec lists no fact the code lacks), so the specification cannot drift from the
# engine unnoticed.
cd "$(dirname "$0")/.." || exit 2
SPEC=${1:-SPEC.md}
checks=0; fails=0
pass() { checks=$((checks+1)); }
fail() { checks=$((checks+1)); fails=$((fails+1)); echo "  FAIL  $*"; }
# the spec is read once and searched in the shell; a grep per fact cost a process each (tens of milliseconds
# on Windows), which made this check the slowest part of the suite.
SPECTXT=$(cat "$SPEC")
has()  { case $SPECTXT in *"$1"*) return 0 ;; esac; return 1; }
expect() { if has "$2"; then pass; else fail "$1: the spec has no line with '$2'"; fi; }
count() { if [ "$2" = "$3" ]; then pass; else fail "$1: the spec lists $3, the code has $2"; fi; }

# ---- every opcode: number, mnemonic and form (§4) ----
form() {   # sets FORM (a function that echoes would cost a subshell per opcode)
    case $1 in
        F_NONE) FORM=none ;; F_R) FORM=R ;; F_RR) FORM=RR ;; F_RRR) FORM=RRR ;; F_RI) FORM=RI ;;
        F_RRI) FORM=RRI ;; F_MEM) FORM=MEM ;; F_TARGET) FORM=target ;; F_RTARGET) FORM="a, target" ;;
        F_CONST) FORM=const ;; F_DATA) FORM=data ;; F_IMM) FORM=imm ;; *) FORM="?$1" ;;
    esac
}
HDR=$(cat src/trine_int.h)
nops=0
while read -r sym mn fm; do
    # the first "$sym = 0x.." in the header, as grep -o | head -1 found it; the shell's regex takes the leftmost
    num=""; re="$sym *= *0x([0-9A-Fa-f]+)"
    [[ $HDR =~ $re ]] && num=${BASH_REMATCH[1]}
    case $num in *[a-f]*) num=$(printf '%s' "$num" | tr 'a-f' 'A-F') ;; esac
    if [ -z "$num" ]; then fail "$sym has no number in src/trine_int.h"; continue; fi
    nops=$((nops+1))
    form "$fm"
    expect "opcode $mn" "| 0x$num | \`$mn\` | $FORM |"
done < <(sed -n 's/^ *OPS(\(OP_[A-Z0-9_]*\), *"\([^"]*\)", *\(F_[A-Z]*\)).*/\1 \2 \3/p' src/ops.c)
count "opcodes" "$nops" "$(grep -cE '^\| 0x[0-9A-F]{2} \| ' "$SPEC")"

# ---- every trap: number and name (Appendix B) ----
ntraps=0
while read -r name; do
    expect "trap $ntraps" "| $ntraps | \`$name\` |"
    ntraps=$((ntraps+1))
done < <(sed -n '/TRAP_NAMES\[TRAP__COUNT\]/,/};/p' src/ops.c | grep -oE '"[a-z-]+"' | tr -d '"')
count "traps" "$ntraps" "$(grep -cE '^\| [0-9]+ \| `[a-z-]+` \|' "$SPEC")"
expect "the first unreserved trap" "a trap after $((ntraps-1))"

# ---- limits and versions (§0, Appendix A) ----
value() {   # value FILE MACRO: a #define's value, evaluated
    local v
    v=$(sed -n "s/^#define $2 *\([^/]*\).*/\1/p" "$1" | head -1 | sed 's/\([0-9A-Fa-f]\)u/\1/g; s/ *$//')
    [ -n "$v" ] && echo $(( v ))
}
nconst=0
for pair in TRINE_NREG:src/trine.h TRINE_CALL_DEPTH:src/trine.h TRINE_MAX_DEPTH:src/trine.h \
            TRINE_SAVE_WORDS:src/trine.h \
            TRINE_MAX_MEM:src/trine.h TRINE_MAX_OBJ:src/trine.h TRINE_MAX_CODE:src/trine.h \
            TRINE_MAX_CONSTS:src/trine.h TRINE_MAX_CHUNKS:src/trine.h TRINE_DESC_BYTES:src/trine.h \
            TRINE_MAX_COLS:src/trine.h TRINE_MAX_GROUPS:src/trine.h TRINE_MAX_STAGES:src/trine.h \
            TRINE_BORROWED_BASE:src/trine_int.h LANES=TRINE_FFLANES:src/verb_scan.c \
            TRINE_JIT_MAX_CODE:src/trine.h \
            TRINE_API:src/trine.h TRINE_IMAGE_VERSION:src/trine.h; do
    name=${pair%%:*}; file=${pair#*:}; macro=${name#*=}; name=${name%%=*}
    code=$(value "$file" "$macro")
    spec=$(sed -n "s/^| \`$name\` | \([0-9xA-Fa-f]*\) |.*/\1/p" "$SPEC" | head -1)
    nconst=$((nconst+1))
    if [ -z "$code" ]; then fail "$macro: no value in $file"
    elif [ -z "$spec" ]; then fail "$name: not in the spec"
    elif [ "$(( spec ))" != "$code" ]; then fail "$name: the spec says $spec, the code $code"
    else pass; fi
done
count "limits and versions" "$nconst" "$(grep -cE '^\| `[A-Z_]+` \| [0-9]' "$SPEC")"
rel=$(sed -n 's/^#define TRINE_RELEASE *"\(.*\)".*/\1/p' src/trine.h)
expect "the release" "| \`TRINE_RELEASE\` | \`$rel\` |"
expect "the image version" "version $(value src/trine.h TRINE_IMAGE_VERSION), a 40-byte header"
# every limit says whether a 1.x release may raise it (Appendix A), so a new one cannot go unclassified
appa=$(awk '/^## Appendix A/{f=1} /^## Appendix B/{f=0} f' "$SPEC")
rise=$(printf '%s\n' "$appa" | awk '/^\*\*Which limits may rise/{f=1} f')
[ -n "$rise" ] || fail "Appendix A does not say which limits may rise"
for nm in $(printf '%s\n' "$appa" | sed -n 's/^| `\([A-Z_]*\)` | [0-9].*/\1/p'); do
    case $rise in *"\`$nm\`"*) pass ;; *) fail "$nm: Appendix A does not say whether 1.x may raise it" ;; esac
done

# ---- verb kinds and accumulators (§5) ----
nk=0
for kv in $(grep -oE 'TV_[A-Z0-9]+ = [0-9]+' src/trine.h | grep -v TV_NONE | tr -d ' '); do
    nm=${kv%%=*}; expect "verb kind" "${kv#*=} \`${nm#TV_}\`"; nk=$((nk+1))
done
expect "the verb kinds' count" "a verb kind after $nk"
for kv in $(grep -oE 'TA_[A-Z0-9]+ *= *[0-9]+' src/trine.h | grep -v TA_NONE | tr -d ' '); do
    n=${kv#*=}; nm=${kv%%=*}; expect "accumulator" "$n \`${nm#TA_}\`"; [ "$n" -gt "${na:-0}" ] && na=$n
done
expect "the accumulators' count" "an accumulator type after $na"

# ---- the standard host's requests and errors (§11) ----
ns=0; ne=0
for kv in $(grep -oE 'TSH_[A-Z_]+ = -?[0-9]+' host/stdhost.h | grep -v 'TSH_G_' | tr -d ' '); do
    n=${kv#*=}; nm=${kv%%=*}; nm=${nm#TSH_}
    expect "standard host $nm" "| $n | \`$nm\` |"
    case $n in -*) ne=$((ne+1)) ;; *) ns=$((ns+1)) ;; esac
done
count "standard services" "$ns" "$(grep -cE '^\| [0-9]+ \| `[A-Z]+` \|' "$SPEC")"
count "standard errors" "$ne" "$(grep -cE '^\| -[0-9]+ \| `[A-Z_]+` \|' "$SPEC")"
expect "the embedder's numbers" "| $(value host/stdhost.h TSH_K_PRIVATE)-262143 |"

ASMC=$(cat src/asm.c)
for c in $(grep -rhoE 'TRINE_JIT_CTL_[A-Z0-9_]+' src/ --exclude=asm.c | grep -v '_$' | sort -u); do
    if case $ASMC in *"defined($c)"*) true ;; *) false ;; esac; then pass
    else fail "JIT control $c: src/asm.c does not keep the assembler interpreted under it"; fi
done

echo "spec: $checks checks, $fails failures"
[ "$fails" -eq 0 ]
