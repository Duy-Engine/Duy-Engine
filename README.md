# 独一引擎 V6（Duyi Engine V6）

**中文** | [English](README.en.md)

实验性认知引擎项目：**不使用 LLM，也不依赖任何外部模型**。基本单元（Unit）在「规则 → 原语 → 算子」三层驱动的生态中按规则运行和演化；代码作为输入（食物），概念作为记忆，判定与改写由引擎自身的原语、规则和 `.duy` 组件完成。

> **项目状态：实验性。** 接口、数据结构、默认配置与运行行为都可能随实验调整，当前仓库不承诺稳定性或效果。下文与 `docs/` 描述的是当前实现，不构成对能力、性能或用途的评价。

- 语言：C++17，Windows 单机工程（Winsock / WinHTTP / 多媒体计时器 / PSAPI）
- 形态：单个常驻进程 `brain_server_cpp.exe`，通过本地 TCP JSON 行协议（默认端口 `39901`）接受命令；配套独立沙箱 `brain_sandbox.exe`（纯求值器）
- 许可：**PolyForm Noncommercial License 1.0.0（禁止商用）**，详见 [LICENSE](LICENSE) 与文末说明

---

## 一、功能概览

| 组成 | 说明 |
|---|---|
| 三层数据驱动 | 规则表（`brain_saves/brain_rules.json`）编排原语；原语（`primitives.json` / `duy/*.duy`）是算子序列；算子是 C++ 中固定的 VM 指令（69 个，`g_vm_ops`） |
| 表达式层 | 支持算术、比较、内置函数和公式库调用；主引擎与沙箱共用 `expr_core.h` |
| 独语组件（`.duy`） | 行式组件格式；`duy/` 目录按文件名顺序装载，同名组件可覆盖 JSON 原语 |
| 独语执行机 | 可选的调用点特化寄存器 IR 执行路径（`duy_compile.cpp` / `duy_vm.cpp`），通过 `duy/duy_vm.armed` 启用；未启用时走通用解释路径 |
| 生态模拟 | 单位具有能量、代谢、记忆、关系、分层（L0–L7）、预测、繁殖与变异；变异体系覆盖原语、表达式、公式三域 |
| 候选与放行 | 共现归纳 → 候选区 → 沙箱求值 → 人工三步放行（`sig_mark` / `sig_admit` / `sig_release`） |
| 持久化与恢复 | `brain_saves/` 数据文件、`adv_lib.json` 四槽缓存自举、WAL、快照（BE61）、崩溃日志 |
| 安全边界 | A/B 类算子白名单、写类回执强制、文件/环境变量/子进程/探测/进食白名单、循环与调用深度护栏 |

---

## 二、目录结构

```text
.
├─ brain_*.cpp / .h       引擎主体（12 个 .cpp + 3 个 .h）
│   ├─ brain_core.*       世界核心：Unit/记忆/感知/放电/预测/成长/繁殖/快照接口
│   ├─ brain_vm.cpp       VM：69 算子、原语装载与校验、编译执行、自写结算
│   ├─ brain_words.cpp    规则层：规则装载、rules_apply、验算库、决策库收编
│   ├─ brain_srv.cpp      TCP 服务端（39901）、命令分派、auto 线程、启动编排、WAL
│   ├─ brain_mech.cpp     机制块：概念清理、注入、坐标感知、采集、世界 IO
│   ├─ brain_mem.cpp      记忆载体管理：原子写、adv_lib、认知层三库
│   ├─ brain_snap.cpp     快照序列化（BE61）与 WAL
│   ├─ brain_evolve.cpp   变异体系：dmut（prim / expr / formula）
│   ├─ brain_signals.cpp  认知层：共现归纳、候选区、沙箱送验、文本提炼
│   ├─ duy_compile.cpp / duy_vm.cpp / duy_ir.h   独语编译器 / 执行机 / IR
│   ├─ expr_core.h        表达式求值语义唯一实现（header-only）
│   └─ super_bridge.cpp   独语超级算子装载器（duy/ → 原语表）
├─ duy/                   .duy 组件框架（唯一源）与运行开关标记
├─ molds/                 模具 / 骨架 JSON（18 份）
├─ brain_saves/           配置、定义库、白名单、语料、目标表、运行库
├─ sandbox/               独立沙箱源码与固化环境
├─ dist/                  运行产物目录；src_*.cpp 为 SRC_FEED 组件读取的源码副本
├─ tools/                 冒烟测试、审计、连接器（MCP stdio）等脚本
├─ docs/                  发布文档
├─ rebuild.ps1            主引擎编译脚本
├─ start_brain.bat        主引擎启动（后台、端口就绪等待）
├─ stop_brain.ps1         停止引擎并复验进程与端口
├─ probe_health.py        演化机制健康探针（只读）
├─ brain_probe.py         端点连通性探测小工具
└─ Doxyfile
```

---

## 三、快速开始

### 1. 构建环境

