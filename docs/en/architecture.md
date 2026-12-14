**English** | [中文](../架构设计.md)

# Duyi Engine V6 Architecture Design

This document describes the overall structure, core data flow, and main mechanisms of the engine. The numerical values in this document are current implementation values; for specific constants, refer to `STD_LIB_LIST` in `brain_core.h` and the source symbols.

---

## 1. Positioning

Duyi Engine V6 is an **experimental cognitive engine**: it does not use an LLM and does not load external models. The basic unit (Unit, neuron) lives in an ecosystem driven by three layers: "rules → primitives → operators":

- **Code is food**: external expression text enters the code pool, is collected by units as `code_mem`, and is converted into energy and memory after execution (`EXEC_MEM`).
- **Concepts are knowledge**: units form concept memory through perception, co-occurrence induction, and corpus adjudication, and settle into candidate entry stores.
- **Evaluation and rewriting are performed by the engine itself**: the mutation system periodically generates expression/formula/primitive fragments, the sandbox performs structured evaluation, and humans approve release through a three-step command sequence.

The project's goal is to observe, under the condition of no external models, whether a rule-driven procedural ecosystem can run over the long term, form persistent memory structures, and remain observable and intervenable. The current implementation is experimental exploration and does not promise that the anticipated cognitive capabilities will emerge.

---

## 2. Three-Layer Data-Driven Architecture

```text
┌────────────────────────────────────────────────────────────────────────────────┐
│ Rule orchestration layer   brain_saves/brain_rules.json     22 rules           │  ← data
├────────────────────────────────────────────────────────────────────────────────┤
│ Primitive definition layer   primitives.json (15) + duy/*.duy (37 components)  │  ← data (operator sequences)
├────────────────────────────────────────────────────────────────────────────────┤
│ VM core   brain_vm.cpp   g_vm_ops, 69 operators                                │  ← fixed in C++
├────────────────────────────────────────────────────────────────────────────────┤
│ Expression layer   expr_core.h   parse_expr → Tok → eval                       │  ← shared by main engine / sandbox
└────────────────────────────────────────────────────────────────────────────────┘
```

**The most easily confused point**: the operator layer and the expression layer are two separate layers.

- **Operator layer** (`g_vm_ops`): action instructions, with no standalone arithmetic operators.
- **Expression layer** (`parse_expr` / `eval_expr` / the `src` field of `cond` / `prob`): provides complete arithmetic, comparison, built-in functions, and formula-library call capability.

In addition, the `.duy` files in the `duy/` directory form the **Duy component framework**: the loader `super_bridge.cpp` reads all `.duy` files in filename order, parses them as components, and then overrides JSON primitives with the same name; the `.duy` files are the single source of truth for these components, and same-named entries in JSON serve as cache/fallback.

---

## 3. Module Map

The root directory contains 12 `.cpp` files and 3 `.h` files in total:

