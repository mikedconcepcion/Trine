# Security

Trine exists to run programs nobody has vetted. A way for one to reach past what it was given is the most serious
fault Trine can have, and reports are welcome.

## Report privately

Open this repository's **Security** tab and choose **Report a vulnerability**. Please do not open a public issue.
Include the program (`.tasm` or the image), the command line or host code, the platform, and what happened.

There is one maintainer, who answers as time allows. No response time is promised.

## What counts

- **Escaping memory:** a program, or an image the loader should have refused, that reads or writes outside the memory
  it was given, or crashes the host process.
- **Escaping grants:** the standard host (`host/`) doing something its grants do not allow, such as opening a file
  outside a granted directory or writing under a read-only grant.
- **Breaking determinism:** results or step counts that differ where [`SPEC.md`](SPEC.md) says they may not.

## What does not

- What an embedding program does with the bytes a guest hands it.
- How long something takes. Trine promises the same bytes, not the same time.
- A link swapped by another process between the host's check and its open (SPEC §11.9).
- A program without a step budget that never ends.

The threat model is SPEC §11.8, and §11.9 for files.

## Supported versions

The latest release. A fix ships in the next one.
