**English** | [中文](../开发约定.md)

# Development Conventions

This document records the development discipline for Duyi Engine V6. Its purpose is to make changes traceable and verifiable and to keep the numeric system and security boundaries consistent.

---

## 1. Standard Parameter System (Single Source of Numeric Values)

The engine has only one system for **mechanism values**: the standard parameter library. It is defined by `STD_LIB_LIST` in `brain_core.h` and accessed at runtime through `std_get` / `std_ref` / `std_find`.

### 1.1 Membership

Numeric values used by mechanisms always go into the standard parameter library, and code refers to them by reference:

```cpp
STD_MUL(NAME)  STD_ADD(NAME)  STD_SET(NAME)  STD_CMP(NAME)  STD_MIN(NAME)  STD_MAX(NAME)  STD_COUNT(NAME)
```

There are only four categories of values that do **not** go into the library, and the category and rationale must be documented in a comment at the definition site:

- File format / protocol boundaries (magic, field limits, tag rules, filename length);
- Compile-time structure (array dimensions, buffer/shard counts, static step limits);
- Infrastructure tuning (performance parameters such as thread-pool spinning);
- Frozen ecosystem genes (finalized values derived by `apply_params`).

### 1.2 Rules

1. Do not create new parameters, establish separate mapping names, or hard-code raw values in mechanism code; when a new number is needed, check the library first, and if there is no match, discuss it before adding it to `STD_LIB_LIST`.
2. One standard parameter = rule type + name + value; usage is a combination of parameters (clamping = take-max + take-min, probability gate = random + compare, mean = sum + count), and combinations do not occupy entries on their own.
3. Remember that `STD_MIN` takes the smaller value (upper bound / cap) and `STD_MAX` takes the larger value (lower bound / floor).
4. When a mechanism is removed, delete its corresponding parameters at the same time; entries with zero references must not be kept.
5. `.duy` components do not rebuild the parameter system: read through `std_get`, or call the `P_*` parameter components in `duy/params.duy`.

---

## 2. Code Conventions

1. **No dead code, duplicate implementations, or one-off wrappers**; when adding a mechanism, remove the old mechanism it replaces at the same time—do not only add without subtracting.
2. Before deleting anything, confirm that no readers exist anywhere in the tree: loaders, validators, persistence readers/writers, and consumers outside the engine (tools, documentation, scripts, and runtime consumers that match by prefix).
3. **Sandbox boundary**: sandbox-specific code may only live under `sandbox/`; the criterion is whether the code has any effect during production runs of the main engine.
4. **Check locks first for shared containers**: `g_unit_lk`, `g_adv_lib_lk`, `g_shared_obs_mu`, `g_ready_mu`, etc.; structural writes (push/erase) are only allowed in serial sections or in command handling that holds `g_lock`.
5. **Random streams and merge order**: randomness uses the unit stream (`RngOwnerGuard`), and parallel floating-point reduction merges in unit-index order; when modifying these paths, preserve the existing conventions so that before/after comparisons can be made (full reproducibility across versions is not promised).
6. **Three-stage validation awareness**: when adding an operator or step field, check `g_vm_ops`, `step_field_type`, `vm_op_aclass` / `vm_op_wclass` / `vm_op_effects`, `primitives.json`, and the `.duy` templates at the same time; a missed update in any one place will cause rules to be skipped silently or parallel evaluation to be inaccurate.
7. **Write-class operators must carry receipts**: `out` must be placed on the write-class step and exported by the primitive's `ret`; the receipt semantics are "the quantity acted on", not a 1/0 success flag.
8. **Whitelist boundaries**: any new file / environment variable / child process / network read capability must go through the corresponding whitelist configuration (`file_paths.json` / `env_allow.json` / `proc_allow.json` / `probe_targets.json` / `feed_targets.json`) and must not bypass it.
9. **The unit pointer is null in the `per_gen` context**: operators that write unit memory may only be used in `per_unit` components.
10. **Comments describe the current contract only**: explain invariants, constraints, rationales, and pitfalls; do not write timeline narratives ("removed / used to be / changed on a certain date") or personal decision records. History is handled by version control.

