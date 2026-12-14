# Duyi Engine V6

**English** | [中文](README.md)

An experimental cognitive engine project. It does **not** use an LLM or any external model. Basic units (Units) run and evolve in an ecosystem driven by three layers: **rules → primitives → operators**. Code is treated as input ("food"), concepts as memory, and both evaluation and rewriting are carried out by the engine's own primitives, rules, and `.duy` components.

> **Project status: experimental.** Interfaces, data structures, default configuration, and runtime behavior may change as experiments continue. This repository does not promise stability or results. The descriptions below and in `docs/` reflect the current implementation; they are not claims about capability, performance, or fitness for any purpose.

- Language: C++17, a Windows-only single-machine project (Winsock / WinHTTP / multimedia timer / PSAPI)
- Form: one long-running process, `brain_server_cpp.exe`, controlled through a local TCP JSON-lines protocol (default port `39901`); a separate sandbox, `brain_sandbox.exe` (pure evaluator)
- License: **PolyForm Noncommercial License 1.0.0 (commercial use prohibited)**; see [LICENSE](LICENSE) and the note at the end of this file

---

## 1. Overview

| Component | Description |
|---|---|
| Three-layer data flow | A rule table (`brain_saves/brain_rules.json`) orchestrates primitives; primitives (`primitives.json` / `duy/*.duy`) are operator sequences; operators are fixed VM instructions in C++ (69 operators, `g_vm_ops`) |
| Expression layer | Arithmetic, comparison, built-in functions, and calls to a verified formula library; the main engine and the sandbox share `expr_core.h` |
| `.duy` components | A line-oriented component format; the `duy/` directory is loaded in filename order, and components may override JSON primitives with the same key |
| Duy execution engine | An optional call-site-specialized register-IR execution path (`duy_compile.cpp` / `duy_vm.cpp`), enabled by the presence of `duy/duy_vm.armed`; without it, the engine uses the generic interpreter path |
| Ecosystem simulation | Units have energy, metabolism, memory, relations, layers (L0–L7), prediction, reproduction, and mutation; mutation covers the primitive, expression, and formula domains |
| Candidates and release | Co-occurrence induction → candidate area → sandbox evaluation → manual three-step release (`sig_mark` / `sig_admit` / `sig_release`) |
| Persistence and recovery | Data files under `brain_saves/`, four-slot cache bootstrap in `adv_lib.json`, WAL, snapshots (BE61), and crash logs |
| Safety boundaries | A/B operator whitelists, mandatory receipts for write-class operators, file/environment/process/probe/feed whitelists, and loop/call-depth guards |

---

## 2. Repository Layout

```text
.
├─ brain_*.cpp / .h       Engine core (12 .cpp files + 3 headers)
│   ├─ brain_core.*       World core: Units, memory, perception, firing, prediction, growth,
│   │                     reproduction, snapshot interfaces
│   ├─ brain_vm.cpp       VM: 69 operators, primitive loading/validation, compilation/execution,
│   │                     self-write settlement
│   ├─ brain_words.cpp    Rule layer: rule loading, rules_apply, formula library, decision library
│   ├─ brain_srv.cpp      TCP server (39901), command dispatch, auto thread, startup, WAL
│   ├─ brain_mech.cpp     Mechanisms: concept cleanup, injection, coordinate sensing, foraging,
│   │                     world I/O
│   ├─ brain_mem.cpp      Memory carrier management: atomic writes, adv_lib, cognitive-layer stores
│   ├─ brain_snap.cpp     Snapshot serialization (BE61) and WAL
│   ├─ brain_evolve.cpp   Mutation system: dmut (primitive / expression / formula)
│   ├─ brain_signals.cpp  Cognitive layer: co-occurrence induction, candidates, sandbox requests,
│   │                     text distillation
│   ├─ duy_compile.cpp / duy_vm.cpp / duy_ir.h   Duy compiler / execution engine / IR
│   ├─ expr_core.h        Shared expression evaluation implementation (header-only)
│   └─ super_bridge.cpp   Duy super-operator loader (duy/ → primitive table)
├─ duy/                   .duy component framework (single source) and runtime switch
├─ molds/                 Mold / skeleton JSON files (18)
├─ brain_saves/           Configuration, definition libraries, whitelists, corpus, targets, runtime stores
├─ sandbox/               Standalone sandbox source and fixed environment
├─ dist/                  Runtime output directory; src_*.cpp are source copies read by SRC_FEED
├─ tools/                 Smoke test, audit scripts, MCP connector, and other scripts
├─ docs/                  Documentation (English and Chinese)
├─ rebuild.ps1            Main engine build script
├─ start_brain.bat        Start the engine in the background and wait for the port
├─ stop_brain.ps1         Stop the engine and verify processes/port
├─ probe_health.py        Read-only evolution-health probe
├─ brain_probe.py         Small endpoint connectivity probe
└─ Doxyfile
```

---

## 3. Quick Start

### Requirements

- Windows 10/11 x64
- g++ (MinGW-w64 or w64devkit; C++17 required; link `-lws2_32 -lwinhttp -lwinmm -lpsapi`)
- Python 3.8+ (only for scripts under `tools/`)