| File | Responsibility |
|---|---|
| `brain_core.h` | Declarations shared across modules: standard parameter library `STD_LIB_LIST` (215 entries, 7 categories), `Unit` / `Mem`, `RelMap` / `IdxMap`, random streams and unit context, VM type layer (`VmOp` / `VmStep` / `RuleStep` / `Rule` / `VarTable` / `RuleEnv` / `VmCtx`), module interfaces |
| `expr_core.h` | Single implementation of expression evaluation semantics (header-only, zero world dependencies): `Tok` / `VarTable` / `parse_expr` (including RPN stack-balance validation) / `eval_var_core` / `eval_toks_impl<T,LOC>` / callable function table / `ExprHooks` world hooks. Shared by the main engine and the sandbox |
| `brain_core.cpp` | World core: intern, Unit construction, memory read/write and eviction, perception `perceive`, firing `discharge`, prediction settlement, coordination, layer modulation, growth and restructuring `synapse_growth`, reproduction `neurogenesis`, LA, the `one_gen` main flow, atomic file writes |
| `brain_vm.cpp` | VM layer: operator classification and effect signatures `vm_op_aclass` / `vm_op_wclass` / `vm_op_effects`, primitive library loading/validation/serialization, `vm_compile` / `vm_run_seq`, evaluation, write-class receipts, self-write settlement, Duy execution engine host boundary |
| `duy_ir.h` | Duy IR: instruction set (CONST / CALL_HOST / arithmetic and comparison / MOV / GUARD / RET, etc.), `DuyValue` / `DuyFunction` / `DuyFrame`, `DuyHostId` contract |
| `duy_compile.cpp` | Duy compiler: call-site-specialized compilation (component IR + closure inlining + constant baking) |
| `duy_vm.cpp` | Duy execution engine: general-purpose register machine, zero engine dependencies, `thread_local` register file, host table injection |
| `brain_words.cpp` | Rule layer: rule loading and validation, `rules_apply` driver, self-write persistence, formula verification library, decision library incorporation, ecosystem cache (cache_guard), task orchestration `orchestrator_run` |
| `brain_srv.cpp` | TCP server (default 39901): JSON-lines protocol, dispatch of 23 commands, auto-advance thread, startup orchestration, WAL, snapshot commands |
| `brain_evolve.cpp` | Mutation system: dmut three domains (prim / expr / formula), AST mutation, fragment pool, L4 ecosystem self-mutation |
| `brain_signals.cpp` | Cognitive layer: co-occurrence induction, candidate area, marking, sandbox submission, concept Q&A and corpus adjudication, text distillation, clustering |
| `brain_mem.cpp` | Memory carrier management: carrier registration and status, atomic writes, ring logs, `adv_lib` access, cognitive-layer entry stores (code / concept) |
| `brain_snap.cpp` | Snapshot serialization (BE61 format) and WAL append |
| `brain_mech.cpp` | Mechanism block: concept cleanup, targeted injection, coordinate sensing, foraging, world I/O (external feeding / endpoint probing / attack target directory) |
| `super_bridge.cpp` | Duy super-operator loader: parses `duy/*.duy` and performs authoritative loading |

Directory notes:

- `sandbox/`: standalone sandbox (`sandbox_srv.cpp` + `sandbox_eval.cpp/.h`), compiled as `brain_sandbox.exe`.
- `duy/`: component framework (10 `.duy` files: 37 components + 15 parameter constants).
- `molds/`: 18 mold / skeleton JSON files.
- `tools/`: Python tools for smoke testing, auditing, connectors, and so on.

---

## 4. Data Structure Foundations

### 4.1 Unit (Neuron)

Defined in `brain_core.h`. Main field groups:

| Field group | Contents |
|---|---|
| Identity | `key_id` / `key` / `name` / `world`; the composite key `world:name` is mapped to an integer id via intern |
| Six behavior weights | `weights[6]`: share / exchange / suppress / withdraw / observe / rest, normalized via `weights_normalize6` |
| Firing | `threshold` / `gain` / `activation` / `fired` / `refractory` / `act_bias` / `last_fire_gen` / `act_avg` / `act_short` |
| Three memory sets | `mem` (unit memory), `world_mem` (concept memory), `code_mem` (code memory) and their corresponding indices |
| Relations and networks | `relations` (STDP relation weights, with a capacity limit), `ensemble`, `taxis` |
| Prediction | `pred_inds`, `pred_obsv`, `pred_acc`, `self_pred`, `self_err`, `pred_w`, `pred_err`, `focus` |
| Ecological attributes | `pow`, `level` (0–7; 7 is LA), `tier` (basic / advanced), `spine`, `plasticity`, `restructures`, `lifespan`, `age`, `mark` |
| Energy | `energy`, `metab`, `decay` |
| Space | `x`, `y` (fixed at birth; units do not move) |
| Randomness and modulation | `rng_state` (splitmix64), `upper_act`, `val_bias` |

### 4.2 Mem (Memory Entry)