---

## 3. Modification Workflow

1. **Read the full chain before changing anything**: structure → loading → all usage sites (search the whole tree and inspect each one) → documentation; do not start editing based only on the lines returned by a search.
2. **Change → build → verify → commit**, and do not stop in a half-finished state:
   - Build with `-Wall -Wextra -Wshadow` enabled and zero warnings;
   - Run `python tools\smoke_test.py` to verify the basic closed loop;
   - When rules / components are affected, use the `cases` anchors of `shadow` or `refactor` for comparison verification.
3. **Modify only the target entries in data files**: do not change the format, reorder entries, or rewrite the whole file.
4. **Commit code and data separately**: runtime-generated `brain_ready/`, `logs/`, `ckpt_*.bin`, `macro_*.json`, and `*.exe` must not enter version control.
5. **Leave no temporary files**: delete one-off scripts, logs, and differential-test snapshots once used; put reusable check/smoke scripts in `tools/` and track them in version control.
6. **Do not repeatedly hot-edit configuration while the engine is running**; changes to `engine.conf` take effect only after a restart.

---

## 4. Comment and Documentation Conventions

- Locations in documentation and comments always use **symbol names** (function, constant, or operator names), never bare line numbers; line numbers become invalid as changes are made.
- Comments and documentation describe only current behavior and contracts, not version history or timelines; if removing a narrative would lose a technical point, rewrite it as a constraint statement in the present tense.
- Each document covers a single topic; after adding or removing features or operators, re-check the following in sync: `README.en.md`, `docs/en/architecture.md`, `docs/en/technical.md`, `docs/en/commands.md`, `duy/README.en.md`.
- When adding a `.duy` file or component, update the module list in `duy/README.md` and `duy/README.en.md` at the same time.
- Derived data given in documentation, such as counts and item numbers, must be directly verifiable from source code or data files; numbers that cannot be verified must not be written into documentation.
- After adding or modifying content, verify the commands, field names, and paths in the document using examples that match actual behavior.

---

## 5. Testing Discipline

1. **Single instance**: run only one engine instance at a time (either the main engine or a test copy), to avoid port conflicts and measurement interference.
2. **Use an isolated copy for tests**: start in a temporary directory in the manner of `tools/smoke_test.py`, and do not write test artifacts into the production `brain_saves/` and `logs/`.
3. **Release authority belongs to humans**: the three steps `sig_mark` → `sig_admit` → `sig_release` must be performed by a person or under explicit authorization, and must not be made into an automatic release flow; the sandbox only performs structured evaluation and judgment.
4. **Test cleanup**: stop the engine and re-verify that no processes or ports remain; clean up temporary files, snapshots, and temporary configurations created by this test run; do not delete or overwrite the production runtime store (unless the test purpose is explicit and a backup has been made).
5. **Equivalence checks must cover the dimensions**: empty, single character, whitespace, repeated characters, non-ASCII, long strings, and random sampling points, rather than only a few convenient samples.
6. **Do not treat "not there" as a conclusion**: zero search hits do not mean something does not exist (an alias may have been used); check the source data (`primitives.json`, `brain_rules.json`, `STD_LIB_LIST`, `g_vm_ops`) first, then draw a conclusion.

---

## 6. Commit Messages and Change Descriptions

- Commit messages should state clearly what changed, why, and how it was verified;
- Commit functional changes and runtime data changes separately;
- Do not commit files containing personal paths, hostnames, accounts, or keys; do not commit local artifacts such as `.cache/`, editor indexes, logs, and snapshots;
- Before release, run a keyword scan to confirm there are no local absolute paths, personal usernames, or private document references.
