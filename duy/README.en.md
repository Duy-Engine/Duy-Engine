**English** | [中文](README.md)

# duy/ — Duy Component Framework (`.duy` Single Source)

The `duy/` directory holds Duy components (the `.duy` textual form of primitives). The loader `super_bridge.cpp` reads all `*.duy` files in filename order, concatenates and parses them, and runs each component through the same validation path as JSON primitives before overlaying entries with the same key; when validation fails, the JSON entry with the same key continues to serve as a fallback. When the directory is missing or empty, the engine degrades to pure JSON primitive mode.

## 1. Three-Level Structure

```
Framework duy/ (directory loading · concatenated in filename order)
  └─ Unit files (*.duy, named by semantic domain)
       └─ Unit modules (file-level functional grouping, described in the file header comment)
            └─ Functions (components: prim_key header declaration + walk body)
```

## 2. Writing Rules

- Components only call host operators (the full VM operator set; see `../docs/en/technical.md` and `g_vm_ops` in `brain_vm.cpp`).
- Operator wrapper components are kept together in `op.duy` (Class A, controlled side effects) and `op_b.duy` (Class B, containing external exits or global side effects); functional-domain files invoke operator-domain components via `call`. `call` looks up the primitive table, and calls between file-level units are legal.
- Dynamically generated components produced by self-writing (`gen_*.duy`) are likewise looked up by key and are not restricted by static file boundaries.
- Mechanism numeric values come from the standard parameter library: read `STD_*` via `std_get name='...' out='_v'`, or invoke `P_*` parameter components in `params.duy` via `call`. Where a literal is genuinely required (compile-time structural constants, protocol boundaries, etc.), the reason must be stated in a comment.
- The complete syntax contract (header declarations, three field forms, parameter types, guard semantics, `while`/`stop`, receipts, and execution-engine specialization and fallback) is given in Chapter 5 of `../docs/en/technical.md`.

## 3. Loading and Runtime Switches

- `super_bridge.cpp`: `duy_parse_components` parses the text → `duy_load_authoritative` performs authoritative loading; failed items are recorded in the load report (visible in `status.load_report`).
- **Duy execution-engine arming gate**: call-site-specialized compilation is enabled only when the `duy/duy_vm.armed` file exists; the repository provides `duy/duy_vm.armed.off` by default (not enabled; everything uses the generic interpreter path). To enable it, rename `duy_vm.armed.off` to `duy_vm.armed` (the file content is `armed`).
- Any primitive-table reload (`reload primitives`, self-write flush to disk, etc.) advances the execution-engine generation and rebuilds the specialization cache.

## 4. File and Module List

| File | Module | Functions |
|---|---|---|
| `op.duy` | Operator domain, Class A (operators with controlled side effects) | `GEN_MEM` `MEASURE` `MEASURE_ALIGN` `CLEAR_MEM` `BOOST_PROB` `EVAL_EXPR` `NOW` `RAND_VAL` `MEM_COUNT` `CLAMP_VAR` `SELF_PATH` `STR_LEN` `STR_READ_XFER` `PARSE_EXPR` |
| `op_b.duy` | Operator domain, Class B (external exits / global side effects) | `ATTACK_EXT` `TRIGGER_FIRE` `PROBE_SENSE` `VERIFY_LIB` `WRITE_PRIM` `WRITE_RULE` `PARSE_MEM` `EXEC_MEM` `CLEAR_MEM_ALL` `CLEANUP_EVOLVED` `SENSE_OVERWRITE` |
| `params.duy` | Parameter library (mechanism values on the `.duy` side) | 15 constant components with the `P_` prefix: `P_OBS_BUDGET_BASE` `P_OBS_BUDGET_FLOOR` `P_OBS_CONSOLIDATE_RATE` `P_NUTRIENT_RATE` `P_NUTRIENT_POOL_SCALE` `P_PIPE_CAP_PER_ALIVE` `P_PIPE_CAP_BASE` `P_PIPE_COUPLE_CONFLICT` `P_PIPE_COUPLE_RATE` `P_PIPE_COUPLE_HI` `P_PIPE_COUPLE_LO` `P_PIPE_SHARE_BASE_W` `P_PIPE_SHARE_NET_W` `P_PIPE_GIVE_RATE` `P_MEM_DEL_MAX_LEN` |
| `selfwrite.duy` | Self-write domain | `SKEL_GEN` (skeleton transfer; writes an archive copy) |
| `one_gen.duy` | Orchestration domain | Orchestration shell: `FORAGE` `ENSEMBLES` `LAYER` `SENSE` `TAIL` `ADV_MAINT` (calls host segment functions via `seg_call`, triggered by the corresponding rules in `brain_rules.json`); function-level component: `MECH_PIPE` (nutrient pipeline) |
| `sense.duy` | Sensing domain | `SELF_SENSE` (`prim_dump` introspectively exports active component definitions to `self:prim:<KEY>` text memory) |
| `gen_health.duy` | Observation domain | `INSTR_PROBE` (`instr_read` samples instruction counts into knowledge) |
| `gen_src_feed.duy` | Source-code sensing feed | `SRC_FEED` (`file_read` reads `dist/src_*.cpp` source copies into `src:*` concept text memory) |
| `obs_breathe.duy` | Observation-surface breathing | `OBS_BREATHE` (`obs_predict` + `obs_consolidate` two-state rotation: predictive learning ⇄ inductive elimination) |

There are currently 10 `.duy` files: 37 components + 15 parameter constants.

`duy_vm.armed.off` is an execution-engine switch marker, not a component file.

## 5. Generated-Artifact Conventions

- Engine-generated artifacts use the `gen_` prefix (`gen_*.duy`) and do not overwrite handwritten framework files;
- Generated content also goes through load validation; when rejected, the JSON entry with the same key continues to serve as a fallback (gradual degradation);
- Components written via the `refactor` command are forced into `duy/gen_*.duy`.

**Classification of new code**: new components are written into the module file for their functional domain; for a new domain, create a new unit file (using the formal category name, with the file name as the module name). Operator wrappers belong in `op.duy` / `op_b.duy` (split by Class A/B).
