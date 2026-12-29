# Changelog

## 1.1.0 (2026-12-29)

The first public release. Versions before it were not published.

- The specification ([`SPEC.md`](SPEC.md)), 95 instructions, image format 4, interface version 1.
- An interpreter for every supported platform and a compiler for x86-64.
- The standard host: streams, files below a granted directory, arguments, a clock, seeded randomness, waiting and
  watching, with record and replay.
- Memory a host lends to many virtual machines, read-only or writable.
- An assembler and a builder of native executables for Windows and Linux, written in Trine.
- Verbs (`vop`) are deprecated. They work unchanged through 1.x.