```cpp
struct Mem {
    std::string type;   // knowledge / text / self / sense / pain / share / ...
    uint32_t who;       // target intern id (0 = untagged residual fragment)
    float val;          // value
    int gen;            // generation written
    float decay;        // per-generation decay factor
    float log_decay;    // log(decay)
    float mood;         // mood marker
    int hits;           // hit count (use it or lose it)
    std::string text;   // long-text carrier (text type)
    // weight cache: weight(now_gen) = val * exp(log_decay * (now_gen - gen))
};
```

**Decay is a function of time (generation)**: `weight = val × decay^(now - gen)`, lazily cached per generation. When memory recall `recall_id` hits, it refreshes `gen` and performs `hits++`; this is the only implementation of "use it or lose it".

### 4.3 Capacity and Indices

- Concept memory capacity: `WM_CAP_BASE + WM_CAP_PER_LEVEL × level`; advanced units multiply it further by `ADV_CAP_MULT`.
- Unit memory capacity: `MEM_CAP_BASE + MEM_CAP_PER_LEVEL × level`.
- L7 / advanced have dedicated cap policies; when capacity is exceeded, the entry with the smallest weight is evicted (weight = `weight(gen) × (1 + hits × HIT_BONUS)`), and `self` memories are protected from eviction in unit memory.
- The high-frequency indices `RelMap` / `IdxMap` are contiguous arrays sorted by ascending key with binary search (interface modeled after `unordered_map`), used on hot paths.

---

## 5. Generation Pipeline (`one_gen`)

`one_gen` is the complete flow by which the engine advances one generation (`brain_core.cpp`); the general order is as follows:

1. Ecosystem maintenance and pre-generation rules: concept cleanup, coordination network `update_ensembles`, layer modulation `layer_modulation`, `world_info` macro statistics, targeted injection, the LA independent path `act_la`, mood computation, perception accumulation, spatial coordinate recognition, and so on;
2. Parallel cost settlement: memory metabolism cost, pain maintenance cost;
3. Nutrient allocation (`.duy` component `MECH_PIPE`);
4. Build layered spatial buckets `g_grid` and the unit mapping;
5. **DES event loop**: schedule unit events by time bucket (101 slots), executing perceive → cascade → act;
6. Parallel finalization: self-model / scarcity cost / introspection, text memory distillation;
7. Co-occurrence decay;
8. Cognitive-layer induction `sig_induct_once`;
9. `adv_lib` maintenance (window decay, demotion, eviction);
10. Homeostatic plasticity adjustment;
11. Prediction settlement (error → energy reward/penalty → learning → lifespan extension);
12. Clear temporary state, `synapse_growth` (growth and restructuring), phase advance;
13. **`rules_apply`**: rule-table-driven execution of `per_unit` + `per_gen` rules; followed by the task orchestrator `orchestrator_run` (periodic tasks declared in `brain_saves/orchestrator.json`, such as mutation tick, formula verification, incorporation, text distillation, clustering);
14. Foraging `mech_forage` and statistics finalization.

Key points of the DES loop:

- 101 time buckets (`TIME_PER_GEN = 100`); entries within a bucket are ordered by `(t, seq)`;
- Two-phase locking: phase 1 locks the unit's own shard to execute perceive; phase 2 acquires locks in ascending shard order to execute the act chain;
- Cascade: after A's act is applied to B, B gets `next_time = t + SYNAPSE_DELAY`, and propagation continues within the same generation;
- Spontaneous events: with probability `SPONTANEOUS_RATE`, a unit schedules itself;
- Random cascade: with probability `DISC_CROSS_P`, another unit that satisfies the layer-call condition is added to the seen set.

---

## 6. Firing, Prediction, and Layers

### 6.1 Firing Model (`discharge`)

Firing strength is composed from the base value, STDP relation weights, memory recall, recency weights, self-prediction confidence, prediction response, scarcity signals, and so on; the threshold is affected by upper-layer arousal `upper_act`, macro activation `macro`, γ phase, and layer modulation. Finally, a stochastic sigmoid readout is used, combined with `act_bias`, layer rhythm, and refractory suppression:

