// brain_vm.cpp — VM 编译器/执行器 + 原语库（微程序：原语 = 算子序列）
//   算子枚举与 VmStep/RuleStep 类型见 brain_core.h（跨 TU 共用）
//   原语 = 数据（primitives.json）：装载/校验/序列化/补丁；程序仓同形态不同岗位
//   执行 = vm_run_seq（算子序列）· 装载期 vm_compile 把原语模板编译成 VmStep
#include "brain_core.h"
#include <chrono>
#include <cstdlib>
#include <cctype>
#include <mutex>
#include <atomic>
#include <set>
#include <unordered_map>
#include <windows.h>   // 自省/环境变量算子：GetCurrentDirectoryW/GetEnvironmentVariableW/WideCharToMultiByte

// VM 算子解释器（微程序：原语 = 算子序列）
// 装载契约：primitives.json 有 steps → VM 路径；无 steps → 规则加载拒绝
// RNG 保真：cond 先行（不抽随机数）→ prob 后抽（恰一次 frand·含空 prob 也抽）·fast 模式跳过两者（不抽）
// per_gen 步骤永远运行时求值（不读 pre 缓存）
// once 键集（TU 级·可清——load_primitives 声明变更时重置·重置后首代重写）
static std::set<std::string> g_once_fired;
void once_fired_reset() { g_once_fired.clear(); }

const std::map<std::string, int> g_vm_ops = {
    {"cond", VOP_COND}, {"prob", VOP_PROB}, {"read_var", VOP_READ_VAR}, {"write_var", VOP_WRITE_VAR},
    {"eval_expr", VOP_EVAL_EXPR}, {"parse_expr", VOP_PARSE_EXPR}, {"write_mem", VOP_WRITE_MEM}, {"scale_mem", VOP_SCALE_MEM},
    {"str_cat", VOP_STR_CAT}, {"str_sub", VOP_STR_SUB}, {"str_read", VOP_STR_READ},
    {"str_ord", VOP_STR_ORD}, {"str_num", VOP_STR_NUM}, {"write_named", VOP_WRITE_NAMED},
    {"http_req", VOP_HTTP_REQ},
    {"measure", VOP_MEASURE}, {"measure_align", VOP_MEASURE_ALIGN}, {"trig_set", VOP_TRIG_SET},
    {"ext_log", VOP_EXT_LOG}, {"mem_parse", VOP_MEM_PARSE}, {"mem_exec", VOP_MEM_EXEC},
    {"attack", VOP_ATTACK}, {"unit_foreach", VOP_UNIT_FOREACH},
    {"probe_sense", VOP_PROBE_SENSE},   // 探测感知
    {"verify_lib", VOP_VERIFY_LIB},   // 公式库验算（per_gen）
    {"write_prim", VOP_WRITE_PRIM}, {"write_rule", VOP_WRITE_RULE},
    {"remember", VOP_REMEMBER}, {"unit_get", VOP_UNIT_GET}, {"unit_add", VOP_UNIT_ADD}, {"relations_weight", VOP_RELATIONS_WEIGHT},
    {"sense_overwrite", VOP_SENSE_OVERWRITE}, {"world_info_get", VOP_WORLD_INFO_GET}, {"cooc_code_decay", VOP_COOC_CODE_DECAY},
    {"pipe_get", VOP_PIPE_GET}, {"pipe_set", VOP_PIPE_SET},
    {"instr_ctl", VOP_INSTR_CTL}, {"instr_read", VOP_INSTR_READ},
    {"pipe_unit_state", VOP_PIPE_UNIT_STATE},
    {"obs_predict", VOP_OBS_PREDICT}, {"obs_consolidate", VOP_OBS_CONSOLIDATE},
    {"while", VOP_WHILE}, {"stop", VOP_STOP},
    {"prim_dump", VOP_PRIM_DUMP}, {"now", VOP_NOW}, {"self_path", VOP_SELF_PATH}, {"env_get", VOP_ENV_GET},
    {"file_read", VOP_FILE_READ}, {"file_write", VOP_FILE_WRITE},
    {"code_read", VOP_CODE_READ},
    {"proc_run", VOP_PROC_RUN},
    {"call", VOP_CALL},
    {"rand_val", VOP_RAND_VAL}, {"str_len", VOP_STR_LEN}, {"mem_count", VOP_MEM_COUNT}, {"clamp_var", VOP_CLAMP_VAR},
    {"if", VOP_IF}, {"str_slice", VOP_STR_SLICE}, {"str_eq", VOP_STR_EQ}, {"str_chr", VOP_STR_CHR}, {"str_find", VOP_STR_FIND},
    {"str_ld", VOP_STR_LD}, {"str_st", VOP_STR_ST}, {"str_esc", VOP_STR_ESC},
    {"pool_put", VOP_POOL_PUT}, {"pool_get", VOP_POOL_GET},
    {"once", VOP_ONCE},
    {"seg_call", VOP_SEG_CALL},
    {"mem_del_if", VOP_MEM_DEL_IF}
};
// VM_MAX_STEPS 真源在 brain_core.h（跨 TU 共用：本文件加载校验 / evolve dmut 插步上限）

// A 类算子白名单——引擎自写原语只许组合这些（B 类锁死·安全红线）
// A 类判据 = **副作用受控**，两路之一：
//   ①只动本单位记忆与规则变量表（write_mem/scale_mem/measure 等·文本域 str_* 只读写本单位 text 记忆）；
//   ②虽触及外部环境但受**显式白名单**兜底（file_read/file_write 限 file_paths 白名单目录、
//     env_get 限 env_allow 白名单键、prim_dump 为自省导出）。
// B 类判据 = 能改世界状态（unit_foreach / attack / seg_call）或真外部出口（http_req / proc_run / ext_log），
//   以及虽只写本单位但属「改单位本体」的高风险写（remember / unit_add）——自写产物不授予这些能力。
// ⚠ 与「效果签名 EFF_EXTERNAL」不是同一根轴：A 类含 4 个 EXTERNAL 算子（file_read / file_write /
//   prim_dump / env_get，均有白名单兜底），B 类亦含纯 W_LOCAL 算子（remember / unit_add）
//   ⇒ **不可用 EFF_EXTERNAL 反推 A/B 归类**，增删算子必须显式判类。
// 循环护栏：while 运行期轮数上限 = STD_SET(VM_WHILE_MAX_ITER)——until 恒假时按上限退出，不无界转。
// call 归 A 类（自举要它——新语言产物必须能互相调用）·但**类别按被调用链传递**：
//   自写产物（aclass_only 装载）的 call 目标链上若含 B 类步骤 ⇒ 该 call 步按 B 类拒（守外部副作用红线）。
//   环检测在装载期做（prim_call_cycle_check）·运行期另有 VM_CALL_MAX_DEPTH 兜底。
// 公共工作池：引擎级 KV 草稿区（跨步骤跨单位·不持久不淘汰不进认知打包）——编译器管线等工作态的住处，
// 与单位记忆分类隔离。VM 私有文件级静态（避免跨文件调用）·互斥锁保护（单位 VM 多线程并发）。
static std::unordered_map<std::string, std::string> g_work_pool;
static std::mutex g_work_pool_mu;

static bool vm_op_aclass(int op) {
    return op == VOP_COND || op == VOP_PROB || op == VOP_READ_VAR || op == VOP_WRITE_VAR ||
           op == VOP_EVAL_EXPR || op == VOP_PARSE_EXPR || op == VOP_WRITE_MEM || op == VOP_SCALE_MEM ||
           op == VOP_MEASURE || op == VOP_MEASURE_ALIGN ||
           op == VOP_STR_CAT || op == VOP_STR_SUB || op == VOP_STR_READ || op == VOP_STR_ORD ||
           op == VOP_STR_NUM || op == VOP_WRITE_NAMED || op == VOP_WHILE || op == VOP_STOP ||
           op == VOP_PRIM_DUMP || op == VOP_NOW || op == VOP_SELF_PATH || op == VOP_ENV_GET ||
           op == VOP_FILE_READ || op == VOP_FILE_WRITE ||
           op == VOP_CODE_READ ||   // 只读本单位 code_mem、只写本单位 text 记忆 ⇒ 无外部副作用
           op == VOP_RAND_VAL || op == VOP_STR_LEN || op == VOP_MEM_COUNT || op == VOP_CLAMP_VAR ||
           op == VOP_CALL ||
           op == VOP_IF || op == VOP_STR_SLICE || op == VOP_STR_EQ || op == VOP_STR_CHR || op == VOP_STR_FIND ||
           op == VOP_STR_LD || op == VOP_STR_ST || op == VOP_STR_ESC ||
           op == VOP_POOL_PUT || op == VOP_POOL_GET || op == VOP_ONCE ||   // 编译器指令集 + 工作池/一次性门：读本单位与寄存器/池草稿·无外部副作用（pool = 引擎内草稿区·互斥锁保护·once = 引擎内静态键集）
           op == VOP_UNIT_GET || op == VOP_RELATIONS_WEIGHT || op == VOP_WORLD_INFO_GET ||   // 单位/上下文字段只读（field 白名单枚举·无副作用）
           op == VOP_OBS_PREDICT || op == VOP_OBS_CONSOLIDATE;   // 观测呼吸：只动本单位 pred_obsv + 相位（无外部副作用·与 write_mem 同判据）
}
// 写类算子 = 安全分类（与 A 类自写白名单是两根不同的轴：A 类管"引擎自写能组合谁"，写类管"谁必须带回执"）。
// 判据 = 本次求值结束后仍留痕：改单位记忆／全局触发表／公式库／引擎自身代码。
// 只在规则变量表内流转的（cond/prob/read_var/write_var/eval_expr/measure/measure_align/mem_parse/ext_log）= 读算类：
// 那张表每规则开头随 vars.clear() 一并清掉，不留痕 ⇒ 不要求回执。
// 效果签名（逐算子·并发安全轴——批量并行的判据源）
// 口径：R_LOCAL/W_LOCAL = 本单位与规则变量表（并行安全·每 worker 独立 env 副本）；W_WORLD = 写他单位或全局
//（并行不安全·串行兜底）；RNG = 单位流（隔离·批量重排变流序）；EXTERNAL = 外部副作用（必须串行/专属通道）。
unsigned vm_op_effects(int op) {
    switch (op) {
    case VOP_COND:          return EFF_R_LOCAL;
    case VOP_PROB:          return EFF_R_LOCAL | EFF_RNG;
    case VOP_READ_VAR:      return EFF_R_LOCAL;
    case VOP_WRITE_VAR:     return EFF_W_LOCAL;
    case VOP_EVAL_EXPR:     return EFF_R_LOCAL;
    case VOP_PARSE_EXPR:    return EFF_R_LOCAL;
    case VOP_WRITE_MEM:     return EFF_W_LOCAL;
    case VOP_SCALE_MEM:     return EFF_W_LOCAL;
    case VOP_STR_CAT: case VOP_STR_SUB: case VOP_STR_NUM: case VOP_WRITE_NAMED:
                            return EFF_W_LOCAL;
    case VOP_STR_READ: case VOP_STR_ORD:
                            return EFF_R_LOCAL | EFF_W_LOCAL;
    case VOP_HTTP_REQ:      return EFF_EXTERNAL;
    case VOP_MEASURE: case VOP_MEASURE_ALIGN:
                            return EFF_R_LOCAL;
    case VOP_TRIG_SET:      return EFF_W_WORLD;
    case VOP_EXT_LOG:       return EFF_R_LOCAL;
    case VOP_MEM_PARSE:     return EFF_R_LOCAL;
    case VOP_REMEMBER:      return EFF_W_LOCAL;   // 全语义记忆写（本单位 wmem/mem/relations）
    case VOP_UNIT_GET:      return EFF_R_LOCAL;   // 单位字段只读（field 白名单）
    case VOP_UNIT_ADD:      return EFF_W_LOCAL;   // 单位字段增量写（白名单仅 energy·unit_foreach 语境 = 遍历单位局部语义）
    case VOP_RELATIONS_WEIGHT: return EFF_R_LOCAL;   // 关系权重纯读
    case VOP_SENSE_OVERWRITE: return EFF_W_LOCAL;   // 感知条目原地覆盖（本单位记忆）
    case VOP_WORLD_INFO_GET: return EFF_R_LOCAL;   // WorldInfo 只读（field 白名单）
    case VOP_COOC_CODE_DECAY: return EFF_W_WORLD;   // 代码线共现表全局衰减（跨单位状态）
    case VOP_PIPE_GET:      return EFF_R_WORLD;   // 养分管道 g_pipe 全局读
    case VOP_PIPE_SET:      return EFF_W_WORLD;   // 养分管道 g_pipe 全量写
    case VOP_INSTR_CTL:     return EFF_W_WORLD;   // 指令检测开关/清零（全局计数表写）
    case VOP_INSTR_READ:    return EFF_R_WORLD;   // 指令计数表全局读
    case VOP_PIPE_UNIT_STATE: return EFF_R_LOCAL;   // 养分分配单位状态批量读（本单位五字段）
    case VOP_OBS_PREDICT:      return EFF_R_LOCAL | EFF_W_LOCAL;   // 观测呼吸·预测学习期（读 size + 置归纳相位）
    case VOP_OBS_CONSOLIDATE:  return EFF_R_LOCAL | EFF_W_LOCAL | EFF_RNG;   // 观测呼吸·归纳期（随机起点淘汰观测面）
    case VOP_MEM_EXEC:      return EFF_R_LOCAL | EFF_W_LOCAL;   // 写点全局部/线程安全：energy=单位私有·env=per-worker
                            // 副本·共现=cooc_code_note tls 槽零锁（代末主线程全槽合并）·code_mem 读=单位私有·
                            // pick=gen%hits 确定性无单位流消耗——批量并行资格位
    case VOP_ATTACK:        return EFF_W_WORLD;
    case VOP_UNIT_FOREACH:  return EFF_R_WORLD | EFF_W_WORLD;
    case VOP_SEG_CALL:      return EFF_W_WORLD;
    case VOP_MEM_DEL_IF:    return EFF_W_WORLD;   // 删记忆（世界级副作用面·串行）   // 段宿主调用（编排段副作用面=宿主段全集·保守串行·per_gen 执行点天然串行）
    case VOP_PROBE_SENSE:   return EFF_W_LOCAL;   // 写点=单位记忆（现行空实现恒 0·启用后 remember 写本单位——两态皆并行资格位）
    case VOP_VERIFY_LIB:    return EFF_EXTERNAL;
    case VOP_WRITE_PRIM: case VOP_WRITE_RULE:
                            return EFF_EXTERNAL;
    case VOP_WHILE: case VOP_STOP:
                            return EFF_R_LOCAL;
    case VOP_PRIM_DUMP:     return EFF_W_LOCAL | EFF_EXTERNAL;
    case VOP_NOW:           return EFF_TIME;
    case VOP_SELF_PATH:     return EFF_R_LOCAL;
    case VOP_ENV_GET:       return EFF_R_LOCAL | EFF_EXTERNAL;
    case VOP_FILE_READ:     return EFF_EXTERNAL;
    case VOP_FILE_WRITE:    return EFF_EXTERNAL;
    case VOP_CODE_READ:     return EFF_R_LOCAL | EFF_W_LOCAL;   // 写点=本单位 text 记忆（write_text_mem）·code_mem 读=单位私有·
                            // pick=gen%hits 确定性——共现写只在 mem_exec（tls 槽）·本算子无全局写——批量并行资格位
    case VOP_PROC_RUN:      return EFF_EXTERNAL;
    case VOP_RAND_VAL:      return EFF_RNG | EFF_W_LOCAL;   // 抽单位流 + 写 out 槽
    case VOP_STR_LEN:       return EFF_R_LOCAL;
    case VOP_MEM_COUNT:     return EFF_R_LOCAL;
    case VOP_CLAMP_VAR:     return EFF_W_LOCAL;
    // 编译器指令集 + 工作池/一次性门效果位（须与 wclass 同步收录：两表不同步会落 default CALL_DYN，
    // 含这些算子的规则全串行 + shadow 拒绝）
    case VOP_IF:            return EFF_R_LOCAL;
    case VOP_STR_EQ: case VOP_STR_FIND:
                            return EFF_R_LOCAL;
    case VOP_STR_SLICE: case VOP_STR_CHR: case VOP_STR_ESC: case VOP_STR_ST:
                            return EFF_W_LOCAL;
    case VOP_STR_LD:        return EFF_R_LOCAL | EFF_W_LOCAL;
    case VOP_POOL_GET:      return EFF_R_WORLD;   // 公共池读（引擎级 KV·互斥锁）
    case VOP_POOL_PUT:      return EFF_W_WORLD;   // 公共池写（全局状态）
    case VOP_ONCE:          return EFF_W_WORLD;   // 一次性门写静态键集（显式化·与 default CALL_DYN 串行同效）
    case VOP_CALL:          return EFF_CALL_DYN;
    default:                return EFF_CALL_DYN;
    }
}
static bool vm_op_wclass(int op) {
    return op == VOP_WRITE_MEM || op == VOP_SCALE_MEM || op == VOP_ATTACK || op == VOP_UNIT_FOREACH ||
           op == VOP_TRIG_SET || op == VOP_PROBE_SENSE || op == VOP_VERIFY_LIB ||
           op == VOP_WRITE_PRIM || op == VOP_WRITE_RULE || op == VOP_MEM_EXEC || op == VOP_HTTP_REQ ||
           op == VOP_STR_CAT || op == VOP_STR_SUB || op == VOP_STR_NUM || op == VOP_STR_READ || op == VOP_WRITE_NAMED ||
           op == VOP_PRIM_DUMP || op == VOP_SELF_PATH || op == VOP_ENV_GET ||
           op == VOP_REMEMBER || op == VOP_UNIT_ADD ||   // 全语义记忆写 / 单位字段增量写（留痕 ⇒ 回执强制）
           op == VOP_SENSE_OVERWRITE ||   // 感知条目原地覆盖（留痕 ⇒ 回执强制）
           op == VOP_PIPE_SET ||   // 管道全量写（留痕 ⇒ 回执强制）
           op == VOP_INSTR_CTL ||   // 开关/清零（写全局计数表 ⇒ 回执强制）
           op == VOP_FILE_READ || op == VOP_FILE_WRITE ||   // 写本单位 text 记忆（与 str_read 同款判据）
           op == VOP_POOL_PUT ||   // 写公共工作池（引擎级 KV 草稿·状态变更 ⇒ 回执须可导出）
           op == VOP_STR_ST ||   // 寄存器 → 概念记忆（写本单位 text 记忆·同 str_cat 判据）
           op == VOP_ONCE ||   // 引擎级一次性门（写静态键集·状态变更 ⇒ 回执须可导出）
           op == VOP_CODE_READ ||   // 写本单位 text 记忆（同款判据）
           op == VOP_PROC_RUN;   // 外部进程（副作用在宿主机）
}
// 组装连接算子 = A 类里既不依赖单位记忆、也不依赖随机源的那几个。
// 认知层组装产物的 ops 只从这里取（算子名单唯一真源 = g_vm_ops，此处不另立名单）。
// 排除判据：prob = 随机源 · now = 时间源；cond / while / stop = 控制流不做连接；
// write_mem / scale_mem / measure / measure_align = 读写单位记忆；
// str_* / write_named / prim_dump / self_path / env_get = 写本单位记忆或读外部配置（不属连接算子）。
void vm_asm_ops(std::vector<std::string>& out) {
    out.clear();
    std::vector<std::pair<int, std::string>> hit;
    for (const auto& kv : g_vm_ops) {
        int op = kv.second;
        if (!vm_op_aclass(op)) continue;
        if (op == VOP_PROB || op == VOP_COND) continue;
        if (op == VOP_WRITE_MEM || op == VOP_SCALE_MEM || op == VOP_MEASURE || op == VOP_MEASURE_ALIGN) continue;
        if (op == VOP_STR_CAT || op == VOP_STR_SUB || op == VOP_STR_READ || op == VOP_STR_ORD ||
            op == VOP_STR_NUM || op == VOP_WRITE_NAMED) continue;
        if (op == VOP_WHILE || op == VOP_STOP) continue;   // 控制流不做连接
        if (op == VOP_PRIM_DUMP || op == VOP_SELF_PATH || op == VOP_ENV_GET) continue;   // 写本单位记忆 / 读外部配置
        if (op == VOP_NOW) continue;   // 时间源（与随机源同款·非确定性）
        if (op == VOP_RAND_VAL) continue;   // 随机源（与 prob 同款）
        if (op == VOP_STR_LEN || op == VOP_MEM_COUNT) continue;   // 读单位记忆（与 measure 同款）
        if (op == VOP_FILE_READ || op == VOP_FILE_WRITE) continue;   // 文件读写（外部 IO·不做连接）
        if (op == VOP_CODE_READ) continue;   // 读本单位 code_mem + 写本单位 text 记忆 ⇒ 不做连接
        if (op == VOP_CALL) continue;   // 调用不做连接（连接算子 = 单步无副作用的值变换）
        if (op == VOP_IF || op == VOP_STR_SLICE || op == VOP_STR_EQ || op == VOP_STR_CHR || op == VOP_STR_FIND ||
            op == VOP_STR_LD || op == VOP_STR_ST || op == VOP_STR_ESC ||
            op == VOP_POOL_PUT || op == VOP_POOL_GET || op == VOP_ONCE) continue;   // 编译器指令集/工作池/一次性门·不做连接（演化组合面按需开放）
        hit.push_back({op, kv.first});
    }
    std::sort(hit.begin(), hit.end());   // 按算子表声明序输出 ⇒ 跨进程同名同序
    for (const auto& h : hit) out.push_back(h.second);
}
// 自写闭环暂存（rules_apply 代末·循环外结算应用——不在 g_rules 迭代中重建·防迭代器失效）
static bool g_prim_staged = false; static std::string g_prim_staged_key, g_prim_staged_payload;
static bool g_rule_staged = false; static std::string g_rule_staged_payload;
static std::unordered_map<std::string, std::string> g_written_hash;   // 哈希脏检（内容未变不写）
static int g_last_selfwrite_gen = -99;                                // 代冷却（同代最多一次自写）
// PRIM 自写跨代冷却（同 key 20 代内不重复落盘——防每代热重载风暴）
static std::unordered_map<std::string, int> g_prim_last_gen;
static bool prim_write_allow(const std::string& key, int gen) {
    auto it = g_prim_last_gen.find(key);
    if (it == g_prim_last_gen.end()) return true;
    return (gen - it->second) >= 20;
}
static void prim_write_note(const std::string& key, int gen) { g_prim_last_gen[key] = gen; }
// 自写拒绝日志收敛（进程级首条详情 + 每代汇总——常态零详情·异常首现有现场）
static long long g_selfwrite_rej = 0; static bool g_selfwrite_rej_detail = false;
static void selfwrite_rej_log(const std::string& msg, int gen) {
    g_selfwrite_rej++;
    if (!g_selfwrite_rej_detail) { g_selfwrite_rej_detail = true; fprintf(stderr, "[selfwrite] gen=%d %s (后续拒绝仅汇总)\n", gen, msg.c_str()); }
}
// 原语定义层：原语 = 数据（primitives.json）
// 语义：文件存在且解析成功 → 文件是唯一权威（缺 key → 引用它的规则条目被拒）；缺文件/解析失败 → 内置 14 原语默认表兜底（不崩溃）
// 坏定义（scope 非法/参数类型非法/非对象/坏算子）→ 拒绝该原语 + 日志（key 整体移除 → 引用它的规则条目被拒 = 可观测行为变化）
static std::map<std::string, PrimDef> g_primitives;
static int g_duy_gen = 0;   // 独语机世代（prim 表任何变更即 ++·RuleStep 缓存按此在代首 pass 刷新）
static bool g_duy_armed = false;   // 武装门（duy/duy_vm.armed 存在 = 特化编译启用·缺失 = 全解释）
static void duy_arm_gate();  // 武装门读取（定义于 prim_count 后）
static void duy_measure_cache_clear();   // 概念步缓存清钩子（定义于宿主边界块）
// 'a' 概念步缓存（键 = 特化函数内 in.arr 稳定地址·刷新期串行写·运行期并行只读·世代拍点清）
static std::unordered_map<const std::vector<std::string>*, VmStep> duy_h_measure_cache;
static void duy_measure_cache_clear() { duy_h_measure_cache.clear(); }
std::atomic<long long> g_prim_exec_count{0};   // 观测：vm_exec 真执行次数（规则执行在单位并行段·必须原子）
static std::atomic<long long> g_instr_on_cell{0};   // 指令检测开关（instr 命令控制·关 = vm_run_seq 零计数开销）
static std::atomic<long long> g_instr_count_cell[64];   // 指令检测计数表（下标 = VmOp 枚举值·容量 64 = 编译期结构）
std::atomic<long long> g_instr_on{0};
std::atomic<long long>* g_instr_count = g_instr_count_cell;

