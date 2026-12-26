# Versioning (`xx.x.xxx`)

Dyad uses a three-part numeric version format: **`xx.x.xxx`**

| Field | Range | When to increment |
|-------|-------|-------------------|
| `xx` (major) | `0`, `1`, `2`, ... | Major architectural shifts, breaking syscall/UAPI ABI changes, or milestone releases |
| `x` (minor) | `0`–`9` | Significant new subsystems, driver groups, or broad feature expansions |
| `xxx` (patch) | `0` (initial), `001`–`999` | Small bug fixes, register corrections, documentation updates, and targeted refinements |

## Progression Examples

- Initial release of the `0.9` line: **`0.9.0`**
- First bug-fix release after `0.9.0`: **`0.9.001`**
- Second bug-fix release: **`0.9.002`**
- Next significant feature release: **`0.10.0`** (or **`1.0.0`** for a major milestone)

Using three-digit zero-padded patch numbers keeps small incremental fixes well-ordered alphabetically (`v0.9.001`, `v0.9.002`, ..., `v0.9.099`, `v0.9.100`) without exhausting major/minor numbers.

## Single Source of Truth

Whenever the version changes, keep these files in sync:

1. `VERSION` (repo root)
2. `kernel/include/dyad/config.h` (`DYAD_VERSION`)
3. `include/uapi/dyad/types.h` (comment on `dyad_sysinfo.version`)
4. `tests/qemu_shell_test.py` (expected `uname` output)
5. `CHANGELOG.md` and the corresponding Git tag (`v<version>`, e.g. `v0.9.0`)

The CI `hygiene` job verifies that `VERSION` and `DYAD_VERSION` match on every push and pull request.