```text
net     = sig × gain - threshold (+ decision-code correction)
p_fire  = sigmoid(net / SIGMOID_SCALE) × act_bias × rhythm_term × refractory_term
frand() < p_fire  →  firing: activation = 1, refractory = 2, last_fire_gen = gen
```

Inter-layer rhythm: `LAYER_RHY_T[8]` and `LAYER_RHY_OFF[8]` form an oscillation that is slow at lower layers and fast at higher layers, with phase offsets.

Post-firing action: `sig > 1.0` favors share; when `sig < -1.0`, suppress or withdraw is decided depending on `weights[2]` and the layer; otherwise behavior is selected by roulette wheel over the normalized 6-dimensional weights.

### 6.2 Layer Authority (L0–L7)

| Layer | Authority |
|---|---|
| L0 | Starting point of the perception interface: no perception targets, smallest memory capacity, no prediction |
| L1 | Observes only L0; no prediction |
| L2 | Can predict; can call L1 |
| L3+ | Has spatial coordinate sensing |
| L4 | Middle-layer evolution subject: mutation authority gating (no mutation without an L4 subject) |
| L5+ | Self-model, introspection, `adv` library, weighted coordinate extraction |
| L6 | Macro modulation source, lifespan bonus, top layer for natural birth |
| L7 / LA | Surface consciousness singleton: does not participate in nutrient allocation, perception interface exemption, carrier of `save_macro` |
| advanced | Parallel channel with the same authority as L5+ (a tier, not an evolution layer) |

Call relationships are constrained by `level_call_ok`: L2+ can call only lower layers, L1 can call only L0, and L0 has no targets. Layered spatial buckets let perception scan only the permitted layer range.

### 6.3 Prediction Settlement

Each generation, for the objects in `pred_obsv`, the error between the previous generation's prediction and the current generation's actual activation is settled:

- Error below tolerance → a hit, granting an energy reward; otherwise energy is deducted according to the error;
- Error above the attention threshold → set `focus` and raise that object's recency weight;
- Local smooth learning: `pred_acc` is updated with decay, and `pred_inds` steps toward `pred_acc`;
- When an L6 unit's hit rate exceeds the threshold, its lifespan is extended.

### 6.4 Relations and Coordination

- STDP: `remember()` accumulates relation weights; when a unit acts, `REL_GAIN` is added to responders; during restructuring, weights are scaled by `GROW_REL_BOOST` and weak relations are deleted. Relations have a capacity limit that grows with layer.
- Coordination network: surviving units are sorted by `pow` in ascending order; adjacent units whose relative difference is below `ENSEMBLE_WINDOW` add each other to `ensemble` (up to a limit); `taxis` records the callable non-coordinated object with the largest `pow`.
- Shared observations `g_shared_obs`: a global `who → {acc, seen}` table, allowing new objects to inherit existing observation experience.

---

## 7. Growth, Reproduction, and Ecology

### 7.1 Growth and Restructuring (`synapse_growth`)

- `spine` grows according to plasticity, behavioral activation, and nutrient intake;
- Once one full segment is accumulated, restructuring is triggered: `SPINE_THRESHOLD[restructures]` is subtracted, the dominant weight increases while the remaining weights decay and are normalized, weak relations are deleted / strong relations are strengthened, `pow` increases, `level` is mapped from `pow` (birth is capped at L6), `restructures++`, and `lifespan` is restored to baseline;
- `WG_LO[i] = P0 << i` (P0 = 8) forms restructuring step sizes that double layer by layer.

### 7.2 Reproduction (`neurogenesis`)