// 规则 step 字段 → 类型（'n'num/'s'str/'a'str数组/'e'expr·0=未知字段）
char step_field_type(const std::string& f) {
    if (f == "concept" || f == "var" || f == "boost_var" || f == "trig_out" || f == "target") return 's';
    if (f == "skel_file" || f == "skel_text") return 's';   // SKEL_GEN 骨架生成声明槽（显式扩展·非任意字段）
    if (f == "val" || f == "decay" || f == "ratio" || f == "coef" || f == "cap" || f == "radius" || f == "every") return 'n';   // 与 rule_num 映射对齐（ext_log/rotate 不列入数值字段，避免引用链断裂时静默取 0）
    if (f == "concepts" || f == "source") return 'a';
    if (f == "val_expr" || f == "prob" || f == "cond" || f == "base" || f == "gain" || f == "scale" || f == "rate" || f == "threshold") return 'e';
    return 0;
}

// ⚠ 维护纪律：原语 params / 模板槽 / 本类型表 / `brain_saves/primitives.json`
//   **四处锁步**。删任一处之前必须全树查三件事：
//   ① 现役 `brain_rules.json` 里有没有规则以该字段为**步骤键**（步骤键受 schema 校验 ⇒ 违反即整条规则 skip）；
//   ② 运行期缓存 `primitives.json` 里有没有声明（`param_type` 查的是它，不是源码）；
//   ③ 别处有没有读取该值。

// 单条原语定义解析校验（load_primitives 与 write_prim 算子共用）
// aclass_only=true → steps 只许 A 类算子（引擎自写边界·安全红线）
// 算子序列解析（原语顶层与循环体 body 共用同一份校验·body 递归下去）
// total = 静态步数累计（循环体递归计入——只约束体积；循环跑多少轮由 until 决定，不在此限）
// in_loop = 当前是否在循环体内（stop 只能出现在循环体内：循环体外没有可退出的层）
static bool prim_parse_steps(const Json* st, std::vector<VmTplStep>& out, int& total, bool aclass_only, bool in_loop, std::string& err) {
    if (!st) return true;
    if (st->t != Json::ARR) { err = "steps 非法（须数组）"; return false; }
    for (auto& sj : st->arr) {
        if (sj.t != Json::OBJ) { err = "steps 含非对象"; return false; }
        const Json* op = sj.get("op");
        if (!op || op->t != Json::STR || !g_vm_ops.count(op->str)) { err = "steps 含未知算子 '" + std::string(op ? op->str.c_str() : "?") + "'"; return false; }
        int opid = g_vm_ops.at(op->str);
        if (aclass_only && !vm_op_aclass(opid) && op->str != "write_prim" && op->str != "write_rule") {
            // 元级豁免：write_prim/write_rule 只动原语/规则表（装入物仍过本闸·无新能力面）——自举必需（编译器须能自安装）。
            // 真外部副作用（file_write/http_req/proc_run/mem_exec）红线不变。
            err = "steps 含 B 类算子 '" + op->str + "'（引擎自写禁用外部副作用·安全红线）"; return false; }
        if (opid == VOP_STOP && !in_loop) { err = "stop 只能出现在循环体内（循环体外没有可退出的层）"; return false; }
        const Json* bd = sj.get("body");
        if (bd && opid != VOP_WHILE && opid != VOP_IF && opid != VOP_UNIT_FOREACH) { err = "只有 while/if/unit_foreach 能带循环体 body（算子 '" + op->str + "' 不行）"; return false; }
        VmTplStep ts; ts.op = op->str;
        bool has_until = false;
        for (auto& kv2 : sj.obj) {
            if (kv2.first == "op" || kv2.first == "body") continue;
            VmTplField tf; tf.k = kv2.first;
            if (kv2.second.t == Json::NUM) {
                tf.num = kv2.second.num; tf.is_num = true;
                char b[64];   // NUM 双向兼容：数值字段同步落字符串形（bind_str 通道可见·整 %lld 小数 %.6g）
                long long ll = (long long)kv2.second.num;
                if ((double)ll == kv2.second.num) snprintf(b, sizeof b, "%lld", ll); else snprintf(b, sizeof b, "%.6g", kv2.second.num);
                tf.s = b;
            }
            else if (kv2.second.t == Json::STR) { tf.s = kv2.second.str; if (tf.k == "until" && !tf.s.empty()) has_until = true; }
            else { err = "steps 字段 '" + kv2.first + "' 类型非法"; return false; }
            ts.f.push_back(std::move(tf));
        }
        if (opid == VOP_WHILE) {
            if (!bd || bd->t != Json::ARR || bd->arr.empty()) { err = "while 必须带非空循环体 body"; return false; }
            if (!has_until) { err = "while 必须声明 until（停止条件）——循环必须说清怎么结束"; return false; }
        }
        if (++total > VM_MAX_STEPS) { err = "steps 总数超限（循环体递归计入·≤" + std::to_string(VM_MAX_STEPS) + " 步）"; return false; }
        out.push_back(std::move(ts));
        if (bd && !prim_parse_steps(bd, out.back().body, total, aclass_only, true, err)) return false;
    }
    return true;
}
bool prim_parse_def(const std::string& key, const Json& pj, PrimDef& d, std::string& err, bool aclass_only) {
    if (pj.t != Json::OBJ) { err = "非对象"; return false; }
    const Json* sc = pj.get("scope");
    if (!sc || sc->t != Json::STR || (sc->str != "per_unit" && sc->str != "per_gen")) { err = "scope 非法（须 per_unit/per_gen）"; return false; }
    d.key = key; d.per_unit = (sc->str == "per_unit");
    { const Json* ph = pj.get("phase"); if (ph && ph->t == Json::STR && ph->str == "pre_rules") d.pre_rules = true; }   // phase 锚点
    { const Json* pr = pj.get("precision"); if (pr && pr->t == Json::STR && !pr->str.empty()) d.precision = atoi(pr->str.c_str()); }   // 精度契约（影子对拍容差源）
    const Json* de = pj.get("desc");
    if (de && de->t == Json::STR) d.desc = de->str;
    // 执行时态（prim_run·声明即调度）：unit=每单位每代（缺省）·once=引擎级一次·everyN=周期 N（粘连数字·首到单位执行）。
    const Json* rn = pj.get("run");
    if (rn) {
        if (rn->t != Json::STR) { err = "run 非字符串"; return false; }
        if (rn->str == "once") d.run_mode = RUN_ONCE;
        else if (rn->str.rfind("every", 0) == 0) {
            d.run_mode = RUN_EVERY;
            d.run_every = atoi(rn->str.c_str() + 5);
            if (d.run_every <= 0) { err = "run every 周期非法（须正整数·如 every500）"; return false; }
        }
        else if (rn->str != "unit") { err = "run 非法（unit/once/everyN）"; return false; }
    }
    // 返回值：必须指向本原语里确实会出现的变量（steps 的 out 或形参名），否则声明了个取不到的东西，
    // 违反「危险操作必须有回执」。空 = 无返回值（不是返回 0）。
    const Json* rt = pj.get("ret");
    if (rt) {
        if (rt->t != Json::STR) { err = "ret 非字符串"; return false; }
        d.ret = rt->str;
    }
    const Json* pa = pj.get("params");
    if (pa) {
        if (pa->t != Json::OBJ) { err = "params 非对象"; return false; }
        for (auto& pp : pa->obj) {
            char t = 0;
            if (pp.second.t == Json::STR) {
                const std::string& ts = pp.second.str;
                if (ts == "num") t = 'n'; else if (ts == "str") t = 's'; else if (ts == "arr") t = 'a'; else if (ts == "expr") t = 'e';
            }
            if (!t || pp.first.empty()) { err = "参数 '" + pp.first + "' 类型非法"; return false; }
            d.params.push_back({pp.first, t});
        }
    }
    const Json* st = pj.get("steps");
    int n_steps = 0;
    if (!prim_parse_steps(st, d.steps, n_steps, aclass_only, false, err)) return false;
    // 树建完后再递归扫（此时不再 push_back ⇒ 指针安全）：写类步清单 + 全部 out 名（循环体一并计入）
    std::vector<const VmTplStep*> wstep, lstep;
    std::vector<std::string> outs;
    bool has_http = false;
    auto scan_all = [&](auto&& self, const std::vector<VmTplStep>& steps) -> void {
        for (const auto& s : steps) {
            if (vm_op_wclass(g_vm_ops.at(s.op))) wstep.push_back(&s);
            if (g_vm_ops.at(s.op) == VOP_HTTP_REQ) has_http = true;
            if (g_vm_ops.at(s.op) == VOP_WHILE) lstep.push_back(&s);
            for (const auto& f : s.f) if ((f.k == "out" || f.k == "n_out") && !f.is_num) outs.push_back(f.s);
            self(self, s.body);
        }
    };
    scan_all(scan_all, d.steps);
    if (has_http && !d.per_unit) { err = "http_req 仅限 per_unit 原语（写单位记忆·per_gen 无单位上下文）"; return false; }

    // ret 有效性：须是本原语里会出现的变量——steps 的 out（VM 局部／单位变量）或形参名。
    // 声明一个取不到的变量 = 假回执，比不声明更糟（危险操作看起来有返回值，实际永远 has=false）。
    if (!d.ret.empty()) {
        std::string bare = (!d.ret.empty() && d.ret[0] == '$') ? d.ret.substr(1) : d.ret;
        bool found = false;
        for (const auto& o : outs) if (o == d.ret || o == bare) found = true;
        for (const auto& p : d.params) if (p.first == bare) found = true;
        if (!found) { err = "ret 指向的变量 '" + d.ret + "' 不在本原语的 out 或形参里"; return false; }
        // 写类强制：回执必须落在某个写类步（或循环步）的 out 上。
        // 回执槽是 '_' 局部时随本次执行上下文蒸发，不被 ret 导出就等于没有回执；
        // 落在形参上也不算——那是调用方传进来的入参，不是这次作用出来的结果。
        // 循环步与写类步并列：`while` 的 out = 迭代次数，同样是「这次作用出来的量」，
        // 允许它当回执导出（一个原语只有一个 ret ⇒ 导出迭代次数就导不出写值，是取舍不是漏洞）。
        if (!wstep.empty()) {
            bool on_w = false;
            for (const auto* ps : wstep)
                for (const auto& f : ps->f) if ((f.k == "out" || f.k == "n_out") && !f.is_num && (f.s == d.ret || f.s == bare)) on_w = true;
            for (const auto* ps : lstep)
                for (const auto& f : ps->f) if (f.k == "out" && !f.is_num && (f.s == d.ret || f.s == bare)) on_w = true;
            if (!on_w) {
                // 1/0 归约放宽（返回值契约 ret = 真/假）：ret 槽由 eval_expr 归约产出且归约式引用了某写类步的
                // 回执槽 ⇒ 回执经布尔归约传导导出（信息值留中间槽·成败归约到 ret）。
                for (const auto& stp : d.steps) {
                    std::string sret, ssrc;
                    for (const auto& f : stp.f) {
                        if (f.k == "out" && !f.is_num && (f.s == d.ret || f.s == bare)) sret = f.s;
                        if (f.k == "src" && !f.is_num) ssrc = f.s;
                    }
                    if (sret.empty() || stp.op != "eval_expr") continue;
                    for (const auto* ps : wstep)
                        for (const auto& f : ps->f)
                            if ((f.k == "out" || f.k == "n_out") && !f.is_num && f.s.size() > 1 && ssrc.find(f.s) != std::string::npos) on_w = true;
                }
            }
            if (!on_w) { err = "含写类算子但 ret '" + d.ret + "' 未落在写类步/循环步的回执槽 out 上（危险操作的回执必须可导出）"; return false; }
        }
    } else if (!wstep.empty()) {
        err = "含写类算子但未声明 ret（危险操作必须有可导出的回执）"; return false;
    }
    return true;
}

// 原语表缓冲解析安装（load_primitives 与生态恢复 cache_guard_apply_prim 共用）
// 结构失败（parse fail / 无 primitives{}）返回 false；逐 key 校验拒绝仅计数（文件 = 唯一权威语义不变）
bool prim_install_buf(const std::string& buf, int& n_ok_out, int& n_bad_out) {
    Json j = jparse(buf);
    if (j.t != Json::OBJ) return false;
    const Json* ps = j.get("primitives");
    if (!ps || ps->t != Json::OBJ) return false;
    g_primitives.clear();
    int n_ok = 0, n_bad = 0;
    for (auto& kv : ps->obj) {
        const std::string& key = kv.first;
        PrimDef d;
        std::string perr;
        if (!prim_parse_def(key, kv.second, d, perr, false)) { n_bad++; fprintf(stderr, "[prim] [%s] %s - 拒绝\n", key.c_str(), perr.c_str()); continue; }
        g_primitives[key] = std::move(d);
        n_ok++;
    }
    n_ok_out = n_ok; n_bad_out = n_bad;
    // 独语超级算子权威装载（components.duy）：.duy = 超级算子唯一源——JSON 先装
    // （含产物条目 compiled_*/EV_EXT/SENSE_SELF + boot_load 特例）→ .duy 逐组件校验后覆盖
    // 同名条目；校验拒绝 → JSON 残留条目兜底在役（渐进降级·不空转）。
    { int _rj = 0; std::string _e;
      int _n = duy_load_authoritative(_rj, _e);
      if (_n < 0) fprintf(stderr, "[duy] 无 components.duy（纯 JSON 兼容态）\n");
      else if (!_e.empty()) fprintf(stderr, "[duy] 解析失败: %s（本 boot 纯 JSON）\n", _e.c_str());
    }
    return true;
}

static bool file_path_allow(const std::string& name, bool for_write, std::string& out);   // 前向声明（refactor_apply 用·定义在后）

bool refactor_apply(const std::string& file, const std::string& text, int gen, const std::string& render,
                    const std::string& semantic, const std::string& cases_in, std::string& key_out, std::string& err) {
    // 重构链命令执行体（refactor 命令·一条命令闭环）：声明 → 白名单校验 → 原子写
    // → load_primitives 重载（once_fired_reset·新件在役）——完成声明 = 返回写入字节数
    // render/semantic 非空 → 同步追加 VERIFY_LIB 候选批（brain_ready/algo.json pending·
    //   formula_verify 每代验算·vs sig_math_lib 基准 → 等价 verified 入库——验证复用通路）
    // 两模式（原地替换优先、不引入并列版本）：text 的 key 已存在于目标文件 = **原地段替换**
    //   （--update·改进合并进原段·无并列版本）；不存在 = 新建（gen_ 前缀强制·生成件纪律）
    std::string p;
    if (file.empty() || text.empty()) { err = "refactor 需 file+text"; return false; }
    if (!file_path_allow(file, true, p)) { err = "refactor 路径未授权（file_paths 白名单）"; return false; }
    // 提取 text 的组件 key（首个 prim_key 行）
    std::string new_key;
    {
        size_t pk = text.find("prim_key");
        if (pk == std::string::npos) { err = "refactor text 缺 prim_key 声明"; return false; }
        size_t vs = pk + 8, ve = vs;
        while (vs < text.size() && text[vs] == ' ') vs++;   // 跳过 prim_key 后空格
        ve = vs;
        while (ve < text.size() && (isalnum((unsigned char)text[ve]) || text[ve] == '_')) ve++;
        new_key = text.substr(vs, ve - vs);
        if (new_key.empty()) { err = "refactor prim_key 空"; return false; }
    }
    // 防御①：text 必须**恰好含 1 个组件**。
    // 成因：多组件文本整体喂入时，new_key 只取首个 key ⇒ update 模式用「多组件文本」替换「单个组件段」
    //   ⇒ 目标文件当场复制出 N-1 份重复声明，且每次重复调用再复制一遍。
    {
        int nkey = 0; size_t pos = 0;
        while (pos < text.size()) {
            size_t kp = text.find("prim_key ", pos);
            if (kp == std::string::npos) break;
            if (kp == 0 || text[kp - 1] == '\n') nkey++;   // 行首锚（注释行 "# prim_key x" 不计）
            pos = kp + 9;
        }
        if (nkey != 1) {
            err = "refactor text 必须恰好含 1 个组件（实测 " + std::to_string(nkey)
                + " 个 prim_key）——多组件请逐个喂入（整体喂入会造成文件内重复声明）";
            return false;
        }
    }
    std::string existing;
    bool have = read_file_all(p, existing);
    // 键定位：行首锚 + 键尾分隔校验——裸 find("prim_key gen_pa") 会命中
    // "prim_key gen_pab" 前缀 → 错误判定 update 模式并吞掉整段（gen_pab 段会被静默替换）
    auto find_key_line = [&](const std::string& hay, const std::string& key) -> size_t {
        size_t pos = 0;
        while ((pos = hay.find("prim_key " + key, pos)) != std::string::npos) {
            bool line_start = (pos == 0 || hay[pos - 1] == '\n');
            size_t e = pos + 9 + key.size();
            bool key_end = (e >= hay.size()) || hay[e] == '\n' || hay[e] == ' ' || hay[e] == '\t' || hay[e] == '\r';
            if (line_start && key_end) return pos;
            pos = e;
        }
        return std::string::npos;
    };
    bool is_update = have && find_key_line(existing, new_key) != std::string::npos;
    if (!is_update && file.substr(file.find_last_of('/') + 1).rfind("gen_", 0) != 0) {
        // 新建模式才强制 gen_ 前缀（更新既有组件 = 原地替换·框架件合法）
        err = "refactor 新建产出必须 gen_ 前缀（更新模式自动生效：目标文件已含同 key 组件段）";
        return false;
    }
    std::string payload;
    if (is_update) {
        // 原地段替换：旧段（prim_key new_key 行首 → 下一个 prim_key 行首/文件尾）→ text
        size_t seg0 = find_key_line(existing, new_key);
        size_t seg1 = existing.find("\nprim_key ", seg0 + 1);
        if (seg1 == std::string::npos) seg1 = existing.size(); else seg1 += 1;   // 下一段行首
        payload = existing.substr(0, seg0) + text + "\n" + existing.substr(seg1);
    } else {
        // 追加（新建·现行为）
        payload = (have && !existing.empty() && existing.back() == '\n') ? existing + text + "\n"
               : (have ? existing + "\n" + text + "\n" : text + "\n");
    }
    // 防御②：写后去重校验（行首锚 + 键尾分隔·与 find_key_line 同判据）——保证目标文件在本次写入后
    //   new_key 恰好 1 份。存量脏数据（既有 refactor 残留）不会被本分支放过：重复数 ≠1 即拒绝落盘
    //   （宁可不写也不再造重复——存量重复请先清理重复段再喂，或直接用 refactor --update 单组件对齐）
    {
        int cnt = 0; size_t pq = 0;
        while ((pq = payload.find("prim_key " + new_key, pq)) != std::string::npos) {
            bool ls = (pq == 0 || payload[pq - 1] == '\n');
            size_t e = pq + 9 + new_key.size();
            bool ke = (e >= payload.size()) || payload[e] == '\n' || payload[e] == ' ' || payload[e] == '\t' || payload[e] == '\r';
            if (ls && ke) cnt++;
            pq = e;
        }
        if (cnt != 1) {
            err = "refactor 写后去重校验失败：目标文件将含 " + std::to_string(cnt) + " 份 " + new_key
                + "（存量重复需先清理再喂）";
            return false;
        }
    }
    if (!atomic_write_path(p, payload)) { err = "refactor 原子写失败: " + p; return false; }
    if (!render.empty()) {
        if (!algo_candidate_add(render, semantic, gen, err)) return false;   // 验证复用通路（VERIFY_LIB 候选批）
    }
    load_primitives(g_prim_path);   // 重载（once_fired_reset 内含·新件在役）
    key_out = new_key;              // 组件 key 输出（回执层 cases 验收定位形参序用）
    // 锚点库持久化（判分通路）：cases 非空 → 写 <file 同名>.cases.tsv（随组件文件——dmut 变异
    //   判分读它作 fitness 判据·框架件锚点 = 回归保护基线）——--update 同步更新（锚点即组件契约的一部分）
    // 路径从 file 参数直接推导（同目录同基名·正斜杠形态与白名单路由一致——cp 经 file_path_allow
    //   展开后含 root 前缀·分隔符形态不定 ⇒ 不能用它反推目录）
    // 适用面：gen_ 件与框架件通用（框架组件锚点 = 回归保护·确定性组件适用；
    //   状态依赖组件非确定输出走 fingerprint 对照不走 cases）
    // ⚠ 条件按 file（.duy 文件）——new_key 是组件 key（如 ROMAN_TO_INT）不带路径
    if (!cases_in.empty() && file.rfind(".duy") != std::string::npos) {
        std::string cpath = file.substr(0, file.rfind(".duy")) + ".cases.tsv";
        std::string cp;
        if (file_path_allow(cpath, true, cp)) {
            std::string cold;
            std::string ctext = "# key=" + new_key + "\n" + cases_in;   // 首行 key（dmut 变异判分定位形参序）
            if (!read_file_all(cp, cold) || cold != ctext)   // 内容变了才写（原子写幂等）
                if (!atomic_write_path(cp, ctext)) fprintf(stderr, "[refactor] cases 持久化失败: %s\n", cp.c_str());
        }
    }
    return true;
}

// 只读 adv_lib.json·CK 校验不过即视为不可用
static std::string advlib_cache_text_from_file(const char* cid) {
    std::string raw = mem_read("/adv_lib.json");
    if (raw.empty()) return "";
    Json j = jparse(raw);
    if (j.t != Json::OBJ) return "";
    const Json* cs = j.get("caches");
    if (!cs || cs->t != Json::OBJ) return "";
    const Json* ce = cs->get(cid);
    if (!ce || ce->t != Json::OBJ) return "";
    const Json* tx = ce->get("text");
    const Json* ck = ce->get("ck");
    if (!tx || tx->t != Json::STR || !ck || ck->t != Json::STR || tx->str.empty()) return "";
    if (fnv1a_hex(tx->str) != ck->str) return "";   // CK 不符 = 缓存不可用（不据以保留）
    return tx->str;
}

