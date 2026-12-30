#!/bin/sh
# tests/hostio/move.sh DIR COMMAND... : Linux, a watched directory moved.
# Drives tests/hostio/wat.tasm, run by COMMAND with DIR/g granted (DIR is made anew here), and prints a line a step:
#   "moved: mv"       g/mv was moved out of the grant
#   "outside: *no*"   files made in it there are named by nobody (else: mv/X mv/deep/Y)
#   "within: a z"     g/a was renamed g/z
#   "renamed: z/b/N"  a file made below it is named, once and by its new path
#   "linked: e"       g/e was moved out and a link to it left in its place
#   "behind: *no*"    a file made in it there is named by nobody (else: e/L)
#   "lost: *"         10,000 files made unread, and g/c moved out among them
#   "after: *no*"     a file made in it there is named by nobody (else: c/Z)
# or "refused" alone where the system does not let a watched directory be moved (WSL 1). It needs a POSIX shell, mkfifo,
# grep, awk and sort, so that a small system can run it. With STEPS in the environment, other steps:
#   STEPS=many MANY=N , for a system whose queue (fs.inotify.max_queued_events) holds fewer than N events:
#   "many: *"         N directories watched, and 2 N files made unread (else: no answer, for ever)
#   "then: sub/d7/N"  a file made in one of them is named
#   STEPS=links : a name whose middle has become a link by the time it is looked at
#   "out: p p/s"      g/p/s made, g/p deleted, and g/p a link to a directory outside that has an s
#   "past: *no*"      a file made in that s is named by nobody (else: p/s/X)
#   "in: r r/s t"     g/r/s made, g/r renamed g/t, and g/r a link to g/q, whose s is watched
#   "kept: q/s/N"     a file made in q/s is named (else: not)
#   and with HELPER=tests/hostio/helper.c's program two directories exchanged in one step
#   "swap: x y"       g/x and g/y
#   "both: x/N y/N"   a file made in each is named (else: x/N alone)
#   "outer: v"        g/v and one outside
#   "new: v/N"        a file made in the one that came is named, one in the other not (else: the reverse)
#   STEPS=behind HELPER=...: the queue full, and between the program's first two reads of it g/w moved out, the queue
#                     filled again and g/w made anew
#   "burst: *"        and then "fresh: w/N", a file made in the new g/w is named (else: not)
#   STEPS=steady HELPER=..., a queue of fewer than 100 events: files made after each of the program's reads
#   "steady: *"       it answers all the same (else: no answer)
#   STEPS=drip HELPER=..., the same with ten files a time, which never fill the queue
#   "drip: named"     it answers all the same (else: no answer)
#   STEPS=grant : the grant's own directory
#   "gone: *"         moved away
#   "there: *no*"     a file made in it there is named by nobody (else: X)
#   "back: *"         moved back while the program sleeps in WAIT
#   "heard: N"        a file made in it is named
#   "deleted: *", "anew: *", "fresh: M"   deleted; made anew (else: not seen); a file made in the new one
#   STEPS=parent : the grant's parent renamed, and another with a grant's name put there; nothing says so
#   "swapped: *"      (else: not seen)
#   "only: k/IN"      files made in the old one, now outside, and in the new one (else: OUT, and not k/IN)
#   STEPS=closed HELPER=... , run as another user: g/a may not be searched when a directory is made in it
#   "closed: *"       (else: a/n, and n watched by nobody)
#   STEPS=nofile HELPER=... : no file descriptor left when g/n/r is made, then enough of them
#   "none: *"         "enough: *"         "named: n/r/N"   a file made in it (else: n, *no*, *no*)
#   STEPS=late : g/sub moved out, a file made and removed in it there, and moved back
#   "late: sub"       (else: sub sub/s)
#   STEPS=via : the grant's parent moved, and a link to a directory outside, which has a g, in its place
#   "via: *"          "elsewhere: *no*"   a file made in that g (else: S)
#   STEPS=during HELPER=... , a program that only READs: after the first read of a full buffer the grant's
#                     parent is moved and a file made in the old place: "during: *" (else: OUT and others)
#   STEPS=long , the same program: the parent moved, 12,000 files with names of 240 letters written in the
#                     old place (more than two drains of 4 MB), a READ, and the parent moved back
#   "long: *"         "back: *"         "heard: N"   (else: names of them with it)
#   STEPS=lost HELPER=... , run as another user, a queue of fewer than 1,000 events, filled before each
#   "shut: *"         the grant's own directory not readable        "open: *"    readable again   "heard: N"
#   "a: *"            g/a not readable     "a open: a"     readable again    "a heard: a/N" (else: *no*)
#   STEPS=moves HELPER=... MANY=N : the grant moved out and back 4,000 times, and each time a
#                     letter written in it
#   "moves: *"        "heard: N"   (else: no answer, each of the 8,000 moves a walk of N directories)
#   STEPS=again HELPER=... , the program that only READs: no descriptors when g/n is made
#   "none: *", "again: *"   the walk tried again takes other watches away (*no* before)   "enough: *", "named: a/N"
#   STEPS=deep HELPER=... : twelve directories one in the other, with eight descriptors in all
#   "deep: 1", "named: 1/2/...12/N"   (`trine run` until *, as each level took a descriptor)
#   STEPS=forbidden HELPER=... , as another user: g/z may never be read; no descriptors when g/n/r is made
#   "z: *", "none: *", "enough: *" (else: *no*), "named: n/r/N"
#   STEPS=round: the grant's parent moved away, a file made and removed in the grant there, and moved back
#   "round: *"        "heard: N"   (else: OUT)
#   STEPS=hidden HELPER=..., run as another user, who may not read the grant's parent: the steps of round
#   "round: *"        "heard: N"
#   STEPS=twice: g/T made, g/a moved into it and from there out, a file made and removed in it there, and
#                     moved back into g/T, all between two reads
#   "twice: T T/a a"  "heard: T/a/N"   (else: T/a/OUT with them)
#   STEPS=limit, a queue of fewer than 100 events and 90 watches in all: 40 of 60 directories moved out, 40 others made
#   "limit: *"        and then "named: 40", a file made in each of the 40 is named (else: 22)
d=$1; shift; steps=${STEPS:-move}; many=0; HELPER=${HELPER:-}; io=$d.io
rm -rf "$d" "$d.old" "$io"
mkdir -p "$io" "$d/g/mv/deep" "$d/g/a/b" "$d/g/c" "$d/g/sub" "$d/g/e" "$d/out" || exit 1
case $steps in
    links) mkdir -p "$d/g/p" "$d/g/q/s" "$d/g/r" "$d/g/x" "$d/g/y" "$d/g/v" "$d/out/s" "$d/out/v" || exit 1 ;;
    behind) mkdir "$d/g/w" || exit 1 ;;
    many|moves) many=$MANY ;;
    limit) many=60 ;;
    hidden) chmod 711 "$d" || exit 1 ;;