1. Aging: `age++`; units that are not L7 and have `age >= lifespan` die;
2. Cell-cycle-style division: when `pow >= mark × SPLIT_TRIGGER`, an offspring is produced and `mark` is reset;
3. The offspring's initial `pow` is determined by `CHILD_MODE` (low starting point or half of the parent's value);
4. Inheritance: behavior weights, threshold, gain, metabolism, and plasticity are taken from the parent, with noise added and then clamped; `tier` flips with a small probability;
5. Memory inheritance: scaled by the layer ratio `inh = min(1, level / INHERIT_FULL_LEVEL)`; high-layer or advanced offspring inherit `self` memory; `world_mem` is copied as a whole and scaled; text memory (including `EXPR:` code) is copied as well;
6. L4 mutation: inherited `EXPR:` text undergoes structured mutation with some probability;
7. LA fallback: if no L7 is alive, one is forcibly created;
8. Layer-wise pruning: eviction follows layer capacity ratios; L7 / LA are exempt.

### 7.3 LA (Level 7 Surface Consciousness)

LA is a unique, perpetual, pure-executor special unit: it does not participate in coordination, DES interaction, the nutrient network, the reproduction pool, or introspection; each generation it aggregates the states of every layer and sets its activation according to the degree of scarcity, and every 25 generations it records `la:L0..L6` and `la:all` statistical memories. It is the interface through which the engine interacts with and is observed by the outer layer.

### 7.4 Collection and Nutrients

- Collection `mech_forage`: with some probability, an expression is taken from the code pool or the mutation fragment pool and attached to `code_mem`; executing code `EXEC_MEM` digests it for energy; holding food-related concepts can increase collection yield.
- The nutrient pipeline is implemented by the `.duy` component `MECH_PIPE`: each generation, world nutrients are injected into `g_pipe` according to the number of surviving units and their layers, and then distributed according to unit network degree and behavior weights; the pipeline is read and written in `g_pipe` and is not included in snapshots (it self-heals on restart).

---

## 8. Random Streams and Reproducibility

- Each unit holds an independent random stream `rng_state`, seeded by `key_id × 0x9E3779B97F4A7C15` mixed through splitmix64;
- The world stream `g_rng` is used for generation-level, non-unit operations and is reseeded each generation with `gen ^ 0x9E3779B97F4A7C15`;
- `frand()` prefers the unit stream at unit task boundaries (`RngOwnerGuard`); `unit_firand` uses Lemire's unbiased approximation;
- Parallel floating-point summation uses "per-unit slots + main-thread merge in unit-index order", to reduce the effect of thread scheduling on results;
- Three frozen switches (`g_rng_unit_mode`, `g_breed_parallel`, `g_feed_parallel`) are kept at `true`.

The conventions for random streams and merge order exist to make before/after comparisons easier within the same build and with identical inputs; **full reproducibility across versions, platforms, or configurations is not promised**.

---

## 9. Mutation System (`brain_evolve.cpp`)

`dmut_tick` is called periodically by the orchestrator (default: every 20 generations):

- **Grammar example injection**: on first run, `EXPR:` lines from `code_lib.txt` are added to the donor pool;
- **prim domain**: using active primitives as corpus, mutated primitives are generated in memory through 10 structural operators (without rewriting `primitives.json`), including operator substitution, step deletion/insertion, redirection, crossover, extraction, duplication, reordering, common subexpression, and inlining;
- **Fragment pool** `g_dmut_exprs`: extracts in-step expression fragments with bounded capacity, consumed by the collection path;
- **expr domain**: expression-tree mutation, with quotas and depth/size limits;
- **formula domain**: mutation of x/y algebraic formulas; outputs enter the candidate area `brain_ready/algo.json` and are judged by the verification pipeline;
- **L4 ecosystem self-mutation**: when reproduction inherits code, `EXPR:` text is mutated with some probability; numeric fine-tuning is applied to `RULE:` design memories (without structural change), and the same id is not written to disk again during its cooldown period.

Boundaries of the mutation pathways: dmut outputs are expression fragments/food, not directly effective primitives; the built-in expression mutation operators do not include text-assembly operators; in-engine evolution contains no automatic scoring and relies mainly on formula verification and sandbox structural judgment for screening.

---

## 10. Cognitive Layer and Sandbox

### 10.1 Co-occurrence and Induction