void load_primitives(const std::string& path) {
    g_prim_path = path;   // 记录装载路径（自写闭环代末落盘/重载用）
    once_fired_reset();   // 声明变更时重置（reload 后 once 组件重跑一次·写入新烘焙内容）
    g_duy_gen++;          // prim 表重载 ⇒ 独语机缓存世代失效（代首 pass 重查·自写热重载同门）
    duy_measure_cache_clear();   // 旧世代概念步缓存键（旧特化函数内地址）随之失效·清防无界增长/地址复用串味
    // 兜底基线 = duy/ 框架装载（.duy = 唯一静态源·C++ 内置表不再作为权威源）——JSON 缺失/损坏时框架 17 组件在役
    g_primitives.clear();
    { int _rj = 0; std::string _e;
      int _bn = duy_load_authoritative(_rj, _e);
      if (_bn > 0) fprintf(stderr, "[prim] 兜底基线 = duy/ 框架 %d 组件\n", _bn);
    }
    std::string buf;
    if (!read_file_all(path, buf)) {
        // 缺失 = 武装（生态有缓存则下代恢复全量原语·无则内置表 + 低频复查）
        fprintf(stderr, "[prim] no %s - duy/ 框架基线 + cache recovery armed\n", path.c_str());
        g_cache_guard_prim.armed = true; g_cache_guard_prim.dirty = false; g_cache_guard_prim.next_try_gen = 0; g_cache_guard_prim.fail_logged = false; g_cache_guard_prim.last_n = 0;
        crash_note("LOAD prims=NOFILE armed");   // 黑匣子
        duy_arm_gate();
        return;
    }
    int n_ok = 0, n_bad = 0;
    if (!prim_install_buf(buf, n_ok, n_bad)) {
        // 结构损坏 = 武装（生态恢复·不再静默降级内置表）
        fprintf(stderr, "[prim] load fail from %s - duy/ 框架基线 + cache recovery armed\n", path.c_str());
        g_cache_guard_prim.armed = true; g_cache_guard_prim.dirty = false; g_cache_guard_prim.next_try_gen = 0; g_cache_guard_prim.fail_logged = false; g_cache_guard_prim.last_n = 0;
        crash_note("LOAD prims=FAIL armed");   // 黑匣子
        duy_arm_gate();
        return;
    }
    fprintf(stderr, "[prim] loaded %d primitives from %s (%d bad)\n", n_ok, path.c_str(), n_bad);
    // 降级自举：文件可解析但条数低于内置基线 = 降级载荷（截断/损坏）
    // → 缓存自举：记忆库缓存（健康原文）原子写回文件并改以缓存为装载源 → 本 boot 即恢复健康
    // （rules 依赖原语表·连带正常）。无健康缓存（已清/损坏）= 操作者放弃缓存权威（逃生口：
    // 有意缩减/还原前先清缓存）→ 文件照常装载（降级运行·上报偏差·等人工还原）。
    {
        int _builtin_n = duy_framework_count();   // 降级基线 = duy/ 框架组件数（.duy 唯一源）
        if (_builtin_n > 0 && n_ok < _builtin_n) {
            std::string _keep = advlib_cache_text_from_file(g_cache_guard_prim.cid);
            int _kn = 0, _kb = 0;
            // 预检健康（数条目·不装）：<17 的缓存不算健康（逃生口重建的低基线缓存不可触发自举）
            // 先验后装——prim_install_buf 有清空重装副作用，不可在未确认健康前执行
            int _kcn = 0;
            if (!_keep.empty()) {
                Json _kj = jparse(_keep);
                const Json* _ko = (_kj.t == Json::OBJ) ? _kj.get("primitives") : nullptr;
                if (_ko && _ko->t == Json::OBJ) _kcn = (int)_ko->obj.size();
            }
            if (_kcn >= _builtin_n && prim_install_buf(_keep, _kn, _kb)) {
                if (atomic_write_path(path, _keep))
                    fprintf(stderr, "[prim] 缓存自举：文件 %d 条 < 基线 %d → 缓存 %d 条写回 %s\n", n_ok, _builtin_n, _kn, path.c_str());
                else
                    fprintf(stderr, "[prim] 缓存自举：写回失败 %s → 本 boot 以缓存 %d 条运行\n", path.c_str(), _kn);
                buf = _keep;          // 装载源切换为缓存原文（自愈·prim_install_buf 已清空重装 g_primitives）
                n_ok = _kn; n_bad = _kb;
            } else {
                fprintf(stderr, "[prim] 无健康缓存可自举（已清缓存或缓存损坏）→ 文件 %d 条照常装载\n", n_ok);
            }
        }
    }
    g_cache_guard_prim.src = buf; g_cache_guard_prim.dirty = true; g_cache_guard_prim.armed = false; g_cache_guard_prim.fail_logged = false; g_cache_guard_prim.last_n = n_ok;
    g_advlib_pending = true;   // src 变更待刷记忆库
    crash_note("LOAD prims=" + std::to_string(n_ok));   // 黑匣子
    cache_guard_flush_advlib();   // 缓存内容变更 → 记忆库同步（事件驱动）
    duy_arm_gate();   // 独语执行机武装（armed 标记门·全表尝试编译·失败=解释路径）
}

const PrimDef* prim_find(const std::string& key) {
    auto it = g_primitives.find(key);
    return it == g_primitives.end() ? nullptr : &it->second;
}
bool prim_replace(const std::string& key, PrimDef&& d) {   // .duy 权威装载写点（装载器唯一写通路·写点集中可审计）
    g_primitives[key] = std::move(d);
    g_duy_gen++;   // prim 表变更 ⇒ 特化缓存世代失效（代首 pass 重编译）
    duy_measure_cache_clear();   // 旧世代概念步缓存键（旧特化函数内地址）随之失效·清防无界增长/地址复用串味
    return true;
}
int prim_count() { return (int)g_primitives.size(); }

// 武装门读取：武装开关 = duy/duy_vm.armed 文件存在（特化编译在代首刷新逐步进行·失败=该步解释）
static void duy_arm_gate() {
    std::string marker;
    g_duy_armed = read_file_all("duy/duy_vm.armed", marker);
    if (!g_duy_armed) fprintf(stderr, "[duy-vm] 未武装（缺 duy/duy_vm.armed）——全解释路径\n");
    duy_measure_cache_clear();   // 世代拍点同步（特化函数重建·缓存键地址复用防串味）
}

// 独语机缓存世代刷新（代首 pass 串行调用·每步一次 int 比较·世代变才重查/重建闭包）
void vm_step_duy_refresh(RuleStep& s, bool per_unit) {
    if (s.duy_gen == g_duy_gen) return;
    s.prim_pd = prim_find(s.op);
    s.duy_special.reset();
    // 调用点特化编译（武装门 + per_unit 门·每步一次·常量烘焙+闭包内联 = 零运行期绑定）
    if (g_duy_armed && per_unit && s.prim_pd && !s.prim_pd->steps.empty()) {
        DuyFunction sf; std::string e;
        if (duy_compile_specialized(*s.prim_pd, s, sf, e)) {
            // MEASURE 概念步预构建（串行写·运行期并行只读·键 = 特化函数内 in.arr 稳定地址）
            for (auto& in2 : sf.code) {
                if (in2.op != DOpi::CALL_HOST || in2.host != DUY_H_MEASURE || in2.arr.empty()) continue;
                VmStep v;
                v.conc_strs = in2.arr;
                v.conc_ids.assign(v.conc_strs.size(), -1);
                bool all_ok = true;
                for (size_t i = 0; i < v.conc_strs.size(); i++) {
                    uint32_t id = intern_read(v.conc_strs[i]);
                    v.conc_ids[i] = (id == INVALID_ID) ? -1 : (long long)id;
                    if (id == INVALID_ID) all_ok = false;
                }
                if (all_ok) duy_h_measure_cache[&in2.arr] = std::move(v);
            }
            s.duy_special = std::make_shared<DuyFunction>(std::move(sf));
        } else {
            fprintf(stderr, "[duy-vm] %s 特化编译失败（%s）——解释路径\n", s.op.c_str(), e.c_str());
        }
    }
    s.duy_gen = g_duy_gen;
}

int prim_list(std::vector<std::string>& out) {   // 只读遍历（dmut 语料源·声明见 brain_core.h）
    out.clear();
    out.reserve(g_primitives.size());
    for (auto& kv : g_primitives) out.push_back(kv.first);
    return (int)out.size();
}

// write_prim：校验（key 字符集/参数名/参数类型）→ 入内存 → 全量序列化落盘（""=成功·否则错误信息）
// ── 序列化真源：PrimDef → Json → pretty 文本（与数据工具 json.dump(indent=2) 同构）——
// patch 替换 / 整文件写 / 自省导出三路共用一份结构输出，两套写方格式统一，单行/多行混排不再发生。
static Json jstr(const std::string& s) { Json j; j.t = Json::STR; j.str = s; return j; }
static Json prim_steps_to_json(const std::vector<VmTplStep>& steps) {
    Json a; a.t = Json::ARR;
    for (auto& ts : steps) {
        Json st; st.t = Json::OBJ;
        st.obj.push_back({"op", jstr(ts.op)});
        for (auto& tf : ts.f) {
            Json v;
            if (tf.is_num) { v.t = Json::NUM; v.num = tf.num; }
            else v = jstr(tf.s);
            st.obj.push_back({tf.k, std::move(v)});
        }
        if (!ts.body.empty()) st.obj.push_back({"body", prim_steps_to_json(ts.body)});   // 循环体递归——漏掉 body ⇒ 自写原语落盘重载即丢循环体
        a.arr.push_back(std::move(st));
    }
    return a;
}
static Json prim_to_json(const PrimDef& pd) {
    Json j; j.t = Json::OBJ;
    j.obj.push_back({"scope", jstr(pd.per_unit ? "per_unit" : "per_gen")});
    if (pd.run_mode != RUN_UNIT)   // unit=缺省不落盘（与 desc 同款省略风格）
        j.obj.push_back({"run", jstr(pd.run_mode == RUN_ONCE ? "once" : "every" + std::to_string(pd.run_every))});
    if (!pd.ret.empty()) j.obj.push_back({"ret", jstr(pd.ret)});   // 空=无返回值⇒不落盘
    if (!pd.params.empty()) {
        Json pa; pa.t = Json::OBJ;
        for (auto& pn : pd.params) {
            const char* tn = pn.second == 'n' ? "num" : pn.second == 's' ? "str" : pn.second == 'a' ? "arr" : "expr";
            pa.obj.push_back({pn.first, jstr(tn)});
        }
        j.obj.push_back({"params", std::move(pa)});
    }
    j.obj.push_back({"steps", prim_steps_to_json(pd.steps)});
    if (!pd.desc.empty()) j.obj.push_back({"desc", jstr(pd.desc)});
    return j;
}
static std::string json_pretty(const Json& j, int depth) {
    std::string pad((size_t)depth * 2, ' '), pad1((size_t)(depth + 1) * 2, ' ');
    if (j.t == Json::OBJ) {
        if (j.obj.empty()) return "{}";
        std::string out = "{\n";
        for (size_t i = 0; i < j.obj.size(); i++) {
            if (i) out += ",\n";
            out += pad1 + "\"" + json_esc(j.obj[i].first) + "\": " + json_pretty(j.obj[i].second, depth + 1);
        }
        return out + "\n" + pad + "}";
    }
    if (j.t == Json::ARR) {
        if (j.arr.empty()) return "[]";
        std::string out = "[\n";
        for (size_t i = 0; i < j.arr.size(); i++) {
            if (i) out += ",\n";
            out += pad1 + json_pretty(j.arr[i], depth + 1);
        }
        return out + "\n" + pad + "]";
    }
    if (j.t == Json::STR) return "\"" + json_esc(j.str) + "\"";
    if (j.t == Json::NUM) { char b[64]; snprintf(b, sizeof b, "%g", j.num); return b; }
    if (j.t == Json::BOOL) return j.b ? "true" : "false";
    return "null";
}
// 单条原语定义 → pretty 文本（自省导出）
static std::string prim_ser_def(const PrimDef& pd) {
    Json j = prim_to_json(pd);
    j.obj.insert(j.obj.begin(), {"key", jstr(pd.key)});
    return json_pretty(j, 0);
}

// 重构链判别仪器（搜先于造）：q 各词（空格分）ASCII 折叠后须全部命中 key+定义文本
// （AND·ASCII 大小写不敏感·中文原样比对）。返回命中总数；out 追加前 nmax 条 (key, 定义文本)。
// 判别口径：引擎只做检索曝光，功能等价的最终判定归操作方人工确认。
static std::string ascii_lower_copy(const std::string& s) {
    std::string r(s);
    for (auto& ch : r) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    return r;
}
// 组件声明位反查（判别步的位置确认）：duy/*.duy 逐文件找行首（容忍缩进）`prim_key <key>`
// 且键尾边界为空白/行尾（防 gen_pa 误吞 gen_pab 同款前缀）→ "文件名:行号"。找不到 = JSON 兜底在役。
static std::string prim_locate(const std::string& key) {
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("duy/*.duy", &fd);
    if (h == INVALID_HANDLE_VALUE) return "";
    std::string hit;
    auto scan_file = [&](const std::string& path) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return;
        char line[4096];
        int ln = 0;
        while (hit.empty() && fgets(line, sizeof line, f)) {
            ln++;
            const char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "prim_key ", 9) != 0) continue;
            const char* k = p + 9;
            while (*k == ' ' || *k == '\t') k++;
            size_t klen = key.size();
            if (strncmp(k, key.c_str(), klen) != 0) continue;
            char nx = k[klen];
            if (nx == 0 || nx == '\n' || nx == '\r' || nx == ' ' || nx == '\t')
                hit = path.substr(4) + ":" + std::to_string(ln);   // 去 "duy/" 前缀（回执口径与 file 白名单一致）
        }
        fclose(f);
    };
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) scan_file(std::string("duy/") + fd.cFileName);
    while (hit.empty() && FindNextFileA(h, &fd)) {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        scan_file(std::string("duy/") + fd.cFileName);
    }
    FindClose(h);
    return hit;
}
int prim_search(const std::string& q, int nmax, std::vector<PrimHit>& out) {
    std::vector<std::string> toks;
    {
        std::string cur;
        for (char ch : q) {
            if (isspace((unsigned char)ch)) { if (!cur.empty()) { toks.push_back(ascii_lower_copy(cur)); cur.clear(); } }
            else cur += ch;
        }
        if (!cur.empty()) toks.push_back(ascii_lower_copy(cur));
    }
    if (toks.empty() || nmax < 0) return 0;
    int total = 0;
    for (auto& kv : g_primitives) {
        std::string hay = ascii_lower_copy(kv.first + "\n" + prim_ser_def(kv.second));
        bool hit = true;
        for (auto& t : toks) if (hay.find(t) == std::string::npos) { hit = false; break; }
        if (!hit) continue;
        total++;
        if ((int)out.size() < nmax) {
            PrimHit ph;
            ph.key = kv.first;
            ph.def = prim_ser_def(kv.second);
            ph.loc = prim_locate(kv.first);
            out.push_back(std::move(ph));
        }
    }
    return total;
}

// 系统宽字符 → UTF-8（引擎内部文本一律 UTF-8：GetCurrentDirectoryA / getenv 返回本地代码页·
// 直接落库会产出非法 UTF-8 ⇒ 一律走宽字符接口再转码）
static std::string wstr_to_utf8(const wchar_t* w, int len) {
    if (!w || len <= 0) return std::string();
    int need = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return std::string();
    std::string s((size_t)need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, &s[0], need, nullptr, nullptr);
    return s;
}

// env_get 白名单（管理面 = brain_saves/env_allow.json·仿 probe_targets 模式：缺文件 = 空白名单全拒）
static std::vector<std::string> g_env_allow;
static bool env_allow(const std::string& name) {
    for (auto& a : g_env_allow) if (a == name) return true;
    return false;
}
int load_env_allow(const std::string& path) {
    g_env_allow.clear();
    std::string buf, why;
    if (!read_file_capped(path, buf, 65536, &why)) {
        if (why == "no") fprintf(stderr, "[env] no %s - 环境变量白名单空（未授权任何键）\n", path.c_str());
        else fprintf(stderr, "[env] %s %s\n", path.c_str(), why.c_str());
        return 0;
    }
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { fprintf(stderr, "[env] parse fail\n"); return 0; }
    const Json* ks = j.get("keys");
    if (!ks || ks->t != Json::ARR) { fprintf(stderr, "[env] no keys[]\n"); return 0; }
    for (auto& kj : ks->arr) {
        if (kj.t != Json::STR || kj.str.empty()) continue;
        if (kj.str.size() > 64) { fprintf(stderr, "[env] 键名超长拒绝\n"); continue; }
        g_env_allow.push_back(kj.str);
    }
    fprintf(stderr, "[env] loaded %d keys from %s\n", (int)g_env_allow.size(), path.c_str());
    return (int)g_env_allow.size();
}

// file_read / file_write 目录白名单（管理面 = brain_saves/file_paths.json·仿 probe_targets 模式）
// 只认「白名单 root 下的相对名」：拒绝 .. 穿越、盘符、绝对路径、反斜杠——路径不能逃出授权目录
struct FileRoot { std::string path; bool write; };
static std::vector<FileRoot> g_file_roots;
static bool file_path_allow(const std::string& name, bool for_write, std::string& out) {
    out.clear();
    if (name.empty()) return false;
    if (name.find("..") != std::string::npos) return false;
    if (name.find('\\') != std::string::npos) return false;
    if (name.size() > 1 && name[1] == ':') return false;
    if (name[0] == '/') return false;
    // root 名前缀路由：name 以 "root/" 开头 = 显式选该 root（去前缀·如 duy/gen_x.duy）——SKEL_GEN 在役位/生产位分流
    for (auto& r : g_file_roots) {
        if (for_write && !r.write) continue;
        std::string rp = r.path + "/";
        if (name.rfind(rp, 0) == 0) { out = r.path + "/" + name.substr(rp.size()); return true; }
    }
    for (auto& r : g_file_roots) {
        if (for_write && !r.write) continue;
        out = r.path + "/" + name;
        return true;
    }
    return false;
}
int load_file_paths(const std::string& path) {
    g_file_roots.clear();
    std::string buf, why;
    if (!read_file_capped(path, buf, 65536, &why)) {
        if (why == "no") fprintf(stderr, "[file] no %s - 目录白名单空（未授权任何读写）\n", path.c_str());
        else fprintf(stderr, "[file] %s %s\n", path.c_str(), why.c_str());
        return 0;
    }
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { fprintf(stderr, "[file] parse fail\n"); return 0; }
    const Json* rs = j.get("roots");
    if (!rs || rs->t != Json::ARR) { fprintf(stderr, "[file] no roots[]\n"); return 0; }
    for (auto& rj : rs->arr) {
        if (rj.t != Json::OBJ) continue;
        const Json* p = rj.get("path");
        if (!p || p->t != Json::STR || p->str.empty()) continue;
        const Json* w = rj.get("write");
        g_file_roots.push_back({p->str, w && w->t == Json::NUM && w->num > 0.0});
    }
    fprintf(stderr, "[file] loaded %d roots from %s\n", (int)g_file_roots.size(), path.c_str());
    return (int)g_file_roots.size();
}

// proc_run 命令白名单（管理面 = brain_saves/proc_allow.json·仿 probe_targets 模式）
// 只认白名单里的**命令名**；命令行不经 shell（CreateProcessA 直接执行 ⇒ 无 shell 元字符注入）
static std::vector<std::string> g_proc_allow;
static bool proc_allow(const std::string& name) {
    for (auto& a : g_proc_allow) if (a == name) return true;
    return false;
}
int load_proc_allow(const std::string& path) {
    g_proc_allow.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { fprintf(stderr, "[proc] no %s - 命令白名单空（未授权任何执行）\n", path.c_str()); return 0; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz > 65536) { fclose(f); fprintf(stderr, "[proc] %s 过大 - 拒绝\n", path.c_str()); return 0; }
    std::string buf(sz, '\0'); fread(&buf[0], 1, sz, f); fclose(f);
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { fprintf(stderr, "[proc] parse fail\n"); return 0; }
    const Json* ks = j.get("cmds");
    if (!ks || ks->t != Json::ARR) { fprintf(stderr, "[proc] no cmds[]\n"); return 0; }
    for (auto& kj : ks->arr) {
        if (kj.t != Json::STR || kj.str.empty()) continue;
        if (kj.str.find('/') != std::string::npos || kj.str.find('\\') != std::string::npos) continue;   // 不认带路径分隔符
        g_proc_allow.push_back(kj.str);
    }
    fprintf(stderr, "[proc] loaded %d cmds from %s\n", (int)g_proc_allow.size(), path.c_str());
    return (int)g_proc_allow.size();
}

// 单条目序列化（缩进 4 空格·pretty 多行与 json.dump(indent=2) 同构——patch 替换后文件格式不漂移）
static void prim_ser_entry(const std::string& key, const PrimDef& pd, std::string& out) {
    out += "    \"" + json_esc(key) + "\": " + json_pretty(prim_to_json(pd), 2);
}

// 从 '{' 起括号匹配到对应的 '}'（跳过字符串内容）；失败返回 npos
static size_t prim_match_brace(const std::string& s, size_t p) {
    int depth = 0; bool in_str = false;
    for (size_t i = p; i < s.size(); i++) {
        char c = s[i];
        if (in_str) { if (c == '\\') { i++; continue; } if (c == '"') in_str = false; continue; }
        if (c == '"') { in_str = true; continue; }
        if (c == '{') depth++;
        else if (c == '}') { if (--depth == 0) return i; }
    }
    return std::string::npos;
}

// 只改写目标条目·原文件其余字节原样保留（准则：数据文件只改目标条目·不整文件重写）。
// 命中已有 key ⇒ 整块替换；未命中 ⇒ 插到 primitives 对象开头。失败返回 false 由调用方退化。
static bool prim_patch_file(const std::string& path, const PrimDef& d, std::string& out) {
    std::string buf;
    if (!read_file_all(path, buf)) return false;
    std::string entry;
    prim_ser_entry(d.key, d, entry);
    std::string pat = "\"" + d.key + "\"";
    for (size_t p = buf.find(pat); p != std::string::npos; p = buf.find(pat, p + 1)) {
        size_t q = p + pat.size();
        while (q < buf.size() && isspace((unsigned char)buf[q])) q++;
        if (q >= buf.size() || buf[q] != ':') continue;
        q++;
        while (q < buf.size() && isspace((unsigned char)buf[q])) q++;
        if (q >= buf.size() || buf[q] != '{') continue;
        size_t e = prim_match_brace(buf, q);
        if (e == std::string::npos) continue;
        buf.replace(p, e - p + 1, entry);
        out = buf;
        return true;
    }
    size_t pp = buf.find("\"primitives\"");
    if (pp == std::string::npos) return false;
    size_t ob = buf.find('{', pp);
    if (ob == std::string::npos) return false;
    size_t oe = prim_match_brace(buf, ob);
    if (oe == std::string::npos) return false;
    bool empty = true;
    for (size_t i = ob + 1; i < oe; i++) if (!isspace((unsigned char)buf[i])) { empty = false; break; }
    std::string ins = "\n" + entry;
    if (!empty) ins += ",";
    buf.insert(ob + 1, ins);
    out = buf;
    return true;
}

std::string prim_upsert_save(const std::string& path, const PrimDef& d) {
    if (d.key.empty() || d.key.size() > 64) return "key 非法（空或超 64 字符）";
    for (unsigned char c : d.key) if (!isalnum(c) && c != '_') return "key 含非法字符（仅字母数字下划线）: " + d.key;
    for (auto& p : d.params) {
        if (p.first.empty()) return "参数名为空";
        if (p.second != 'n' && p.second != 's' && p.second != 'a' && p.second != 'e')
            return "参数类型非法（须 num/str/arr/expr）: " + p.first;
    }
    g_primitives[d.key] = d;    std::string out;
    if (!prim_patch_file(path, d, out)) {
        // 退化路径：文件缺失或格式异常 ⇒ 整文件生成（此分支只在异常时走）
        out = "{\n  \"primitives\": {\n";
        bool first = true;
        for (auto& kv : g_primitives) {
            if (!first) out += ",\n";
            first = false;
            prim_ser_entry(kv.first, kv.second, out);
        }
        out += "\n  }\n}\n";
    }
    // 原子写（tmp+rename）——落盘中断不会留下截断档
    if (!atomic_write_path(path, out)) return "落盘失败: " + path;
    fprintf(stderr, "[prim] upsert '%s' -> %s (%d primitives)\n", d.key.c_str(), path.c_str(), (int)g_primitives.size());
    return "";
}
// 外部触发器状态查询（同一实现·入口共用）：名字带 "trig:" 前缀时查表，未命中 0.0f
static float trig_lookup(const std::string& name) {
    auto _it = g_trig.find(name.substr(5));
    return _it != g_trig.end() ? _it->second : 0.0f;
}
// $概念读数钩子（expr_core 世界侧注册·expr_core.h 零世界依赖）：code: 前缀查独立载体 code_mem
// （条数·单权重语义），其余查 wmem_idx 权重和（与食物权重同口径·读单位私有数据并行安全）。
// 概念未驻留 / 单位无此记忆 = 0（弱语义）。
static float expr_concept_read(const void* up, const std::string& name, int gen) {
    const Unit* u = (const Unit*)up;
    if (name.rfind("code:", 0) == 0) {
        uint32_t _cc = intern_read(name);
        float _cw = 0.0f;
        if (_cc != INVALID_ID) for (auto& cm : u->code_mem) if (cm.tag == _cc) _cw += 1.0f;
        return _cw;
    }
    uint32_t cid = intern_read(name);
    if (cid != INVALID_ID) {
        auto it = u->wmem_idx.find(cid);
        if (it != u->wmem_idx.end()) {
            float w = 0.0f;
            for (int _mi : it->second) w += u->world_mem[_mi].weight(gen);
            return w;
        }
    }
    return 0.0f;
}
// RuleEnv → ExprEnv 求值视图（expr_core 求值器零世界依赖·POD 聚合拷贝廉价）
static inline ExprEnv expr_env_of(const RuleEnv& env) {
    ExprEnv e;
    e.vars = &env.vars; e.u = env.u; e.gen = env.gen; e.alive = env.alive;
    e.ux = env.ux; e.uy = env.uy; e.level = env.level; e.align_rate = env.align_rate;
    return e;
}
// expr_core 世界钩子注册（静态初始化一次：trig/param/concept 三钩——沙箱不注册 = 引擎同口径未知符号取 0）
static struct ExprHooksInstall {
    ExprHooksInstall() {
        g_expr_hooks.trig = [](const std::string& n) -> float { return trig_lookup(n); };
        g_expr_hooks.param = [](const char* n) -> const float* { return find_param(n); };
        g_expr_hooks.concept_read = [](const void* u, const std::string& n, int g) -> float { return expr_concept_read(u, n, g); };
    }
} _expr_hooks_install;
// 栈式求值单一实现在 expr_core.h（eval_toks_impl<T, LOC>·主引擎/沙箱共用）——三入口薄桥：
struct VmCtx;   // 定义见 brain_core.h
static float vm_loc_get(const VmCtx& c, const std::string& n);
static float vm_loc_adapter(const void* c, const std::string& n) { return vm_loc_get(*(const VmCtx*)c, n); }
// 调用链用 thread_local 复用容量：递归展开时它就是"当前调用栈"，并行段每线程一份互不干扰。
float eval_toks(const std::vector<Tok>& toks, const RuleEnv& env) {
    static thread_local std::vector<std::string> chain;
    chain.clear();
    return eval_toks_impl<float>(toks, expr_env_of(env), nullptr, nullptr, &chain);
}
// double 入口——VERIFY 验算（verify_lib_eval）与 EXPR 记忆执行（VOP_MEM_EXEC）
// 走此域（常量 2^53 精确·整除判别 fmod 可靠·低频）；热路径仍走 float 入口（零接触·性能红线）
double eval_toks_d(const std::vector<Tok>& toks, const RuleEnv& env) {
    static thread_local std::vector<std::string> chain;
    chain.clear();
    return eval_toks_impl<double>(toks, expr_env_of(env), nullptr, nullptr, &chain);
}

