# Trine

**Run code you don't trust, without handing it your computer.**

Trine is a sandboxed virtual machine with a compiler inside. You give a program some memory, a list of the things it may
ask for, and a budget of steps, and it stops when it tries to go past any of them.

Trine is open source under the [Apache License 2.0](LICENSE). You can use it, change it and ship it in your own products,
commercial ones included, as long as you keep the licence and copyright notices.

## What it's for

- **Plugins and user scripts.** Let other people extend your program without letting them into the rest of it.
- **Code an AI wrote.** Run it with only the files it needs, and stop it when its budget is spent.
- **Results that must match.** Games, simulations and checks where every computer has to reach the same answer.
- **Faults that are hard to catch.** Record the run where it went wrong, then replay it as often as you need.

It is for people who build software. Programs for Trine are written in its own assembly language, and it does not run
existing programs or code written in Python, JavaScript, C or Rust. It is not WebAssembly.

## What you get

- **It can't reach out.** A program has no files, network or clock of its own. It asks, and you grant or refuse.
- **It gives the same answer every time.** The same program and inputs produce the same bytes, interpreted or compiled,
  on one thread or many.
- **It can be replayed.** Record a run, and later get the same run back, down to the time it read from the clock.
- **It fits inside your program.** One C header to include, and no other libraries to install.

This is version 1.1.1.

## Build it

```
git clone https://github.com/mikedconcepcion/Trine.git
cd Trine
./build.sh
./tests/run.sh
```

You need gcc or clang, and a Unix-style shell. On Windows, use the UCRT64 window of [MSYS2](https://www.msys2.org).

## Watch it refuse

This program asks for 16 bytes of memory, then reads the bytes after them.

```asm
; past.tasm
        li    r1, 16
        alloc.arena r2, r1    ; r2 = 16 bytes of memory
        ld.64 r3, r2, 16      ; read 8 bytes, starting where they end
        halt
```

```console
$ ./build/trine asm past.tasm -o past.tbin
$ ./build/trine run past.tbin
trine: trap 9 (span) at pc 2
```

A trap is how Trine stops a program. It names the reason and the instruction, and your own program carries on.

This one never ends, so give it a budget. It stops after exactly a million steps.

```asm
; forever.tasm
loop:   jmp   loop
```

```console
$ ./build/trine asm forever.tasm -o forever.tbin
$ ./build/trine run forever.tbin --max-steps 1000000 --dump
trap 7 step-budget
pc 0
steps 1000000
```

And this one wants to print. You can see that before you run it, and it prints only if you allow it.

```asm
; hello.tasm
.data msg
        .ascii "hello, world\n"
        ldd   r2, msg         ; the text
        li    r1, 1           ; where to: standard output
        li    r3, 13          ; how many bytes
        host  2               ; ask the host to write it
        halt
```

```console
$ ./build/trine asm hello.tasm -o hello.tbin
$ ./build/trine reach hello.tbin
; 1 host instruction naming 1 request number
host 2 write sites 1 needs stdout|stderr|dir:PATH:rw
$ ./build/trine run hello.tbin
trine: trap 20 (host) at pc 3
$ ./build/trine run hello.tbin --grant stdout
hello, world
```

Add `--jit` to any of these to run the program compiled. The result is the same.

## Replay a run

```asm
; clock.tasm
        li    r1, 1           ; the time of day
        host  5               ; ask for it: the answer arrives in r0
        halt
```

```console
$ ./build/trine asm clock.tasm -o clock.tbin
$ ./build/trine run clock.tbin --grant clock --record run.log --dump
trap 0 none
pc 2
steps 3
r0 1798539011667135700
r1 1
$ ./build/trine run clock.tbin --replay run.log --dump
trap 0 none
pc 2
steps 3
r0 1798539011667135700
r1 1
```

The second run never looks at the clock. It gets the recorded answer, so a fault you saw once can be seen again.

## Use it from C

```c
/* add.c */
#include "trine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    const char *src = "add r0, r1, r2\n halt\n";
    uint8_t *bytes; size_t size; char err[256];
    TrineImage *image; TrineVM *vm;

    if (trine_assemble(src, strlen(src), &bytes, &size, err, sizeof err) != 0 ||
        trine_image_load(&image, bytes, size, err, sizeof err) != 0) {
        printf("%s\n", err);
        return 1;
    }
    if (trine_vm_new(&vm, image, NULL, NULL, NULL) != 0) return 1;

    trine_vm_set_reg(vm, 1, 40);
    trine_vm_set_reg(vm, 2, 2);
    int trap = trine_vm_call(vm, trine_image_entry(image), 1000);    /* at most 1,000 steps */
    printf("trap %d, answer %d\n", trap, (int)trine_vm_reg(vm, 0));

    trine_vm_free(vm);
    trine_image_free(image);
    free(bytes);
    return 0;
}
```

```console
$ ./build.sh lib
$ gcc -Isrc add.c build/libtrine.a -lpthread -lm -o add
$ ./add
trap 0, answer 42
```

## Read more

| | |
|---|---|
| [`docs/SYNTAX.md`](docs/SYNTAX.md) | write programs: the assembly language on one page |
| [`docs/EMBEDDING.md`](docs/EMBEDDING.md) | put Trine inside a C program |
| [`docs/TRAPS.md`](docs/TRAPS.md) | every reason a program can be stopped |
| [`SPEC.md`](SPEC.md) | the full specification, with [the image format](docs/IMAGE.md) and [the verbs](docs/VERBS.md) |

## How it is tested

`./tests/run.sh` runs 368 programs whose right answers were worked out by hand or by a separate model, never
copied from Trine, and 45 more that must be refused. It also attacks the loader with damaged programs and compares
the specification with the source. Fuzzers run random programs both interpreted and compiled, and the two must agree.

GitHub runs these tests on three systems after every change. Others may work, but are not tested.

| System | How programs run |
|---|---|
| Windows, x86-64 | interpreted or compiled |
| Linux, x86-64 | interpreted or compiled |
| macOS, arm64 (Apple silicon) | interpreted only |

## Limits to know

- **The wall is around the whole virtual machine.** Inside its own memory, a program can reach any of its own objects.
  Put two programs that must not read each other in two machines ([`SPEC.md`](SPEC.md) §3.1).
- **Old references are caught up to a point.** One kept while its block is freed 65,535 times, or its memory reset
  65,535 times, can match again (§3.1).
- **One object holds at most 65,534 bytes.** Larger data is made of several.
- **On Windows, do not move a folder while a program is watching it.** If the granted folder itself is moved, the
  program goes on seeing the names of new files in it. It cannot open them. This is a known fault, not fixed yet.
- **Native executables** that Trine builds need a processor with AVX2 and FMA if the program uses the block
  instructions. On one without them they say so and stop.

## Help

One person maintains Trine, as time allows. Please report a security problem [privately](SECURITY.md). To change
something, start with [`CONTRIBUTING.md`](CONTRIBUTING.md). Releases in the 1.x line only add; [`CHANGELOG.md`](CHANGELOG.md)
says what.

## Licence

Open source, [Apache License 2.0](LICENSE). Copyright 2026 Michael Mark Dela Concepcion and the Trine contributors. The licence does
not cover the name "Trine" for other software. Saying that yours runs on Trine, or is built with it, is welcome.
