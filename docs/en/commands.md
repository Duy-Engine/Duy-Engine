**English** | [中文](../命令参考.md)

# Duyi Engine V6 Command Reference

The main engine listens on a local TCP port (default `39901`) and uses a **JSON line protocol**: each request is one line of UTF-8 JSON (ending with `\n`), and each response is also one line of JSON. A success response contains `"ok": 1` and `"cmd"`; a failure response contains `"ok": 0`, `"cmd"`, and `"error"`.

The companion standalone sandbox `brain_sandbox.exe` listens on `39902` (the port comes from `sandbox/sandbox_brain/brain_saves/engine.conf`), using the same protocol.

---

## I. Processes and Start/Stop

| Port | Process | Description |
|---|---|---|
| 39901 | `brain_server_cpp.exe` | Main engine (single instance; the port/WAL/global lock prevent running multiple instances in parallel) |
| 39902 | `brain_sandbox.exe` | Sandbox: a pure evaluator, spawned on demand by the cognitive layer and exits when finished |

```powershell
.\rebuild.ps1                # Build the main engine (terminates the old brain_server_cpp process first)
.\sandbox\Sandbox.ps1        # Build the sandbox
.\start_brain.bat            # Start the main engine in the background and wait for 39901 to be ready
.\stop_brain.ps1             # Write .stop_reason, terminate brain processes, and re-check the port
python tools\smoke_test.py   # Smoke test on a temporary copy (dedicated port 40284)
```

Notes:

- Before starting, `start_brain.bat` removes proxy variables that differ only in letter case in the process environment (`http_proxy` / `https_proxy` / `all_proxy`) to avoid abnormal child-process environments; it also creates the `logs/` directory automatically if it does not exist.
- `.stop_reason` is only a "stop-reason marker for the next start", not a stop command; the engine does not read it while running. `stop_brain.ps1` writes the marker, terminates the `brain_server_cpp` / `brain_sandbox` processes, and re-checks the port.
- The engine has no built-in resident exit command; to stop it, use `stop_brain.ps1` or terminate the process directly.

---

## II. Configuration Keys (`brain_saves/engine.conf`)

At startup the engine reads only the configuration file (`--conf <path>` may specify another location); any other command-line argument causes startup to fail. The configuration is a UTF-8 JSON object; comment keys such as `_note` are allowed (and ignored).

| Key | Type | Description |
|---|---|---|
| `port` | number | Listening port, default 39901 |
| `n` | number | Initial number of units in a newborn world, default 600 |
| `cap` | number | Ecosystem capacity limit, default 1500 (the repository configuration is 5000) |
| `auto` | boolean | `true` starts the automatic advancement thread; `false` advances only via `step` |
| `auto-every` | number | Interval between batches in auto mode |
| `ckpt-sec` | number | Automatic save interval (seconds), 0 = disabled |
| `threads` | number | Number of parallel worker threads, default 4; `<=1` runs serially |
| `wal` | string | WAL file path |
| `wal-max-mb` | number | WAL file size limit (MB), 0 = unlimited; rotates when the limit is exceeded |
| `priority` | string | Process priority: `high` / `normal` / `below` |
| `restore` | string | Snapshot tag to restore at startup (`ckpt_<tag>.bin`); if missing, falls back to `autosave`, then to a newborn world, in that order |

Changes take effect only after restarting the engine (`reload` does not re-read the conf).

---

## III. Command Overview (23)

### 1. Status and Advancement

| Command | Request Example | Description |
|---|---|---|
| `status` | `{"cmd":"status"}` | Returns `gen`, `units`, `uptime_s`, `total_gens`, `primitives`, `rules`, `load_report`, `wal_bytes`, `wal_max_bytes`, `wal_rotations` |
| `step` | `{"cmd":"step","n":10}` | Advances n generations (default 1) and returns the latest `gen`. When `auto=true`, this only accelerates advancement; it does not mean "run to completion and stop" |
| `inject` | See below | Schedules targeted injections by generation |
| `priority` | `{"cmd":"priority","level":"normal"}` | Changes or queries the process priority; `level` accepts `high` / `normal` / `below` / `?` |
| `instr` | `{"cmd":"instr","op":"on"}` | Instruction-count observation: `op` accepts `on` / `off` / `clear` / `?`; returns `total` and `counts` sorted in descending order of count |

`inject` request format:

```json
{
  "cmd": "inject",
  "data": {
    "1005": {
      "type": "external text",
      "text": "……",
      "memory": {"type": "knowledge", "who": "concept name", "val": 0.5, "decay": 0.99},
      "effect": {"shortage": 0.2},
      "level": 5
    }
  }
}
```

The keys of `data` are future generations (integers in string form); generations that have already passed are rejected and listed in the response's `rejected`, accepted ones are listed in `scheduled`, and `engine_gen` is the current generation at the time of acceptance.

