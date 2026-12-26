## Summary
Describe what changed and why.

## Version Impact (`xx.x.xxx`)
- [ ] No version bump needed
- [ ] Patch (`0.9.00x`) — bug fix / small refinement
- [ ] Minor (`0.x.0`) — significant feature / subsystem
- [ ] Major (`x.0.0`) — breaking ABI or architecture milestone

## Checklist
- [ ] `python3 -m py_compile tools/*.py tests/*.py` passes.
- [ ] `./dyad test` and applicable standalone host tests pass.
- [ ] `make -j$(nproc) image` builds cleanly with zero warnings.
- [ ] Strict `-fsyntax-only -Wall -Wextra -Wshadow -Wundef` adds zero warnings outside vendored dirs.
- [ ] QEMU dual-core boot smoke test passes (if kernel/stage0/driver code changed).
- [ ] Docs (`docs/`) and `CHANGELOG.md` updated where relevant.
- [ ] No private keys, build outputs, or non-standard OS-specific naming introduced.