esac
if [ "$many" -gt 0 ]; then
    # shellcheck disable=SC2086
    (cd "$d/g/sub" && i=0 && l= && while [ $i -lt "$many" ]; do l="$l d$i"; i=$((i + 1)); done && mkdir $l) ||
        exit 1
fi
files() {   # $1 files in g/sub, their names beginning with $2: two events each
    i=0; while [ $i -lt "$1" ]; do : > "$d/g/sub/$2$i"; i=$((i + 1)); done
}
hook() {    # the script that $HELPER runs: what stands on standard input, with d and files
    echo "d=$d; files() { i=0; while [ \$i -lt \$1 ]; do : > \$d/g/sub/\$2\$i; i=\$((i + 1)); done; }" > "$io/hook"
    cat >> "$io/hook"
}
case $steps in
    behind) echo 'mv $d/g/w $d/out/w; files 2100 h; mkdir $d/g/w' | hook; set -- "$HELPER" once "$io/hook" "$@" ;;
    steady) echo 'files 100 h; : > $d.io/ran' | hook; set -- "$HELPER" every "$io/hook" "$@" ;;
    drip) echo 'files 10 h; : > $d.io/ran' | hook; set -- "$HELPER" every "$io/hook" "$@" ;;
    during) echo 'mv $d $d.old; : > $d.old/g/OUT; : > $d.io/ran' | hook; set -- "$HELPER" once "$io/hook" "$@" ;;
    closed|lost|forbidden|hidden) set -- "$HELPER" as 1000 "$@" ;;
