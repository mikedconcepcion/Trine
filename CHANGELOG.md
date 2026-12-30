# Changelog

## 1.1.2 (2026-12-30)

The two known faults of 1.1.1, both in the folder watch. The engine is the same: every program gives the same bytes,
step counts and traps, and an embedder that does not use `host/` changes nothing.

- **Windows: a watch followed its granted directory out of its place.** When the directory itself was moved, a program
  went on learning the names of files made in it there. It could not open them. When it was deleted and made anew, or
  another was put in its place, the watch heard nothing more, without a word. Now it answers `*`, "look again
  yourself", names nothing while the directory is away, and goes on with what is at the granted path. `trine run`, the
  standard host and native executables. If you use `host/` on Windows, take this one.
- **Linux: a directory away and back between two reads.** A directory above the grant, or one inside it that came back
  below a new parent: a file made in it meanwhile and removed again was named. Now it is not. One narrow case is left,
  where a directory above the grant may not be read by the program's user (`SPEC.md` §11.11, threat model).
- **Changed on Windows:** where the program's user may not list the directory above the granted one, a watch answers
  `*` for every change and gives no names, because a move away and back cannot be noticed there.
- A look at a watch on Windows asks the system once where the directory is: about 25 microseconds.

## 1.1.1 (2026-12-30)

Faults and checks only. Every program gives the same bytes, step counts and traps as on 1.1.0, and an embedder changes
nothing.

- **Linux: a watch named files outside its grant.** A program with a watch went on learning the names of files made in a
  directory after it was moved out of the grant, behind a link that took a directory's place, and in the grant's own
  directory once it, or a directory above it, was moved. It could not open them. `trine run`, the standard host and
  native executables all did it, and no longer do. If you use `host/` on Linux, take this one. Two rare cases are left,
  because the system tells nobody: a directory above the grant moved away and back between two reads, and one inside it
  moved, then moved out and back between two reads. A file made there and removed again meanwhile is named.
- **Not fixed yet, on Windows: a watch follows the granted directory itself when that is moved.** The program goes on
  learning the names of files made in it, and hears nothing of a directory put in its place. It cannot open them. A
  directory moved out from inside the grant is not affected. Until it is fixed, do not move a granted directory while a
  program watches it.
- **Linux: a watch went deaf without a word** when the grant's directory was deleted and made anew, or replaced, or
  could not be read for a moment. Now it answers `*`, "look again yourself", and goes on. A `READ` of a watch returns
  however busily another program writes.
- **A native executable on a processor without AVX2 and FMA** died with "Illegal instruction". Now it says what it needs
  and ends with status 1 before anything has run. A program that uses neither runs there as before.
- **Three lists of the compiler are bounded where they are appended to.** No program is known that filled one; if one
  did, it now runs interpreted.
- **Windows:** `trine run`'s standard error is binary, as its standard output was; and two builds of the same sources in
  the same folder give the same bytes.
- `./build.sh exegen` needs no GNU awk.

## 1.1.0 (2026-12-29)

The first public release. Versions before it were not published.

- The specification ([`SPEC.md`](SPEC.md)), 95 instructions, image format 4, interface version 1.
- An interpreter for every supported platform and a compiler for x86-64.
- The standard host: streams, files below a granted directory, arguments, a clock, seeded randomness, waiting and
  watching, with record and replay.
- Memory a host lends to many virtual machines, read-only or writable.
- An assembler and a builder of native executables for Windows and Linux, written in Trine.
- Verbs (`vop`) are deprecated. They work unchanged through 1.x.