// VM 编译与执行（微程序）
// 参数绑定表：原语 params 名 → RuleStep 字段值（schema↔struct 同一张表）
float rule_num(const RuleStep& s, const std::string& name) {
    if (name == "val") return s.val;
    if (name == "decay") return s.decay;
    if (name == "ratio") return s.ratio;
    if (name == "coef") return s.coef;
    if (name == "cap") return s.cap;
    if (name == "radius") return s.radius;
    if (name == "every") return (float)s.every;
    return 0.0f;
}
const std::string& rule_str(const RuleStep& s, const std::string& name) {
    static const std::string EMPTY;
    if (name == "concept") return s.concept_name;
    if (name == "var") return s.var;
    if (name == "boost_var") return s.boost_var;
    if (name == "trig_out") return s.trig_out;
    if (name == "target") return s.target;
    if (name == "skel_file") return s.skel_file;
    if (name == "skel_text") return s.skel_text;
    return EMPTY;
}
const std::vector<Tok>* rule_expr(const RuleStep& s, const std::string& name) {
    if (name == "val_expr") return &s.val_expr;
    if (name == "prob") return &s.prob;
    if (name == "cond") return &s.cond;
    if (name == "base") return &s.base;
    if (name == "gain") return &s.gain;
    if (name == "scale") return &s.scale;
    if (name == "rate") return &s.rate;
    if (name == "threshold") return &s.threshold;
    return nullptr;
}
const std::vector<std::string>* rule_arr(const RuleStep& s, const std::string& name) {
    if (name == "concepts") return &s.concepts;
    if (name == "source") return &s.source;
    return nullptr;
}
static bool vm_is_unit_var(const std::string& v) {
    if (v.empty()) return false;
    if (v[0] == '$') return true;
    if (v[0] == '_') return true;   // VM 局部
    if (v == "ALIVE") return false;
    return find_param(v.c_str()) == nullptr;
}
static bool vm_has_unit_var(const std::vector<Tok>& toks) {
    for (auto& t : toks) if (t.t == Tok::VAR && vm_is_unit_var(t.var)) return true;
    return false;
}
// 静态表达式中的 $param 引用替换（最长匹配参数名·未命中保留原样）
static bool vm_subst(const std::string& in, const PrimDef& pd, const RuleStep& s, std::string& out) {
    out.clear();
    size_t i = 0;
    while (i < in.size()) {
        if (in[i] != '$') { out += in[i++]; continue; }
        size_t j = i + 1;
        while (j < in.size() && (isalnum((unsigned char)in[j]) || in[j] == '_')) j++;
        std::string tok = in.substr(i + 1, j - i - 1);
        if (tok.empty()) { out += '$'; i++; continue; }
        bool hit = false;
        for (size_t len = tok.size(); len >= 1; len--) {
            std::string cand = tok.substr(0, len);
            char pt = pd.param_type(cand);
            if (pt == 'n') { char b[64]; snprintf(b, sizeof b, "%g", (double)rule_num(s, cand)); out += b; hit = true; break; }
            if (pt == 's') { out += rule_str(s, cand); hit = true; break; }
        }
        if (!hit) out += in.substr(i, j - i);
        i = j;
    }
    return true;
}
// 表达式字段编译："" 空 / "$param"(e/n/s) 绑定 / 静态表达式（$替换后 parse）
static bool vm_compile_expr(const std::string& raw, const PrimDef& pd, const RuleStep& s, std::vector<Tok>& out, std::string& err) {
    out.clear();
    if (raw.empty()) return true;
    if (raw[0] == '$') {
        size_t j = 1;
        while (j < raw.size() && (isalnum((unsigned char)raw[j]) || raw[j] == '_')) j++;
        if (j == raw.size() && j > 1) {
            std::string pn = raw.substr(1);
            if (pn[0] == '_') { out.push_back({Tok::VAR, 0, pn}); return true; }   // 纯 $ 局部槽引用（body out 产出·非形参）→ 按局部槽求值
            char pt = pd.param_type(pn);
            if (pt == 'e') { const std::vector<Tok>* pe = rule_expr(s, pn); if (pe) { out = *pe; return true; } out.clear(); return true; }
            if (pt == 'n') { out.push_back({Tok::NUM, rule_num(s, pn), ""}); return true; }
            if (pt == 's') { out.push_back({Tok::VAR, 0, rule_str(s, pn)}); return true; }
            err = "表达式字段引用了非表达式参数: " + raw;
            return false;
        }
    }
    std::string sub; vm_subst(raw, pd, s, sub);
    if (!parse_expr(sub, out)) { err = "静态表达式解析失败: " + raw; return false; }
    return true;
}
// $参数名扫描（bind_str/bind_num/bind_arr 与 write_mem 共用）：返回不含 '$' 的名字；非 $ 或名字非法 → 空串
static std::string vm_param_name(const char* raw) {
    if (!raw || raw[0] != '$') return std::string();
    size_t j = 1;
    while (raw[j] && (isalnum((unsigned char)raw[j]) || raw[j] == '_')) j++;
    if (j > 1 && !raw[j]) return std::string(raw + 1);
    return std::string();
}
// 寄存器三态绑定（str 家族 ra/rb/ro）：字段存在且非空 → 寄存器下标（0-7·运算后 &7 收敛）；缺省 -1
static int vm_reg_bind(const std::vector<VmTplField>& fl, const char* k) {
    for (auto& f : fl) if (f.k == k && !f.s.empty()) return atoi(f.s.c_str());
    return -1;
}

// 单位字段白名单（协议边界·unit_get/unit_add 编译期校验）：只读 7 字段·可写仅 energy
//（mech_pipe 养分分配唯一写字段——level/synapse 成长归 synapse_growth·坐标归 act 决策·不可经算子直写）
static bool unit_field_allowed(const std::string& f, bool write) {
    if (write) return f == "energy";
    return f == "energy" || f == "level" || f == "x" || f == "y" ||
           f == "spine" || f == "act_shares" || f == "act_conflicts" || f == "setpoint";
}
// WorldInfo 字段白名单（协议边界·world_info_get 编译期校验）——9 字段全只读（one_gen 上下文快照）
static bool wi_field_allowed(const std::string& f) {
    return f == "shortage" || f == "max_pow" || f == "nutrient" || f == "mod" ||
           f == "avg_energy" || f == "emo" || f == "conflicts" || f == "shares" || f == "macro";
}

// 模板 → 编译步骤（每规则 step 一份·load 时）
// 字符串字段绑定（steps 的字段与原语 ret 共用同一套替换——两边取到的必须是同一个名字）
static bool vm_bind_str(const PrimDef& pd, const RuleStep& s, const char* raw, std::string& dst, std::string& err) {
    if (!*raw) { dst.clear(); return true; }
    std::string pn = vm_param_name(raw);
    if (!pn.empty()) {
        if (pn[0] == '_') { dst = pn; return true; }   // 局部引用
        char pt = pd.param_type(pn);
        if (pt == 's') { dst = rule_str(s, pn); return true; }
        err = "字符串字段引用了非 str 参数: " + std::string(raw); return false;
    }
    std::string sub; vm_subst(raw, pd, s, sub); dst = sub; return true;
}
// chain = 正在展开的 call 链（顶层为 nullptr）·环检测靠它：A→B→A 在编译期就地拒绝（否则无限展开）
static bool vm_compile_seq(const PrimDef& pd, const RuleStep& s, const std::vector<VmTplStep>& tpl, std::vector<VmStep>& out, std::string& err,
                           std::vector<std::string>* chain = nullptr);   // 前向声明（while 的循环体递归回自己）