esac
mkfifo "$io/in"; : > "$io/log"
"$@" < "$io/in" > "$io/log" & p=$!
exec 3> "$io/in"
n=0
go() {      # one byte in (then, a second later, the command $@), and what the watch named up to the next "--", in $r
    printf g >&3; n=$((n + 1)); i=0
    [ $# = 0 ] || { sleep 1; "$@"; }
    while [ "$(grep -c '^--$' "$io/log")" -lt $n ]; do
        sleep 0.1; i=$((i + 1)); [ $i -le 200 ] || { r="no answer"; return; }
    done
    r=$(awk -v n=$n '$0 == "--" { k++; next } k == n - 1' "$io/log" | sort | tr '\n' ' ' | cut -c1-900)
    r=${r% }; r=${r:-*no*}
}
sleep 0.5                                       # the watch is there before anything is moved
if [ "$steps" = many ]; then
    files $((many * 2)) f; go; echo "many: $r"
    [ "$r" = "no answer" ] || { : > "$d/g/sub/d7/N"; go; echo "then: $r"; }
elif [ "$steps" = steady ]; then
    files 100 f; go; [ -e "$io/ran" ] || r="the hook never ran"; echo "steady: $r"
elif [ "$steps" = drip ]; then
    files 10 f; go; [ -e "$io/ran" ] || r="the hook never ran"
    case $r in "no answer"|the*) ;; *) r=$(echo "$r" | grep -q 'sub/h9' && echo named) ;; esac; echo "drip: $r"
elif [ "$steps" = grant ]; then
    mv "$d/g" "$d/out/g"; go; echo "gone: $r"
    : > "$d/out/g/X"; go; echo "there: $r"
    go mv "$d/out/g" "$d/g"; echo "back: $r"
    : > "$d/g/N"; go; echo "heard: $r"
    rm -r "$d/g"; go; echo "deleted: $r"
    mkdir "$d/g"; go; echo "anew: $r"
    : > "$d/g/M"; go; echo "fresh: $r"
elif [ "$steps" = round ] || [ "$steps" = hidden ]; then
    if mv "$d" "$d.old" 2> /dev/null; then
        : > "$d.old/g/OUT"; rm "$d.old/g/OUT"; mv "$d.old" "$d"; go; echo "round: $r"
        : > "$d/g/N"; go; echo "heard: $r"
    else echo refused; fi
elif [ "$steps" = twice ]; then
    mkdir "$d/g/T"
    if mv "$d/g/a" "$d/g/T/a" 2> /dev/null; then
        mv "$d/g/T/a" "$d/out/a"; : > "$d/out/a/OUT"; rm "$d/out/a/OUT"; mv "$d/out/a" "$d/g/T/a"; go; echo "twice: $r"
        : > "$d/g/T/a/N"; go; echo "heard: $r"
    else echo refused; fi
elif [ "$steps" = parent ]; then
    mv "$d" "$d.old"; mkdir -p "$d/g/k"; go; echo "swapped: $r"
    : > "$d.old/g/OUT"; : > "$d/g/k/IN"; go; echo "only: $r"
elif [ "$steps" = closed ]; then
    chmod 700 "$d/g/a"; go; mkdir "$d/g/a/n"; go; echo "closed: $r"
elif [ "$steps" = nofile ]; then
    "$HELPER" files $p 4; mkdir -p "$d/g/n/r"; go; echo "none: $r"
    "$HELPER" files $p 100; go; echo "enough: $r"
    : > "$d/g/n/r/N"; go; echo "named: $r"
elif [ "$steps" = late ]; then
    mv "$d/g/sub" "$d/out/sub"; : > "$d/out/sub/s"; rm "$d/out/sub/s"; mv "$d/out/sub" "$d/g/sub"; go; echo "late: $r"
    : > "$d/g/sub/N"; go; echo "heard: $r"
elif [ "$steps" = via ]; then
    mv "$d" "$d.old"; mkdir -p "$io/else/g"; ln -s "$io/else" "$d"; go; echo "via: $r"
    : > "$io/else/g/S"; go; echo "elsewhere: $r"
    rm "$d"; mv "$d.old" "$d"; go; echo "back: $r"
    : > "$d/g/N"; go; echo "heard: $r"
elif [ "$steps" = during ]; then
    files 1100 f; go; [ -e "$io/ran" ] || r="the hook never ran"
    echo "during: $(echo "$r" | tr ' ' '\n' | sed 's/^sub.*/sub/' | sort -u | tr '\n' ' ' | sed 's/ $//')"
elif [ "$steps" = long ]; then
    mv "$d" "$d.old"
    x=xxxxxxxxxxxxxxxxxxxx; x=$x$x$x$x$x$x; x=$x$x; i=0
    while [ $i -lt 12000 ]; do echo > "$d.old/g/$x$i"; i=$((i + 1)); done
    go; echo "long: $r"
    mv "$d.old" "$d"; go; echo "back: $(echo "$r" | tr ' ' '\n' | cut -c1-9 | sort -u | tr '\n' ' ' | sed 's/ $//')"
    go; : > "$d/g/N"; go; echo "heard: $r"