- Windows 10/11 x64
- g++（MinGW-w64 / w64devkit 均可，需支持 C++17；链接 `-lws2_32 -lwinhttp -lwinmm -lpsapi`）
- Python 3.8+（仅运行 `tools/` 下脚本时需要）

确保 `g++` 在 `PATH` 中；若工具链不在 `PATH`，可用环境变量 `W64DEVKIT_HOME` 指向工具链根目录（脚本会前置其 `bin` 目录）。

### 2. 编译

```powershell
.\rebuild.ps1                  # 编译主引擎 → brain_server_cpp.exe
.\sandbox\Sandbox.ps1          # 编译沙箱   → brain_sandbox.exe
```

`rebuild.ps1` 开启 `-Wall -Wextra -Wshadow`，出现任何告警即视为失败。编译脚本会先停止正在运行的 `brain_server_cpp` 进程。

### 3. 配置与启动

运行时配置全部位于 `brain_saves/engine.conf`（除 `--conf <路径>` 外不接受任何命令行参数；修改配置后需重启生效）。

```powershell
.\start_brain.bat              # 后台启动主引擎，等待 39901 就绪，日志写入 logs\
.\stop_brain.ps1               # 写停止原因、结束进程并复验
```

`engine.conf` 的 `auto` 为 `true` 时引擎自动推进代数，`step N` 仅用于加速；为 `false` 时引擎常驻待命，由 `step N` 驱动推进。

### 4. 发送一条命令

协议为 TCP 上的单行 JSON（`\n` 结尾），默认端口 `39901`：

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

完整命令与参数见 [docs/命令参考.md](docs/命令参考.md)。

### 5. 冒烟测试

```powershell
python tools\smoke_test.py
```

脚本会在临时目录中以独立端口启动一份引擎副本，依次执行 `status` / `step` / `save` / `load`，不触碰正式的 `brain_saves/` 与 `logs/`，结束后清理临时目录。

---

## 四、文档导航

| 文档 | English | 内容 |
|---|---|---|
| [docs/架构设计.md](docs/架构设计.md) | [English](docs/en/architecture.md) | 总体架构、模块职责、数据结构、一代流水、演化与认知层、持久化、安全边界 |
| [docs/技术文档.md](docs/技术文档.md) | [English](docs/en/technical.md) | 算子与表达式层、VM 编译执行、`.duy` 语法、独语执行机、标准参数库、规则/原语格式、沙箱协议、已知限制 |
| [docs/命令参考.md](docs/命令参考.md) | [English](docs/en/commands.md) | `engine.conf` 键表、TCP 命令（23 个）、查询类型、配置白名单、启停与日志 |
| [docs/开发约定.md](docs/开发约定.md) | [English](docs/en/development.md) | 数值与参数纪律、注释与文档规范、数据与代码分离、测试与提交约定 |
| [duy/README.md](duy/README.md) | [English](duy/README.en.md) | `.duy` 组件框架、模块清单、装载与参数规则 |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | — | 第三方材料（ConceptNet IsA 语料）署名与许可 |

---

## 五、安全边界与使用提示

- **默认外部目标表为空**：`feed_targets.json`（外部进食）、`probe_targets.json`（端点探测）、`attack_targets.json`（攻击目标目录）均为空表，引擎默认不主动读取外部 URL、不探测端点，也不攻击外部目标；`SRC_FEED` 仅读取仓库内 `dist/src_*.cpp`。
- **白名单**：`file_paths.json` 只允许访问 `dist/`、`brain_ready/`、`duy/`；`env_allow.json` 仅放行 `OS`、`TEMP`、`USERNAME`；`proc_allow.json` 仅放行 `gcc`。缺失白名单文件时对应能力全部拒绝。
- **自修改机制**：`WRITE_PRIM`、`WRITE_RULE` 等自写原语/规则能力存在于代码中，但默认规则表未接线，且受 A 类算子白名单、哈希脏检与冷却、代末结算等约束。
- **网络服务**：主引擎仅监听本地端口，没有身份认证；请勿将端口暴露到不可信网络。
- 本仓库不包含 PE 可执行文件生成类组件，也不包含任何可执行二进制或快照数据。

---

## 六、许可与禁止商用说明

本仓库采用 **PolyForm Noncommercial License 1.0.0**（`LICENSE`）：

- **允许**：个人学习、研究、实验、业余项目，以及慈善组织、教育机构、公共研究机构、公共安全/卫生机构、环保组织、政府机构等非商业主体使用；允许修改与再分发（须附带许可文本与 `Required Notice` 声明）。
- **禁止**：任何商业用途（包括但不限于商业产品、商业服务、以营利为目的的内部使用）。
- 该许可属于「源码可用（source-available）」而非 OSI 定义的开源许可。
- `brain_saves/corpus_isa.txt` 来自 ConceptNet 中文 IsA 数据，按 **CC BY-SA 4.0** 单独授权，不受上述非商业条款覆盖，详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

如需商业授权，请联系版权持有人另行协商。