### 2. Snapshots

| Command | Description |
|---|---|
| `{"cmd":"save","tag":"t1"}` | Writes `brain_saves/ckpt_t1.bin` (BE61 snapshot) |
| `{"cmd":"load","tag":"t1"}` | Loads a snapshot; returns `ok:0` if missing or corrupted |
| `{"cmd":"save_macro","tag":"m1"}` | Writes `brain_saves/macro_m1.json` (L5–L7 macro summary) |

`tag` rules: non-empty, ≤64 bytes, must not contain Windows reserved characters `< > : " / \ | ? *` or control characters, must not begin or end with a space, and must not end with a dot.

### 3. Query

`{"cmd":"query","kind":"<kind>"}` supports 7 values of `kind`:

| kind | Extra Parameters | Returns | Purpose |
|---|---|---|---|
| `统计` | — | `alive`, `total`, `gen`, `prim_exec`, `shares`, `conflicts`, `resist`, `accept`, `emo`, `pred_err`, `self_err`, `levels`, `top`, `self_rate`, `self_n`, `avg_mem`, `avg_wm`, `adv_*` | Ecosystem aggregate overview (statistics) |
| `概念` | `concept` (exact name) | Number of memory entries for that concept in the ecosystem and their weights | Concept diagnostics (concept) |
| `探测` | — | Probe-related concept statistics | Probe-surface drill-down (probe) |
| `记忆库` | — | `adv_lib` contents | Attribution library inspection (memory library) |
| `sig_ready` | `lib` (`code` default / `concept`), `all` (1 = full), `limit` (default 50) | List of releasable items in the candidate area `ready[].{key,a,b,w,marked}`, `count`, `total`, `marked_count` | Release step 0 (take `key`) |
| `sig_cands` | `n` (0 = unlimited) | Code-line candidates awaiting verification `cands[].{a,b,w,key}` | View batches awaiting verification |
| `assemble_state` | `n` (0 = unlimited) | Cluster state `clusters[].{key,w,entries}`, `count`, `gen` | Read-only observation |

### 4. Hot Reload

`{"cmd":"reload","what":"<domain>"}` supports the following domains:

| Domain | Reloads |
|---|---|
| `corpus` | `brain_saves/corpus_isa.txt` |
| `rules` | Rules, attack targets, code library, feeding definitions |
| `primitives` | `primitives.json` (including authoritative loading of execution `duy/`) and re-validates rules; returns `primitives`, `rules` counts |
| `code` | `code_lib.txt` and `feed_targets.json`; returns `pool` |
| `feed` / `probe` | `feed_targets.json` / `probe_targets.json`; returns `targets` |
| `env` / `file` / `proc` | `env_allow.json` / `file_paths.json` / `proc_allow.json` |

### 5. Primitives, Components, and Sandbox Trial Runs

| Command | Description |
|---|---|
| `{"cmd":"write_prim","key":"...","scope":"per_unit","params":{"x":"num"},"desc":"...","run":"unit"}` | Adds one primitive definition (add-only, no overwrite; `steps` / `ret` cannot be provided through this command, and an existing key returns an error). `params` values may be `num` / `str` / `arr` / `expr`; `run` may be `unit` / `once` / `everyN` |
| `{"cmd":"refactor","file":"gen_x.duy","text":"<full .duy content>","render":"<optional expression>","semantic":"<optional description>","cases":"<optional TSV>"}` | Writes a component to `duy/gen_*.duy` (the filename is forced to have the `gen_` prefix) and reloads it into service; when `render` is non-empty it is also submitted to the formula candidate batch; `cases` is TSV of "input<TAB>expected", and immediately after publication each case is checked via shadow validation, returning `cases:{n,passed,failed}` |
| `{"cmd":"shadow","text":"<full .duy content>","args":{...},"n":2}` | Executes a `.duy` component in an isolated synthetic unit and returns observations such as `key`, `steps`, `vops`, `eff`, `ret_value`, `shadow_mem`, `precision`; when `n>=2`, multiple sets of random inputs with a fixed seed are used to compute a behavioral fingerprint |
| `{"cmd":"prim_search","q":"<keyword>","n":8}` | Searches in-service component definitions: `q` is split on spaces with AND semantics and is ASCII case-insensitive; returns `count` and `matches[].{key,loc,def}` |

### 6. Triggers and Memory Library Maintenance

| Command | Description |
|---|---|
| `{"cmd":"trigger","op":"set","name":"gate","val":1}` | Sets an external trigger (`val` defaults to 1) |
| `{"cmd":"trigger","op":"clear","name":"gate"}` | Clears a trigger |
| `{"cmd":"trigger","op":"list"}` | Lists all triggers (`trig_<name>`) |
| `{"cmd":"resetlib"}` | Resets attribution library statistical counters |
| `{"cmd":"resetmem"}` | Clears the memory library and the knowledge memory of all units (use with caution) |
| `{"cmd":"delmem","who":"<concept name>"}` | Deletes the memory-library entry for the specified `who` and cleans up unit memory accordingly |