elif [ "$steps" = lost ]; then
    files 600 f; chmod 0 "$d/g"; go; echo "shut: $r"
    chmod 755 "$d/g"; go; echo "open: $r"
    : > "$d/g/N"; go; echo "heard: $r"
    files 600 f; chmod 0 "$d/g/a"; go; echo "a: $r"
    chmod 755 "$d/g/a"; go; echo "a open: $r"
    : > "$d/g/a/N"; go; echo "a heard: $r"
elif [ "$steps" = moves ]; then
    "$HELPER" moves "$d/g" "$d/out/g" log 4000 || r="the helper failed"; go; echo "moves: $r"
    go; : > "$d/g/N"; go; echo "heard: $r"
elif [ "$steps" = again ]; then
    "$HELPER" files $p 4; mkdir "$d/g/n"; go; echo "none: $r"
    go; echo "again: $r"
    "$HELPER" files $p 100; go; echo "enough: $r"
    go; : > "$d/g/a/N"; go; echo "named: $r"
elif [ "$steps" = deep ]; then
    "$HELPER" files $p 8; mkdir -p "$d/g/1/2/3/4/5/6/7/8/9/10/11/12"; go; echo "deep: $r"
    go; : > "$d/g/1/2/3/4/5/6/7/8/9/10/11/12/N"; go; echo "named: $r"
elif [ "$steps" = forbidden ]; then
    mkdir -m 0 "$d/g/z"; go; echo "z: $r"
    "$HELPER" files $p 4; mkdir -p "$d/g/n/r"; go; echo "none: $r"
    "$HELPER" files $p 100; go; echo "enough: $r"
    : > "$d/g/n/r/N"; go; echo "named: $r"
elif [ "$steps" = behind ]; then
    files 10000 f; go; [ -d "$d/out/w" ] || r="the hook never ran"; echo "burst: $r"
    : > "$d/g/w/N"; go; echo "fresh: $r"
elif [ "$steps" = limit ]; then
    files 100 f; : > "$d/out/one"
    i=0; while [ $i -lt 40 ]; do mv "$d/g/sub/d$i" "$d/out/d$i"; i=$((i + 1)); done
    i=0; while [ $i -lt 40 ]; do mkdir "$d/g/sub/n$i"; i=$((i + 1)); done
    go; echo "limit: $r"
    i=0; while [ $i -lt 40 ]; do ln "$d/out/one" "$d/g/sub/n$i/N"; i=$((i + 1)); done       # one event each
    go; echo "named: $(echo "$r" | tr ' ' '\n' | grep -c '^sub/n[0-9]*/N$')"
elif ! mv "$d/g/mv" "$d/out/mv" 2> /dev/null; then echo refused
elif [ "$steps" = links ]; then
    go
    mkdir "$d/g/p/s"; rm -r "$d/g/p"; ln -s "$d/out" "$d/g/p"; go; echo "out: $r"
    : > "$d/out/s/X"; go; echo "past: $r"
    mkdir "$d/g/r/s"; mv "$d/g/r" "$d/g/t"; ln -s q "$d/g/r"; go; echo "in: $r"
    : > "$d/g/q/s/N"; go; echo "kept: $r"
    if [ -n "$HELPER" ]; then
        "$HELPER" xchg "$d/g/x" "$d/g/y"; go; echo "swap: $r"
        : > "$d/g/x/N"; : > "$d/g/y/N"; go; echo "both: $r"
        "$HELPER" xchg "$d/out/v" "$d/g/v"; go; echo "outer: $r"
        : > "$d/g/v/N"; : > "$d/out/v/O"; go; echo "new: $r"
    fi
else
    go; echo "moved: $r"
    : > "$d/out/mv/X"; : > "$d/out/mv/deep/Y"; go; echo "outside: $r"
    mv "$d/g/a" "$d/g/z"; go; echo "within: $r"
    : > "$d/g/z/b/N"; go; echo "renamed: $r"
    mv "$d/g/e" "$d/out/e"; ln -s "$d/out/e" "$d/g/e"; go; echo "linked: $r"
    : > "$d/out/e/L"; go; echo "behind: $r"
    files 10000 f; mv "$d/g/c" "$d/out/c"; go; echo "lost: $r"
    : > "$d/out/c/Z"; go; echo "after: $r"
fi
exec 3>&-; [ "$r" != "no answer" ] || kill $p; wait $p; rm -rf "$d" "$d.old" "$io"
