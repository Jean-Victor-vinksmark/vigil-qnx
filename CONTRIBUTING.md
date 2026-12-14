# Contributing to Vigil

## Git workflow

1. Start from an up-to-date `main`: `git switch main && git pull`
2. Create a branch named after the workstream: `git switch -c w1/r-peak-detection`
3. Make small, clear commits, in English, in the form `type(scope): message`
   - e.g. `feat(vitals-core): add R-peak detection`, `fix(sensor-rm): handle short reads`, `docs: update setup`
4. `git push -u origin <branch>`, then open a PR to `main`
5. At least one review by another member before the merge
6. Never push directly to `main`

## Code

- C11 (`-std=gnu11`), no warnings with `-Wall -Wextra`
- 4 spaces, no tabs (except in the Makefile), see `.editorconfig`
- Every source file starts with a comment that explains its role
- QNX-specific code is commented: explain *why* we use a given QNX API (the judges read the code)

## The shared contract

`include/vigil/protocol.h` is shared by every process. Announce any change in the team group before the merge.

## Testing

- On QNX: `make && scp build/x86_64/* root@<vm>:/tmp/`, then start `guardian`
- Without QNX: `make host` (guardian and stubs only)