- Concept co-occurrence `g_cooc`: keyed by a 64-bit integer formed from two intern ids;
- Code co-occurrence `g_cooc_code`: keyed by length-prefixed text pairs;
- Co-occurrence strength decays every generation, and entries below the threshold are deleted; executed code fragments increase co-occurrence strength.
- The cognitive layer rebuilds the code candidate area on a unified time period (60 seconds): batching, spawning sandbox verification, collecting verdicts, and writing the candidate area.

### 10.2 Sandbox

- `brain_sandbox.exe` is a pure evaluator: it does not run a world and has no units/memory/generations/disk writes;
- It is spawned by the main engine via `CreateProcess` + Job Object, does not connect back to the main engine, and the load sequence is sent with the request;
- Main judgment: `asm_runnable` (every part can be evaluated and has discriminative power) and structural validity; `asm_wellformed` is currently observational only.

### 10.3 Three Libraries and the Three-Step Release

| Name | Description |
|---|---|
| Candidate area `brain_ready/{code,algo,concept}.json` | Candidates from each track; written after judgment passes |
| Entry stores `sig_code_lib.json` / `sig_concept_lib.json` / `sig_math_lib.json` | Stored entries; `state` is `pending` or `admitted` |
| Released artifacts | Take effect on the engine after `sig_release` |

Three-step release (manual operation, cannot be skipped automatically):

1. `sig_mark {lib, key, on:true}`: mark candidates (not persisted to disk; marks must be reapplied after a restart);
2. `sig_admit {lib, marked:true}`: write marked candidate entries into the entry store with state `pending`;
3. `sig_release {lib, marked:true}`: release `pending` entries in the store (`admitted`).

Release destinations: `code` is appended to `code_lib.txt` and fed back into the code pool; `concept` and `formula` are mounted to L5 via injection broadcast.

---

## 11. Self-Write Ladder

| Level | Carrier | Pathway |
|---|---|---|
| L1 Parameter tuning | `JSON:` parameter memory | `PARSE_MEM` parses it into rule variables |
| L2 Rule writing | `RULE:` design memory | `WRITE_RULE` → written to `brain_rules_engine.json` and hot-reloaded |
| L3 Primitive invention | `PRIM:` design memory | `WRITE_PRIM` → class-A operator whitelist validation → written to `primitives.json` and hot-reloaded |

Defensive measures: the class-A whitelist restricts which operators self-written primitives may use; hash dirty checks + a 20-generation cooldown prevent hot-reload storms; applications are settled uniformly at generation end, at most once per generation. The default `brain_rules.json` does not reference these carrier primitives, so this capability is not wired in by default and is a reserved safety boundary.

---

## 12. Persistence and Recovery

### 12.1 Carrier Files

| File | Role |
|---|---|
| `primitives.json` / `brain_rules.json` | Primitive table / rule table (`.duy` overrides same-named primitives) |
| `dec_lib.json` / `sig_math_lib.json` | Decision library / formula verification library |
| `code_lib.txt` | Code food entry point (`EXPR:` lines) |
| `corpus_isa.txt` | Concept adjudication corpus (ConceptNet IsA) |
| `feed_targets.json` / `probe_targets.json` / `attack_targets.json` | External feeding / endpoint probing / attack target configuration |
| `file_paths.json` / `env_allow.json` / `proc_allow.json` | File / environment variable / child process whitelists |
| `engine.conf` | The single runtime configuration; restart required after modification |
| `adv_lib.json` | Attribution library `lib` section + `caches` four-slot cache (prim / rule / dec / math) |
| `sig_code_lib.json` / `sig_concept_lib.json` | Cognitive-layer entry stores (code / concept) |
| `brain_ready/*.json` | Candidate area runtime outputs |
| `logs/*.log` | WAL, crash black box, service output, diagnostic logs |
| `ckpt_<tag>.bin` | World snapshot (BE61) |

### 12.2 Cache Bootstrap and Recovery Chain

