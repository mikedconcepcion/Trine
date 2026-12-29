# Contributing

Trine has one maintainer, and support is best effort. An issue may wait, and a change may be declined because it does
not fit, however good it is. For anything larger than a fix, please open an issue first.

**Reporting a fault.** Give the program, the command, the platform and what you expected. A security problem goes to
[`SECURITY.md`](SECURITY.md) instead.

**Proposing a change.**

1. Keep it to one thing.
2. Add a test that fails without the change. Work its expected output out by hand; do not copy what the engine printed.
3. `./build.sh && ./tests/run.sh` must pass.
4. Do not change what the specification freezes for 1.x (`SPEC.md` §0). Additions are possible.
5. Sign off every commit (`git commit -s`). This states that you wrote the change or may submit it, as set out in the
   [Developer Certificate of Origin](https://developercertificate.org), and that it comes under the project's licence.