### 7. Cognitive Layer (Candidate Area / Three Libraries / Release)

| Command | Description |
|---|---|
| `{"cmd":"sig_mark","lib":"code","key":"<key>","on":true}` | Marks a candidate as "scheduled for release" (not persisted to disk; it must be marked again after restart); `key` is the original string returned by `query sig_ready` |
| `{"cmd":"sig_admit","lib":"code","marked":true}` | Batch-writes marked candidate items into the entry library (`state=pending`, does not act on the engine); supports only `code` / `concept` |
| `{"cmd":"sig_admit","lib":"formula","entry":{"src":"..."}}` | Single-entry insert: `lib` may be `code` / `formula` / `concept`, and `entry` may carry `src`, `slots`, `refs` |
| `{"cmd":"sig_release","lib":"code","marked":true}` | Batch-releases marked entries already in the library (`pending → admitted`); fails if not yet in the library, so `sig_admit marked` must come first |
| `{"cmd":"sig_release","lib":"code","id":"co-00000001","wire":"..."}` | Single release; `code` is injected back into the code pool and written to `code_lib.txt`; `concept` / `formula` are broadcast and mounted at L5 |
| `{"cmd":"sig_verify","gens":1}` | Manually triggers one verification; returns `verdict` / `clusters` / `runnable` (the `gens` parameter is no longer used) |
| `{"cmd":"sig_clear","lib":"concept","keep_marked":true}` | Clears the candidate area; `lib` supports only `concept` / `all` (the `code` candidate area is rebuilt automatically by a periodic gate) |

**Recommended release flow**:

```json
{"cmd":"query","kind":"sig_ready","lib":"code"}
{"cmd":"sig_mark","lib":"code","key":"<key returned by the previous step>","on":true}
{"cmd":"sig_admit","lib":"code","marked":true}
{"cmd":"sig_release","lib":"code","marked":true}
```

---

## IV. Sandbox Commands (`brain_sandbox.exe`, 39902)

| Command | Description |
|---|---|
| `{"cmd":"status"}` | Self-check; returns `form="pure-evaluator"` and similar fields |
| `{"cmd":"sandbox_eval","entries":[{"key":"...","ops":[...],"parts":["...","..."]}],"vars":{...},"funcs":[{"name":"...","render":"..."}]}` | Evaluates by cluster: each item in `entries` corresponds to one cluster, `parts` are two expression segments, and `ops` are the connecting operators; `vars` supplies variable values; `funcs` supplies callable formulas. Response `entries[].{key,asm_runnable,asm_wellformed,asm_parts,asm_steps,asm_bad_parts,asm_value,roles}` |
| `{"cmd":"query","kind":"eval_result"}` | Fetches the result of the last `sandbox_eval` |

The sandbox is a pure evaluator: it does not run the world, does not read or write the `brain_saves/` entry library, and does not connect back to the main engine; its fixed configuration is located in `sandbox/sandbox_brain/brain_saves/`.

---

## V. Helper Scripts

| Script | Usage | Purpose |
|---|---|---|
| `tools/smoke_test.py` | `python tools\smoke_test.py` | Smoke test on a temporary copy (status/step/save/load) |
| `tools/brain_connector.py` | MCP stdio service | Exposes `brain_start` / `brain_stop` / `brain_cmd` / `brain_conf` / `brain_guide` to MCP clients |
| `tools/files_audit.py` | `python tools\files_audit.py --help` | Source/documentation file audit |
| `tools/ops_audit.py` | `python tools\ops_audit.py --help` | Operator reference and zero-reference audit |
| `tools/perm_optimize.py` | `python tools\perm_optimize.py --help` | Operator permission/cost table optimization experiment tool |
| `probe_health.py` | `python probe_health.py --help` | Read-only health probe (connects to the engine + reads `dec_lib.json` + tail of logs) |
| `brain_probe.py` | `python brain_probe.py <url> [--name <label>] [--port 39901]` | Keyless endpoint connectivity probe that writes a trigger |

For the full arguments of each script, see the docstring at the top of the script or `--help`.

---

## VI. Logs

| File | Content |
|---|---|
| `logs/brain_srv_out.log` / `logs/brain_srv_err.log` | Main engine stdout / stderr (redirected by `start_brain.bat`) |
| `logs/brain_wal.log` | Append-only WAL (heartbeat, generation, world statistics); rotates after reaching the size limit |
| `logs/crash.log` | Crash black box (ring buffer) |
| `logs/.probe_health_state.json` | Trend cache for `probe_health.py` (optional) |

For common stderr prefixes and their periods, see Section 10 of [Technical Documentation](technical.md).