Make sure `g++` is on `PATH`. If the toolchain is not on `PATH`, set `W64DEVKIT_HOME` to its root directory; the scripts will prepend its `bin` directory.

### Build

```powershell
.\rebuild.ps1                  # build the main engine -> brain_server_cpp.exe
.\sandbox\Sandbox.ps1          # build the sandbox    -> brain_sandbox.exe
```

`rebuild.ps1` compiles with `-Wall -Wextra -Wshadow`; any warning is treated as a failure. The build script first stops a running `brain_server_cpp` process.

### Configure and run

All runtime configuration lives in `brain_saves/engine.conf`. Apart from `--conf <path>`, the engine rejects command-line arguments; restart the engine after changing the file.

```powershell
.\start_brain.bat              # start in the background, wait for 39901, logs go to logs\
.\stop_brain.ps1               # write the stop reason, terminate processes, verify
```

When `auto` is `true`, the engine advances generations automatically and `step N` only accelerates it. When `auto` is `false`, the engine stays idle until driven by `step N`.

### Send a command

The protocol is one JSON object per line over TCP (`\n`-terminated), default port `39901`:

```python
import json, socket

def rpc(obj, port=39901):
    with socket.create_connection(("127.0.0.1", port), timeout=30) as s:
        s.sendall((json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            buf += s.recv(65536)
        return json.loads(buf.split(b"\n", 1)[0].decode("utf-8"))

print(rpc({"cmd": "status"}))
print(rpc({"cmd": "step", "n": 10}))
print(rpc({"cmd": "query", "kind": "统计"}))
```

See [docs/en/commands.md](docs/en/commands.md) for the complete command reference.

### Smoke test

```powershell
python tools\smoke_test.py
```

The script starts an isolated copy of the engine on a separate port in a temporary directory, runs `status` / `step` / `save` / `load`, and cleans up afterwards. It does not touch the production `brain_saves/` or `logs/`.

---

## 4. Documentation

Detailed documentation is available in both English and Chinese:

| Document | Chinese | Contents |
|---|---|---|
| [docs/en/architecture.md](docs/en/architecture.md) | [中文](docs/架构设计.md) | Architecture, module responsibilities, data structures, generation pipeline, evolution and cognitive layer, persistence, safety boundaries |
| [docs/en/technical.md](docs/en/technical.md) | [中文](docs/技术文档.md) | Operators and expression layer, VM compilation/execution, `.duy` syntax, Duy execution engine, standard parameter library, rule/primitive formats, sandbox protocol, known limitations |
| [docs/en/commands.md](docs/en/commands.md) | [中文](docs/命令参考.md) | `engine.conf` keys, TCP commands (23), query types, configuration whitelists, start/stop, logs |
| [docs/en/development.md](docs/en/development.md) | [中文](docs/开发约定.md) | Numeric/parameter discipline, comment and documentation conventions, data/code separation, testing and commit conventions |
| [duy/README.en.md](duy/README.en.md) | [中文](duy/README.md) | `.duy` framework, module list, loading and parameter rules |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | — | Third-party attribution (ConceptNet IsA corpus) and licensing |

---

## 5. Safety Notes

- **External target tables are empty by default.** `feed_targets.json` (external feeding), `probe_targets.json` (endpoint probing), and `attack_targets.json` (attack targets) are empty. The engine does not actively fetch external URLs, probe endpoints, or target external systems by default. `SRC_FEED` only reads `dist/src_*.cpp` inside this repository.
- **Whitelists.** `file_paths.json` only grants access to `dist/`, `brain_ready/`, and `duy/`; `env_allow.json` allows only `OS`, `TEMP`, and `USERNAME`; `proc_allow.json` allows only `gcc`. If a whitelist file is missing, the corresponding capability is denied.
- **Self-modification.** `WRITE_PRIM` and `WRITE_RULE` exist in the code, but they are not wired into the default rule table. They are constrained by the A-class operator whitelist, hash checks, cooldowns, and end-of-generation settlement.
- **Network service.** The engine listens on a local port only and has no authentication. Do not expose the port to untrusted networks.
- This repository does not include PE-generating components, executable binaries, or snapshot data.

---

## 6. License and Non-Commercial Notice

This repository is released under the **PolyForm Noncommercial License 1.0.0** (see [LICENSE](LICENSE)):

- **Permitted:** personal study, research, experimentation, hobby projects, and use by charitable organizations, educational institutions, public research organizations, public safety or health organizations, environmental protection organizations, and government institutions. Modification and redistribution are permitted provided the license text and `Required Notice` statement are included.
- **Prohibited:** any commercial use, including commercial products, commercial services, and internal use for commercial advantage.
- This is a **source-available** license, not an OSI-approved open-source license.
- `brain_saves/corpus_isa.txt` is derived from ConceptNet Chinese IsA data and is separately licensed under **CC BY-SA 4.0**. It is not covered by the non-commercial terms above; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

For commercial licensing, please contact the copyright holder.