```
adv_lib.json caches four-slot bootstrap (prim → rule → dec → math)
  → WAL (experience records, no replay)
    → snapshot ckpt (archive)
      → unit memory (second-layer recovery source)
```

- If parsing of the configuration/runtime library fails or the structural sentinel does not match → mark as armed, bootstrap from the `adv_lib` cache, and forbid overwriting with an empty library;
- If parseable but inconsistent with the full cached text → report only, do not overwrite;
- Bootstrap into memory succeeding while disk write-back fails, and cache flush failures, all produce explicit logs and never falsely report success.

### 12.3 Snapshots and WAL

- Snapshots `ckpt_<tag>.bin` use the BE61 format, with atomic writes (temporary file + rename); the reader validates per-field boundaries, and on corruption/truncation rejects the file and degrades to `autosave` or `genesis` (newborn world);
- `code_mem` does not enter snapshots;
- WAL is an append-only heartbeat/generation event log with no replay, rotated according to `wal-max-mb`;
- The crash black box `logs/crash.log` is a ring log recording OOM, uncaught exceptions, startup, and key events.

---

## 13. Command Surface and Configuration Overview

- TCP JSON-lines protocol, default port `39901`, 23 commands (`status`, `step`, `save`, `load`, `save_macro`, `query`, `trigger`, `reload`, `priority`, `write_prim`, `refactor`, `shadow`, `resetlib`, `resetmem`, `delmem`, `instr`, `prim_search`, `sig_mark`/`sig_admit`/`sig_release`/`sig_verify`/`sig_clear`, `inject`);
- The single source of configuration is `brain_saves/engine.conf`, which recognizes only 11 keys: `port`, `n`, `cap`, `auto`, `auto-every`, `restore`, `wal`, `wal-max-mb`, `ckpt-sec`, `threads`, `priority`; any command-line argument other than `--conf` causes startup to be refused.

See [commands.md](commands.md) for details.

---

## 14. Safety Boundaries

| Boundary | Mechanism |
|---|---|
| Class-A/B whitelist | Self-written artifacts may combine only class-A (controlled-side-effect) operators; anything containing class-B operators is rejected (`vm_op_aclass`) |
| Mandatory write-class receipts | A primitive containing write-class operators must declare `ret` and place it on the `out` of the write-class step/loop step (`vm_op_wclass`) |
| Effect signatures | Per-operator `VmEff` bitmask (read/write scope, random, external, time, dynamic call); when a rule's effect signature does not satisfy the local set, it is executed serially |
| File whitelist | `file_paths.json` restricts directories; rejects `..`, drive letters, absolute paths, and backslashes; atomic writes |
| Environment variable whitelist | `env_allow.json`; if the file is missing, everything is denied |
| Command whitelist | `proc_allow.json`; no shell is used; commands containing path separators are not recognized |
| Probe whitelist | `probe_targets.json`; http(s) only; minimum interval 30 seconds |
| Loop and size guards | Static limit of 256 steps per primitive, at most 4096 loop iterations, call depth limit of 16, and load-time cycle detection |
| Self-write rate limiting | 20-generation cooldown per key/id + hash dirty check |
| Sandbox isolation | No access to entry stores, no write-back, no release |
| Manual release | The three steps `sig_mark` → `sig_admit` → `sig_release` cannot be automated |
| Random stream conventions | Per-unit random streams + floating-point merge in unit order (used to reduce run-to-run variability; full reproducibility is not promised) |

---

## 15. Known Limitations

- Transitive-closure class-A validation for `call` is not currently performed, so self-written artifacts could in theory call non-class-A targets indirectly through `call`;
- `MEASURE_ALIGN` currently always returns 0 (the target point is no longer in the engine);
- `code_mem` does not enter snapshots;
- The engine supports Windows only (Winsock / WinHTTP / WinMM / PSAPI, and `CreateProcess`);
- The server has no authentication mechanism and is suitable for local use only;
- The default configurations (`engine.conf`, `brain_saves/*.json`) are starting points for runs rather than fixed baselines; ecosystem state and performance change as the engine runs.
