**English** | [中文](../技术文档.md)

# Duyi Engine V6 Technical Documentation

This document is intended for readers who need to modify the engine, write `.duy` components, or troubleshoot runtime issues. Every assertion in this document can be traced back to source-code symbols; where this document disagrees with the source code, the source code prevails.

---

## 1. Environment and Build

- **System**: Windows x64
- **Compiler**: MinGW-w64 g++ (tested with w64devkit g++ 16.2), `-std=c++17`
- **Link libraries**: `-lws2_32` (Winsock), `-lwinhttp` (HTTP feed), `-lwinmm` (1 ms timer resolution), `-lpsapi` (memory probing)
- **Warning gate**: `-Wall -Wextra -Wshadow`; any warning fails the build

```powershell
# Main engine (12 .cpp files)
g++ -O3 -std=c++17 -Wall -Wextra -Wshadow `
  brain_srv.cpp brain_core.cpp brain_words.cpp brain_vm.cpp duy_compile.cpp duy_vm.cpp `
  brain_mech.cpp brain_snap.cpp brain_mem.cpp brain_evolve.cpp brain_signals.cpp super_bridge.cpp `
  -o brain_server_cpp.exe -lws2_32 -lwinhttp -lwinmm -lpsapi
```

`rebuild.ps1` at the repository root wraps the command above (and first terminates old `brain_server_cpp` processes); `sandbox/Sandbox.ps1` compiles `sandbox_srv.cpp` + `sandbox_eval.cpp` to produce `brain_sandbox.exe`.

The build scripts prepend the toolchain's `bin` subdirectory if the environment variable `W64DEVKIT_HOME` is set; otherwise they use `g++` from `PATH`.

---

## 2. Configuration (conf-only)

The engine reads startup parameters only from `brain_saves/engine.conf` (or the file specified by `--conf <path>`). Any command-line argument other than `--conf` causes an immediate `exit(1)`.

- conf missing, not starting and ending with `{}`, or not parsing to an object → startup refused;
- a value whose type is not a JSON boolean/NUM/STR → startup refused;
- unknown keys are ignored (no error is reported); after editing, check the startup log line `[conf] loaded ... (N 项)`.

| Key | Default | Description |
|---|---|---|
| `port` | 39901 | Listening port |
| `n` | 600 | Initial number of units in a newborn world |
| `cap` | 1500 (repository config 5000) | Ecosystem capacity limit |
| `auto` | false | `true`: start the auto thread to advance automatically; `false`: stay resident on standby, advancing only on `step` |
| `auto-every` | 30 | Interval between two advance batches in auto mode |
| `restore` | empty | Snapshot tag restored at startup: `ckpt_<tag>.bin` → `ckpt_autosave.bin` → newborn world |
| `wal` | `logs/brain_wal.log` | WAL path |
| `wal-max-mb` | 0 (unlimited) | WAL single-file size limit; rotates after exceeding it |
| `ckpt-sec` | 0 (off) | Time-based automatic save interval (seconds) |
| `threads` | 4 | Number of parallel worker threads; `<=1` degrades to serial |
| `priority` | high | Process priority: `high` / `normal` / `below` |

The sandbox's fixed configuration is in `sandbox/sandbox_brain/brain_saves/engine.conf` (port 39902); the sandbox reads only a few keys such as the port.

---

## 3. Operator Layer and Expression Layer

### 3.1 Full Operator Set (69)

The operator table is defined in `g_vm_ops` in `brain_vm.cpp` and has 69 entries in total. Grouped by function (names match the source code):

| Group | Operators |
|---|---|
| Control flow | `cond` `prob` `while` `stop` `if` `once` |
| Variable table | `read_var` `write_var` `clamp_var` |
| Expressions | `eval_expr` `parse_expr` `rand_val` |
| Memory read/write | `write_mem` `scale_mem` `measure` `measure_align` `mem_count` `mem_parse` `mem_exec` `mem_del_if` `sense_overwrite` `write_named` `remember` `unit_add` `unit_get` `relations_weight` `world_info_get` |
| Text and registers | `str_cat` `str_sub` `str_read` `str_ord` `str_len` `str_num` `str_slice` `str_eq` `str_chr` `str_find` `str_ld` `str_st` `str_esc` `code_read` `pool_put` `pool_get` |
| Self-writing / formulas / triggers / introspection | `write_prim` `write_rule` `verify_lib` `prim_dump` `self_path` `now` `trig_set` `ext_log` |
| External environment | `env_get` `file_read` `file_write` `http_req` `proc_run` |
| Calls and orchestration | `call` `seg_call` `unit_foreach` `attack` `probe_sense` `instr_ctl` `instr_read` `cooc_code_decay` `pipe_get` `pipe_set` `pipe_unit_state` |
| Observation | `obs_predict` `obs_consolidate` |

Each operator has three mutually independent classification axes:

1. **Class A/B (`vm_op_aclass`)**: determines whether self-written primitives may use it. Class A = controlled side effects (only touches the unit's own memory/rule variable table, or external access is constrained by whitelists); Class B = has external outlets or global side effects. Primitives written by `write_prim` may use only Class A operators.
2. **Read-compute/write class (`vm_op_wclass`)**: determines whether a receipt must be declared. Write-class operators leave traces (writing memory, writing pools, writing global tables, writing externally); a primitive containing a write-class operator must declare `ret` and have it land on the `out` of a write-class step.
3. **Effect signature (`vm_op_effects` → `VmEff`)**: a per-operator bitmask describing read/write domains (local / world), randomness, external access, time, and dynamic calls; used to decide whether a rule can enter a parallel section.

### 3.2 Expression Grammar (`expr_core.h`)

The expression text is converted by `parse_expr` into a reverse Polish notation sequence of `Tok`s; during parsing an evaluation stack is simulated (RPN balance check: never underflows, and the final state is exactly 1).

| Category | Form |
|---|---|
| Value | Numeric literal; `$variable` (unit variable / rule variable / local slot `_x` / trigger `$trig:<name>`) |
| Arithmetic | `+ - * / % ^`, unary minus |
| Comparison | `> < >= <= == !=` (result is 0/1) |
| Functions | `min` `max` (binary); built-in unary `sqrt` `abs` `exp` `log` `sin` `cos` `floor` |
| User functions | `fname(a, b)`: calls a formula in `sig_math_lib.json` that has been verified (`verified_err == 0`), binding `x`/`y` positionally, with at most 2 arguments; built-in names take precedence; a recursive cycle evaluates to 0 |

Other conventions:

- There are no logical operators `&&` / `||`; conjunction is expressed with multiplication `*`;
- Free variables commonly use `x` / `y` or environment symbols; with more than 2 free parameters, split into multiple steps and pass values through `_xxx` local slots;
- The runtime variable symbol table also includes `ALIVE`, `UX`, `UY`, `LEVEL`, `ENERGY`, `METAB`, `SIG`, `$trig:<name>`, etc. (provided by `eval_var`);
- The main engine and the sandbox share `expr_core.h`, keeping evaluation semantics consistent between the two sides.

The source also contains another set of string functions used to generate `.duy` step bodies (`str_cat` / `str_sub` / `str_read` / `str_slice` / `str_eq` / `str_chr` / `str_find` / `str_ld` / `str_st` / `str_esc` / `pool_put` / `pool_get`, etc.) and the `if` instruction; these belong to the compilation/assembly layer of operators and are likewise located in `g_vm_ops`.

---

## 4. VM Compilation and Execution

### 4.1 Primitive Format (`primitives.json`)

```json
"GEN_MEM": {
  "scope": "per_unit",
  "desc": "生成记忆（cond 通过→prob 门控→val/val_expr 求值写入 knowledge）",
  "ret": "_wm",
  "params": { "concept": "str", "val": "num", "decay": "num", "val_expr": "expr", "prob": "expr", "cond": "expr" },
  "steps": [
    { "op": "cond", "src": "$cond" },
    { "op": "prob", "src": "$prob" },
    { "op": "eval_expr", "src": "$val_expr", "fallback": "$val", "out": "_v" },
    { "op": "write_mem", "type": "knowledge", "concept": "$concept", "val": "_v", "decay": "$decay", "out": "_wm" }
  ]
}
```

- **Parameter types** (values of `params`): `num` / `str` / `arr` / `expr`, referenced in templates as `$parameter_name`.
- **Field values**: `$parameter_name` is a formal-parameter reference; a `_` prefix denotes a VM local slot (valid within the current execution); everything else is a literal (number or string).
- **`scope`**: `per_unit` (for each surviving unit) or `per_gen` (once per generation, with a null unit pointer).
- **`ret`**: receipt slot. `_local` reads directly from a VM local; `$parameter` / a variable name reads from the shared variable table; empty means no receipt.
- **`run`** (parsed from `prim_run` in `.duy`): `unit` (default) / `once` / `everyN`.
- A primitive may carry `every` (generation-period throttling); when `gen % every != 0`, the entire primitive is skipped (including not drawing random numbers).

### 4.2 Rule Format (`brain_rules.json`)

```json
{
  "id": "rule_id",
  "desc": "说明",
  "scope": "per_unit",
  "steps": [
    { "op": "GEN_MEM", "concept": "危险", "val": 0.5, "decay": 0.9, "prob": "$ax > 0" }
  ]
}
```

Two hard constraints:

1. `op` must be a loaded primitive name (writing an operator name is rejected);
2. Step field names must be in the `step_field_type` type table: `str` type `concept/var/boost_var/trig_out/target`, `num` type `val/decay/ratio/coef/cap/radius/ext_log/every/rotate`, `arr` type `concepts/source`, `expr` type `val_expr/prob/cond/base/gain/scale/rate/threshold`. A field name not in the table causes the entire rule to be skipped (the reason is visible in `load_report`).

Relationship between rule fields and expressions:

- Expression fields (`expr`) are precompiled during the `vm_compile_seq` stage;
- `per_gen` contexts with `u == nullptr`, loop bodies, and steps related to `while`/`stop`/`parse_expr` are forced to evaluate at runtime;
- Generation-level precomputation: steps independent of the unit are computed only once per generation (`pre` cache);
- When a unit holds `code:fast` text memory (`FAST:op1,op2`), matching primitives enter the fast path and skip `cond`/`prob` checks.

### 4.3 Three Stages of Validation

**Load time (`prim_parse_steps`, recursing into loop bodies)**

- Unknown operator → reject;
- Class B operator present in `aclass_only` mode → reject;
- `stop` outside a loop body → reject;
- `while` missing `body` or `until` → reject; only `while` may carry `body`;
- Static total step count (recursively including loop bodies) exceeding `STD_SET(VM_MAX_STEPS)` (256) → reject;
- Contains a write-class operator but does not declare `ret`, or `ret` does not land on the `out` of any write-class step/loop step → reject.

**Compile time (`vm_compile_seq`)**

- The `until` of `while` must reference the `out` of some step in the loop body;
- If the loop body contains a cross-unit operator (`unit_foreach` / `attack`), `until` must hang on that operator's own receipt `out`/`n_out`;
- Required-field checks for individual operators (e.g. `http_req` requires `out`).

**Runtime guard rails (truncate only, never reject)**

- `while` iteration cap `STD_SET(VM_WHILE_MAX_ITER)` (4096);
- `call` depth cap `STD_SET(VM_CALL_MAX_DEPTH)` (16); load time additionally performs cycle detection;
- `every` throttling.

### 4.4 Execution Flow and Receipts

```cpp
enum class VmFlow { Go, End, Stop };
```

- `Go` continues; `cond` evaluating to ≤ 0 or `prob` missing → `End` (the entire primitive aborts, with no receipt); `stop` only exits the current loop level.
- `ret` with `has=false` means there is no return value; 0 is not substituted for it.
- Receipt semantics are "the quantity acted upon": for example, `write_mem` returns the final stored value (including long-word discount and emotion correction), `scale_mem` returns the sum of affected memory strengths, `http_req` returns the status code, `file_write` returns the number of bytes actually written, and `proc_run` returns the exit code.
- Loops: each round executes the loop body first and then evaluates `until`; `while`'s `out` is the actual number of iterations (at least one round); a failed `cond`/`prob` inside the loop body aborts the entire primitive.
- Throttling and randomness: when `every` does not match, the entire primitive is skipped and the random stream does not advance.

### 4.5 Default Primitives

`brain_saves/primitives.json` retains 15 primitive entries (`ATTACK_EXT`, `BOOST_PROB`, `CLEAR_MEM`, `CLEAR_MEM_ALL`, `EXEC_MEM`, `GEN_MEM`, `MEASURE`, `MEASURE_ALIGN`, `PARSE_MEM`, `PROBE_SENSE`, `TRIGGER_FIRE`, `VERIFY_LIB`, `WRITE_PRIM`, `WRITE_RULE`, `boot_load`). When a component with the same name exists in `duy/`, the `.duy` version prevails.

### 4.6 Duy Super-Operators (`duy/`)

- Loading order: first load the JSON primitive table, then `duy_load_authoritative` in `super_bridge.cpp` scans `duy/*.duy` (sorted by filename), concatenates and parses them, and each component goes through the same validation path before `prim_replace` overrides the entry of the same name; components that fail validation do not override, and the JSON entry continues to serve as fallback; when there is no `duy/` at all, it can still fall back to pure JSON mode.
- File conventions are described in [duy/README.en.md](../../duy/README.en.md); the syntax contract is in the next section.

---

## 5. Duy Component Syntax (`.duy` v3.1)

A component consists of "header declarations + step body", with one statement per line:

```text
prim_key GEN_MEM
prim_scope per_unit
prim_run unit
prim_param concept str
prim_param val num
prim_ret _wm
cond src='$cond'
prob src='$prob'
eval_expr src='$val_expr' fallback='$val' out='_v'
write_mem type='knowledge' concept='$concept' val='_v' decay='$decay' out='_wm'
```

Header declarations:

| Declaration | Meaning |
|---|---|
| `prim_key <KEY>` | Component name (unique across the whole table; equivalent to the primitive key) |
| `prim_scope per_unit \| per_gen` | Scope |
| `prim_run unit \| once \| everyN` | Execution mode; `once` is controlled by an engine-level one-off key set, `everyN` executes every N generations |
| `prim_param <name> <type>` | Formal parameter; type is `num` / `str` / `arr` / `expr`; declaration order is binding order |
| `prim_ret <slot>` | Receipt slot; empty means no receipt. When write-class operators are present, it must be declared and point to the `out` of the last write-class step |

Step body: each line is `operator_name field=value ...`. Field values come in three forms:

- `$parameter_name`: formal-parameter reference, type-checked at load time;
- `_local_slot`: local register within the component;
- Literal: a number or single-quoted text.

Lines beginning with `#` are comment lines; module-description comments may appear between components.

`cond` semantics: an empty `src` is treated as always true; evaluating to ≤ 0 aborts this component with no receipt.
`prob` semantics: exactly one random number is drawn each time; an empty `src` is treated as 1.0; a miss aborts.
`while` / `stop`: `while` must carry `body` and `until`, and nested steps are allowed inside `body`; `stop` may appear only inside a loop body.

**Scope convention**: in a `per_gen` context the unit pointer is null, so operators that write unit memory or text memory (such as `file_read`, `write_mem`, `measure`) may appear only in `per_unit` components; otherwise a null-pointer crash occurs (load validation may let it through, so authors must observe this rule).

**Parameter convention**: mechanism numeric values should preferably be read from the standard parameter library via `std_get`, or obtained via `call` to the `P_*` parameter components in `duy/params.duy`; literals are used only for compile-time structural constants, protocol boundaries, etc., and should be explained with comments.

### 5.1 Duy Execution Engine (In-Process IR)

- `duy_compile.cpp` performs **call-site specialization** for each rule step: it inlines and expands the component template together with `expr` parameters, bakes constant parameters into instructions, and produces `DuyFunction` register IR;
- `duy_vm.cpp` is a generic register machine with a `thread_local` register file, calling back into the engine's `op_*` semantic implementations through the `DuyHostId` host table;
- Supported expression subset: numeric constants, `$variables`, arithmetic, comparison, `min/max/neg`, unary built-in functions; formula calls `CALL` and local-slot `_x` references are not supported (if encountered, specialization fails and that step falls back to the interpreter path);
- **Arming gate**: specialized compilation is enabled only when the file `duy/duy_vm.armed` exists; the repository ships `duy/duy_vm.armed.off` by default (not enabled), in which case everything takes the generic interpreter path. To enable it, rename the file to `duy/duy_vm.armed` (content `armed`); any change to the primitive table increments the execution-engine generation and rebuilds the cache.

---

## 6. Standard Parameter Library (`STD_LIB_LIST`)

- Single definition: the `STD_LIB_LIST(X)` macro in `brain_core.h`, currently **215 entries** (`MUL` 87, `SET` 55, `CMP` 36, `ADD` 18, `MIN` 10, `MAX` 8, `COUNT` 1);
- Each entry = rule type + name + value; expanded into a compile-time enum, and read at runtime via `std_get` / `std_ref` / `std_find`;
- Mechanism code writes `STD_MUL(NAME)` / `STD_CMP(NAME)` / `STD_SET(NAME)` / `STD_ADD(NAME)` / `STD_MIN(NAME)` / `STD_MAX(NAME)` / `STD_COUNT(NAME)`, never bare numeric values;
- Trade-off: `MIN` takes the smaller value (upper bound/cap), `MAX` takes the larger value (lower bound/floor);
- The world-tunable parameters `SENSE_RANGE` and `SYNAPSE_DELAY` are not in the library; they are returned separately by `find_param`;
- Usage patterns (clamping, weighting, probability gates, averaging, etc.) are combinations of parameters and do not occupy entries of their own;
- Adding or removing parameters requires updating `STD_LIB_LIST` in sync; when a mechanism is removed, its parameters must be deleted together with it, and entries with zero references must not be kept.

For the complete parameter names and values, consult `STD_LIB_LIST` in `brain_core.h` directly (the whole table fits on one screen); they are not copied here to avoid drift.

---

## 7. Cognitive Layer, Formula Verification, and Persistence

### 7.1 Formula Verification (`VERIFY_LIB`)

- The formula library is `brain_saves/sig_math_lib.json`, with fields `id`, `render`, `semantic`, `origin`, `verified_err` (`== 0.0` is treated as verified), and optional `refs`;
- The candidate batch is located in `brain_ready/algo.json` (`pending`); verification compares candidate formulas against the current library baseline at multiple sample points within a relative tolerance; equivalents are merged into the current library (deduplicated, keeping the one with the shortest render);
- Verified formulas also become the function table callable from the expression layer (`funcs_load`, startup snapshot).

### 7.2 Candidate Area and the Three Libraries

- Candidate area: `brain_ready/code.json` (code candidates), `algo.json` (formula candidates), `concept.json` (concept candidates);
- Three libraries: `brain_saves/sig_code_lib.json`, `sig_concept_lib.json`, `sig_math_lib.json`; entry fields `state=pending|admitted`, `src`, `slots`, `refs`, `gen`, `id`;
- Co-occurrence key: for the concept line, a `uint64` concatenation of two intern ids; for the code line, text of the form "length prefix + smaller + larger"; the candidate `key` is the corresponding key string, passed through as-is to `sig_mark`;
- The three-step release (`sig_mark` → `sig_admit marked` → `sig_release marked`) and the corresponding command parameters are described in [commands.md](commands.md).

### 7.3 Carrier Files and Recovery

- `adv_lib.json`: a `lib` array + a `caches` object (`prim_cache`, `rule_cache`, `dec_cache`, `math_cache`, each slot containing `text`, `n`, `ck` checksum); at startup, if a configuration file is corrupted or missing, it is bootstrapped from the cache and written back;
- `dec_lib.json`: an `entries` array (decision-code incorporation library, re-injected according to execution activity / used as mutation corpus);
- `sig_math_lib.json`: a `formulas` array;
- `sig_code_lib.json` / `sig_concept_lib.json`: a `lib` array;
- `brain_saves/*.bin` snapshots: BE61 header + field-by-field encoding; reads perform bounds checks and reject/degrade on failure; `code_mem` does not enter snapshots;
- Atomic writes: write `*.tmp` first, then rename; the WAL file is size-limited and rotated by `wal-max-mb`; `logs/crash.log` is a ring-buffer crash black box.

### 7.4 Startup Sequence (Outline)

1. Parse conf, set process priority, initialize Winsock and the thread pool;
2. Probe memory carriers, record the crash-log prefix;
3. `load_corpus_isa` loads the corpus index → `funcs_load` → `load_primitives` (which runs the authoritative `duy/` load) → rules / target tables → whitelists → self-check of the three libraries → candidate-area load → vocabulary pre-residency → cache boot verification;
4. `load_adv_lib` restores the attribution library and bootstraps caches;
5. Load a snapshot according to `restore` or `autosave`, otherwise `genesis` creates a newborn world;
6. Listen on the port; if `auto=true`, start the auto-advance thread.

---

## 8. Sandbox Protocol (`brain_sandbox.exe`, Default Port 39902)

The sandbox is an independently compiled pure-evaluation process; it does not run a world, does not read or write the runtime libraries, and does not connect back to the main engine. Its commands are likewise TCP single-line JSON:

| Command | Description |
|---|---|
| `status` | Returns self-check information such as `form="pure-evaluator"` |
| `sandbox_eval {entries:[{key, ops, parts}], vars:{...}, funcs:[{name, render}]}` | Evaluates one cluster (two segments `parts` + joining operators `ops`); `vars` supplies variable values and `funcs` supplies callable formulas; returns `entries[].{key, asm_runnable, asm_wellformed, asm_parts, asm_steps, asm_bad_parts, asm_value, roles}` |
| `query kind=eval_result` | Fetches the last evaluation result |

- `vars` is optional and is used to feed values to expression variables (e.g. `ENERGY_REF`, `WI_STARVE_ENERGY`, `EXEC_RUN_GAIN_MULT`, `FORAGE_COST_MULT`, `SPON_METAB`);
- Verdicts: `asm_runnable` means every segment can be evaluated and has discriminating power (constant expressions are exempt; when variables are involved, the result must vary with the input); `asm_wellformed` means the two segments can be joined (at least one end provides `out` and one end can accept `in`), and is currently observational only;
- `roles` has the same length as `parts`; each segment takes `{"in","out"}`, derived from the sandbox evaluation result.

---

## 9. External IO and Whitelist Configuration

| File | Structure | Purpose |
|---|---|---|
| `file_paths.json` | `{"roots":[{"path":"dist","write":1}, ...]}` | Relative root directories allowed for `file_read` / `file_write`; `write=1` allows writing; rejects `..`, drive letters, absolute paths, and backslashes |
| `env_allow.json` | `{"keys":["OS","TEMP","USERNAME"]}` | Environment variable names that `env_get` may read |
| `proc_allow.json` | `{"cmds":["gcc"]}` | Command names that `proc_run` may execute (no shell; command names containing path separators are rejected) |
| `feed_targets.json` | `{"feeds":[{id,type:"file"|"url",paths?,urls?,marker?,sink?,consume?}]}` | External feed targets; empty list by default in the repository |
| `probe_targets.json` | `{"targets":[{name,url,interval_s}]}` | Endpoint probe whitelist; http(s) only, `interval_s >= 30`; empty list by default in the repository |
| `attack_targets.json` | `{"targets":[{id,type,...}]}` | Target catalog for `ATTACK_EXT`; empty list by default in the repository |

All configuration files above can be hot-reloaded via `reload <domain>` (`file` / `env` / `proc` / `feed` / `probe` / `code` / `rules` / `primitives` / `corpus`); `engine.conf` is the exception and requires a restart.

---

## 10. Logging and Diagnostics

stderr diagnostic lines (written to `logs/brain_srv_err.log`) roughly follow this schedule:

| Prefix | Period (default) | Meaning |
|---|---|---|
| `[dmut]` | Determined by `dmut_tick` in `orchestrator.json` (20 generations) | Mutation fragment-pool production and sampling |
| `[LA]` / `[chain]` / `[cross]` | 60 seconds | Ecosystem overview / cascade and cross-cell diagnostics |
| `[signals]` | 100 generations | Co-occurrence, candidate area, verdict counts |
| `[l4]` | 100 generations | Expression mutation sampling |
| `[dec-lib]` | Determined by `dec_lib_collect` (500 generations) | Decision-library incorporation and re-injection |
| `[algo]` / `[dedup]` / `[verify]` | 1000 generations | Formula verification |
| `[probe]` | Throttled to every 8 generations | Endpoint probe results (no output when configuration is empty) |
| `[conf]` / `[rules]` / `[duy-vm]` / `[boot]` | Startup or event-driven | Configuration loading, rule validation, execution-engine arming, startup recovery |

The `load_report` returned by `status` lists entries skipped or rejected during rule/primitive loading and the reasons.

---

## 11. Known Limitations

- Windows x64 only;
- Transitive-closure Class-A validation for `call` is not implemented: a Class-A whitelisted primitive can in theory reach a non-Class-A target indirectly through `call`;
- `ALIGN_RATE` of `MEASURE_ALIGN` is currently always 0;
- `code_mem` does not enter snapshots;
- The server has no authentication and is suitable only for local or trusted environments;
- `duy/duy_vm.armed` does not exist by default (the file shipped in the repository is `.off`), so the Duy execution engine is not enabled by default;
- No assurance is given that primitives/rules/formulas produced by in-engine evolution are semantically correct; every capability that takes effect externally must pass through the sandbox and manual release.