static bool vm_compile_seq(const PrimDef& pd, const RuleStep& s, const std::vector<VmTplStep>& tpl, std::vector<VmStep>& out, std::string& err,
                           std::vector<std::string>* chain) {
    out.clear();
    auto bind_str = [&](const char* raw, std::string& dst) -> bool { return vm_bind_str(pd, s, raw, dst, err); };
    auto bind_num = [&](const char* raw, float dflt, float& dst) -> bool {
        if (!*raw) { dst = dflt; return true; }
        std::string pn = vm_param_name(raw);
        if (!pn.empty()) {
            char pt = pd.param_type(pn);
            if (pt == 'n') { dst = rule_num(s, pn); return true; }
            err = "数值字段引用了非 num 参数: " + std::string(raw); return false;
        }
        std::string sub; vm_subst(raw, pd, s, sub);
        dst = (float)atof(sub.c_str()); return true;
    };
    auto bind_arr = [&](const char* raw, std::vector<std::string>& dst) -> bool {
        dst.clear();
        if (!*raw) return true;
        std::string pn = vm_param_name(raw);
        if (!pn.empty()) {
            if (pd.param_type(pn) == 'a') {
                const std::vector<std::string>* pa = rule_arr(s, pn);
                if (!pa) { err = "数组形参名无绑定槽: " + pn; return false; }   // 防御（静默空禁令）
                dst = *pa; return true;
            }
            err = "数组字段引用了非 arr 参数: " + std::string(raw); return false;
        }
        dst.push_back(raw); return true;
    };
    for (auto& t : tpl) {
        auto it = g_vm_ops.find(t.op);
        if (it == g_vm_ops.end()) { err = "未知算子: " + t.op; return false; }
        VmStep v; v.op = it->second;
        auto fs = [&](const char* k) -> const char* {
            static const char* EMPTY = "";
            for (auto& f : t.f) if (f.k == k) return f.s.c_str();
            return EMPTY;
        };
        // 数值字段：模板静态 NUM 或 $param 引用（fs 只走字符串·数值字段需按字段类型分派）
        auto ff = [&](const char* k) -> const VmTplField* {
            for (auto& f : t.f) if (f.k == k) return &f;
            return nullptr;
        };
        auto bind_numf = [&](const char* k, float dflt, float& dst) -> bool {
            const VmTplField* f = ff(k);
            if (!f) { dst = dflt; return true; }
            if (f->is_num) { dst = (float)f->num; return true; }
            return bind_num(f->s.c_str(), dflt, dst);
        };
        switch (v.op) {
        case VOP_CALL: {   // 调用原语 / 程序仓程序：prim=目标 key·out=返回值槽·其余字段 = 形参名 → 调用方槽名
            if (!bind_str(fs("prim"), v.call_prim)) return false;
            if (v.call_prim.empty()) { err = "call 缺 prim（被调用的原语/程序 key）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            for (auto& f : t.f) {
                if (f.k == "op" || f.k == "prim" || f.k == "out") continue;
                v.call_args.push_back({f.k, f.s});   // 形参名 → 调用方槽名（原文·运行期按 '_' 前缀分流取值）
            }
            const PrimDef* callee = prim_find(v.call_prim);
            if (!callee) { err = "call 目标不存在: " + v.call_prim; return false; }
            if (chain) {
                for (auto& k : *chain) if (k == v.call_prim) {
                    err = "call 环: " + std::string(pd.key) + " → " + v.call_prim + "（链条上已出现）";
                    return false;
                }
            }
            std::vector<std::string> sub_chain;
            if (chain) sub_chain = *chain;
            sub_chain.push_back(v.call_prim);
            // 展开：把被调用者的 steps 编译进 v.body（装载期一次·运行期零编译开销）
            if (!vm_compile_seq(*callee, s, callee->steps, v.body, err, &sub_chain)) return false;
            v.call_ret = callee->ret;   // 返回值槽（运行期取它写回 out）
            break;
        }
        case VOP_COND:
        case VOP_PROB:
            if (!vm_compile_expr(fs("src"), pd, s, v.src, err)) return false;
            break;
        case VOP_READ_VAR:
            if (!bind_str(fs("name"), v.name)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        case VOP_WRITE_VAR:
            if (!bind_str(fs("name"), v.name)) return false;
            if (!bind_str(fs("from"), v.from)) return false;
            break;
        case VOP_RAND_VAL: {
            if (!bind_num(fs("min"), 0.0f, v.vmin)) return false;
            if (!bind_num(fs("max"), 1.0f, v.vmax)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_LEN: {
            v.ra = vm_reg_bind(t.f, "ra");
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_MEM_COUNT: {
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_CLAMP_VAR: {
            if (!bind_str(fs("var"), v.name)) return false;
            if (!bind_num(fs("min"), 0.0f, v.vmin)) return false;
            if (!bind_num(fs("max"), 1.0f, v.vmax)) return false;
            break;
        }
        case VOP_OBS_PREDICT: {   // 观测呼吸·预测学习期：src=上限阈值表达式（支持局部槽·按层算）·out=当前观测面 size
            if (!vm_compile_expr(fs("src"), pd, s, v.src, err)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_OBS_CONSOLIDATE: {   // 观测呼吸·归纳期：src=淘汰比例表达式（0..1·支持局部槽）·out=剩余 size
            if (!vm_compile_expr(fs("src"), pd, s, v.src, err)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_EVAL_EXPR: {
            if (!vm_compile_expr(fs("src"), pd, s, v.src, err)) return false;
            const char* fb = fs("fallback");
            if (!*fb) { v.has_lit = true; v.lit = 0.0f; }
            else if (fb[0] == '$') {
                size_t j = 1;
                while (fb[j] && (isalnum((unsigned char)fb[j]) || fb[j] == '_')) j++;
                if (j > 1 && !fb[j]) {
                    std::string pn = fb + 1;
                    char pt = pd.param_type(pn);
                    if (pt == 'n') { v.has_lit = true; v.lit = rule_num(s, pn); }
                    else if (pt == 's') { v.from = rule_str(s, pn); }   // 变量名 fallback（运行期读）
                    else { err = "fallback 参数类型非法: " + std::string(fb); return false; }
                } else { err = "fallback 引用非法: " + std::string(fb); return false; }
            } else {
                bool is_num = *fb != 0;
                for (const char* pch = fb; *pch; pch++)
                    if (!((*pch >= '0' && *pch <= '9') || *pch == '.' || *pch == '-' || *pch == '+' || *pch == 'e' || *pch == 'E')) { is_num = false; break; }
                if (is_num) { v.has_lit = true; v.lit = (float)atof(fb); }
                else { std::string sub; vm_subst(fb, pd, s, sub); if (!parse_expr(sub, v.src2)) { err = "fallback 表达式解析失败: " + std::string(fb); return false; } }
            }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_PARSE_EXPR: {
            // 运行期文本→Tok→执行——装载期只存文本不编译（静态解析不过的形式——函数调用等——由此算子运行期才 parse）
            if (!bind_str(fs("src"), v.src_text)) return false;
            if (bind_str(fs("from_concept"), v.out_concept) && !v.out_concept.empty()) {
                // from_concept：文本不在 src 字面量·运行期从该概念的 text 记忆读取（元循环：文本存记忆→算子变换→执行）
                v.src_text.clear();
            }
            if (v.src_text.empty() && v.out_concept.empty()) { err = "parse_expr 需 src 或 from_concept"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_CAT: {
            v.ra = vm_reg_bind(t.f, "ra");
            v.rb = vm_reg_bind(t.f, "rb");
            v.ro = vm_reg_bind(t.f, "ro");
            if (!bind_str(fs("a"), v.text_a)) return false;
            if (!bind_str(fs("b"), v.text_b)) return false;
            if (!bind_str(fs("from_a"), v.from_a)) return false;   // 记忆取指源（可选·非空覆盖同侧字面）
            if (!bind_str(fs("from_b"), v.from_b)) return false;
            if (v.ra >= 0 && !v.text_a.empty()) { err = "str_cat 的 a 与 ra 同现（A 操作数唯一：字面请写 b）"; return false; }
            if (!v.from_a.empty() && !v.text_a.empty()) { err = "str_cat 的 a 与 from_a 同现（A 操作数唯一：字面请写 b）"; return false; }
            if (v.rb >= 0 && !v.text_b.empty()) { err = "str_cat 的 b 与 rb 同现（B 操作数唯一：字面请写 a）"; return false; }
            if (!v.from_b.empty() && !v.text_b.empty()) { err = "str_cat 的 b 与 from_b 同现（B 操作数唯一：字面请写 a）"; return false; }
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty() && v.ro < 0) { err = "str_cat 需 out_concept（文本写记忆载体·寄存器版免）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_IF: {
            if (!vm_compile_expr(fs("cond"), pd, s, v.src, err)) return false;   // 谓词（>0 执行 body）
            if (!vm_compile_seq(pd, s, t.body, v.body, err, chain)) return false;   // 体递归编译（同 while）
            for (auto& b : v.body) b.unit_dep = true;   // 体不参与代级预计算（body 步骤的 pre 从未计算=恒 0）
            break;
        }
        case VOP_STR_SLICE: {
            v.ra = vm_reg_bind(t.f, "ra");
            v.ro = vm_reg_bind(t.f, "ro");
            if (!bind_str(fs("a"), v.text_a)) return false;              // 干草堆（字面·可空）
            if (!bind_str(fs("from_concept"), v.text_b)) return false;   // 干草堆（记忆）
            if (v.text_a.empty() && v.ra < 0 && v.text_b.empty()) { err = "str_slice 需 a | ra | from_concept（haystack）"; return false; }
            if (!vm_compile_expr(fs("start"), pd, s, v.src, err)) return false;   // start 表达式
            if (!vm_compile_expr(fs("len"), pd, s, v.src2, err)) return false;    // len 表达式
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;   // 记忆落库目标（ro 未设时走 write_text_mem——漏绑 = 写空概念静默失效）
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_EQ: {
            v.ra = vm_reg_bind(t.f, "ra");
            if (!bind_str(fs("a"), v.text_a)) return false;              // 右侧字面量
            if (!bind_str(fs("from_concept"), v.text_b)) return false;   // 左侧记忆文本
            if (v.ra < 0 && v.text_b.empty()) { err = "str_eq 需 ra 或 from_concept（左操作数）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_CHR: {
            v.ro = vm_reg_bind(t.f, "ro");
            if (!bind_str(fs("n"), v.src_text)) return false;            // 码表达式（同 str_num 口径）
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty() && v.ro < 0) { err = "str_chr 需 out_concept 或 ro（输出）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_FIND: {
            v.ra = vm_reg_bind(t.f, "ra");
            v.rb = vm_reg_bind(t.f, "rb");
            if (!bind_str(fs("a"), v.text_a)) return false;              // 子串（needle·字面）
            if (!bind_str(fs("from_concept"), v.text_b)) return false;   // 干草堆（记忆）
            if (v.text_b.empty() && v.ra < 0) { err = "str_find 需 from_concept 或 ra（haystack）"; return false; }
            if (v.text_a.empty() && v.rb < 0) { err = "str_find 需 a 或 rb（needle）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_LD: {
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (!bind_num(fs("reg"), 0.0f, v.ratio)) return false;       // 目标寄存器下标（.duy 契约字段名 = reg）
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_ST: {
            if (!bind_num(fs("reg"), 0.0f, v.ratio)) return false;       // 来源寄存器下标
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "str_st 需 out_concept"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_ESC: {
            v.ra = vm_reg_bind(t.f, "ra");
            if (!bind_str(fs("a"), v.text_a)) return false;              // 输入（字面）
            if (!bind_str(fs("from_concept"), v.text_b)) return false;   // 输入（记忆）
            if (v.text_a.empty() && v.ra < 0 && v.text_b.empty()) { err = "str_esc 需 a | ra | from_concept（输入）"; return false; }
            v.ro = vm_reg_bind(t.f, "ro");
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty() && v.ro < 0) { err = "str_esc 需 out_concept 或 ro（输出）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_POOL_PUT: {
            bind_str(fs("k"), v.name);                                   // 键（字面）
            if (v.name.empty()) { err = "pool_put 需 k（键）"; return false; }
            if (!bind_str(fs("a"), v.text_a)) return false;              // 值（字面）
            v.ra = vm_reg_bind(t.f, "ra");
            if (!bind_str(fs("from_concept"), v.text_b)) return false;   // 值（记忆）
            if (v.text_a.empty() && v.ra < 0 && v.text_b.empty()) { err = "pool_put 需 a | ra | from_concept（值）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_POOL_GET: {
            bind_str(fs("k"), v.name);                                   // 键（字面）
            if (v.name.empty()) { err = "pool_get 需 k（键）"; return false; }
            v.ro = vm_reg_bind(t.f, "ro");
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (!bind_str(fs("out"), v.out)) return false;               // 回执 = 值长度·缺键 = -1
            break;
        }
        case VOP_ONCE: {
            if (!bind_str(fs("name"), v.name)) return false;             // 一次性键（引擎级唯一·字面）
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_SEG_CALL: {
            if (!bind_str(fs("name"), v.name)) return false;             // 段名（字面·查段函数表）
            if (v.name.empty()) { err = "seg_call 需 name（段名）"; return false; }
            break;
        }
        case VOP_MEM_DEL_IF: {
            if (!bind_str(fs("prefix"), v.name)) return false;           // 概念前缀（字面）
            if (v.name.empty()) { err = "mem_del_if 需 prefix（前缀）"; return false; }
            if (!vm_compile_expr(fs("max_len"), pd, s, v.src, err)) return false;   // 长阈（表达式·演化位）
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_SUB: {
            v.ra = vm_reg_bind(t.f, "ra");
            v.ro = vm_reg_bind(t.f, "ro");
            if (!bind_str(fs("a"), v.text_a)) return false;
            if (bind_str(fs("from_concept"), v.text_b) && !v.text_b.empty()) {
                v.text_a.clear();   // from_concept：操作数从该概念的 text 记忆读取（text_b 复用承载概念名·元循环取指）
            }
            // start：含 '_' ⇒ 局部槽引用·编译成表达式（运行期求值·可随循环推进）；否则维持数值字段绑定
            {
                const char* rstart = fs("start");
                if (rstart && *rstart && std::strchr(rstart, '_')) {
                    if (!vm_compile_expr(std::string(rstart), pd, s, v.toks_start, err)) return false;
                    v.start_is_expr = true;
                } else {
                    if (!bind_num(rstart, 0.0f, v.ratio)) return false;
                }
            }
            if (!bind_num(fs("len"), 0.0f, v.cap)) return false;
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_ORD: {
            v.ra = vm_reg_bind(t.f, "ra");
            if (!bind_str(fs("a"), v.text_a)) return false;
            if (bind_str(fs("from_concept"), v.text_b) && !v.text_b.empty()) v.text_a.clear();
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_NUM: {
            if (!bind_str(fs("n"), v.src_text)) return false;
            if (!bind_str(fs("prefix"), v.text_a)) return false;
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "str_num 需 out_concept"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_WRITE_NAMED: {
            if (!bind_str(fs("name_from"), v.concept_name)) return false;
            if (!bind_str(fs("val_from"), v.val_from)) return false;
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_STR_READ: {
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_REMEMBER: {   // 全语义记忆写：type/who(concept)/val/decay/mood——remember() 单一源（长词折扣+情绪修正+relations）
            if (!bind_str(fs("type"), v.text_a)) return false;
            if (v.text_a.empty()) { err = "remember 需 type（记忆类型·knowledge/sense/self/share/exchange/win/reinforce/observe/pain）"; return false; }
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (v.concept_name.empty()) { err = "remember 需 concept（who 概念名）"; return false; }
            if (!bind_num(fs("val"), 0.0f, v.ratio)) return false;
            if (!bind_num(fs("decay"), -1.0f, v.decay)) return false;   // -1 = 用单位自身衰减（remember 内 decay_in>=0 判断·同源语义）
            if (!bind_num(fs("mood"), 0.0f, v.vmin)) return false;   // 情感值（缺省 0 中性·vmin 复用为 mood 槽）
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_UNIT_GET: {   // 单位字段只读：field 白名单（energy/level/x/y/spine/act_shares/act_conflicts）
            if (!bind_str(fs("field"), v.text_a)) return false;
            if (v.text_a.empty() || !unit_field_allowed(v.text_a, false)) { err = "unit_get field 非法或不在只读白名单"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_UNIT_ADD: {   // 单位字段增量写：白名单仅 energy——val 字面烘焙 / from 变量源（运行时·mech_pipe 分配 give）二选一
            if (!bind_str(fs("field"), v.text_a)) return false;
            if (v.text_a.empty() || !unit_field_allowed(v.text_a, true)) { err = "unit_add field 非法或不在可写白名单（仅 energy）"; return false; }
            if (!bind_num(fs("val"), 0.0f, v.ratio)) return false;
            if (!bind_str(fs("from"), v.from)) return false;   // 可选：非空 = 增量取变量（优先于 val 字面）
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_RELATIONS_WEIGHT: {   // 单位关系权重：无参纯读 → 回执
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_SENSE_OVERWRITE: {   // 感知条目原地覆盖：concept/val——sense_overwrite() 单一源
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (v.concept_name.empty()) { err = "sense_overwrite 需 concept（感知目标概念名）"; return false; }
            if (!bind_num(fs("val"), 0.0f, v.ratio)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_WORLD_INFO_GET: {   // WorldInfo 只读：field 白名单（9 字段·协议边界）
            if (!bind_str(fs("field"), v.text_a)) return false;
            if (v.text_a.empty() || !wi_field_allowed(v.text_a)) { err = "world_info_get field 非法或不在白名单"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_COOC_CODE_DECAY: {   // 代码线共现衰减：无参段算子 → 回执
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_PIPE_GET: {   // 养分管道读：无参 → 回执 = g_pipe
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_PIPE_SET: {   // 养分管道全量写：from 变量源（运行时值·mech_pipe 分配遍历的池写回）
            if (!bind_str(fs("from"), v.from)) return false;
            if (v.from.empty()) { err = "pipe_set 需 from（管道新值变量槽）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_INSTR_CTL: {   // 指令检测开关/清零：field 白名单（on/off/clear——协议边界）
            if (!bind_str(fs("field"), v.text_a)) return false;
            if (v.text_a.empty() || (v.text_a != "on" && v.text_a != "off" && v.text_a != "clear")) { err = "instr_ctl field 非法（on/off/clear）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_INSTR_READ: {   // 指令计数总读：无参 → 回执 = 全算子计数和
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_PIPE_UNIT_STATE: {   // 养分分配单位状态批量读：五 out 槽（energy/level/setpoint/shares/conflicts）
            if (!bind_str(fs("out"), v.out)) return false;
            if (!bind_str(fs("out2"), v.out2)) return false;
            if (!bind_str(fs("out3"), v.out3)) return false;
            if (!bind_str(fs("out4"), v.out4)) return false;
            if (!bind_str(fs("out5"), v.out5)) return false;
            break;
        }
        case VOP_HTTP_REQ: {
            // 出口算子（B 类·无白名单）：method 固定集·url 走字面量/参数或 url_concept 运行期读记忆
            if (!bind_str(fs("method"), v.method)) return false;
            if (v.method.empty()) v.method = "GET";
            else if (v.method != "GET" && v.method != "POST" && v.method != "PUT" && v.method != "DELETE"
                     && v.method != "HEAD" && v.method != "OPTIONS") {
                err = "http_req method 不在允许集（GET/POST/PUT/DELETE/HEAD/OPTIONS）: " + v.method; return false;
            }
            if (!bind_str(fs("url"), v.url)) return false;
            if (!bind_str(fs("body"), v.req_body)) return false;
            if (!bind_str(fs("url_concept"), v.url_concept)) return false;
            if (v.url.empty() && v.url_concept.empty()) { err = "http_req 需 url 或 url_concept"; return false; }
            if (!v.req_body.empty() && v.method != "POST" && v.method != "PUT" && v.method != "DELETE") {
                err = "http_req 仅 POST/PUT/DELETE 可带 body"; return false;
            }
            if (!bind_str(fs("out"), v.out)) return false;
            if (v.out.empty()) { err = "http_req 需 out（状态码回执·写类强制）"; return false; }
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            break;
        }
        case VOP_WRITE_MEM: {
            if (!bind_str(fs("type"), v.memtype)) return false;
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            const char* raw = fs("val");
            std::string pn = vm_param_name(raw);
            if (!pn.empty()) {
                if (pn[0] == '_') v.from = pn;
                else if (pd.param_type(pn) == 'n') { v.has_lit = true; v.lit = rule_num(s, pn); }
                else { err = "write_mem val 参数类型非法"; return false; }
            } else if (raw[0] == '$') { err = "write_mem val 非法"; return false; }
            else if (*raw) {
                // 数字校验（防静默 atof=0——装载感知哲学：坏实参编译期报错·不静默吞）
                bool is_num = *raw != 0;
                for (const char* pch = raw; *pch; pch++)
                    if (!((*pch >= '0' && *pch <= '9') || *pch == '.' || *pch == '-' || *pch == '+')) { is_num = false; break; }
                if (!is_num) { err = "write_mem val 须为数字（文本写入走 str_cat→concept 落库）: " + std::string(raw); return false; }
                v.has_lit = true; v.lit = (float)atof(raw);
            }
            else { v.has_lit = true; v.lit = 0.0f; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽（写类·空=不接回执）
            break;
        }
        case VOP_SCALE_MEM: {
            if (!bind_arr(fs("concepts"), v.conc_strs)) return false;
            if (!bind_numf("ratio", 1.0f, v.ratio)) return false;
            { float fc; if (!bind_numf("fast_count", 0.0f, fc)) return false; v.fast_count = fc > 0.5f; }
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽
            break;
        }
        case VOP_MEASURE: {
            if (!bind_arr(fs("source"), v.conc_strs)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            { float om; if (!bind_numf("only_if_missing", 0.0f, om)) return false; v.only_if_missing = om > 0.5f; }
            break;
        }
        case VOP_MEASURE_ALIGN:
            if (!bind_num(fs("radius"), STD_SET(PRIM_RADIUS_DEFAULT), v.lit)) return false;
            break;
        case VOP_TRIG_SET: {
            if (!bind_str(fs("name"), v.name)) return false;
            if (!bind_str(fs("src"), v.from)) return false;
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽
            break;
        }
        case VOP_EXT_LOG:
            if (!bind_str(fs("src"), v.from)) return false;
            break;
        case VOP_MEM_PARSE:
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            break;
        case VOP_MEM_EXEC:
            if (!bind_str(fs("concept"), v.concept_name)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            { float rt; if (!bind_numf("rotate", 0.0f, rt)) return false; v.rotate = rt > 0.5f; }
            break;
        case VOP_ATTACK:
            if (!bind_str(fs("src"), v.from)) return false;
            if (!bind_str(fs("target"), v.target)) return false;
            if (!bind_num(fs("coef"), 1.0f, v.coef)) return false;
            if (!bind_num(fs("cap"), 1.0f, v.cap)) return false;
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽
            break;
        case VOP_UNIT_FOREACH: {
            std::string k;
            if (!bind_str(fs("kind"), k)) return false;        // kind 省略 = body 形态（通用遍历·对每存活单位执行子步体）
            if (!bind_str(fs("out"), v.out)) return false;     // 回执槽（body 形态 = 作用到的单位数——
                                                               //   缺此绑定则组件 ret 无法落在循环步的回执槽上）
            if (!bind_str(fs("n_out"), v.n_out)) return false;  // 第二回执槽（跨单位算子通用：作用到的单位数）
            if (k == "scale_mem") { v.kind = 1; if (!bind_arr(fs("concepts"), v.conc_strs)) return false; if (!bind_numf("ratio", 1.0f, v.ratio)) return false; }
            else if (k.empty() || k == "body") {   // kind 省略 = body 形态
                if (!vm_compile_seq(pd, s, t.body, v.body, err, chain)) return false;   // 子步体递归编译（解释执行·不进独语机特化——嵌套寄存器堆契约）
                for (auto& b : v.body) b.unit_dep = true;   // 体不参与代级预计算（每单位执行·pre 缓存会把单位值烘焙成代级常量——同 if 体纪律）
            }
            else { err = "unit_foreach kind 非法: " + k; return false; }
            if (!bind_str(fs("out"), v.out)) return false;     // 回执槽：作用到的量（全体受影响记忆的强度合计）
            if (!bind_str(fs("n_out"), v.n_out)) return false; // 第二回执槽：作用到的单位数（可选）
            break;
        }
        case VOP_PROBE_SENSE: {   // 探测感知：无外部字段（配置驱动 probe_targets.json）·decay 可选
            { float dc; if (!bind_numf("decay", STD_MUL(PRIM_DECAY_ALT), dc)) return false; v.decay = dc; }
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽
            break;
        }
        case VOP_VERIFY_LIB:   // 公式库验算：every=N 周期（字段可选·0=每代）
            { float ev; if (!bind_numf("every", 0.0f, ev)) return false; v.every = (int)ev; }
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽
            break;
        case VOP_WRITE_PRIM:
        case VOP_WRITE_RULE:
            if (!bind_str(fs("out"), v.out)) return false;   // 回执槽（其余字段无·扫描单位 PRIM:/RULE: 设计记忆）
            break;
        case VOP_STOP:   // 循环停止命令（只允许出现在循环体内·加载期已校验）：src 空 = 无条件停，否则 >0 才停
            if (!vm_compile_expr(fs("src"), pd, s, v.src, err)) return false;
            break;
        case VOP_WHILE: {
            if (!vm_compile_expr(fs("until"), pd, s, v.src, err)) return false;   // 停止条件（>0 停）
            if (!bind_str(fs("out"), v.out)) return false;
            if (!vm_compile_seq(pd, s, t.body, v.body, err, chain)) return false;
            // 循环体内步骤强制运行时求值——body 不参与代级预计算（预计算只遍历顶层 vms·
            // body 步骤的 pre 从未计算=恒 0·循环内 vars 推进全部失效）。嵌套 while 递归经过本 case ⇒ 全深度覆盖。
            for (auto& b : v.body) b.unit_dep = true;
            // 停止条件必须挂在循环体产出的量上：until 引用的变量里至少有一个来自循环体内某步的 out。
            // 拿体外常量／入参当终止判据 = 循环跑多久都改不动它 ⇒ 等于没说清怎么结束。
            std::vector<std::string> body_outs, xu_outs;
            bool has_xu = false;   // 循环体里含跨单位算子（一轮扫遍全世界）
            auto collect_outs = [&](auto&& self, const std::vector<VmStep>& steps) -> void {
                for (const auto& bv : steps) {
                    if (!bv.out.empty()) body_outs.push_back(bv.out);
                    if (!bv.n_out.empty()) body_outs.push_back(bv.n_out);
                    if (bv.op == VOP_UNIT_FOREACH || bv.op == VOP_ATTACK) {   // 跨单位算子
                        has_xu = true;
                        if (!bv.out.empty()) xu_outs.push_back(bv.out);
                        if (!bv.n_out.empty()) xu_outs.push_back(bv.n_out);
                    }
                    self(self, bv.body);
                }
            };
            collect_outs(collect_outs, v.body);
            bool on_body = false;
            for (const auto& tk : v.src)
                if (tk.t == Tok::VAR)
                    for (const auto& bo : body_outs) if (bo == tk.var) on_body = true;
            if (!on_body) { err = "while 的 until 没挂在循环体产出的量上（停止条件必须引用循环体内某步的 out）"; return false; }
            // 跨单位算子一轮 O(N) ⇒ until 必须挂在「它自己」的回执上：它的回执才是随轮次收缩的那个量，
            // 挂在体内别的变量上（哪怕是个自增计数器）= 每轮照样扫一遍全世界 = 无界。
            if (has_xu) {
                bool on_xu = false;
                for (const auto& tk : v.src)
                    if (tk.t == Tok::VAR)
                        for (const auto& xo : xu_outs) if (xo == tk.var) on_xu = true;
                if (!on_xu) { err = "循环体含跨单位算子（unit_foreach/attack）⇒ until 必须挂在该算子的回执 out/n_out 上（一轮扫遍全世界·只有它的回执能说明收缩）"; return false; }
            }
            break;
        }
        case VOP_PRIM_DUMP: {
            if (!bind_str(fs("key"), v.concept_name)) return false;   // 目标原语名（空 = 无导出）
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "prim_dump 需 out_concept（定义文本落库载体）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_NOW: {
            if (!bind_str(fs("out"), v.out)) return false;
            v.unit_dep = true;   // 墙钟每代都变·不参与代级预计算
            break;
        }
        case VOP_SELF_PATH: {
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "self_path 需 out_concept（路径文本落库载体）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_ENV_GET: {
            if (!bind_str(fs("name"), v.name)) return false;
            if (v.name.empty()) { err = "env_get 需 name（环境变量名·受白名单约束）"; return false; }
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "env_get 需 out_concept（取值落库载体）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_FILE_READ: {
            if (!bind_str(fs("name"), v.name)) return false;
            if (v.name.empty()) { err = "file_read 需 name（白名单 root 下的相对路径）"; return false; }
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "file_read 需 out_concept（文件内容落库载体）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_FILE_WRITE: {
            if (!bind_str(fs("name"), v.name)) return false;
            if (v.name.empty()) { err = "file_write 需 name（白名单可写 root 下的相对路径）"; return false; }
            { const char* fv = fs("from_var");
              if (*fv) {   // from_var 模式：内容 = 规则实参文本（编译期烘焙进 text_a·kind=2）——SKEL_GEN 骨架生成通路
                  if (!bind_str(fv, v.text_a)) return false;
                  if (v.text_a.empty()) { err = "file_write from_var 空内容"; return false; }
                  v.kind = 2;
                  if (!bind_str(fs("out"), v.out)) return false;
                  break;
              }
            }
            if (!bind_str(fs("from_concept"), v.concept_name)) return false;
            if (v.concept_name.empty()) { err = "file_write 需 from_concept（内容来源概念）"; return false; }
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_CODE_READ: {
            if (!bind_str(fs("concept"), v.concept_name)) return false;   // 可选：概念 tag（空 = 第一条）
            { float rt; if (!bind_numf("rotate", 0.0f, rt)) return false; v.rotate = rt > 0.5f; }   // 可选：轮换（同 mem_exec·rotate 是 bool）
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;
            if (v.out_concept.empty()) { err = "code_read 需 out_concept（代码文本落库载体）"; return false; }
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;
            break;
        }
        case VOP_PROC_RUN: {
            if (!bind_str(fs("cmd"), v.name)) return false;
            if (v.name.empty()) { err = "proc_run 需 cmd（白名单内的命令名）"; return false; }
            if (!bind_str(fs("args"), v.text_a)) return false;   // 可选：参数（不经 shell·按空格传）
            if (!bind_str(fs("out_concept"), v.out_concept)) return false;   // 可选：stdout 落库
            if (!bind_num(fs("decay"), STD_MUL(PRIM_DECAY_DEFAULT), v.decay)) return false;
            if (!bind_str(fs("out"), v.out)) return false;   // 回执 = 退出码
            break;
        }
        default:
            err = "未实现算子: " + t.op;
            return false;
        }
        v.conc_ids.assign(v.conc_strs.size(), -1);
        // until / stop 的条件必须每轮重新求值（循环体会改它引用的量）⇒ 强制运行时求值：
        // 走代级预计算缓存就永远读不到变化 = 循环停不下来。
        // parse_expr 同理：文本在运行期才 parse（vars/记忆状态参与求值·预计算无意义）
        // cond 一并强制运行时求值：cond 是哨兵/守卫语义（判单位自己的状态标记·如一次性门）——
        // 代级预计算会把「别的单位」的标记值缓存给全单位 ⇒ 一次性门全单位同代误判。
        v.unit_dep = (v.op == VOP_WHILE || v.op == VOP_STOP || v.op == VOP_PARSE_EXPR || v.op == VOP_COND) ? true : (vm_has_unit_var(v.src) || vm_has_unit_var(v.src2));
        out.push_back(std::move(v));
    }
    return true;
}
// 原语编译入口（循环体由 vm_compile_seq 递归下去）
bool vm_compile(const PrimDef& pd, const RuleStep& s, std::vector<VmStep>& out, std::string& ret_out, std::string& err) {
    out.clear(); ret_out.clear();
    if (!vm_compile_seq(pd, s, pd.steps, out, err)) return false;
    // 空门剔除（装载期·指令检测画像：cond/prob 空步 ≈ 54% VM 步——src 空 = 恒真/无门·步删除）
    // PROB 空抽语义 = 恒抽 frand——删除后随机流不推进（生态轨迹变化·优化必然·非行为破坏）
    out.erase(std::remove_if(out.begin(), out.end(), [](const VmStep& v) {
        return (v.op == VOP_COND || v.op == VOP_PROB) && v.src.empty();
    }), out.end());
    // 原语返回值名编译：ret 可以指向形参（$var），必须与 steps 的 out 走同一套替换——
    // 否则运行期按字面量取，拿到的是形参名本身（"var"）而不是规则绑定的实际变量名 = 假回执。
    if (!pd.ret.empty()) {
        if (pd.ret[0] == '_') ret_out = pd.ret;
        else if (!vm_bind_str(pd, s, pd.ret.c_str(), ret_out, err)) return false;
    }
    return true;
}

// VM 执行
static float vm_loc_get(const VmCtx& c, const std::string& n) {
    // 键口径与 vm_set_out 对齐：词法把 "$_x" 的标识符保留为 "$_x"（带 $）·而 out 字段写入的是 "_x"（无 $）
    // ⇒ 读取侧 strip 首个 $（与 eval_var 的 substr(1) 同口径；否则原语内 $_slot 引用恒 0）
    const std::string k = (n.size() > 1 && n[0] == '$') ? n.substr(1) : n;
    for (auto& kv : c.loc) if (kv.first == k) return kv.second;
    return 0.0f;
}
static void vm_loc_set(VmCtx& c, const std::string& n, float v) {
    for (auto& kv : c.loc) if (kv.first == n) { kv.second = v; return; }
    c.loc.push_back({n, v});
}
// 算子 out 落点统一：'_' 前缀 = VM 局部（本次执行内的暂存·随 VmCtx 一同蒸发），
// 否则 = 规则变量表（同规则后续步可读）。写类算子的回执槽也走这里——空 out = 不接回执。
static void vm_set_out(VmCtx& c, RuleEnv& env, const std::string& out, float v) {
    if (out.empty()) return;
    if (out[0] == '_') vm_loc_set(c, out, v);
    else env.vars.set(out, v);
}
// 表达式求值（"_" 前缀 → VM 局部·其余走 eval_var）——同一份实现（eval_toks_impl<float>），仅多带 VmCtx
float vm_eval(const std::vector<Tok>& toks, const RuleEnv& env, const VmCtx& c) {
    // 补传调用链——原语内 eval_expr/parse_expr 带链 ⇒ Tok::CALL 生效（与规则层一致）——thread_local 每线程一份
    static thread_local std::vector<std::string> tlc;
    tlc.clear();
    return eval_toks_impl<float, true>(toks, expr_env_of(env), &c, &vm_loc_adapter, &tlc);
}
// text 记忆读取唯一入口（who 索引·**倒序取最新命中**——元循环语义 = 当前指令段·first-match 会撞蒸馏空壳/旧段）
static std::string read_text_mem(Unit& u, uint32_t cid) {
    if (cid == INVALID_ID) return "";
    auto it = u.wmem_idx.find(cid);
    if (it == u.wmem_idx.end()) return "";
    const auto& idxs = it->second;
    for (int k = (int)idxs.size() - 1; k >= 0; k--) {
        const Mem& m = u.world_mem[idxs[k]];
        if (m.type == "text" && m.who == cid) return m.text;
    }
    return "";
}

static uint32_t vm_conc_id(VmStep& v, size_t i) {
    if (i < v.conc_ids.size() && v.conc_ids[i] >= 0) return (uint32_t)v.conc_ids[i];
    uint32_t id = intern_read(v.conc_strs[i]);
    if (id != INVALID_ID) {
        if (v.conc_ids.size() <= i) v.conc_ids.resize(i + 1, -1);
        v.conc_ids[i] = id;
    }
    return id;
}
// 统一执行器：u==nullptr 为 per_gen 上下文（use_pre/fast 恒 false·per_gen 永远运行时求值）
// 命中记忆遍历：某单位里与概念 id 关联的全部记忆项——VM scale_mem / measure / unit_foreach / attack 共用
template <class F>
static void for_each_wmem_of(Unit& u, uint32_t id, F f) {
    if (id == INVALID_ID) return;
    auto it = u.wmem_idx.find(id);
    if (it != u.wmem_idx.end()) for (int _mi : it->second) f(u.world_mem[_mi]);
}
// 按 step 概念列表遍历命中记忆（scale_mem / measure / unit_foreach 共用）
template <class F>
static void for_each_conc_mem(Unit& u, VmStep& v, F f) {
    for (size_t i = 0; i < v.conc_strs.size(); i++) for_each_wmem_of(u, vm_conc_id(v, i), f);
}

// 一段算子序列的执行流：Go = 继续 · End = 整条原语中止（cond/prob 不满足） · Stop = 退出本层循环（停止命令）
enum class VmFlow { Go, End, Stop };
static VmFlow vm_run_seq(std::vector<Unit>& world, Unit* u, int gen, const WorldInfo& wi, std::vector<VmStep>& st,
                         RuleEnv& env, VmCtx& c, bool fast, bool use_pre);   // 前向声明（while 的循环体递归回自己）

// ==================== 算子函数化 ====================
// vm_run_seq 的算子体抽为独立函数：case 只剩转发——算子语义单一源（解释器与执行层共用同一实现）。
// 按执行面需要逐案抽取。

static float op_measure(Unit& u, int gen, VmStep& v) {   // 概念记忆权重合计（感知量）
    float w = 0;
    for_each_conc_mem(u, v, [&](Mem& m){ w += m.weight(gen); });
    return w;
}

static float op_mem_exec(std::vector<Unit>& world, Unit* u, int gen, const VmStep& v, RuleEnv& env) {   // 代码执行=消化（能量发放+共现）
    // 约定：EXEC_MEM 保持 float——神经元个体层不承担复杂运算
    // （个体简单·聚合复杂：复杂度来自网络组合与知识层验算·double 域只服务 VERIFY 验算/知识收编）。
    // Tok.num 已 double（常量 parse 保真）·float 求值窄化 = 与 (float)strtod 位级一致。
    float vv = 0.0f;
    uint32_t cid = v.concept_name.empty() ? 0u : intern_read(v.concept_name);
    // 环境注入（code_exp_loop 前置）：与 unit_decide_mod 对齐
    // 同一代码在规则通道与 decide 通道读到一致环境（添加变量不改原有求值）
    env.vars.set("ENERGY", u->energy);
    env.vars.set("METAB", u->metab);
    // 轮换（反位置垄断）：收集全部命中→rotate 时从 gen % n 起点选（默认 0=第一条位级不变）
    // 从独立载体 code_mem 读（单权重·不再扫 world_mem text）
    {
        std::vector<int> hits;
        for (int _ci = 0; _ci < (int)u->code_mem.size(); _ci++) {
            if (cid != 0u && u->code_mem[(size_t)_ci].tag != cid) continue;
            hits.push_back(_ci);
        }
        if (!hits.empty()) {
            int pick = v.rotate ? (gen % (int)hits.size()) : 0;
            CodeMem& m = u->code_mem[(size_t)hits[pick]];
            cooc_code_note(world, u, m.text);   // 代码线：被执行的 EXPR 入代码共现（零行为影响·只写 g_cooc）
            // EXPR 文本→Tok 解析缓存（共用助手·命中跳过解析）
            const std::vector<Tok>* _et = expr_toks_cached(m.text);
            if (_et) vv = eval_toks(*_et, env);
            // 执行=消化：代码被执行才发放能量（单权重无 has_run·每次执行发放）
            u->energy += u->metab * STD_MUL(EXEC_RUN_GAIN_MULT);
        }
    }
    return vv;
}

static float op_write_mem(Unit& u, const std::string& memtype, const std::string& concept_name, float val, float decay, int gen, const WorldInfo& wi) {   // 知识写入（回执=实存值）
    return remember(u, memtype, concept_name, val, decay, false, 0, 0, "", 0, gen, wi);
}

// ==================== 独语机宿主边界（DuyHost·语义单一源 = 上方 op_* 函数/eval_var/builtin_apply）====================
// 临时 VmStep 与编译期绑定同口径：measure 概念步 conc_ids 预 intern（缓存见文件头 duy_h_measure_cache）·
// mem_exec concept/rotate 直映。守卫宿主（cond/prob）false = 中止整条运行；fast = 单位 fast_ops 命中
//（守卫跳过口径·与 vm_run_seq 一致）。

static bool duy_h_measure(DuyFrame& f, const DIr& in, const DuyValue*, DuyValue& dst) {
    // 概念步缓存：键 = 指令立即数向量（in.arr·特化函数内常驻·地址恒定）·刷新期预构建（串行写）·
    // 运行期并行只读（无锁·map 世代间不变）。未预构建（含 INVALID 概念·vm_conc_id 运行期写有竞态）
    // = 每调用本地构建（不走缓存）。
    const VmStep* vp = nullptr;
    {
        auto it = duy_h_measure_cache.find(&in.arr);
        if (it != duy_h_measure_cache.end()) vp = &it->second;
    }
    VmStep local;
    if (!vp) {
        local.conc_strs = in.arr;
        local.conc_ids.assign(local.conc_strs.size(), -1);
        for (size_t i = 0; i < local.conc_strs.size(); i++) {
            uint32_t id = intern_read(local.conc_strs[i]);
            local.conc_ids[i] = (id == INVALID_ID) ? -1 : (long long)id;
        }
        vp = &local;
    }
    dst = DuyValue{};
    dst.tag = 'n';
    // 缓存步 conc_ids 全预 intern ⇒ vm_conc_id 走只读路径（写分支不可达）·const_cast 安全
    dst.num = op_measure(*(Unit*)f.unit, f.gen, *const_cast<VmStep*>(vp));
    return true;
}

static bool duy_h_mem_exec(DuyFrame& f, const DIr& in, const DuyValue* regs, DuyValue& dst) {
    VmStep v;
    v.concept_name = in.str;
    v.rotate = regs[in.args[0]].num != 0.0;
    dst = DuyValue{};
    dst.tag = 'n';
    dst.num = op_mem_exec(*(std::vector<Unit>*)f.world, (Unit*)f.unit, f.gen, v, *(RuleEnv*)f.env);
    return true;
}

static bool duy_h_env_set(DuyFrame& f, const DIr& in, const DuyValue* regs, DuyValue&) {
    ((RuleEnv*)f.env)->vars.set(in.str, (float)regs[in.args[0]].num);
    return true;
}

static bool duy_h_prob_check(DuyFrame& f, const DIr& in, const DuyValue* regs, DuyValue&) {
    if (f.fast) return true;
    return frand() < (float)regs[in.args[0]].num;   // 恒抽一次（空 prob 烘焙 1.0）——vm_run_seq PROB 同口径
}

static bool duy_h_write_mem(DuyFrame& f, const DIr& in, const DuyValue* regs, DuyValue& dst) {
    dst = DuyValue{};
    dst.tag = 'n';
    dst.num = op_write_mem(*(Unit*)f.unit, in.str, regs[in.args[0]].str, (float)regs[in.args[1]].num, (float)regs[in.args[2]].num, f.gen, *(const WorldInfo*)f.wi);
    return true;
}

static bool duy_h_eval_var(DuyFrame& f, const DIr& in, const DuyValue*, DuyValue& dst) {
    dst = DuyValue{};
    dst.tag = 'n';
    dst.num = eval_var_core(in.str, expr_env_of(*(RuleEnv*)f.env));   // 名字 = 指令立即数（编译期常量·零拷贝）——expr_core 单源
    return true;
}

static bool duy_h_func1(DuyFrame&, const DIr& in, const DuyValue* regs, DuyValue& dst) {
    dst = DuyValue{};
    dst.tag = 'n';
    dst.num = builtin_apply(in.str, (float)regs[in.args[0]].num);   // 函数名 = 指令立即数
    return true;
}

// HOST 表索引契约 = duy_ir.h DuyHostId（duy_compile.cpp 模式表同一约定序）
static const DuyHostFn kDuyHost[] = {
    duy_h_measure,     // DUY_H_MEASURE
    duy_h_mem_exec,    // DUY_H_MEM_EXEC
    duy_h_env_set,     // DUY_H_ENV_SET
    duy_h_prob_check,  // DUY_H_PROB_CHECK
    duy_h_write_mem,   // DUY_H_WRITE_MEM
    duy_h_eval_var,    // DUY_H_EVAL_VAR
    duy_h_func1,       // DUY_H_FUNC1
};

static VmFlow vm_run_seq(std::vector<Unit>& world, Unit* u, int gen, const WorldInfo& wi, std::vector<VmStep>& st,
                         RuleEnv& env, VmCtx& c, bool fast, bool use_pre) {
    for (auto& v : st) {
        if (g_instr_on.load(std::memory_order_relaxed)) g_instr_count[v.op & 63].fetch_add(1, std::memory_order_relaxed);   // 指令检测（instr on 才计数·关 = 零开销）
        switch (v.op) {
        case VOP_COND: {
            if (fast) break;
            if (v.src.empty()) break;
            float cv = use_pre && !v.unit_dep ? v.pre : vm_eval(v.src, env, c);
            if (cv <= 0.0f) return VmFlow::End;
            break;
        }
        case VOP_PROB: {
            if (fast) break;
            // 恒抽一次 frand（空 prob 也抽·step_prob 空=1.0）
            float pv = 1.0f;
            if (!v.src.empty()) pv = use_pre && !v.unit_dep ? v.pre : vm_eval(v.src, env, c);
            if (frand() >= pv) return VmFlow::End;
            break;
        }
        case VOP_READ_VAR: {
            std::string n = v.name;
            if (!n.empty() && n[0] == '$') n.erase(0, 1);   // 兼容 $ 前缀
            vm_loc_set(c, v.out, env.vars.get(n));
            break;
        }
        case VOP_WRITE_VAR:
            env.vars.set(v.name, vm_loc_get(c, v.from));
            break;
        case VOP_REMEMBER: {   // 全语义记忆写（remember() 单一源·brain_core.cpp）：长词折扣+情绪修正+relations 饱和裁剪——回执 = 实际落值
            float rv = remember(*u, v.text_a, v.concept_name, v.ratio, v.decay, false, 0.0f, 0.0f, "", v.vmin, gen, wi);
            vm_set_out(c, env, v.out, rv);
            break;
        }
        case VOP_UNIT_GET: {   // 单位字段只读（field 白名单装载期已校验）——回执 = 字段值
            float fv = 0.0f;
            if (v.text_a == "energy") fv = u->energy;
            else if (v.text_a == "level") fv = (float)u->level;
            else if (v.text_a == "x") fv = u->x;
            else if (v.text_a == "y") fv = u->y;
            else if (v.text_a == "spine") fv = u->spine;
            else if (v.text_a == "act_shares") fv = (float)u->act_shares;
            else if (v.text_a == "act_conflicts") fv = (float)u->act_conflicts;
            else if (v.text_a == "setpoint") fv = setpoint_of(u->level);   // 目标能量（setpoint_of() 单一源·g_cap/eff_lv C++ 侧闭环）
            vm_set_out(c, env, v.out, fv);
            break;
        }
        case VOP_UNIT_ADD: {   // 单位字段增量写（白名单仅 energy）——val 字面 / from 变量源二选一——回执 = 增后值
            if (v.text_a == "energy") {
                float dv = (!v.from.empty() && v.from[0] == '_') ? vm_loc_get(c, v.from) : env.vars.get(v.from);
                u->energy += dv;
                vm_set_out(c, env, v.out, u->energy);
            }
            break;
        }
        case VOP_PIPE_GET: {   // 养分管道读（g_pipe 单一源）——回执 = 管道存量
            vm_set_out(c, env, v.out, g_pipe);
            break;
        }
        case VOP_PIPE_SET: {   // 养分管道全量写（from 变量源·'_' 前缀局部槽）——回执 = 写后值
            float nv = (!v.from.empty() && v.from[0] == '_') ? vm_loc_get(c, v.from) : env.vars.get(v.from);
            g_pipe = std::max(0.0f, nv);
            vm_set_out(c, env, v.out, g_pipe);
            break;
        }
        case VOP_INSTR_CTL: {   // 指令检测开关/清零（field 白名单装载期已校验）——回执 = 总步数（操作后）
            if (v.text_a == "on") g_instr_on.store(1);
            else if (v.text_a == "off") g_instr_on.store(0);
            else if (v.text_a == "clear") { for (int i = 0; i < 64; i++) g_instr_count[i].store(0); }
            long long tot = 0;
            for (int i = 0; i < 64; i++) tot += g_instr_count[i].load();
            vm_set_out(c, env, v.out, (float)tot);
            break;
        }
        case VOP_INSTR_READ: {   // 指令计数总读——回执 = 全算子计数和（观测采样信号）
            long long tot = 0;
            for (int i = 0; i < 64; i++) tot += g_instr_count[i].load();
            vm_set_out(c, env, v.out, (float)tot);
            break;
        }
        case VOP_OBS_PREDICT: {   // 观测呼吸·预测学习期：学习期内 size 超阈值 ⇒ 置归纳相位（此后只出不进）；归纳期早退
            float _cap = eval_toks(v.src, env);
            int _n = (int)u->pred_obsv.size();
            if (u->obs_phase == 0 && _cap > 0.0f && _n > (int)_cap) u->obs_phase = 1;   // 满了 → 进入归纳期
            vm_set_out(c, env, v.out, (float)_n);
            break;
        }
        case VOP_OBS_CONSOLIDATE: {   // 观测呼吸·归纳期：随机起点淘汰一段（O(1) 搬移·不按权重）·归零 ⇒ 转回学习期
            float _r = eval_toks(v.src, env);
            int _n = (int)u->pred_obsv.size();
            if (u->obs_phase == 1 && _n > 0 && _r > 0.0f) {
                int _k = (int)ceilf(_n * (_r > 1.0f ? 1.0f : _r));   // 本代淘汰数（至少 1）
                _k = std::max(1, std::min(_n, _k));
                int _maxst = _n - _k;                                 // 随机起点上界（探索性·无权重排序）
                int _st = (_maxst > 0) ? std::min(_maxst, (int)(frand() * (float)(_maxst + 1))) : 0;
                u->pred_obsv.erase(u->pred_obsv.begin() + _st, u->pred_obsv.begin() + _st + _k);
                _n = (int)u->pred_obsv.size();
                if (_n == 0) u->obs_phase = 0;   // 归纳完成 → 重新进入预测学习期
            }
            vm_set_out(c, env, v.out, (float)_n);
            break;
        }
        case VOP_PIPE_UNIT_STATE: {   // 养分分配单位状态批量读（五字段一次·合并 5 次 unit_get 调度步）
            vm_set_out(c, env, v.out, u->energy);
            vm_set_out(c, env, v.out2, (float)u->level);
            vm_set_out(c, env, v.out3, setpoint_of(u->level));
            vm_set_out(c, env, v.out4, (float)u->act_shares);
            vm_set_out(c, env, v.out5, (float)u->act_conflicts);
            break;
        }
        case VOP_RELATIONS_WEIGHT: {   // 1 + Σ|relations| + |ensemble|（mech_pipe 网络权重公式单一源）——回执 = 权重
            float nv = 1.0f;
            for (auto& kv : u->relations) nv += std::abs(kv.second);
            nv += (float)u->ensemble.size();
            vm_set_out(c, env, v.out, nv);
            break;
        }
        case VOP_SENSE_OVERWRITE: {   // 感知条目原地覆盖（sense_overwrite() 单一源·免 erase+rebuild）——回执 = 覆写值
            uint32_t sid = intern_read(v.concept_name);
            if (sid == INVALID_ID) sid = intern(v.concept_name);
            sense_overwrite(*u, sid, v.ratio, gen);
            vm_set_out(c, env, v.out, v.ratio);
            break;
        }
        case VOP_WORLD_INFO_GET: {   // WorldInfo 只读（field 白名单装载期已校验）——回执 = 字段值
            float fv = 0.0f;
            if (v.text_a == "shortage") fv = wi.shortage;
            else if (v.text_a == "max_pow") fv = wi.max_pow;
            else if (v.text_a == "nutrient") fv = wi.nutrient;
            else if (v.text_a == "mod") fv = wi.mod;
            else if (v.text_a == "avg_energy") fv = wi.avg_energy;
            else if (v.text_a == "emo") fv = wi.emo;
            else if (v.text_a == "conflicts") fv = wi.conflicts;
            else if (v.text_a == "shares") fv = wi.shares;
            else if (v.text_a == "macro") fv = wi.macro;
            vm_set_out(c, env, v.out, fv);
            break;
        }
        case VOP_COOC_CODE_DECAY: {   // 代码线共现衰减（cooc_code_decay_now() 单一源·段算子化）——回执 = 表条目数
            cooc_code_decay_now();
            vm_set_out(c, env, v.out, (float)g_cooc_code.size());
            break;
        }
        case VOP_RAND_VAL: {   // 随机数值落 out（min..max 均匀·单位流 frand）
            float rv = v.vmin + frand() * (v.vmax - v.vmin);
            vm_set_out(c, env, v.out, rv);
            break;
        }
        case VOP_STR_LEN: {    // 本单位某概念最新 text 记忆长度（只读）·ra = 寄存器直接测长（三态最高）
            float n = 0.0f;
            if (v.ra >= 0) n = (float)c.sreg[v.ra & 7].size();
            else {
                uint32_t cid = v.concept_name.empty() ? 0u : intern_read(v.concept_name);
                if (cid != 0u) n = (float)read_text_mem(*u, cid).size();
            }
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_MEM_COUNT: {  // 本单位某概念记忆条数（wmem_idx O(命中)）
            uint32_t cid = v.concept_name.empty() ? 0u : intern_read(v.concept_name);
            float n = 0.0f;
            if (cid != 0u) {
                auto _mi = u->wmem_idx.find(cid);
                if (_mi != u->wmem_idx.end()) n = (float)_mi->second.size();
            }
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_CLAMP_VAR: {  // 变量钳制到 [min,max] 写回（变量表内流转）
            float cv = env.vars.get(v.name);
            env.vars.set(v.name, std::max(v.vmin, std::min(v.vmax, cv)));
            break;
        }
        case VOP_EVAL_EXPR: {
            float val;
            if (!v.src.empty()) val = use_pre && !v.unit_dep ? v.pre : vm_eval(v.src, env, c);
            else if (v.has_lit) val = v.lit;
            else if (!v.src2.empty()) val = vm_eval(v.src2, env, c);
            else val = vm_loc_get(c, v.from);
            vm_set_out(c, env, v.out, val);
            break;
        }
        case VOP_PARSE_EXPR: {
            // 运行期文本→Tok→求值——函数调用（verified 库）/$vars 引用等静态编译不过的形式由此运行期 parse
            float val = 0.0f;
            std::vector<Tok> toks;
            std::string code = v.src_text;
            if (code.empty() && !v.out_concept.empty())
                code = read_text_mem(*u, intern_read(v.out_concept));   // from_concept：记忆取指（元循环）
            if (!code.empty() && (int)code.size() <= (int)STD_SET(TEXT_PARSE_MAX)
                && parse_expr(code, toks) && !toks.empty())
                val = vm_eval(toks, env, c);
            vm_set_out(c, env, v.out, val);
            break;
        }
        case VOP_STR_CAT: {
            // 字符串算子（B 类·元循环原料）：文本拼接写记忆（type=text·供 parse_expr from_concept 执行）
            // 三态取指：寄存器 > 记忆 > 字面（ra/rb 读 sreg·from_a/from_b 读记忆·缺省用字面）；ro = 结果落寄存器
            std::string sa = v.text_a, sb = v.text_b;
            if (v.ra >= 0) sa = c.sreg[v.ra & 7];
            else if (!v.from_a.empty()) sa = read_text_mem(*u, intern_read(v.from_a));
            if (v.rb >= 0) sb = c.sreg[v.rb & 7];
            else if (!v.from_b.empty()) sb = read_text_mem(*u, intern_read(v.from_b));
            std::string res = sa + sb;
            if (v.ro >= 0) { c.sreg[v.ro & 7] = res; vm_set_out(c, env, v.out, (float)res.size()); break; }
            float n = write_text_mem(*u, v.out_concept, res, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_IF: {
            // 条件块：谓词 >0 执行嵌套 body（同 while 的 body 机制·无循环无 until）。
            // body 流语义与 while body 一致：End = 中止本层序列·Stop = 传给最近 while 层退出。
            if (vm_eval(v.src, env, c) > 0.0f) {
                VmFlow f = vm_run_seq(world, u, gen, wi, v.body, env, c, fast, use_pre);
                if (f == VmFlow::End) return VmFlow::End;
                if (f == VmFlow::Stop) return VmFlow::Stop;
            }
            break;
        }
        case VOP_STR_SLICE: {
            // 运行期 start+len 取子串（str_sub.len 只吃编译期数值的补位）：haystack 三态·结果 → ro | 记忆
            std::string src = v.text_a;
            if (v.ra >= 0) src = c.sreg[v.ra & 7];
            else if (!v.text_b.empty()) src = read_text_mem(*u, intern_read(v.text_b));
            int s0 = (int)vm_eval(v.src, env, c), ln = (int)vm_eval(v.src2, env, c);
            int avail = (int)src.size() - s0;
            std::string sub = (s0 >= 0 && ln > 0 && avail > 0) ? src.substr((size_t)s0, (size_t)(ln < avail ? ln : avail)) : std::string();
            if (v.ro >= 0) { c.sreg[v.ro & 7] = sub; vm_set_out(c, env, v.out, (float)sub.size()); break; }
            float n = write_text_mem(*u, v.out_concept, sub, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_STR_EQ: {
            // 文本精确匹配（1/0）：左 = ra 寄存器 | from_concept 记忆 · 右 = a 字面量（token/关键字判定）
            std::string src = v.text_a;
            if (v.ra >= 0) src = c.sreg[v.ra & 7];
            else if (!v.text_b.empty()) src = read_text_mem(*u, intern_read(v.text_b));
            vm_set_out(c, env, v.out, src == v.text_a ? 1.0f : 0.0f);
            break;
        }
        case VOP_STR_CHR: {
            // 码 → 1 字节（发射器原料）：n 表达式求值 → 0-255 截断
            // 必须用 std::string(1, c)：char[2] 构造遇 0 得空串，二进制里直接丢字节
            float val = 0.0f;
            std::vector<Tok> toks;
            if (parse_expr(v.src_text, toks) && !toks.empty()) val = vm_eval(toks, env, c);
            if (!std::isfinite(val) || val < 0.0f || val > 255.0f) val = 0.0f;
            std::string one(1, (char)(unsigned char)val);
            if (v.ro >= 0) { c.sreg[v.ro & 7] = one; vm_set_out(c, env, v.out, 1.0f); break; }
            float n = write_text_mem(*u, v.out_concept, one, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_STR_FIND: {
            // 子串定位（-1 未命中）：haystack = ra 寄存器 | from_concept 记忆 · needle = rb 寄存器 | a 字面
            std::string src = v.ra >= 0 ? c.sreg[v.ra & 7] : read_text_mem(*u, intern_read(v.text_b));
            std::string needle = v.rb >= 0 ? c.sreg[v.rb & 7] : v.text_a;
            size_t pos = src.find(needle);
            vm_set_out(c, env, v.out, pos == std::string::npos ? -1.0f : (float)pos);
            break;
        }
        case VOP_STR_LD: {   // 概念记忆 → 寄存器（reg 下标·回执 = 字节数）
            std::string txt = v.concept_name.empty() ? std::string() : read_text_mem(*u, intern_read(v.concept_name));
            c.sreg[(int)v.ratio & 7] = txt;
            vm_set_out(c, env, v.out, (float)txt.size());
            break;
        }
        case VOP_STR_ST: {   // 寄存器 → 概念记忆（reg 下标·回执 = 字节数·空文本不落库）
            std::string txt = c.sreg[(int)v.ratio & 7];
            float n = txt.empty() ? 0.0f : write_text_mem(*u, v.out_concept, txt, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_STR_ESC: {
            // JSON 字符串转义（发射器原料）：\ → \\ ，" → \" ，换行 → \n ——与 json.dumps 字节同形
            std::string sv = v.text_a;
            if (v.ra >= 0) sv = c.sreg[v.ra & 7];
            else if (!v.text_b.empty()) sv = read_text_mem(*u, intern_read(v.text_b));
            std::string esc;
            esc.reserve(sv.size() + 8);
            for (char ch : sv) {
                if (ch == '\\') esc += "\\\\";
                else if (ch == '"') esc += "\\\"";
                else if (ch == '\n') esc += "\\n";
                else esc += ch;
            }
            if (v.ro >= 0) { c.sreg[v.ro & 7] = esc; vm_set_out(c, env, v.out, (float)esc.size()); break; }
            float n = write_text_mem(*u, v.out_concept, esc, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_POOL_PUT: {
            // 公共工作池写入：g_work_pool[k] = 值（互斥锁·回执 = 值长度）
            std::string val = v.text_a;
            if (v.ra >= 0) val = c.sreg[v.ra & 7];
            else if (!v.text_b.empty()) val = read_text_mem(*u, intern_read(v.text_b));
            { std::lock_guard<std::mutex> lk(g_work_pool_mu); g_work_pool[v.name] = val; }
            vm_set_out(c, env, v.out, (float)val.size());
            break;
        }
        case VOP_POOL_GET: {
            // 公共工作池读取：命中 → ro 寄存器 | out_concept 记忆（回执 = 长度）·缺键 → out=-1 不写出
            std::string val;
            bool hit = false;
            { std::lock_guard<std::mutex> lk(g_work_pool_mu); auto it = g_work_pool.find(v.name); if (it != g_work_pool.end()) { val = it->second; hit = true; } }
            if (!hit) { vm_set_out(c, env, v.out, -1.0f); break; }
            if (v.ro >= 0) { c.sreg[v.ro & 7] = val; vm_set_out(c, env, v.out, (float)val.size()); break; }
            if (!v.out_concept.empty()) {
                float n = write_text_mem(*u, v.out_concept, val, STD_SET(TEXT_MEM_VAL), v.decay, gen);
                vm_set_out(c, env, v.out, n);
                break;
            }
            vm_set_out(c, env, v.out, (float)val.size());
            break;
        }
        case VOP_ONCE: {
            // 引擎级一次性门：键集 = 引擎生命周期内静态（跨单位共享·不淘汰不受 WM 挤压）——
            // 首单位真执行（out=1·键入集）·已发火 → out=0 + End 中止本序列（哨兵早退）。
            // 用途 = 编译器等引擎级管线的执行节流（每单位每代 1 步早退·零风暴）。
            bool _first = g_once_fired.insert(v.name).second;
            vm_set_out(c, env, v.out, _first ? 1.0f : 0.0f);
            if (!_first) return VmFlow::End;
            break;
        }
        case VOP_SEG_CALL: {
            // 段宿主调用：name 查段函数表（one_gen 编排段宿主通道·编排进 .duy 计算留宿主）——
            // per_gen 串行执行点跑（单位语境无关）·stats 观测由段 wrapper 内部自理（临时表丢弃）
            if (!seg_call(v.name, world, gen)) return VmFlow::End;
            break;
        }
        case VOP_MEM_DEL_IF: {
            // 条件删除记忆：prefix 前缀 + max_len 长阈（表达式求值·演化位）——erase+rebuild 纪律内建
            float _ml = eval_toks(v.src, env);
            float _nd = (float)mech_mem_del_if(world, v.name, _ml);
            vm_set_out(c, env, v.out, _nd);
            break;
        }
        case VOP_STR_SUB: {
            std::string src = v.text_a;
            if (v.ra >= 0) src = c.sreg[v.ra & 7];                                    // 寄存器取指（三态最高）
            else if (!v.text_b.empty()) src = read_text_mem(*u, intern_read(v.text_b));   // from_concept：记忆取指
            int s0 = (int)(v.start_is_expr ? vm_eval(v.toks_start, env, c) : v.ratio), ln = (int)v.cap;
            std::string sub = (s0 >= 0 && s0 < (int)src.size()) ? src.substr(s0, ln > 0 ? (size_t)ln : std::string::npos) : std::string();
            if (v.ro >= 0) { c.sreg[v.ro & 7] = sub; vm_set_out(c, env, v.out, (float)sub.size()); break; }
            float n = write_text_mem(*u, v.out_concept, sub, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_STR_ORD: {
            // 首字符 ASCII 值（分派用：指令类型识别→数值比较）·ra = 寄存器取指（三态最高）
            std::string src = v.text_a;
            if (v.ra >= 0) src = c.sreg[v.ra & 7];
            else if (!v.text_b.empty()) src = read_text_mem(*u, intern_read(v.text_b));   // from_concept：记忆取指
            vm_set_out(c, env, v.out, src.empty() ? 0.0f : (float)(unsigned char)src[0]);
            break;
        }
        case VOP_STR_NUM: {
            // 数值→文本（段名构造）：n 表达式求值→数值转文本（整数 %lld·小数 %.6g·与公式渲染 num_text 同规格）→prefix 拼接→写 text 记忆
            float val = 0.0f;
            std::vector<Tok> toks;
            if (parse_expr(v.src_text, toks) && !toks.empty()) val = vm_eval(toks, env, c);
            if (!std::isfinite(val)) val = 0.0f;   // NaN/Inf 非有限值归零
            char buf[40];
            if (val == std::floor(val) && std::fabs(val) < 1e12) snprintf(buf, sizeof(buf), "%lld", (long long)val);
            else snprintf(buf, sizeof(buf), "%.6g", (double)val);
            float n = write_text_mem(*u, v.out_concept, v.text_a + buf, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_WRITE_NAMED: {
            // 双源直写：name_from 的 text=目标概念名 · val_from 概念权重=值 → wmem_add 直写 knowledge
            //（不走 remember 全语义：无长词折扣/无 relations 变更·目标概念名含 ':' = 保留命名空间拒写）
            uint32_t nc = intern_read(v.concept_name);
            std::string target_name = read_text_mem(*u, nc);
            float val = 0.0f;
            uint32_t vc = intern_read(v.val_from);
            if (vc != INVALID_ID) {
                auto it = u->wmem_idx.find(vc);
                if (it != u->wmem_idx.end())
                    for (int _mi : it->second) {
                        const Mem& m = u->world_mem[_mi];
                        if (m.type == "knowledge" && m.who == vc) { val = m.weight(gen); break; }
                    }
            }
            float ret = 0.0f;
            if (!target_name.empty() && target_name.find(':') == std::string::npos) {
                uint32_t tid = intern_read(target_name);
                if (tid == INVALID_ID) tid = intern(target_name);
                Mem m; m.type = "knowledge"; m.who = tid; m.val = val; m.gen = gen;
                m.decay = v.decay; m.log_decay = std::log(v.decay);
                wmem_add(*u, m, gen, true, true);
                ret = val;
            }
            vm_set_out(c, env, v.out, ret);
            break;
        }
        case VOP_STR_READ: {
            // 读概念的 text 记忆→复制到 out_concept（文本在记忆间的搬运·元循环的取指令）
            std::string got = read_text_mem(*u, intern_read(v.concept_name));
            float n = write_text_mem(*u, v.out_concept, got, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_HTTP_REQ: {
            // 出口算子（B 类·无白名单）：状态码进 out·响应体写 text 记忆（体积上限·超限加截断标记）
            // 限速护栏：全局每代计数（超限本代拒发·out=0·良性竞态=至多多一个窗口）
            static std::atomic<int> g_hr_gen{-1}, g_hr_cnt{0};
            if (g_hr_gen.load(std::memory_order_relaxed) != gen) {
                g_hr_gen.store(gen, std::memory_order_relaxed); g_hr_cnt.store(0, std::memory_order_relaxed);
            }
            if (g_hr_cnt.fetch_add(1, std::memory_order_relaxed) + 1 > (int)STD_SET(HTTP_RATE_PER_GEN)) {
                vm_set_out(c, env, v.out, 0.0f);
                break;
            }
            std::string url = v.url;
            if (!v.url_concept.empty())   // 运行期从该概念 text 记忆读 URL（read_text_mem 倒序读最新·str_read 同款）
                url = read_text_mem(*u, intern_read(v.url_concept));
            int status = -1; std::string rbody;
            if (!url.empty())
                status = http_req_full(url, v.method, v.req_body,
                                       (int)STD_SET(HTTP_TIMEOUT_MS), (int)STD_SET(HTTP_BODY_MAX), rbody);
            if (!v.out_concept.empty() && status >= 0) {   // 响应体落库（write_text_mem：val=TEXT_MEM_VAL·decay=步字段·空体拦截）
                std::string body_txt = rbody;
                if ((int)rbody.size() >= (int)STD_SET(HTTP_BODY_MAX)) body_txt += "\n[TRUNCATED]";
                write_text_mem(*u, v.out_concept, body_txt, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            }
            vm_set_out(c, env, v.out, (float)status);   // 回执 = HTTP 状态码（-1 网络错误·0 限速未发）
            break;
        }
        case VOP_WRITE_MEM:
            vm_set_out(c, env, v.out, op_write_mem(*u, v.memtype, v.concept_name, v.has_lit ? v.lit : vm_loc_get(c, v.from), v.decay, gen, wi));
            break;
        case VOP_SCALE_MEM: {
            float tot = 0;
            for_each_conc_mem(*u, v, [&](Mem& m){ m.scale_val(v.ratio); tot += m.val; });   // 线性缩放 ⇒ 权重缓存同步等比（新值立即生效·递推链不断）
            vm_set_out(c, env, v.out, tot);   // 回执 = 缩放后受影响记忆的强度合计
            break;
        }
        case VOP_MEASURE:
            vm_set_out(c, env, v.out, op_measure(*u, gen, v));
            break;
        case VOP_MEASURE_ALIGN:   // 坐标对齐算子保留；目标点不在引擎内（由记忆库／规则供给）——当前恒 0
            env.align_rate = 0.0f;
            break;
        case VOP_TRIG_SET: {
            float tv = vm_loc_get(c, v.from);
            if (!v.name.empty()) {
                g_trig[v.name] = tv;
            }
            vm_set_out(c, env, v.out, v.name.empty() ? 0.0f : tv);   // 回执 = 真正写进触发表的那个值（没写=0）
            break;
        }
        case VOP_EXT_LOG: {
            (void)vm_loc_get(c, v.from);
            break;
        }
        case VOP_MEM_PARSE: {
            uint32_t cid = v.concept_name.empty() ? 0u : intern_read(v.concept_name);
            for (auto& m : u->world_mem) {
                if (m.type != "text" || m.text.rfind("JSON:", 0) != 0) continue;
                if (cid != 0u && m.who != cid) continue;
                if (m.text.size() > 5 + 512) break;
                const char* jp = m.text.c_str() + 5;
                Json j = jparse(jp, m.text.c_str() + m.text.size(), 0);
                if (j.t == Json::OBJ) {
                    for (auto& kv : j.obj) {
                        const std::string& k = kv.first;
                        if (k.empty() || !((k[0] >= 'a' && k[0] <= 'z') || (k[0] >= 'A' && k[0] <= 'Z') || k[0] == '_')) continue;
                        bool ok = true;
                        for (size_t ci = 1; ci < k.size(); ci++)
                            if (!((k[ci] >= 'a' && k[ci] <= 'z') || (k[ci] >= 'A' && k[ci] <= 'Z') || (k[ci] >= '0' && k[ci] <= '9') || k[ci] == '_')) { ok = false; break; }
                        if (!ok) continue;
                        if (kv.second.t == Json::NUM) env.vars.set(k, (float)kv.second.num);
                        else if (kv.second.t == Json::STR) env.vars.set(k, (float)atof(kv.second.str.c_str()));
                    }
                }
                break;
            }
            break;
        }
        case VOP_MEM_EXEC:
            vm_set_out(c, env, v.out, op_mem_exec(world, u, gen, v, env));
            break;
        case VOP_ATTACK: {
            float av = vm_loc_get(c, v.from);
            float hit = 0.0f;
            if (av > 0.0f) {
                std::string _tid = v.target;
                if (_tid.empty()) _tid = mem_find_target(*u);
                const AttackTarget* tgt = _tid.empty() ? nullptr : attack_target_find(_tid);
                if (tgt && tgt->type == "concept_all") {
                    for (auto& tu : world) {
                        if (!tu.alive) continue;
                        for (size_t _ci = 0; _ci < tgt->concepts.size(); _ci++)
                            for_each_wmem_of(tu, intern_read(tgt->concepts[_ci]), [&](Mem& m){ m.val *= tgt->ratio; });
                    }
                    hit = av;   // 命中目标目录 ⇒ 这次真的打出去了
                }
            }
            vm_set_out(c, env, v.out, hit);   // 回执 = 实际打出的攻击力（没命中=0）
            break;
        }
        case VOP_UNIT_FOREACH: {
            if (!v.body.empty()) {
                // 通用遍历（body 形态）：对每存活单位切换单位上下文执行子步体——**用独语放开表达力**
                //（骨架演化通路·单位级逻辑可表达）——现场快照恢复（env 单位四字段）·嵌套深度防护·
                // 子步体解释执行（不进独语机特化——thread_local 寄存器堆不可重入契约）
                static int _depth = 0;
                if (_depth > 0) { fprintf(stderr, "[vm] unit_foreach 嵌套暂不支持 - 跳过\n"); return VmFlow::End; }
                int n_hit = 0;   // body 形态回执 = 作用到的单位数（无强度合计语义·tot 不适用）
                const Unit* _su = env.u; float _sx = env.ux, _sy = env.uy; int _sl = env.level;
                _depth++;
                for (auto& tu : world) {
                    if (!tu.alive) continue;
                    env.u = &tu; env.ux = tu.x; env.uy = tu.y; env.level = tu.level;
                    VmFlow f = vm_run_seq(world, &tu, gen, wi, v.body, env, c, fast, use_pre);
                    if (f == VmFlow::Stop) { _depth--; env.u = _su; env.ux = _sx; env.uy = _sy; env.level = _sl; return VmFlow::Stop; }
                    n_hit++;   // body End = 跳过该单位继续下一单位（continue 语义）
                }
                _depth--;
                env.u = _su; env.ux = _sx; env.uy = _sy; env.level = _sl;   // 现场恢复
                // ⚠ body 内 write_var 写入的变量会残留到遍历结束后（单位级作用域未隔离·已知取舍——
                //   骨架写 body 时只作单位内暂存·跨单位传递用 out 回执）
                // body 形态回执 = 作用到的单位数（tot 在 body 形态恒 0·无意义；n_hit 才是可导出的回执）
                vm_set_out(c, env, v.out, (float)n_hit);
                vm_set_out(c, env, v.n_out, (float)n_hit);
                break;
            }
            int n_hit = 0; float tot = 0;
            if (v.kind == 1) {
                for (auto& tu : world) {
                    if (!tu.alive) continue;
                    int nm = 0;
                    for_each_conc_mem(tu, v, [&](Mem& m){ m.val *= v.ratio; tot += m.val; nm++; });
                    if (nm) n_hit++;
                }
            }
            vm_set_out(c, env, v.out, tot);                  // 回执 = 作用到的量（全体受影响记忆的强度合计·随缩放递减）
            vm_set_out(c, env, v.n_out, (float)n_hit);       // 第二回执 = 作用到的单位数
            break;
        }
        case VOP_PROBE_SENSE: {   // 探测感知：白名单端点状态 → 概念记忆（拒绝_<名>/开放_<名>/盲区_<名>/连通_<名>·节流零写）
            vm_set_out(c, env, v.out, probe_sense_apply(*u, gen, wi, v.decay));   // 回执 = 本轮写进记忆的感知强度合计
            break;
        }
        case VOP_VERIFY_LIB:   // 公式库验算（per_gen·world 级·u==nullptr 代末执行）
            if (u != nullptr) break;
            vm_set_out(c, env, v.out, (float)verify_lib_run(gen, v.every));   // 回执 = 本轮验算命中数
            break;
        case VOP_WRITE_PRIM: {
            // 引擎自写原语——单位 PRIM:{...} 设计记忆 → 校验（A 类算子白名单）→ 暂存（代末落盘热重载）
            if (g_prim_staged || g_last_selfwrite_gen == gen) { vm_set_out(c, env, v.out, 0.0f); break; }   // 同代最多一次自写
            float wn = 0.0f;   // 回执 = 本次推动落盘的算子步数（没写成=0）
            for (auto rit = u->world_mem.rbegin(); rit != u->world_mem.rend(); ++rit) {
                auto& m = *rit;   // 倒序扫描=取最新（同 read_text_mem 倒序约定·旧发射件不遮蔽新件）
                if (m.type != "text" || m.text.rfind("PRIM:", 0) != 0) continue;
                if (m.text.size() > 5 + 65536) { selfwrite_rej_log("PRIM 设计超长（>64KB 协议上限）- 忽略", gen); continue; }   // 协议边界：自写载荷上限（防解析风暴·jparse 步数预算随长度缩放兜底）——跳过本条继续扫描，不遮蔽其余设计
                const char* jp = m.text.c_str() + 5;
                Json j = jparse(jp, m.text.c_str() + m.text.size(), 0);
                if (j.t != Json::OBJ) { selfwrite_rej_log("PRIM 设计解析失败 - 忽略", gen); break; }
                const Json* kp = j.get("key");
                if (!kp || kp->t != Json::STR || kp->str.empty()) { selfwrite_rej_log("PRIM 设计缺 key - 忽略", gen); break; }
                PrimDef d;
                std::string perr;
                if (!prim_parse_def(kp->str, j, d, perr, true)) { selfwrite_rej_log(std::string("PRIM '") + kp->str + "' 校验失败: " + perr + " - 拒绝", gen); break; }
                if (d.steps.empty()) { selfwrite_rej_log(std::string("PRIM '") + kp->str + "' 无算子序列 - 拒绝", gen); break; }
                // 表达式算子必须有取指源（src 或 from_concept）：**两个皆空 ⇒ 拒绝**。
                // 成因：骨架从空载体（如尚未进食的 code_mem）读到空文本 ⇒ 拼出的载荷
                //   eval_expr src="" ⇒ schema 认为字段存在即合法 ⇒ 自写出的原语是废的·
                //   而 write_prim 按 key 覆盖 ⇒ **空版本会盖掉上一代的好版本**。
                //   注：from_concept 形式（元循环取指）src 本就为空 ⇒ 不能只看 src。
                {
                    bool _nosrc = false;
                    for (const auto& stp : d.steps) {
                        if (stp.op != "eval_expr" && stp.op != "parse_expr") continue;
                        bool has_src = false, has_from = false;
                        for (const auto& fld : stp.f) {
                            if (fld.k == "src" && !fld.s.empty()) has_src = true;
                            if (fld.k == "from_concept" && !fld.s.empty()) has_from = true;
                        }
                        if (!has_src && !has_from) { _nosrc = true; break; }
                    }
                    if (_nosrc) { selfwrite_rej_log(std::string("PRIM '") + kp->str + "' 表达式算子无取指源（src 与 from_concept 皆空）- 拒绝", gen); break; }
                }
                if (!prim_write_allow(kp->str, gen)) break;   // 冷却：同 key 20 代内不重复落盘（防每代热重载风暴）
                std::string h = fnv1a_hex(m.text);
                auto it = g_written_hash.find(d.key);
                if (it != g_written_hash.end() && it->second == h) break;   // 内容未变不写（脏检·防反馈环）
                g_prim_staged = true; g_prim_staged_key = d.key; g_prim_staged_payload = m.text;
                wn = (float)d.steps.size();
                break;
            }
            vm_set_out(c, env, v.out, wn);
            break;
        }
        case VOP_WRITE_RULE: {
            // 引擎自写规则——单位 RULE:{...} 设计记忆 → 预检 → 暂存（代末落盘热重载）
            if (g_rule_staged || g_last_selfwrite_gen == gen) { vm_set_out(c, env, v.out, 0.0f); break; }
            float wn = 0.0f;   // 回执 = 本次推动落盘的规则步数（没写成=0）
            for (auto& m : u->world_mem) {
                if (m.type != "text" || m.text.rfind("RULE:", 0) != 0) continue;
                if (m.text.size() > 5 + 8192) break;
                // 生态自变异：RULE 设计预检前参数微调变异
                //（只扰动数值参数·结构不动·预检/脏检照旧兜底）
                if (frand() < g_l4_rate_rule) {
                    std::string _rout;
                    if (l4_mutate_rule_text(m.text, _rout, gen)) {
                        static int _l4_rule_log_gen = -1;
                        if (gen % 100 == 0 && _l4_rule_log_gen != gen) { _l4_rule_log_gen = gen; fprintf(stderr, "[l4] rule-mut gen=%d: %s\n", gen, _rout.c_str()); }   // 按代节流（每 100 代一行）
                        m.text = _rout;   // 变异写入单位记忆（可死性继承）
                    }
                }
                const char* jp = m.text.c_str() + 5;
                Json j = jparse(jp, m.text.c_str() + m.text.size(), 0);
                if (j.t != Json::OBJ) { selfwrite_rej_log("RULE 设计解析失败 - 忽略", gen); break; }
                const Json* id = j.get("id");
                if (!id || id->t != Json::STR || id->str.empty()) { selfwrite_rej_log("RULE 设计缺 id - 忽略", gen); break; }
                if (!l4_rule_allow(id->str, gen)) break;   // 规则冷却：同 id 20 代内不重复落盘（防热重载风暴）
                const Json* sc = j.get("scope");
                if (!sc || sc->t != Json::STR || (sc->str != "per_unit" && sc->str != "per_gen")) { selfwrite_rej_log(std::string("RULE '") + id->str + "' scope 非法 - 忽略", gen); break; }
                const Json* sts = j.get("steps");
                if (!sts || sts->t != Json::ARR || sts->arr.empty()) { selfwrite_rej_log(std::string("RULE '") + id->str + "' 无 steps - 忽略", gen); break; }
                bool bad = false;
                for (auto& sj : sts->arr) {
                    const Json* op = sj.get("op");
                    if (!op || op->t != Json::STR) { bad = true; break; }
                    const PrimDef* pd = prim_find(op->str);
                    if ((!pd || pd->steps.empty()) && op->str != g_prim_staged_key) {   // 本代新写原语可被同一闭环引用
                        selfwrite_rej_log(std::string("RULE '") + id->str + "' 引用不可执行原语 '" + op->str + "' - 拒绝", gen);
                        bad = true; break;
                    }
                }
                if (bad) break;
                std::string h = fnv1a_hex(m.text);
                auto it = g_written_hash.find("rule:" + id->str);
                if (it != g_written_hash.end() && it->second == h) break;   // 脏检
                g_rule_staged = true; g_rule_staged_payload = m.text;
                wn = (float)sts->arr.size();
                break;
            }
            vm_set_out(c, env, v.out, wn);
            break;
        }
        case VOP_STOP:   // 循环停止命令：src 空 = 无条件停，否则 >0 才停
            if (v.src.empty()) return VmFlow::Stop;
            if (vm_eval(v.src, env, c) > 0.0f) return VmFlow::Stop;
            break;
        case VOP_CALL: {   // 调用原语 / 程序仓程序（装载期已展开进 v.body·此处只跑）
            if (v.body.empty()) break;   // 目标缺失或未展开 ⇒ 跳过（装载期已报错）
            if (c.depth >= (int)STD_SET(VM_CALL_MAX_DEPTH)) break;   // 深度兜底（环本应在装载期被拒）
            VmCtx sub; sub.fast = c.fast; sub.depth = c.depth + 1;
            // 传参：字段名 = 被调用者要读的变量名·字段值 = 调用方槽名（'_' 前缀取局部槽·否则取规则变量表）
            //   值写进**共享**变量表 ⇒ 被调用者 `read_var` 直接读到（与跨原语传值的既有口径一致）
            for (auto& a : v.call_args) {
                float av = (!a.second.empty() && a.second[0] == '_') ? vm_loc_get(c, a.second) : env.vars.get(a.second);
                env.vars.set(a.first, av);
            }
            // 被调用者局部槽独立（不污染调用方）·规则变量表共享（write_var/read_var 跨原语可见）
            VmFlow f = vm_run_seq(world, u, gen, wi, v.body, env, sub, fast, false);
            (void)f;   // 被调用者提前 End = 只是它自己返回·不向上传染
            if (!v.out.empty() && !v.call_ret.empty()) {
                // 回执：'_' 前缀 = 被调用者局部槽（随 sub 蒸发·此处取回）·否则 = 共享变量表
                float rv = (v.call_ret[0] == '_') ? vm_loc_get(sub, v.call_ret) : env.vars.get(v.call_ret);
                vm_set_out(c, env, v.out, rv);
            }
            break;
        }
        case VOP_WHILE: {
            // 每轮：先跑一遍循环体 → 再判停止。循环体内守卫不满足 = 整条中止；停止命令 = 只退出本层。
            // 轮数护栏：until 恒假时不得无界转——装载校验只保证 until 挂在会变的量上，不保证它一定会成真。
            int n_iter = 0;
            const int n_max = (int)STD_SET(VM_WHILE_MAX_ITER);
            while (n_iter < n_max) {
                VmFlow f = vm_run_seq(world, u, gen, wi, v.body, env, c, fast, use_pre);
                n_iter++;
                if (f == VmFlow::End) return VmFlow::End;
                if (f == VmFlow::Stop) break;
                if (vm_eval(v.src, env, c) > 0.0f) break;   // until（>0 停）
            }
            vm_set_out(c, env, v.out, (float)n_iter);   // 回执 = 实际迭代次数（循环作用到的量就是它跑了几轮）
            break;
        }
        case VOP_PRIM_DUMP: {
            // 自省：在役原语定义 → JSON 文本 → 落 text 记忆（新语言读取自身算子序列的通路）
            std::string txt;
            if (!v.concept_name.empty()) {
                auto it = g_primitives.find(v.concept_name);
                if (it != g_primitives.end()) txt = prim_ser_def(it->second);
            }
            float n = write_text_mem(*u, v.out_concept, txt, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);   // 回执 = 落库长度（原语不存在 = 空文本不落·回执 0）
            break;
        }
        case VOP_NOW: {
            // 墙钟时间戳（秒·double 转 float——float 精度约 ±64 秒·只作粗粒度时间戳/文件名/缓存键用）
            double sec = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
            vm_set_out(c, env, v.out, (float)sec);
            break;
        }
        case VOP_SELF_PATH: {
            // 工作目录（进程 cwd）——外部路径构造与 proc 调用的相对基准
            // 先问长度再取（不定缓冲上限·零裸数）
            std::string p;
            DWORD need = GetCurrentDirectoryW(0, nullptr);
            if (need > 0) {
                std::wstring w((size_t)need, L'\0');
                DWORD dn = GetCurrentDirectoryW(need, &w[0]);
                if (dn > 0 && dn < need) p = wstr_to_utf8(w.data(), (int)dn);
            }
            float n = write_text_mem(*u, v.out_concept, p, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_ENV_GET: {
            // 环境变量读取（键受白名单约束·未授权键取空）——配置注入通道，不落未授权值
            std::string val;
            if (env_allow(v.name)) {
                std::wstring wn(v.name.begin(), v.name.end());
                DWORD need = GetEnvironmentVariableW(wn.c_str(), nullptr, 0);
                if (need > 0) {
                    std::wstring w((size_t)need, L'\0');
                    DWORD gn = GetEnvironmentVariableW(wn.c_str(), &w[0], need);
                    if (gn > 0 && gn < need) val = wstr_to_utf8(w.data(), (int)gn);
                }
            }
            float n = write_text_mem(*u, v.out_concept, val, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_FILE_READ: {
            // 白名单相对路径 → 文件内容 → text 记忆（体积上限 FILE_IO_MAX）
            std::string p, txt;
            if (file_path_allow(v.name, false, p)) {
                FILE* f = fopen(p.c_str(), "rb");
                if (f) {
                    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
                    if (sz > 0 && sz <= (long)STD_SET(FILE_IO_MAX)) { txt.resize((size_t)sz); fread(&txt[0], 1, (size_t)sz, f); }
                    fclose(f);
                }
            }
            float n = write_text_mem(*u, v.out_concept, txt, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_CODE_READ: {
            // code_mem（进食/演化的落点·独立载体）→ 本单位 text 记忆
            // 用途：把演化产物搬到 str_* 能读的载体 ⇒ 让它成为新原语的内容源
            uint32_t cid = v.concept_name.empty() ? 0u : intern_read(v.concept_name);
            std::string txt;
            {
                std::vector<int> hits;
                for (int _ci = 0; _ci < (int)u->code_mem.size(); _ci++) {
                    if (cid != 0u && u->code_mem[(size_t)_ci].tag != cid) continue;
                    hits.push_back(_ci);
                }
                if (!hits.empty()) {
                    int pick = v.rotate ? (gen % (int)hits.size()) : 0;
                    txt = u->code_mem[(size_t)hits[pick]].text;
                }
            }
            float n = write_text_mem(*u, v.out_concept, txt, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, n);
            break;
        }
        case VOP_FILE_WRITE: {
            // 内容来源：kind=2 = from_var 烘焙文本（SKEL_GEN 骨架生成通路·编译期已固化）；否则概念记忆
            std::string p, src;
            if (v.kind == 2) src = v.text_a;
            if (!v.concept_name.empty()) src = read_text_mem(*u, intern_read(v.concept_name));
            if (!src.empty() && src.back() != '\n') src += '\n';   // 文本文件尾换行标准化（生成件质量）
            float n = 0;
            if (!src.empty() && file_path_allow(v.name, true, p)) {
                if (atomic_write_path(p, src)) n = (float)src.size();   // 临时文件+rename：多单位同写不互剁
            }
            vm_set_out(c, env, v.out, n);   // 回执 = 实际写入字节数（未授权/空内容/写失败 = 0）
            break;
        }
        case VOP_PROC_RUN: {
            // 白名单命令 → 派生进程（stdout/stderr 走管道·不经 shell）→ 输出落记忆·回执 = 退出码
            int exit_code = -1;
            std::string got;
            if (proc_allow(v.name)) {
                HANDLE rd = nullptr, wr = nullptr;
                SECURITY_ATTRIBUTES sa = {}; sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE;
                if (CreatePipe(&rd, &wr, &sa, 0)) {
                    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);   // 读端不继承
                    STARTUPINFOA si = {}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
                    si.hStdOutput = wr; si.hStdError = wr;
                    PROCESS_INFORMATION pi = {};
                    std::string cmdline = v.name;
                    if (!v.text_a.empty()) cmdline += " " + v.text_a;
                    std::vector<char> cl(cmdline.begin(), cmdline.end()); cl.push_back('\0');
                    if (CreateProcessA(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                       nullptr, nullptr, &si, &pi)) {
                        CloseHandle(wr); wr = nullptr;
                        WaitForSingleObject(pi.hProcess, (DWORD)STD_SET(PROC_TIMEOUT_MS));
                        DWORD ec = 0;
                        if (GetExitCodeProcess(pi.hProcess, &ec)) exit_code = (int)ec;
                        char buf[4096]; DWORD n = 0;
                        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n > 0
                               && got.size() < (size_t)STD_SET(FILE_IO_MAX)) got.append(buf, n);
                        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
                    }
                    if (wr) CloseHandle(wr);
                    CloseHandle(rd);
                }
            }
            if (!v.out_concept.empty())
                write_text_mem(*u, v.out_concept, got, STD_SET(TEXT_MEM_VAL), v.decay, gen);
            vm_set_out(c, env, v.out, (float)exit_code);   // 回执 = 退出码（未授权/派生失败 = -1）
            break;
        }
        default: break;
        }
    }
    return VmFlow::Go;
}
// 返回值经 ret_out 出参交回调用方：has=false 表示本原语没有返回值（不拿 0 冒充）。
// 取值口径与 eval_expr 的 out 一致——'_' 前缀取 VM 局部变量，否则取单位变量
//（ret 指向形参时编译期已换成规则绑定的实际变量名，这里拿到的是换过的名字）。
// 周期节流 = prim_run 声明（声明即调度·rules_apply 路由）——vm_exec 不再做 gen%N 门。
static void vm_exec(std::vector<Unit>& world, Unit* u, int gen, const WorldInfo& wi, std::vector<VmStep>& st,
                    RuleEnv& env, bool fast, bool use_pre, const std::string& ret, PrimRet* ret_out) {
    if (ret_out) *ret_out = PrimRet{};
    g_prim_exec_count.fetch_add(1, std::memory_order_relaxed);
    VmCtx c; c.fast = fast;
    if (vm_run_seq(world, u, gen, wi, st, env, c, fast, use_pre) == VmFlow::End) return;   // 中途守卫不满足 ⇒ 没有结果
    // 走完全部 steps ⇒ 按 ret 取值交回调用方（没执行完就没有结果）
    if (ret_out && !ret.empty()) {
        std::string n = (!ret.empty() && ret[0] == '$') ? ret.substr(1) : ret;
        if (!ret.empty() && ret[0] == '_') ret_out->v = vm_loc_get(c, ret);
        else ret_out->v = env.vars.get(n);
        ret_out->has = true;
    }
}

// 原语执行
// 概念 id 缓存（-1=未解析 → 查表；INVALID_ID 不缓存——概念可能在预驻留/注入后才 intern）
// FAST 代码：单位持 code:fast 记忆（text="FAST:OP1,OP2"）→ 匹配原语跳过 cond/prob（确定性快捷执行·省求值开销）
bool fast_has(const std::string& ops, const std::string& op) {
    size_t pos = 0;
    while (pos <= ops.size()) {
        size_t c = ops.find(',', pos);
        std::string tok = (c == std::string::npos) ? ops.substr(pos) : ops.substr(pos, c - pos);
        if (tok == op) return true;
        if (c == std::string::npos) break;
        pos = c + 1;
    }
    return false;
}

// 原语返回值落到规则 step 声明的 out 变量（未声明 out 就不接——不是所有调用方都想要这个回执）
void exec_step(std::vector<Unit>& world, Unit& u, int gen, const WorldInfo& wi, RuleStep& s, RuleEnv& env, bool fast) {
// 原语 = 算子序列：独语执行机优先（调用点特化函数·闭包内联+常量烘焙·武装门在刷新期）·否则 VM 解释执行
// （per_unit·use_pre=true 代级预计算）
    if (s.duy_special) {
        DuyFrame f;
        f.world = &world; f.unit = &u; f.gen = gen; f.env = &env; f.wi = &wi;
        f.hosts = kDuyHost; f.fast = fast;
        // 回执：与 vm_exec 同口径——走完才有值（中止 = 无回执）·独语机回执经 RET 寄存器直出
        //（ret "$param" = 组件结果寄存器·"_local" = 局部寄存器——不走 ret_vm 字符串读回）
        // 特化函数零参数（常量烘焙+闭包内联）·逐单位纯指令执行
        if (!duy_vm_run(*s.duy_special, f, nullptr, 0) || !f.ret_has) return;
        if (!s.out.empty()) env.vars.set(s.out, (float)f.ret.num);
        return;
    }
    PrimRet pr;
    vm_exec(world, &u, gen, wi, s.vms, env, fast, true, s.ret_vm, s.out.empty() ? nullptr : &pr);
    if (pr.has) env.vars.set(s.out, pr.v);
}
// ══ 组件沙箱（C++ 侧 shadow）：隔离执行 .duy 组件——临时 Unit+隔离 world·世界副作用守门 ══
// 用途：gen 件行为验收（组件级行为对拍）/ 组件局部语义回归测量。
// 守门：效果签名 ⊆ {R_LOCAL, W_LOCAL, R_WORLD, RNG, TIME} 才执行——含 W_WORLD/EXTERNAL/
// CALL_DYN/EVENT 的组件拒绝（世界组件验收走真生态短跑：隔离语境跑不出时序语义）。
// shadow 显式实参应用（单一源·两执行模式共用）：'n'/'s'/'a' → RuleStep 字段（step_field_type 同映射）
static void shadow_apply_args(RuleStep& s, const Json* args) {
    // 键名 = RuleStep 字段名（step_field_type 映射同源）·'a' 类按键名分派（source 独立槽·其余入 concepts）
    if (!args || args->t != Json::OBJ) return;
    for (auto& kv : args->obj) {
        const std::string& nm = kv.first;
        const Json& v = kv.second;
        if (v.t == Json::NUM) {
            float f = (float)v.num;
            if (nm == "val") s.val = f; else if (nm == "decay") s.decay = f;
            else if (nm == "ratio") s.ratio = f; else if (nm == "coef") s.coef = f;
            else if (nm == "cap") s.cap = f; else if (nm == "radius") s.radius = f;
            else if (nm == "every") s.every = (int)f;
        } else if (v.t == Json::STR) {
            if (nm == "concept") s.concept_name = v.str; else if (nm == "var") s.var = v.str;
            else if (nm == "boost_var") s.boost_var = v.str; else if (nm == "target") s.target = v.str;
            else if (nm == "trig_out") s.trig_out = v.str; else if (nm == "skel_file") s.skel_file = v.str;
            else if (nm == "skel_text") s.skel_text = v.str;   // SKEL_GEN 类组件 args 注入通路
        } else if (v.t == Json::ARR) {
            if (nm == "source") { for (auto& e : v.arr) if (e.t == Json::STR) s.source.push_back(e.str); }   // source 独立槽（measure/pressure 绑定）
            else { for (auto& e : v.arr) if (e.t == Json::STR) s.concepts.push_back(e.str); }   // concepts 及其余 'a' 键
        }
    }
}

bool shadow_component_run(const std::string& text, const Json* args, Json& out, std::string& err) {
    auto _jnum = [](double v) { Json j; j.t = Json::NUM; j.num = v; return j; };
    auto _jstr = [](const std::string& v) { Json j; j.t = Json::STR; j.str = v; return j; };
    Json arr;
    if (!duy_parse_components(text, arr, err)) return false;
    if (arr.arr.empty()) { err = "shadow 无组件声明"; return false; }
    const Json& comp = arr.arr[0];
    const Json* kj = comp.get("key");
    if (!kj || kj->t != Json::STR) { err = "shadow 组件缺 key"; return false; }
    PrimDef d;
    if (!prim_parse_def(kj->str, comp, d, err, false)) { err = "shadow 装载拒绝: " + err; return false; }
    // 编译（args 显式实参优先——缺省 = 步体字面默认在役·骨架精度契约同源）
    RuleStep s;
    s.op = kj->str;
    shadow_apply_args(s, args);
    if (!vm_compile(d, s, s.vms, s.ret_vm, err)) { err = "shadow 编译失败: " + err; return false; }
    for (auto& vm : s.vms) s.eff |= vm_op_effects(vm.op);
    // 世界副作用守门（拒绝回执含算子 VOP 明细）
    const unsigned BLOCK = EFF_W_WORLD | EFF_EXTERNAL | EFF_CALL_DYN | EFF_EVENT;
    if (s.eff & BLOCK) {
        Json rej; rej.t = Json::ARR;
        for (auto& vm : s.vms)
            if (vm_op_effects(vm.op) & BLOCK) rej.arr.push_back(_jnum(vm.op));
        out.t = Json::OBJ;
        out.obj.push_back({"key", _jstr(kj->str)});
        out.obj.push_back({"rejected_vops", std::move(rej)});
        err = "shadow 拒绝：组件含世界副作用算子（W_WORLD/EXTERNAL/CALL_DYN/EVENT）——需真生态短跑验收";
        return false;
    }
    // 隔离执行：合成单位（L5 满能力·零记忆·坐标原点）+ 单位 world + 零 WorldInfo
    std::vector<Unit> world(1);
    Unit& u = world[0];
    u.alive = true; u.level = 5;
    WorldInfo wi{};
    RuleEnv env;
    env.u = &u; env.alive = 1; env.level = 5;   // $概念读数上下文（规则执行层同款）
    PrimRet pr;
    vm_exec(world, &u, 0, wi, s.vms, env, false, false, s.ret_vm, &pr);
    // 回执（观测面：ret 值/步数/效果签名/合成单位记忆副作用/精度契约）
    Json vops; vops.t = Json::ARR;
    for (auto& vm : s.vms) vops.arr.push_back(_jnum(vm.op));
    out.t = Json::OBJ;
    out.obj.push_back({"key", _jstr(kj->str)});
    out.obj.push_back({"steps", _jnum((double)s.vms.size())});
    out.obj.push_back({"vops", std::move(vops)});
    out.obj.push_back({"eff", _jnum((double)s.eff)});
    out.obj.push_back({"ret_slot", _jstr(s.ret_vm)});
    out.obj.push_back({"ret_has", _jnum(pr.has ? 1 : 0)});
    out.obj.push_back({"ret_value", _jnum(pr.has ? (double)pr.v : 0.0)});
    out.obj.push_back({"shadow_mem", _jnum((double)u.world_mem.size())});
    out.obj.push_back({"precision", _jnum((double)d.precision)});
    return true;
}
// ── 组件指纹采样（影子对拍数据面）：N 组固定种子随机输入 → 行为指纹（{ret, mem} 采样表）──
// 用途：①gen 件在役前行为预检（装载校验=结构级·指纹=行为级）②版本对照（refactor --update 前后
// 指纹 diff = 行为变化告警）③dmut 演化产物判分（与基准版本指纹比）。
// 可比性设计：固定种子 mt19937（每组 fresh seed = 种子基 + 组号）——同组件任意两版采样输入序列
// 一致 ⇒ 指纹 diff 有效。确定性判定 = 第 0 组输入原样重跑比 ret。
bool shadow_fingerprint_run(const std::string& text, int n, const Json* args, Json& out, std::string& err) {
    auto _jnum = [](double v) { Json j; j.t = Json::NUM; j.num = v; return j; };
    auto _jstr = [](const std::string& v) { Json j; j.t = Json::STR; j.str = v; return j; };
    Json arr;
    if (!duy_parse_components(text, arr, err)) return false;
    if (arr.arr.empty()) { err = "fingerprint 无组件声明"; return false; }
    const Json& comp = arr.arr[0];
    const Json* kj = comp.get("key");
    if (!kj || kj->t != Json::STR) { err = "fingerprint 组件缺 key"; return false; }
    PrimDef d;
    if (!prim_parse_def(kj->str, comp, d, err, false)) { err = "fingerprint 装载拒绝: " + err; return false; }
    // 'n' 类参数清单（随机化目标·'e' 类编译期烘焙不随机·'s'/'a' 不随机）
    std::vector<std::string> num_params;
    for (auto& p : d.params) if (p.second == 'n') num_params.push_back(p.first);
    WorldInfo wi{};
    const unsigned SEED_BASE = 20261026u;
    // 单一组输入构造（固定种子·两版可比·主循环与确定性重放共用 = 单一源）：随机 'n' 参数 + 随机记忆布局
    auto build_case = [&](int run, RuleStep& s, std::vector<Unit>& world) -> int {
        std::mt19937 rng(SEED_BASE + (unsigned)run);
        for (auto& nm : num_params) {
            float v = std::uniform_real_distribution<float>(0.0f, 10.0f)(rng);
            if (nm == "val") s.val = v; else if (nm == "decay") s.decay = v;
            else if (nm == "ratio") s.ratio = v; else if (nm == "coef") s.coef = v;
            else if (nm == "cap") s.cap = v; else if (nm == "radius") s.radius = v;
            else if (nm == "every") s.every = (int)v;
        }
        int mem_n = (int)(rng() % 4);
        world.clear();
        world.emplace_back();
        world[0].alive = true; world[0].level = 5;
        for (int k = 0; k < mem_n; k++) {
            Mem m;
            std::string _cn = "shadow:c" + std::to_string(k % 3);
            uint32_t _cid = intern_read(_cn);
            if (_cid == INVALID_ID) _cid = intern(_cn);   // 兜底（remember/resolve_concept 同口径——intern_read 只查不增）
            m.type = "knowledge"; m.who = _cid;
            m.val = 0.5f + (float)(rng() % 100) / 100.0f; m.gen = 0; m.decay = 1.0f;
            m.text = "shadow采样记忆" + std::to_string(k);
            world[0].wmem_idx[m.who].push_back((int)world[0].world_mem.size());   // 同步建读索引（remember 同款·不建 = $概念读数查空恒 0）
            world[0].world_mem.push_back(std::move(m));
        }
        return mem_n;
    };
    Json samples; samples.t = Json::ARR;
    std::vector<double> rets;
    int deterministic = 1;
    unsigned eff0 = 0;   // 首组效果签名（各组同组件同算子序列·签名一致）
    for (int run = 0; run < n; run++) {
        RuleStep s; s.op = kj->str;
        shadow_apply_args(s, args);   // 显式实参（'s'/'a' 类·'n' 类随后被固定种子随机化覆盖 = 随机输入）
        std::vector<Unit> world;
        int mem_n = build_case(run, s, world);
        std::vector<VmStep> vms; std::string ret_vm;
        if (!vm_compile(d, s, vms, ret_vm, err)) { err = "fingerprint 编译失败(run " + std::to_string(run) + "): " + err; return false; }
        unsigned eff = 0;
        for (auto& vm : vms) eff |= vm_op_effects(vm.op);
        if (run == 0) {
            eff0 = eff;
            const unsigned BLOCK = EFF_W_WORLD | EFF_EXTERNAL | EFF_CALL_DYN | EFF_EVENT;
            if (eff & BLOCK) {
                out.t = Json::OBJ;
                out.obj.push_back({"key", _jstr(kj->str)});
                out.obj.push_back({"rejected_run", _jnum((double)run)});
                err = "fingerprint 拒绝：组件含世界副作用算子（W_WORLD/EXTERNAL/CALL_DYN/EVENT）——需真生态短跑验收";
                return false;
            }
        }
        PrimRet pr;
        {
            RuleEnv env;
            env.u = &world[0]; env.alive = 1; env.level = 5; env.gen = 0;   // $概念读数上下文（规则执行层同款）
            vm_exec(world, &world[0], 0, wi, vms, env, false, false, ret_vm, &pr);
        }
        rets.push_back(pr.has ? (double)pr.v : 0.0);
        Json e; e.t = Json::OBJ;
        e.obj.push_back({"run", _jnum((double)run)});
        e.obj.push_back({"mem_in", _jnum((double)mem_n)});
        e.obj.push_back({"ret_value", _jnum(rets.back())});
        e.obj.push_back({"shadow_mem", _jnum((double)world[0].world_mem.size())});
        samples.arr.push_back(std::move(e));
        // 确定性判定（仅第 0 组：同种子重放 = 同输入 → 重跑比 ret——非确定性检出·复用 build_case 单一源）
        if (run == 0) {
            RuleStep s2; s2.op = kj->str;
            std::vector<Unit> w3;
            build_case(0, s2, w3);
            std::vector<VmStep> vms2; std::string ret_vm2;
            if (!vm_compile(d, s2, vms2, ret_vm2, err)) { err = "fingerprint 重放编译失败: " + err; return false; }
            PrimRet pr3;
            {
                RuleEnv env3;
                env3.u = &w3[0]; env3.alive = 1; env3.level = 5; env3.gen = 0;   // $概念读数上下文
                vm_exec(w3, &w3[0], 0, wi, vms2, env3, false, false, ret_vm2, &pr3);
            }
            double r3v = pr3.has ? (double)pr3.v : 0.0;
            deterministic = (r3v == rets[0]) ? 1 : 0;
        }
    }
    bool varies = false;
    for (size_t i = 1; i < rets.size(); i++) if (rets[i] != rets[0]) varies = true;
    out.t = Json::OBJ;
    out.obj.push_back({"key", _jstr(kj->str)});
    out.obj.push_back({"n", _jnum((double)n)});
    out.obj.push_back({"samples", std::move(samples)});
    out.obj.push_back({"varies", _jnum(varies ? 1 : 0)});
    out.obj.push_back({"deterministic", _jnum((double)deterministic)});
    out.obj.push_back({"eff", _jnum((double)eff0)});
    out.obj.push_back({"precision", _jnum((double)d.precision)});
    return true;
}
void exec_gen_step(std::vector<Unit>& world, int gen, RuleStep& s, RuleEnv& env) {
// per_gen VM 路径（use_pre=false·永远运行时求值）
    static const WorldInfo _wi_gen{};
    PrimRet pr;
    vm_exec(world, nullptr, gen, _wi_gen, s.vms, env, false, false, s.ret_vm, s.out.empty() ? nullptr : &pr);
    if (pr.has) env.vars.set(s.out, pr.v);
}

// 自写闭环结算（代末·循环外应用——不在 g_rules 迭代中重建·防迭代器失效）
void selfwrite_settle(int gen) {
// 自写闭环结算（代末·循环外应用——不在 g_rules 迭代中重建·防迭代器失效）
if (g_prim_staged) {
    g_prim_staged = false;
    g_last_selfwrite_gen = gen;
    const char* jp = g_prim_staged_payload.c_str() + 5;
    Json j = jparse(jp, g_prim_staged_payload.c_str() + g_prim_staged_payload.size(), 0);
    if (j.t == Json::OBJ) {
        const Json* kp = j.get("key");
        PrimDef d; std::string perr;
        if (kp && kp->t == Json::STR && prim_parse_def(kp->str, j, d, perr, true) && !d.steps.empty()) {
            g_written_hash[d.key] = fnv1a_hex(g_prim_staged_payload);
            prim_write_note(d.key, gen);   // 冷却记录（同 key 20 代内不重复落盘）
            {
                std::string serr = prim_upsert_save(g_prim_path, d);
                if (serr.empty()) {
                    fprintf(stderr, "[selfwrite] 引擎自写原语 '%s' 落盘→热重载\n", d.key.c_str());
                    load_primitives(g_prim_path);
                    load_rules(g_rules_path);
                } else fprintf(stderr, "[selfwrite] 原语落盘失败: %s\n", serr.c_str());
            }
        }
    }
}
if (g_rule_staged) {
    g_rule_staged = false;
    g_last_selfwrite_gen = gen;
    std::string payload = g_rule_staged_payload.substr(5);
    std::string rid = rule_obj_id(payload);
    if (!rid.empty() && engine_rule_write(payload)) {
        g_written_hash["rule:" + rid] = fnv1a_hex(g_rule_staged_payload);
        l4_rule_note(rid, gen);   // 规则自写冷却记录（同 id 20 代内不重复落盘）
        fprintf(stderr, "[selfwrite] 引擎自写规则 '%s' 落盘→热重载\n", rid.c_str());
        load_rules(g_rules_path);
    }
}
// 自写拒绝汇总（每代一行·详情已节流为首条）
if (g_selfwrite_rej > 0) { fprintf(stderr, "[selfwrite] gen=%d rejects=%lld\n", gen, g_selfwrite_rej); g_selfwrite_rej = 0; }
}
