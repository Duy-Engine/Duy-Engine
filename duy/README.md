# duy/ —— 独语组件框架（`.duy` 单一源）

**中文** | [English](README.en.md)

`duy/` 目录存放独语组件（原语的 `.duy` 文本形态）。装载器 `super_bridge.cpp` 按文件名顺序读取全部 `*.duy` 文件并拼装解析，逐组件经与 JSON 原语相同的校验路径后覆盖同名条目；校验未通过时同名 JSON 条目继续兜底。目录缺失或为空时引擎退化为纯 JSON 原语模式。

## 一、三级结构

```
框架 duy/（目录装载·按文件名排序拼接）
  └─ 单元文件（*.duy，按语义域命名）
       └─ 单元模块（文件级功能聚合，文件头注释说明）
            └─ 功能（组件：prim_key 头声明 + 步行体）
```

## 二、编写规则

- 组件只调用宿主算子（VM 算子全集，见 `docs/技术文档.md` 与 `brain_vm.cpp` 的 `g_vm_ops`）。
- 算子封装组件集中放在 `op.duy`（A 类，副作用受控）与 `op_b.duy`（B 类，含外部出口或全局副作用）；功能域文件通过 `call` 调用算子域组件。`call` 按原语表查表，文件级单元相互调用合法。
- 自写产生的动态组件（`gen_*.duy`）同样按 key 查表，不受静态文件边界限制。
- 机制数值来自标准参数库：通过 `std_get name='...' out='_v'` 读取 `STD_*`，或通过 `call` 调用 `params.duy` 中的 `P_*` 参数组件。确需字面量的（编译期结构常量、协议边界等）须在注释中说明理由。
- 完整语法契约（头声明、字段三型、参数类型、守卫语义、`while`/`stop`、回执、执行机特化与降级）见 `docs/技术文档.md` 第五章。

## 三、装载与运行开关

- `super_bridge.cpp`：`duy_parse_components` 解析文本 → `duy_load_authoritative` 权威装载；失败项记录到装载报告（`status.load_report` 可见）。
- **独语执行机武装门**：只有存在 `duy/duy_vm.armed` 文件时才会启用调用点特化编译；仓库默认提供的是 `duy/duy_vm.armed.off`（未启用，全部走通用解释路径）。启用方式：将 `duy_vm.armed.off` 重命名为 `duy_vm.armed`（文件内容为 `armed`）。
- 任何原语表重载（`reload primitives`、自写落盘等）都会推进执行机世代并重建特化缓存。

## 四、文件与模块清单

| 文件 | 模块 | 功能 |
|---|---|---|
| `op.duy` | 算子域 A 类（副作用受控算子） | `GEN_MEM` `MEASURE` `MEASURE_ALIGN` `CLEAR_MEM` `BOOST_PROB` `EVAL_EXPR` `NOW` `RAND_VAL` `MEM_COUNT` `CLAMP_VAR` `SELF_PATH` `STR_LEN` `STR_READ_XFER` `PARSE_EXPR` |
| `op_b.duy` | 算子域 B 类（外部出口 / 全局副作用） | `ATTACK_EXT` `TRIGGER_FIRE` `PROBE_SENSE` `VERIFY_LIB` `WRITE_PRIM` `WRITE_RULE` `PARSE_MEM` `EXEC_MEM` `CLEAR_MEM_ALL` `CLEANUP_EVOLVED` `SENSE_OVERWRITE` |
| `params.duy` | 参数库（`.duy` 侧机制数值） | 15 个 `P_` 前缀常量组件：`P_OBS_BUDGET_BASE` `P_OBS_BUDGET_FLOOR` `P_OBS_CONSOLIDATE_RATE` `P_NUTRIENT_RATE` `P_NUTRIENT_POOL_SCALE` `P_PIPE_CAP_PER_ALIVE` `P_PIPE_CAP_BASE` `P_PIPE_COUPLE_CONFLICT` `P_PIPE_COUPLE_RATE` `P_PIPE_COUPLE_HI` `P_PIPE_COUPLE_LO` `P_PIPE_SHARE_BASE_W` `P_PIPE_SHARE_NET_W` `P_PIPE_GIVE_RATE` `P_MEM_DEL_MAX_LEN` |
| `selfwrite.duy` | 自写域 | `SKEL_GEN`（骨架搬运，写留档） |
| `one_gen.duy` | 编排域 | 编排壳：`FORAGE` `ENSEMBLES` `LAYER` `SENSE` `TAIL` `ADV_MAINT`（经 `seg_call` 调用宿主段函数，由 `brain_rules.json` 中对应规则触发）；功能级组件：`MECH_PIPE`（养分管道） |
| `sense.duy` | 感知域 | `SELF_SENSE`（`prim_dump` 自省导出在役组件定义到 `self:prim:<KEY>` 文本记忆） |
| `gen_health.duy` | 观测域 | `INSTR_PROBE`（`instr_read` 采样指令计数到 knowledge） |
| `gen_src_feed.duy` | 源码感知喂 | `SRC_FEED`（`file_read` 读取 `dist/src_*.cpp` 源码副本落入 `src:*` 概念文本记忆） |
| `obs_breathe.duy` | 观测面呼吸 | `OBS_BREATHE`（`obs_predict` + `obs_consolidate` 双态轮转：预测学习 ⇄ 归纳淘汰） |

当前共 10 个 `.duy` 文件：37 个组件 + 15 个参数常量。

`duy_vm.armed.off` 是执行机开关标记，不是组件文件。

## 五、生成件约定

- 引擎生成件命名为 `gen_` 前缀（`gen_*.duy`），不覆盖手写框架文件；
- 生成内容同样经过装载校验，被拒绝时同名 JSON 条目继续兜底（渐进降级）；
- 通过 `refactor` 命令写入的组件强制落在 `duy/gen_*.duy`。

**新代码归类**：新组件按功能域写入对应模块文件；新域则新建单元文件（使用正式类别命名，文件名即模块名）。算子封装件归 `op.duy` / `op_b.duy`（按 A/B 类分文件）。
