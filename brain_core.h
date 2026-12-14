// brain_core.h - 大脑引擎跨模块共享声明（唯一公共头）
// 只放：跨 TU 共享的类型 / 全局 extern / 函数声明 / header inline 热函数；实现一律在 .cpp。
// 文件组织（按层）：
//   brain_core.h      共享声明（本文件）
//   brain_core.cpp    世界核心（Unit/记忆/感知/预测/协同/线程池）+ 表达式词法 + 文件读写
//   brain_vm.cpp      VM 层（算子表/原语库/程序仓/编译+执行/求值/自写结算）
//   brain_words.cpp   规则层（规则装载/apply 主驱动/自写落盘/验算库/决策库/生态缓存/HTTP/共现）
//   brain_mech.cpp    机制块（高频改动区）+ 世界 IO（进食/探测/攻击目标）
//   brain_signals.cpp 认知层（共现归纳/候选区/沙箱送验/概念问答/语料/文本提炼）
//   brain_mem.cpp     记忆载体管理层（adv_lib/crash/原子写/环形日志/认知层三库）
//   brain_snap.cpp    持久化（快照/WAL）
//   brain_srv.cpp     TCP 服务端（命令/自检/WAL/auto 线程）
//   brain_evolve.cpp  L4 生态自变异（表达式树变异）
//   super_bridge.cpp  超级算子引擎侧（super_rules.c 回调 + 转发）
// 分区：① 标准参数库 ② 路径/常量 ③ 跨模块全局 ④ 容器与 Unit/Mem ⑤ 表达式 ⑥ 模块接口
//       ⑦ 记忆/缓存/载体 ⑧ 原语与 VM 类型 ⑨ 机制/变异/RNG/inline 热函数 ⑩ VM 执行接口
// 红线：引擎走机制·词表走数据·记忆走生态；分层正交（词表=概念语义层·规则表=机制事件层）
#pragma once
#include <cstdio>
#include <cstring>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include "duy_ir.h"
#include <random>
#include <map>
#include <cstdint>
#include <utility>   // std::pair（容器键值）
#include <atomic>    // 原子计数（执行计数/文本落库限频）
#include <functional> // 线程池任务类型

// 标准参数（引擎唯一数值体系·7 类规则）
// 标准参数 = 引擎的代码标准与算子结构；机制用数一律用这套规则表达。
// 判断——STD_EQ 等值比较｜STD_CMP 大小比较｜STD_LOGIC 逻辑组合｜STD_SELECT 条件选择
// 变换——STD_SET 赋值｜STD_ADD 加法｜STD_MUL 乘法｜STD_DIFF 差值｜STD_MAX 取大｜STD_MIN 取小
//   STD_MOD 取模·环绕｜STD_ROUND 取整·舍入｜STD_POW 幂｜STD_SIGN 符号·取负
//   STD_ABS 绝对值｜STD_LOG 对数｜STD_TRIG 三角函数
// 随机——STD_RAND 随机取值｜STD_PICK 随机挑选
// 聚合——STD_SUM 求和｜STD_COUNT 计数
// 库清单（唯一真源）：一条 = 规则 + 名字 + 值；名字就用代码里的名字，一个参数一个名字。
// 清单展开成编译期 id：机制里写 STD_<规则>(名字)，运行时是数组下标取值，不查字符串。
#define STD_LIB_LIST(X) \
    X(MUL,   ADV_CAP_MULT,               2.0f)   \
    X(MUL,   GAIN_SCALE,                 3.0f)   \
    X(CMP,    SPONTANEOUS_RATE,          0.02f)   \
    X(MUL,   LAYER_MOD_STRENGTH,        0.15f)   \
    X(ADD,   PRED_LR,                    0.1f)   \
    X(MUL,   PRED_ERR_COST,              0.5f)   \
    X(MUL,   PRED_TOL_RATIO,             0.30f)   \
    X(MUL,   PRED_BONUS_RATIO,           0.60f)   \
    X(MUL,   SHARED_OBS_DECAY,           0.9f)   \
    X(SET,   OBS_BUDGET_BASE,            8.0f)   \
    X(SET,   PRED_INIT,                  0.7f)   \
    X(MUL,   EMO_MEM_GAIN,               0.5f)   \
    X(ADD,   EMO_MEM_DECAY,             0.03f)   \
    X(ADD,   RECENCY_GAIN,              0.15f)   \
    X(ADD,   SELF_LR,                   0.15f)   \
    X(ADD,   SELF_CONF_GAIN,             0.2f)   \
    X(MUL,   PAIN_COST,                  0.3f)   \
    X(ADD,   COOC_DELTA,                0.15f)   \
    X(MUL,   MEM_MAINT_RATE,           0.005f)   \
    X(CMP,   STALE_GENS,               500.0f)   \
    X(CMP,    DISTILL_RATE,              0.02f)   \
    X(MUL,   ADV_LIB_PER_ADV,            2.0f)   \
    X(MIN,   ADV_LIB_MAX,             1000.0f)   \
    X(MUL,   MACRO_STRENGTH,            0.25f)   \
    X(CMP,   CONFLICT_FREE_LEVEL,        1.0f)   \
    X(MUL,   ADV_LIB_MAINT,             0.03f)   \
    X(MIN,   PERCEIVE_LIMIT,             8.0f)   \
    X(CMP,   ENSEMBLE_WINDOW,           0.15f)   \
    X(CMP,   ENSEMBLE_MAX,               3.0f)   \
    X(SET,   BIRTH_W_BASE,              0.10f)   \
    X(MUL,   BIRTH_W_RANGE,             1.00f)   \
    X(SET,   BIRTH_TH_BASE,             0.15f)   \
    X(MUL,   BIRTH_TH_RANGE,            0.30f)   \
    X(SET,   BIRTH_GAIN_BASE,           1.00f)   \
    X(MUL,   BIRTH_GAIN_RANGE,          0.50f)   \
    X(SET,   BIRTH_METAB_BASE,          0.30f)   \
    X(MUL,   BIRTH_METAB_RANGE,         0.40f)   \
    X(SET,   BIRTH_DECAY_BASE,          0.85f)   \
    X(MUL,   BIRTH_DECAY_RANGE,         0.10f)   \
    X(SET,   BIRTH_ACTB_BASE,           0.70f)   \
    X(MUL,   BIRTH_ACTB_RANGE,          0.60f)   \
    X(SET,   BIRTH_PLAST_BASE,          0.50f)   \
    X(MUL,   BIRTH_PLAST_RANGE,         1.50f)   \
    X(CMP,    TIER_FLIP_P,               0.05f)   \
    X(MAX,   PLAST_FLOOR,               0.20f)   \
    X(MIN,   PLAST_CAP,                 2.50f)   \
    X(SET,   INHERIT_FULL_LEVEL,        5.00f)   \
    X(CMP,   INHERIT_MEM_MAX,          32.00f)   \
    X(MUL,   WORD_VAL_DISCOUNT,         0.75f)   \
    X(MUL,   HIT_BONUS,                 0.50f)   \
    X(ADD,   MEM_DECAY_HI_GAIN,         0.05f)   \
    X(ADD,   MEM_DECAY_LO_LOSS,         0.08f)   \
    X(ADD,   REL_GAIN,                  0.01f)   \
    X(MIN,   MEM_DECAY_CAP,             0.98f)   \
    X(MAX,   MEM_DECAY_FLOOR,           0.70f)   \
    X(MUL,   RECALL_W,                  0.50f)   \
    X(MUL,   SHORTAGE_PREF,             0.30f)   \
    X(MUL,   GAMMA_AMP,                 0.10f)   \
    X(MUL,   GIFT_RATIO,                0.10f)   \
    X(MUL,   BASE_LAYER_MOD,            0.35f)   \
    X(ADD,   PRED_RESP_GAIN,            0.20f)   \
    X(ADD,   SHORTAGE_SIG,              0.30f)   \
    X(ADD,   MOD_SIG,                   0.30f)   \
    X(ADD,   LONGWORD_FORGET_STEP,      0.12f)   \
    X(SET,   LONGWORD_FORGET_BASE,      0.95f)   \
    X(SET,   SIG_BASE,                  0.55f)   \
    X(CMP,   SHORTAGE_DOOR,             0.50f)   \
    X(CMP,   PRED_RESP_DOOR,            0.60f)   \
    X(CMP,   ATTACK_W_DOOR,             0.14f)   \
    X(MIN,   GIFT_CAP,                  2.00f)   \
    X(MAX,   LONGWORD_FORGET_FLOOR,     0.30f)   \
    X(SET,   ENERGY_REF,                20.00f)   \
    X(MIN,   REL_CAP,                   5.00f)   \
    X(MUL,   SIGMOID_SCALE,             0.50f)   \
    X(SET,   RHY_BASE,                  0.70f)   \
    X(MUL,   RHY_AMP,                   0.30f)   \
    X(MUL,   REFRACT_SUPPRESS,          0.50f)   \
    X(SET,   TWO_PI,                    6.2831853f)   \
    X(SET,   GROW_BASE,                 0.50f)   \
    X(MUL,   GROW_ACT_COEF,             0.005f)   \
    X(MIN,   GROW_W_DOM_CAP,            0.90f)   \
    X(ADD,   GROW_W_DOM_GAIN,           0.12f)   \
    X(MAX,   GROW_W_FLOOR,              0.01f)   \
    X(ADD,   GROW_W_DECAY,              0.024f)   \
    X(CMP,   GROW_REL_DOOR,             0.10f)   \
    X(MUL,   GROW_REL_BOOST,            1.10f)   \
    X(MAX,   GROW_L6_LIFE_FLOOR,        30.00f)   \
    X(SET,   SHARE_VAL,                 0.50f)   \
    X(SET,   EXCHANGE_VAL,              0.30f)   \
    X(MUL,   POW_COEF,                  0.60f)   \
    X(MUL,   ATTACK_MARGIN,             0.10f)   \
    X(MUL,   CAPTURE_RATE,              0.30f)   \
    X(CMP,   FAIR_HI,                   1.15f)   \
    X(SET,   REINFORCE_VAL,             0.40f)   \
    X(CMP,   CONCEPT_Q_RATE,            0.50f)   \
    X(CMP,   CONCEPT_ANS_DOOR,          0.15f)   \
    X(SET,   CONCEPT_ANS_VAL,           0.30f)   \
    X(ADD,   CONCEPT_ANS_BOOST,         0.10f)   \
    X(MUL,   CONCEPT_LINK_DECAY,        0.995f)   \
    X(SET,   CONCEPT_TEXT_WEAK_VAL,      0.30f)   \
    X(COUNT, CONCEPT_INHERIT_N,         20.00f)   \
    X(SET,   PAIN_VAL,                  -0.50f)   \
    X(SET,   WIN_VAL,                   0.80f)   \
    X(MUL,   WIN_DECAY,                 0.85f)   \
    X(SET,   PAIN_OTHER,                -0.80f)   \
    X(SET,   PAIN_SEVERE,               -0.90f)   \
    X(MUL,   W_INHERIT,                 0.92f)   \
    X(MUL,   W_TRANSFER,                0.08f)   \
    X(MUL,   CAP_INHERIT,               0.96f)   \
    X(MUL,   CAP_TRANSFER,              0.04f)   \
    X(MUL,   W_NOISE,                   0.03f)   \
    X(MAX,   W_CLAMP_LO,                0.01f)   \
    X(MIN,   W_CLAMP_HI,                0.99f)   \
    X(CMP,    OBSERVE_P,                 0.10f)   \
    X(SET,   OBSERVE_VAL,               0.10f)   \
    X(MUL,   OBSERVE_DECAY,             0.50f)   \
    X(SET,   PAIN_LIGHT,                -0.30f)   \
    X(MUL,   PAIN_LIGHT_DECAY,          0.60f)   \
    X(MUL,   COOC_DECAY,                0.95f)   \
    X(CMP,   COOC_DOOR,                 0.05f)   \
    X(MUL,   NWIN_DECAY,                0.9999f)   \
    X(SET,   NWIN_SCALE,                10000.00f)   \
    X(MUL,   STALE_HALVE,               0.50f)   \
    X(SET,   VAL_MID,                   0.50f)   \
    X(CMP,   PRED_ATTN_TOL,             0.40f)   \
    X(SET,   PRED_INIT_ACC,             0.50f)   \
    X(MUL,   WI_SHORT_ENERGY_W,         0.40f)   \
    X(MUL,   WI_SHORT_STARVE_W,         0.80f)   \
    X(CMP,   WI_STARVE_ENERGY,          5.00f)   \
    X(MUL,   FORAGE_COST_MULT,          1.50f)   \
    X(CMP,    FORAGE_EAT_P,              0.10f)   \
    X(SET,   FORAGE_MEM_VAL,            0.90f)   \
    X(MUL,   FORAGE_MEM_DECAY,          0.90f)   \
    X(CMP,    FORAGE_FEED_P,             0.05f)   \
    X(SET,   FEED_FAIL_CD_GENS,        600.00f)   \
    X(SET,   COORD_DENS_CAP,            5000.00f)   \
    X(SET,   COORD_NORM_DIV,            2.00f)   \
    X(MUL,   SENSE_MEM_DECAY,           0.50f)   \
    X(CMP,    MUT_DEEP_P,                0.45f)   \
    X(MIN,   MUT_VAR_MAX,               9.00f)   \
    X(CMP,   MUT_INT_CEIL,              20.00f)   \
    X(MUL,   MUT_FLOAT_STEP,            0.10f)   \
    X(CMP,   DMUT_RATE_FEED,            0.50f)   \
    X(MIN,   DMUT_POOL_CAP,             8.00f)   \
    X(SET,   SNAP_ACT_AVG_DEFAULT,      0.40f)   \
    X(MUL,   CONFLICT_W,                0.50f)   \
    X(MUL,   INTROSPECT_ENERGY_MULT,    2.00f)   \
    X(MUL,   PRIM_DECAY_DEFAULT,        0.90f)   \
    X(MUL,   PRIM_DECAY_ALT,            0.95f)   \
    X(SET,   PRIM_RADIUS_DEFAULT,       5.00f)   \
    X(SET,   BIND_RATIO_DEFAULT,        0.50f)   \
    X(MUL,   EXEC_RUN_GAIN_MULT,        2.00f)   \
    X(CMP,   VERIFY_GRID_SPAN,          2000.00f)   \
    X(SET,   BYTES_PER_MB,              1048576.00f)   \
    X(SET,   MS_PER_SEC,                 1000.00f)   \
    X(SET,   PERCENT,                   100.00f)   \
    X(CMP,   INTERVAL_SEC,              60.00f)   \
    X(CMP,   HEALTH_CHECK_GEN,          200.00f)   \
    X(MUL,   ACT_AVG_DECAY,             0.99f)   \
    X(MUL,   ACT_AVG_GAIN,              0.01f)   \
    X(MUL,   ACT_SHORT_DECAY,           0.75f)   \
    X(MUL,   ACT_SHORT_GAIN,            0.25f)   \
    X(MUL,   TH_PLAST_LR,               0.002f)   \
    X(SET,   TH_TARGET,                 0.40f)   \
    X(MAX,   TH_FLOOR,                  0.05f)   \
    X(MUL,   STARVE_SPINE_DECAY,        0.995f)   \
    X(SET,   SPON_BASE,                 10.00f)   \
    X(MUL,   SPON_METAB,                6.00f)   \
    X(MAX,   SPON_MIN,                  2.00f)   \
    X(MUL,   SPON_JITTER_BASE,          0.80f)   \
    X(MUL,   SPON_JITTER_RANGE,         0.40f)   \
    X(MUL,   PERCEIVE_SAL_COEF,         0.50f)   \
    X(MUL,   PERCEIVE_REL_COEF,         10.00f)   \
    X(CMP,   PAIN_DOOR,                 0.05f)   \
    X(CMP,   INTROSPECT_RATE,           0.05f)   \
    X(MUL,   REPRO_W_NOISE,             0.05f)   \
    X(MUL,   REPRO_NOISE_10,            0.10f)   \
    X(MUL,   REPRO_METAB_NOISE,         0.15f)   \
    X(MUL,   REPRO_PLAST_NOISE,         0.20f)   \
    X(MUL,   LA_MEM_DECAY,              0.98f)   \
    X(MUL,   TEXT_DECAY,                0.90f)   \
    X(ADD,   GAMMA_STEP,                0.60f)   \
    X(SET,   YOU_VAL,                   0.80f)   \
    X(MUL,   RECALL_COORD_BOOST,        2.00f)   \
    X(MUL,   L6_LIFE_GAIN,              2.00f)   \
    X(MUL,   REPRO_POW_HALF,            2.00f)   \
    X(MUL,   EMO_SHORT_W,               0.70f)   \
    X(MUL,   EMO_ENERGY_W,              0.30f)   \
    X(MUL,   RESIDUE_DECAY,             0.30f)   \
    X(CMP,   STARVE_FORGET_P,           0.03f)   \
    X(MUL,   INTROSPECT_COST_MULT,      0.50f)   \
    X(MUL,   KNOW_DECAY_HI,             0.95f)   \
    X(SET,   ALL_LAYERS,                7.00f)   \
    X(MUL,   STARVE_MEM_FADE,           0.50f)   \
    X(SET,   L6_LIFE_MID,               0.50f)   \
    X(MUL,   GROW_KNOW_DECAY,           0.80f)   \
    X(CMP,   MUT_VAR_REUSE_P,           0.50f)   \
    X(CMP,   MUT_DIR_P,                 0.50f)   \
    X(CMP,   MUT_WRAP_P,                0.50f)   \
    X(CMP,   DISC_CROSS_P,              0.30f)   \
    X(ADD,   ADV_LIB_BASE,              0.20f)   \
    X(MUL,   MEM_LEN_FALL,              0.9999f)   \
    X(MUL,   FOCUS_BONUS,               2.00f)   \
    X(CMP,   ECO_RETRY_GENS,            256.00f)   \
    X(CMP,   EXPR_CACHE_MAX,           4096.00f)   \
    X(SET,   HTTP_TIMEOUT_MS,          5000.00f)   \
    X(SET,   HTTP_BODY_MAX,            65536.00f)   \
    X(SET,   HTTP_RATE_PER_GEN,         100.00f)   \
    X(SET,   HTTP_IO_BUF,               8192.00f)   \
    X(SET,   TEXT_MEM_VAL,               1.00f)   \
    X(SET,   TEXT_PARSE_MAX,           4096.00f)   \
    X(SET,   VM_WHILE_MAX_ITER,        4096.00f)   \
    X(SET,   FILE_IO_MAX,           1048576.00f)   \
    X(SET,   PROC_TIMEOUT_MS,         30000.00f)  \
    X(SET,   VM_CALL_MAX_DEPTH,          16.00f)

enum StdId {
#define STD_LIB_ENUM(rule, name, val) Std_##rule##_##name,
    STD_LIB_LIST(STD_LIB_ENUM)
#undef STD_LIB_ENUM
    STD_ID_N
};

// 库的运行态在本 TU（值表/名字表由上面的清单展开）
float std_get(int id);              // 取值（O(1) 下标）
float* std_ref(int id);             // 可写条目指针（set 命令面用）
int std_find(const char* name);     // 按名字找 id（低频用；找不到 -1）

#define STD_MUL(n)   std_get(Std_MUL_##n)
#define STD_ADD(n)   std_get(Std_ADD_##n)
#define STD_SET(n)   std_get(Std_SET_##n)
#define STD_MAX(n)   std_get(Std_MAX_##n)
#define STD_CMP(n)   std_get(Std_CMP_##n)
#define STD_MIN(n)   std_get(Std_MIN_##n)
#define STD_COUNT(n) std_get(Std_COUNT_##n)


// 路径统一（唯一真源·禁止散落硬编码）
// 数据/配置 = brain_saves（git 跟踪）·运行日志 = logs（gitignore）·工具 = tools
#define BRAIN_SAVE_DIR "brain_saves"   // 数据/配置/词表/规则/存档
#define BRAIN_LOG_DIR  "logs"          // 运行日志（crash/wal/trig/signal/srv_out/err）
#define BRAIN_READY_DIR "brain_ready"  // 候选区（三类候选一类一文件·运行产物·gitignore）
// mem 载体目录映射：relpath 开头带 / 前缀（/log/ 开头=logs·其余=brain_saves）
static inline std::string mem_path(const char* relpath) {
    if (!relpath || relpath[0] != '/') return std::string(relpath ? relpath : "");
    if (strncmp(relpath, "/log/", 5) == 0) return std::string(BRAIN_LOG_DIR) + (relpath + 4);
    return std::string(BRAIN_SAVE_DIR) + relpath;
}
// 候选区（brain_ready/）单一名单：三类候选一类一文件
//   三线统一：同一目录、同一命名族、一类一文件。
// file 取 "/名字.json" 形态：与 mem_path 的 relpath 同族（== 完整路径 = BRAIN_READY_DIR + file）。
// ⚠ 名字映射是**故意的**：库层/命令面（sig_admit / sig_release / sig_*_lib）沿用称谓 "formula"，
//   候选文件用 "algo"（公式候选 = 变异批）。改任一侧必须同步改另一侧——两处集中在这里与 ready_of()。
struct ReadyClass { const char* name; const char* file; };   // name = 库层称谓（lib 参数值）
inline constexpr ReadyClass BRAIN_READY_CLASS[3] = {
    { "code",    "/code.json"    },
    { "formula", "/algo.json"    },
    { "concept", "/concept.json" },
};
static inline std::string brain_ready_path(const char* rel) { return std::string(BRAIN_READY_DIR) + rel; }
// 跨模块常量（inline constexpr·C++17 inline variable 单一定义）
// core 私有常量（SPINE_THRESHOLD/WG_*/ENERGY_SETPOINT_* 等）留在 brain_core.cpp static
inline constexpr uint32_t INVALID_ID = 0xFFFFFFFFu;   // intern 哨兵（读写拆分·多线程方案）
inline constexpr int WM_CAP_BASE = 32, WM_CAP_PER_LEVEL = 8;
inline constexpr int MEM_CAP_BASE = 32, MEM_CAP_PER_LEVEL = 10;   // mem 路径容量（与 WM 同规格声明）
inline constexpr float ENERGY_SETPOINT_BASE = 15.0f;   // setpoint_of 跨模块使用
inline constexpr float ENERGY_SETPOINT_PER_LEVEL = 5.0f;
inline constexpr float WORLD_SIZE = 100.0f;   // mech 坐标识别使用

// 跨模块可变参数（extern·定义在 brain_core.cpp）
// srv set 命令 / 规则引擎表达式符号表共用（find_param 按名查·库为唯一来源）
extern int g_cap;
extern std::vector<std::string> g_code_pool;   // 代码食物池（EXPR 片段·采集=吃代码）
// 固定文本来源集：code_lib 装载 / inject 注入 / feed 外部进食入池时标记；
// dec_lib reinject 与放行回注 = 单元记忆自产内容，不入集 ⇒ 共现原料排除判据查此集而非整个池。
extern std::unordered_set<std::string> g_code_pool_fixed;
// 外部触发器：外部世界 -> 引擎 互动通道（trigger 命令 set/clear/list·规则 TRIG: 变量引用·TRIGGER_FIRE 触发置位）
extern std::map<std::string, float> g_trig;
extern float SENSE_RANGE;
extern float SYNAPSE_DELAY;
extern int MATURE_AGE;
// 生态基因（运行时：conf 键 / set 命令可改）
extern float BASE_LIFE, ALPHA, POW_TOP, SPLIT_TRIGGER, SPINE_SPACING;
extern int P0, INIT_POW_LO, INIT_POW_HI, RESTRUCT_MAX;
extern int SPLIT_SRC, CHILD_MODE, CULL_MODE;
extern int CAP_RATIO[7];

// 类型（跨模块共享）
// 扁平 per-unit 容器
// 按 key 升序的连续数组 + 二分（小集合时几乎就是顺序扫描）。接口与 unordered_map 同名同义，调用点无需改写。
struct RelMap {
    typedef std::pair<uint32_t, float> KV;
    std::vector<KV> v;   // 按 first 升序
    typedef std::vector<KV>::iterator iterator;
    typedef std::vector<KV>::const_iterator const_iterator;
    iterator begin() { return v.begin(); }
    iterator end() { return v.end(); }
    const_iterator begin() const { return v.begin(); }
    const_iterator end() const { return v.end(); }
    size_t size() const { return v.size(); }
    void clear() { v.clear(); }
    void reserve(size_t n) { v.reserve(n); }
    iterator _lower(uint32_t k) { return std::lower_bound(v.begin(), v.end(), k, [](const KV& a, uint32_t b) { return a.first < b; }); }
    const_iterator _lower(uint32_t k) const { return std::lower_bound(v.begin(), v.end(), k, [](const KV& a, uint32_t b) { return a.first < b; }); }
    iterator find(uint32_t k) { iterator it = _lower(k); return (it != v.end() && it->first == k) ? it : v.end(); }
    const_iterator find(uint32_t k) const { const_iterator it = _lower(k); return (it != v.end() && it->first == k) ? it : v.end(); }
    size_t count(uint32_t k) const { const_iterator it = _lower(k); return (it != v.end() && it->first == k) ? 1u : 0u; }
    float at(uint32_t k) const { const_iterator it = _lower(k); return (it != v.end() && it->first == k) ? it->second : 0.0f; }
    float& operator[](uint32_t k) { iterator it = _lower(k); if (it == v.end() || it->first != k) it = v.insert(it, KV(k, 0.0f)); return it->second; }
    iterator erase(iterator it) { return v.erase(it); }
    size_t erase(uint32_t k) { iterator it = _lower(k); if (it != v.end() && it->first == k) { v.erase(it); return 1; } return 0; }
    std::pair<iterator,bool> emplace(uint32_t k, float val) { iterator it = _lower(k); if (it != v.end() && it->first == k) return {it, false}; it = v.insert(it, KV(k, val)); return {it, true}; }   // 语义=键已存在保留旧值（pred_inds 用）
};

// 索引容器：who → 下标列表（mem_idx/wmem_idx 用）。迭代项字段名保持 first/second，调用点无需改写。
struct IdxMap {
    struct Ent { uint32_t first; std::vector<int> second; };
    std::vector<Ent> v;   // 按 first 升序
    typedef std::vector<Ent>::iterator iterator;
    typedef std::vector<Ent>::const_iterator const_iterator;
    iterator begin() { return v.begin(); }
    iterator end() { return v.end(); }
    const_iterator begin() const { return v.begin(); }
    const_iterator end() const { return v.end(); }
    size_t size() const { return v.size(); }
    bool empty() const { return v.empty(); }
    void clear() { v.clear(); }
    void reserve(size_t n) { v.reserve(n); }
    iterator _lower(uint32_t k) { return std::lower_bound(v.begin(), v.end(), k, [](const Ent& a, uint32_t b) { return a.first < b; }); }
    const_iterator _lower(uint32_t k) const { return std::lower_bound(v.begin(), v.end(), k, [](const Ent& a, uint32_t b) { return a.first < b; }); }
    iterator find(uint32_t k) { iterator it = _lower(k); return (it != v.end() && it->first == k) ? it : v.end(); }
    const_iterator find(uint32_t k) const { const_iterator it = _lower(k); return (it != v.end() && it->first == k) ? it : v.end(); }
    std::vector<int>& operator[](uint32_t k) { iterator it = _lower(k); if (it == v.end() || it->first != k) it = v.insert(it, Ent{ k, {} }); return it->second; }
    void push_sorted(uint32_t k, int idx) {   // 批量重建用：要求 k 单调不减（先收集→排序后调用）·O(1) 均摊，免逐条 O(k) 位移
        if (v.empty() || v.back().first != k) v.push_back(Ent{ k, {} });
        v.back().second.push_back(idx);
    }
    iterator erase(iterator it) { return v.erase(it); }
    size_t erase(uint32_t k) { iterator it = _lower(k); if (it != v.end() && it->first == k) { v.erase(it); return 1; } return 0; }
};

// 统计计数器升 double：float 在 2^24=16777216 后 +1 被舍入吞掉（实测 shares/conflicts 双双卡死·resist/accept/痛苦信号全失效）
using StatsMap = std::unordered_map<std::string, double>;

// 共享文本句柄（Mem.text 池化载体）：shared_ptr 引用计数 = 自动 GC·并行只读安全
// （写点全在串行段·读点并行无锁）。拷贝 Mem = 共享同一文本块——广播/传递文本常驻 = 单份·非 N 份。
// 文本不可变契约：句柄不提供就地修改（append/assign/clear/非const下标）——清空 = 赋新句柄（断链），
// 改写 = 构造新句柄（各持独立块）。快照格式保持不变（BE60 size+bytes）。
struct MemText {
    std::shared_ptr<std::string> p;
    MemText() = default;
    MemText(const std::string& s) : p(std::make_shared<std::string>(s)) {}
    MemText(std::string&& s) : p(std::make_shared<std::string>(std::move(s))) {}
    MemText(const char* s) : p(std::make_shared<std::string>(s)) {}
    MemText(std::shared_ptr<std::string> s) : p(std::move(s)) {}   // 共享接管（广播单份·不拷贝）
    bool empty() const { return !p || p->empty(); }
    size_t size() const { return p ? p->size() : 0; }
    size_t length() const { return size(); }
    const char* c_str() const { static const std::string _e; return p ? p->c_str() : _e.c_str(); }
    const std::string& str() const { static const std::string _e; return p ? *p : _e; }
    char operator[](size_t i) const { return (*p)[i]; }
    size_t find(const std::string& s, size_t pos = 0) const { return p ? p->find(s, pos) : std::string::npos; }
    size_t find(char c, size_t pos = 0) const { return p ? p->find(c, pos) : std::string::npos; }
    size_t rfind(const std::string& s, size_t pos = std::string::npos) const { return p ? p->rfind(s, pos) : std::string::npos; }
    size_t rfind(char c, size_t pos = std::string::npos) const { return p ? p->rfind(c, pos) : std::string::npos; }
    int compare(const std::string& s) const { return str().compare(s); }
    int compare(size_t pos, size_t len, const char* s) const { return str().compare(pos, len, s); }
    std::string substr(size_t pos = 0, size_t n = std::string::npos) const { return p ? p->substr(pos, n) : std::string(); }
    std::string::const_iterator begin() const { return str().begin(); }
    std::string::const_iterator end() const { return str().end(); }
    bool operator==(const std::string& s) const { return str() == s; }
    bool operator!=(const std::string& s) const { return str() != s; }
    bool operator==(const MemText& o) const { return str() == o.str(); }
    bool operator!=(const MemText& o) const { return str() != o.str(); }
    operator const std::string&() const { return str(); }   // 隐转（混算/传参·只读面）
};
struct Mem {
    std::string type;
    uint32_t who = 0;
    float val; int gen; float decay;
    float log_decay = 0.0f;
    float mood = 0.0f; int hits = 0;
    bool has_run = false; float run_cost = 0, run_gain = 0; std::string run_kind;
    MemText text;   // 长文本记忆载体（蒸馏用·池化共享句柄·不可变）
    mutable float w_cache = 0.0f; mutable int w_gen = -1;
    mutable float k_cache = 0.0f; mutable float k_ld = 0.0f; mutable bool k_ready = false;   // exp(log_decay) 常数缓存（k_ready 哨兵 + k_ld 自校验——防初始值与 log_decay=0 撞车跳过初始化）
    // val 线性缩放（scale_mem/淡忘类写点专用）：weight ∝ val ⇒ 权重缓存同步等比——递推链不断·新值立即生效。
    // 任意非缩放的 val 变更必须走"下代快照重算"语义（w_gen 失效），不得直改 val 绕过本 API。
    void scale_val(float k) { val *= k; w_cache *= k; }
    float weight(int now_gen) const {
        if (w_gen == now_gen) return w_cache;
        int dt = std::max(0, now_gen - gen);
        if (dt == 0) { w_cache = val; w_gen = now_gen; return w_cache; }
        if (!k_ready || k_ld != log_decay) { k_cache = std::exp(log_decay); k_ld = log_decay; k_ready = true; }
        if (w_gen >= gen && now_gen - w_gen == 1) {
            w_cache *= k_cache;   // 相邻代递推：w(g+1)=w(g)·exp(log_decay)——一次乘法替代 exp（measure/scale 热路径）
        } else {
            w_cache = val * std::exp(log_decay * (float)dt);   // 跳代/首读：全算（误差不跨代累积）
        }
        w_gen = now_gen;
        return w_cache;
    }
};

// 代码记忆独立载体——单权重（脱离概念记忆系统：无 val/mood/hits/gen 多维）
// 条数上限 64·池满随机替换（g_dmut_exprs 同款纪律）·不进快照（实验从 0 跑·序列化待办）
struct CodeMem { uint32_t tag = 0; std::string text; };   // tag = 挂载标签（code:decision/exp/attack…·intern id）

// LA = 表层意识（位于 L7 层）——唯一·永续·纯执行器·对接人格层；演化阶梯封顶 L6
inline constexpr int LV_LA = 7;

struct Unit {
    std::string name; int world = 0, gen = 0; bool alive = true;
    float activation = 0.0f; int refractory = 0;
    float weights[6] = {0,0,0,0,0,0};
    uint32_t key_id = 0;
    RelMap relations;   // 扁平容器（perceive/act 热访问路径）
    float threshold = 0.3f, gain = 1.25f, energy = STD_SET(ENERGY_REF), metab = 0.5f;
    std::vector<Mem> mem, world_mem;
    std::vector<CodeMem> code_mem;   // 代码记忆载体（单权重·tag+text·不进概念归因/共现）
    float decay = 0.9f;
    std::vector<uint32_t> ensemble;
    uint32_t taxis = 0;
    float pow = 0.0f; std::string key;
    float lifespan = 8.0f; int age = 0; float next_time = 0.0f;
    int act_shares = 0, act_conflicts = 0;
    std::string tier = "basic"; float spine = 0.0f; int level = 0;
    float plasticity = 1.0f; int restructures = 0;
    float x = 50.0f, y = 50.0f; float upper_act = 0.0f;
    float pred_w = STD_SET(PRED_INIT), pred_err = 0.0f; bool fired = false;   // 默认 PRED_INIT（extern·运行时求值）
    RelMap pred_inds;   // 个体差异化预测：观察对象 key_id → 独立权重（扁平容器）
    std::vector<uint32_t> pred_obsv;   // 观察对象集（升序扁平 set·插入 lower_bound 去重）
    uint8_t obs_phase = 0;   // 观测呼吸相位：0=预测学习期（吸入观测）·1=归纳期（只出不进·逐代淘汰到 0）
                             //   由 .duy 组件 OBS_BREATHE 经 obs_predict / obs_consolidate 驱动（不入快照·重启自愈）
    RelMap wm_cur;      // 工作记忆计数（key_id → 次数·扁平容器）
    float self_pred = 0.5f, self_err = 0.0f;
    bool focus = false;
    float act_bias = 1.0f;   // 个体兴奋性（±30% 分化）
    int last_fire_gen = -99;   // 爆发-沉默（fired 后适应抑制）
    float act_avg = 0.4f;
    float act_short = 0.4f;   // 短窗发放率（时间常数 ~4 代）：预测目标（跟随爆发-沉默·层节律）
    float val_bias = 0.0f;
    uint64_t rng_state = 0;  // 单位随机流状态（splitmix64·make_unit 播种 splitmix(key_id)·不入快照——load 后惰性重播种于 make_unit/恢复路径）
    int llm_cd = 0;
    float mark = 0.0f;   // 上次分裂时的 pow（分裂触发 = pow >= mark*SPLIT_TRIGGER）；不进快照·load 后 <=0 惰性重置
    // 记忆索引：act 高频路径 O(记忆数) 全扫 → O(命中数)
    // mem_idx/wmem_idx: who → 下标列表·wmem_knowledge: world_mem 知识下标（concept_fx/knowledge_sum/快乐供能）
    // 索引维护：remember 建·容量淘汰时修复（下标 -1）·load/继承后 rebuild_unit_index 重建
    IdxMap mem_idx;    // 扁平容器（recall 路径）
    IdxMap wmem_idx;   // 扁平容器（VM 算子每步查·读点最热）
    std::vector<int> wmem_knowledge;
    RelMap pred_acc;   // 本地观测平滑（扁平容器·预测结算并行·代末合并 g_shared_obs——消除全局锁热路径）
};

// 表达式求值语义唯一真源（Tok/FuncDef/VarTable/求值器/函数表/世界钩子）——主引擎与沙箱共用
#include "expr_core.h"

// 表达式词法（中缀 → RPN·brain_core.cpp 实现）——Tok 载体定义在 expr_core.h
const std::vector<Tok>* expr_toks_cached(const std::string& text);   // 入参须带 "EXPR:" 前缀（内部 substr(5)）
bool parse_expr(const std::string& s, std::vector<Tok>& out);        // 中缀 → RPN（false = 语法错/括号不平衡）

// 可调用函数 = 验算库里已 verified 的公式（表与查取在 expr_core.h·funcs_load/funcs_parse 词法在 cpp）
void funcs_load();                          // 启动装载（verified 快照·运行中不变）
void funcs_parse();                                       // 登记完成后统一解析（两趟装载：公式可互相调用）

struct Inject {
    bool has = false;
    std::string type, text;
    bool has_memory = false; std::string mtype, mwho; float mval = 0.5f, mdecay = 0.9f;
    float effect_shortage = -1.0f;
    int level = -1;
};

struct WorldInfo { float shortage = 1.0f, max_pow = 0.0f, nutrient = 1.0f, mod = 0.0f, avg_energy = 0.0f, emo = 0.0f, conflicts = 0.0f, shares = 0.0f, macro = 0.0f; };

struct AdvEntry { uint32_t who = 0; float val = 0.0f; int gen = 0; float mood = 0.0f; float n_win = 0.0f; };   // 全字段默认初始化——装载缺 who = 未初始化垃圾 → g_rev 越界（契约：装载路径零裸构造）

// 迷你 JSON
// 全仓唯一 JSON 解析（jparse 定义在 brain_mem.cpp·srv/words/vm 共用）
struct Json {
    enum Type { NUL, NUM, STR, BOOL, ARR, OBJ } t = NUL;
    double num = 0; std::string str; bool b = false;
    bool trunc = false;   // 解析未走完（到界/深度超限）：调用方按「数据不完整」处理
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json* get(const std::string& k) const {
        for (auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
};
// 全仓唯一 JSON 解析（jparse 定义在 brain_mem.cpp）：范围由调用方给（end = 缓冲区末·不含），
// 递归状态全部在栈上——并发调用互不干扰；到界 / 未闭合 / 深度超限置 Json.trunc，不 abort。
// 便利重载取 std::string 全串（end = c_str() + size()）。
Json jparse(const char*& p, const char* end, int depth);
Json jparse(const std::string& s);
bool jstr(const char*& p, std::string& out);   // JSON 字符串 token 解析（mem 实现·供 words 调用）
void inject_knowledge_broadcast(std::vector<Unit>& world, int gen, const std::string& concept_name);   // 认知广播注入（定义在 brain_core.cpp· 泛化：崩溃:<病因>/缺失:<槽> 共用·world/gen 参数化——g_world/g_gen 为 srv TU static）

// 跨模块全局（extern·定义在 brain_core.cpp）
extern thread_local std::mt19937 g_rng;   // 世界流：代级操作的确定性随机（每代从 gen 重播种）——非单位归属的操作走它
extern std::unordered_map<std::string, uint32_t> g_intern;
extern std::vector<std::string> g_rev;
void intern_freeze();   // intern 冻结：boot 完成后主表只读（srv/standalone main 在 auto 线程启动前调）
// 概念域 API（定义在 brain_signals.cpp·认知层）
int concept_cluster_admit(uint32_t Xid, uint32_t Yid, int gen);   // 概念链聚簇入库（节点条目+refs 接线·post 串行段调用）
void concept_cluster_pass(int gen);                     // 候选链语料裁决→聚簇入库（post 串行段·命中条目化+refs 接线）
int concept_qa(Unit& asker, Unit& answerer, int gen);    // 概念问答（归类竞争+链传播·exchange 交互后调用·串行段·返回 0/1）
long long concept_stat(int which);                       // 概念线统计（0=qa 1=bind 2=verify_pass 3=verify_fail）
void load_corpus_isa(const std::string& path);           // 语料 isa 索引装载（裁决器·boot + reload corpus）
void concept_corpus_sample(Unit& u, int gen);            // 语料链抽样遗传（认知缺口制造·make_unit 调用）
void text_distill_pass(int gen);                         // 文本喂食提炼（feed sink=text 收件箱 → 概念链·rules_apply 尾部调用）
int sig_lib_count(int t);                                // 条目库计数（t=0 code·1 concept）
// 生态缓存进记忆库：adv_lib.json 增加 caches 段（rule/prim/def 三槽载荷）——缓存自带记忆跨进程
bool save_memory_lib();                      // 记忆库整份落盘（lib+caches·tmp+rename 原子写）——save_state 与缓存 flush 共用·false = 落盘失败
std::string json_esc(const std::string& s);   // 库文件写盘 JSON 转义（mem 实现·words 用；srv 序列化面按既定口径保持 TU 私有）
void load_adv_lib(std::vector<Unit>& world, int gen);   // 记忆库整份装载（brain_mem.cpp 实现·与 save_memory_lib 成对·world/gen 参数化——缺失注入用）
void cache_guard_advlib_note_loaded();               // load_adv_lib 完成后标记（未完成前禁止 flush 覆盖旧档）
void cache_guard_flush_advlib();                     // 缓存内容变更后刷记忆库（事件驱动·无变更零成本·g_advlib_ready 前 no-op）
void cache_guard_advlib_ingest(const std::string& cid_name, const std::string& text, const std::string& ck);   // 启动自举：armed 槽从记忆库缓存生效（CK 验证）
void cache_guard_advlib_note_baseline(const std::string& cid_name, int n);   // 记忆库基线登记（caches 段 n·目标参照）
std::string cache_guard_deviation_report();                                  // 启动缺失检测（文件条目 < 记忆基线·非破坏）
// 记忆库数据访问 API（跨 TU 写点全走函数·定义在 brain_core.cpp）
void adv_lib_push(const AdvEntry& ae);                       // 新增条目（无条件·带锁·调用方保证 miss 或主线程）
size_t adv_lib_erase_if(const std::function<bool(const AdvEntry&)>& pred);     // 条件删除（erase 后索引重建内建·返回删除数）
void adv_lib_clear();                                        // 整清（lib+idx·装载/reset 用）
void lib_reset_stats(int gen);                               // resetlib 命令事务（n/gen 清零）
void lib_resetmem(std::vector<Unit>& world);                 // resetmem 命令事务（lib/cooc/pred_hist + 单位 knowledge 全清）
size_t lib_delmem(std::vector<Unit>& world, uint32_t who);   // delmem 命令事务（adv_lib + 单位记忆连带清·返回删除数）
void lib_postload_fix(int gen);                              // 记忆库装载后修正（人称权重· gen 封顶）
extern std::vector<AdvEntry> g_adv_lib;   // 记忆库主表（定义在 brain_core.cpp）
extern std::unordered_map<uint32_t, int> g_adv_idx;   // adv_lib 索引化（who→下标·O(1)）
// 共现两张表（概念线/代码线本来就是两条线·各自成表）
// 概念线：键 = 两个 intern id（uint32）拼 uint64。**不能改成文本键**——
//   gc_unit_keys 靠 `< N && !live[]` 清死键，好让 intern 槽安全复用；
//   若概念共现改成文本键，id 复用后旧共现会指向新概念 ⇒ 归因漂移。
extern std::unordered_map<uint64_t, float> g_cooc;    // 概念线：(a<<32|b) 权重·a<b
// 代码线：键 = **文本对**（长度前缀 = 小者长度数字 + ':' + 小者 + 大者）。EXPR 全文不是词条、没有 intern id，
extern std::unordered_map<std::string, float> g_cooc_code;
void cooc_code_decay_now();   // 代码线共现衰减（vm 算子 cooc_code_decay 执行单一源·brain_core.cpp）
// 键拼拆（两条线共用·单一真源）：规范化为「小者在前」⇒ {A,B} 与 {B,A} 同一个键。
// 形态 = 长度数字 + ':' + 小者 + 大者（理由见 brain_core.cpp 定义处：避免跨进程 JSON 双重转义）。
std::string cooc_key(const std::string& a, const std::string& b);
bool cooc_key_split(const std::string& k, std::string& a, std::string& b);
extern std::unordered_map<uint32_t, std::pair<int,int>> g_pred_hist;
extern size_t mem_diag_shared_obs_size();
extern std::vector<uint32_t> g_intern_free;   // GC：回收槽
extern uint32_t g_intern_new_since_gc;   // GC：增长触发计数
extern void gc_unit_keys(std::vector<Unit>& world, int gen);   // 单位键回收（增长触发·演化速度自适应）
extern void gc_mark_boot();
extern float g_pipe;   // 养分管道（血液·跨代存储）：世界注入 + 采集流入 → 存储 → 分配（管道本身不持有养分之外的东西）
                       // 不入快照（重启后生态几代内自愈）·上限 alive×20 防无限膨胀（物理约束）

// 跨模块函数（定义在 brain_core.cpp）
uint32_t intern(const std::string& s);
int cap_of(int base, int per, int lv, bool advanced);   // 单位容量（容量族 + L7 上限十分之一 + 高级倍数）
uint32_t intern_read(const std::string& s);   // 只读查（预驻留覆盖·零新增）
void preload_words();   // 预驻留（启动时调用·srv main）
Unit make_unit(const std::string& name, int world, int gen, uint32_t pre_key_id = INVALID_ID);   // pre_key_id = 主线程预 intern 的子代 key_id（并行繁殖用·默认走 intern）
// 返回最终写入记忆的 val（长词折扣／情绪修正／自我归因衰减之后的实际落值；不关心回执的调用方直接忽略返回值）
float remember(Unit& u, const std::string& type, const std::string& who, float val, float decay_in, bool has_run, float run_cost, float run_gain, const std::string& run_kind, float mood, int gen, const WorldInfo& wi);
void sense_overwrite(Unit& u, uint32_t who_id, float val, int gen);   // 感知条目原地覆盖（免 erase+push+rebuild·O(1)）
void rebuild_unit_index(Unit& u);   // 全量重建（load/继承后调用·O(记忆数)）
void adv_rebuild_idx();   // adv_lib 索引重建（删除路径后调用：淘汰/清理/delmem）
void one_gen(std::vector<Unit>& world, int gen, StatsMap& stats, const std::map<int, Inject>& injects);
bool ensure_la(std::vector<Unit>& world, int gen);   // LA 生成与初始化绑定（启动即确保 LA 在场·幂等·每代保底同源）
void init_thread_pool(int n);   // 线程池初始化（srv/standalone main 调用·线程数来自 conf·n<=1=串行）
std::vector<Unit> neurogenesis(std::vector<Unit>& world, int target_n, int gen, int cap);
bool save_checkpoint(const std::string& path, const std::vector<Unit>& world, int gen);   // false = 落盘失败（原子写未替换目标）
bool load_checkpoint(const std::string& path, std::vector<Unit>& world, int& gen);
void append_wal(FILE* f, int gen, const StatsMap& stats);

// 参数注册表（统一 set 命令·规则引擎表达式符号表共用）
const float* find_param(const char* name);   // 按名字取参数（库为唯一来源·世界未入库的可调值兜底）·未找到返回 nullptr

// 库/配置装载接口（规则=brain_words·代码库/进食/攻击目标=brain_mech·文件读取=brain_core）
void load_rules(const std::string& path);   // brain_rules.json 加载（热重载复用 reload_words 模式）
void orchestrator_tables_load();   // 任务编排器声明表装载（brain_words.cpp·缺表/坏表=拒绝启动·reload rules 可热换）
extern void load_attack_targets(const std::string& path);   // 攻击目标目录
extern void load_code_lib(const std::string& path);
extern bool read_file_all(const std::string& path, std::string& out);   // 读整个文件到字符串（失败=false·外部代码库抓取/进食文件共用）
extern bool read_file_capped(const std::string& path, std::string& out, size_t cap, std::string* why_out = nullptr);   // 带上限读取（cap=0 不限）

// 外部进食定义（feed_targets.json）：吃掉目标文件
struct FeedTarget {
    std::string id, type, desc;
    std::string sink = "code";       // 内容去向：code=代码池（默认·现状）/ text=文本提炼器（概念链）
    std::vector<std::string> paths;
    std::vector<std::string> urls;   // type=url：吃掉对方服务器内容（HTTP GET）
    std::string marker;              // 进食标记：内容含此标记才视为食物（只吃被标记为食物的数据）
    bool consume = true;
};
extern std::vector<FeedTarget> g_feed_targets;
extern std::vector<std::string> g_text_inbox;   // sink=text 进食收件箱（原文·post 段 text_distill_pass 消费）
extern void load_feed_targets(const std::string& path);
// 攻击目标（attack_targets.json）：数据驱动·type=concept_all 时作用于全体威胁概念（定义 brain_mech.cpp）
struct AttackTarget {
    std::string id, type, desc;
    std::vector<std::string> concepts;
    float ratio = STD_SET(BIND_RATIO_DEFAULT), coef = 1.0f, cap = 1.0f;
};
const AttackTarget* attack_target_find(const std::string& id);   // 按 id 取目标（nullptr = 未登记）
std::string mem_find_target(const Unit& u);                      // 单位 TARGET:<id> 记忆定位（空 = 无）
void crash_note(const std::string& line);   // 崩溃日志/黑匣子（brain_saves/crash.log·环形 64KB·时间戳行·srv/words 共用）

// 生态缓存槽（提升为跨 TU——brain_mem.cpp 组装记忆库需要）
struct CacheGuardCache {
    const char* cid;          // 概念键（记忆 who = intern 名）
    const char* tag;          // 日志前缀（rules/prim/def）
    const char* noun;         // 恢复日志名词（rules/primitives/entries）
    std::string src;          // 最近一次成功加载的配置原文（= 缓存载荷·恢复成功写回点·store 依赖）
    bool dirty = false;       // 待写入生态（成功加载置位·代级入口落地·无存活单位写入失败保持）
    bool armed = false;       // 加载失败待从生态恢复（仅成功解除·失败保持由节流重试复查）
    int next_try_gen = 0;     // 恢复重试节流点（≥256 代间隔·防逐代扫描/刷屏）
    bool fail_logged = false; // 本武装周期失败已日志（状态跃迁纪律·持续失败静默）
    int last_n = 0;           // 最近一次成功装载/恢复的条目数（本 boot 实际）
    int baseline_n = 0;       // 记忆库基线（advlib caches 段 n·上次健康全量的目标参照）
};
extern CacheGuardCache g_cache_guard_rule;   // 规则槽（brain_mem.cpp save_memory_lib 组装 caches 段用）
extern CacheGuardCache g_cache_guard_prim;
typedef bool (*CacheGuardApplyFn)(const CacheGuardCache& ec, const std::string& payload, int& n);
// 库槽扩展：
//   dec/math = 配置类待遇——写库时进缓存·损坏从缓存自举。判损两档：
//   硬（解析失败/内容哨兵不符）→ armed 自动自举（禁空库覆写）；软（能解析但全文 ≠ 缓存）→ 只报
//   （dec_lib 随 git 跟踪、记录演化历程·操作者可能有意恢复旧版本——自动覆盖会吞掉该意图）
//   覆盖清单 = 显式注册表 cache_guard_registry()（不做目录扫描·code_lib.txt/feed_targets 等非收编文件裸奔合法）
//   已知风险：adv_lib.json 与库文件同时损坏 = 缓存断源（单位记忆副本仅随 ckpt 存活）——与三槽既有同级·接受
extern CacheGuardCache g_cache_guard_dec;    // 收编库槽（dec_lib.json·每 500 代一轮写点接缓存）
extern CacheGuardCache g_cache_guard_math;   // 验算库槽（只罩当前库 sig_math_lib.json——可重验再生）
typedef bool (*CacheGuardValidateFn)(const std::string& raw, int& n);   // 槽文件健康校验（判损哨兵·纯读无副作用）
struct CacheGuardSlotReg {           // 槽注册表项（依赖序 prim→rule→dec→math：原语恢复触发规则重校验·dec/math 无交叉依赖排尾）
    CacheGuardCache* ec;
    CacheGuardApplyFn apply;         // 恢复/自举安装（dec/math = 校验 + 原子落盘）
    CacheGuardValidateFn validate;   // 覆盖检查判损（dec/math 严格哨兵·cfg 槽宽松——其 loader 拥有完整性）
    const char* relpath;      // brain_saves 相对路径（覆盖清单文件定位）
    const char* cov_concept;  // 覆盖告警注入概念（缺失:XX·固定名族·注册表静态展开）
};
const std::vector<CacheGuardSlotReg>& cache_guard_registry();   // 注册表访问器（brain_words.cpp 定义·mem/srv 循环共用）
void cache_guard_boot_probe_file_libs();                 // boot 库文件校验（srv 调·load_adv_lib 之前——armed 槽随后由 caches 段自举）
std::string fnv1a_hex(const std::string& s);   // 校验和（brain_mem.cpp 等跨 TU 共用）

// 记忆载体管理层
// 事实：引擎死后唯一活着的 = 载体文件。本模块统一管理：注册表/状态/纪律（原子写·环形·瞬态）
// 原则：物理文件保持独立（故障隔离=记忆冗余前提）·只收管理层不收格式（快照/WAL 读写留原 TU·仅登记状态）
// 状态：0=未知 1=OK 2=损坏 3=缺失
void mem_probe_all();                                          // 文件层探测（存在/大小·语义状态由 loaders mark）
void mem_mark(const char* name, int state);                    // 语义状态回填（advlib 解析结果/ckpt 决策）
std::string mem_carrier_report();                              // 载体状态表渲染（[boot] 报告用）
bool mem_atomic_write(const char* relpath, const std::string& content);   // tmp+rename 原子写（brain_saves 下）·false = 写/替换失败
std::string mem_read(const char* relpath);                     // 整读（.stop_reason 消费用）
bool mem_atomic_write_at(const std::string& path, const std::string& content);   // 原子写内核（给完整路径·候选区 brain_ready/ 用）
extern std::vector<uint32_t> g_exec_concepts;   // 规则表 EXEC_MEM 概念池（吃代码打标签·执行=消化）
extern float unit_decide_mod(Unit& u, int gen, float sig);   // 决策代码下沉（brain_words.cpp 实现·并行段纯读·DEC 统计+收编采样）
extern int load_probe_targets(const std::string& path);   // 端点探测白名单（probe_targets.json·返回目标数）
extern int load_env_allow(const std::string& path);       // env_get 键白名单（env_allow.json·返回键数·缺文件=全拒）
extern int load_file_paths(const std::string& path);      // 文件读写目录白名单（file_paths.json·返回 root 数·缺文件=全拒）
extern int load_proc_allow(const std::string& path);      // proc_run 命令白名单（proc_allow.json·返回命令数·缺文件=全拒）
extern float probe_sense_apply(Unit& u, int gen, const WorldInfo& wi, float decay);   // 探测状态→概念记忆（回执=本轮写入强度合计）
int http_req_full(const std::string& url, const std::string& method, const std::string& body,
                  int timeout_ms, int body_max, std::string& resp_body);   // 引擎唯一 WinHTTP 客户端（返回状态码·响应体按上限截断）

// 原语定义层（primitives.json·定义在 brain_vm.cpp）
// 原语 = 数据：每个原语一个 key + scope + 参数 schema（规则 step 字段校验用）
// steps = 算子序列模板（微程序）·有 steps → VM 解释执行·无 steps → C++ 分支
struct VmTplField { std::string k, s; double num = 0; bool is_num = false; };   // 模板字段：字符串（含 $param/$_local 引用）或数值
struct VmTplStep { std::string op; std::vector<VmTplField> f; std::vector<VmTplStep> body; };   // 模板步骤（body = 循环体·只有 while 填·其余恒空）
// 原语返回值：**可选通道**——有就是有，没有就是没有，不拿固定值冒充。
// 危险（写类）操作必须声明 ret，让它有可观测的"回执"；其余原语可选。
struct PrimRet { bool has = false; float v = 0.0f; };
// 执行时态（prim_run 声明·声明即调度·单一真源）：unit=每单位每代（缺省）·once=引擎级一次·every=每 N 代首到者
enum RunMode { RUN_UNIT = 0, RUN_ONCE = 1, RUN_EVERY = 2 };
struct PrimDef {
    std::string key, desc;
    bool per_unit = true;                             // scope: per_unit / per_gen
    bool pre_rules = false;                           // phase 锚点：per_gen 组件在 rules_apply 前跑（prim_phase 声明·默认后）
    int precision = 4;                                // 精度契约（prim_precision 声明·有效位·影子对拍容差 = 10^-precision·默认 4=1e-4）
    RunMode run_mode = RUN_UNIT;                      // 执行时态（prim_run 声明·声明即调度）
    int run_every = 0;                                // run_mode=RUN_EVERY 的周期值（每 N 代·首到单位执行）
    std::string ret;                                  // 返回值来自哪个变量（空=无返回值）；'_' 前缀=VM 局部变量，否则=单位变量／形参名
    std::vector<std::pair<std::string, char>> params; // 字段名 → 'n'=num 's'=str 'a'=str数组 'e'=expr
    std::vector<VmTplStep> steps;                     // 算子序列模板（空=C++ 路径·独语机特化编译的模板源）
    char param_type(const std::string& n) const { for (auto& p : params) if (p.first == n) return p.second; return 0; }
};
void once_fired_reset();                           // once 键集重置（声明变更 = once 记录失效·load_primitives 调用）
std::string load_report_json();                    // 装载感知报告（skip/拒绝明细 JSON·status 暴露）
void load_report_flush();                          // 装载尾感知落盘（brain_ready/load_report.json）
void load_primitives(const std::string& path);   // 启动/热重载（兜底基线 = duy/ 框架装载·JSON 缓存+自写产物容器）
const PrimDef* prim_find(const std::string& key);   // 规则 step 校验用（nullptr = 原语不存在）
int prim_list(std::vector<std::string>& out);       // 原语表只读遍历（dmut 语料源·返回条数）
bool prim_parse_def(const std::string& key, const Json& pj, PrimDef& d, std::string& err, bool aclass_only);   // 单条定义解析校验（brain_vm 实现·装载与 .duy 装载器共用）
bool prim_replace(const std::string& key, PrimDef&& d);        // 原语表写入点（brain_vm 实现·独语装载器唯一写通路）
bool duy_parse_components(const std::string& text, Json& out_arr, std::string& err);   // .duy 全文 → 组件 Json 数组（super_bridge 实现·独语超级算子装载器）
int duy_load_authoritative(int& n_rejected, std::string& err);   // components.duy 权威装载（super_bridge 实现·返回 -1=无文件·0=解析失败·n=装载数）
int duy_framework_count();                                        // duy/ 框架组件基线计数（降级载荷检测·super_bridge 实现）
bool refactor_apply(const std::string& file, const std::string& text, int gen, const std::string& render, const std::string& semantic, const std::string& cases_in, std::string& key_out, std::string& err);   // key_out = 组件 key（回执层 cases 验收用）·cases_in 非空持久化为 <name>.cases.tsv（锚点库）
bool algo_candidate_add(const std::string& render, const std::string& semantic, int gen, std::string& err);   // 公式候选追加（render → VERIFY_LIB 候选批）
// one_gen 编排段宿主（seg_call 算子的段函数表·编排进 .duy 计算留宿主）
using DuySegFn = void (*)(std::vector<Unit>&, int, StatsMap&);
bool seg_call(const std::string& name, std::vector<Unit>& world, int gen);   // 未知段名 = false（装载期校验拦截）
// 效果签名（并发安全轴·批量并行的判据源）——vm_op_effects 逐算子返回位掩码
// 规则级签名 = steps 效果位 OR。并行判据：签名 ⊆ {R_LOCAL, W_LOCAL, RNG}（每 worker 独立 env.vars 副本·
// 单位流天然隔离）⇒ 可批量并行；含 W_WORLD/EXTERNAL/TIME/CALL_DYN ⇒ 串行兜底。
enum VmEff : unsigned {
    EFF_R_LOCAL  = 1u << 0,   // 读本单位/规则变量表
    EFF_W_LOCAL  = 1u << 1,   // 写本单位（记忆/变量/文本）
    EFF_R_WORLD  = 1u << 2,   // 读他单位/全局只读状态（读旧值无害·逐点判定）
    EFF_W_WORLD  = 1u << 3,   // 写他单位/全局状态（act 链/级联/共享触发表）——并行不安全
    EFF_RNG      = 1u << 4,   // 消耗单位流随机（单位流隔离·批量重排会变流序）
    EFF_EVENT    = 1u << 5,   // 产生事件/改 next_time（线程局部 pend + 归并已安全）
    EFF_EXTERNAL = 1u << 6,   // 外部副作用（文件/网络/进程/库文件写）
    EFF_TIME     = 1u << 7,   // 依赖时间源
    EFF_CALL_DYN = 1u << 8,   // call 目标链运行期聚合（保守 = W_WORLD 处理）
};
unsigned vm_op_effects(int op);                     // 效果签名（逐算子·brain_vm.cpp 实现·批量并行判据源）
void vm_asm_ops(std::vector<std::string>& out);     // 组装连接算子名（A 类里不依赖单位记忆与随机源的）
int prim_count();                                   // 已加载原语数（status/响应）
struct PrimHit { std::string key, def, loc; };      // 判别命中：key + 定义文本 + 声明位（loc 空 = JSON 兜底无 .duy 源）
int prim_search(const std::string& q, int nmax, std::vector<PrimHit>& out);   // 组件定义关键词检索（先搜后造·返回命中总数）
int rules_count();                                  // 已加载规则数（reload 响应·校验后存活数）
std::string prim_upsert_save(const std::string& path, const PrimDef& d);   // write_prim：校验+入内存+落盘（""=成功·否则错误信息）
extern std::atomic<long long> g_prim_exec_count;   // 观测：vm_exec 真执行次数（规则执行在单位并行段·原子累加·统计面读）
extern std::atomic<long long> g_instr_on;          // 指令检测开关（instr 命令·0=关不计数·1=开按算子计数）
extern std::atomic<long long>* g_instr_count;      // 指令检测计数表（下标 = VmOp 枚举值·容量 64 = 编译期结构·62 算子+NONE 尚有余量；instr 命令读）

void rules_apply(std::vector<Unit>& world, int gen, const WorldInfo& wi);
void rules_apply_pre(std::vector<Unit>& world, int gen);   // pre_rules 执行点（phase 锚点·rules_apply 前跑）   // 执行全部规则（per_unit 遍历 + per_gen 结算）
bool shadow_component_run(const std::string& text, const Json* args, Json& out, std::string& err);   // 组件沙箱（shadow·隔离执行+世界副作用守门·args=显式实参{n/s/a}·gen 件验收）
bool shadow_fingerprint_run(const std::string& text, int n, const Json* args, Json& out, std::string& err);   // 组件指纹采样（固定种子 N 组随机输入→行为指纹·版本对照/演化判分）

// 机制块接口（定义在 brain_mech.cpp·高频改动区）
// 机制登记表：每机制一个函数 · one_gen 按原位调用（见 brain_mech.cpp 头部注释）
size_t mech_mem_del_if(std::vector<Unit>& world, const std::string& prefix, float max_len);   // 条件删除记忆（erase+rebuild 纪律内建·骨架演化通路宿主）
void mech_inject(std::vector<Unit>& world, int gen, WorldInfo& wi, const std::map<int, Inject>& injects);   // [pre] 注入段
void mech_coord_sense(std::vector<Unit>& world, int gen);               // [pre] 空间坐标识别
// [post] 养分管道由 duy/one_gen.duy MECH_PIPE 组件实现（功能级 .duy 化·pipe_get/pipe_set 算子）
extern int POST_THREADS;   // 并行线程数（定义 brain_core.cpp·mech 的 tls 槽尺寸用）
void run_parallel_tasks(int total, const std::function<void(int, int)>& fn);   // 跨 TU 并行入口（mech_forage 采集段）
void cooc_note_tid(int tid);            // cooc_code_note 的线程槽登记（worker 任务边界调·主线程 -1）
void cooc_pend_tls_reserve(int worker_n);   // 共现 tls 槽容量预分配（启动单线程期调·init_thread_pool）
void mech_forage(std::vector<Unit>& world, int gen, StatsMap& stats);                        // [post] 采集

// L4 生态自变异
// 候选生成内生：单位代码记忆（EXPR:）在繁殖/进食生态环节的结构化变异（树级·语法合法）。
// 原则：不加新原语·不碰 VM/A 类算子·变异器为纯 C++ 机制调用（定义在 brain_evolve.cpp）。
// 参数（固定为代码常量·不可调·定义于 brain_evolve.cpp）
extern float g_l4_rate_breed;                     // 0.25f（繁殖继承代码记忆时变异概率）
extern float g_l4_rate_feed;                      // 0.20f（进食挂载前变异概率）
extern int g_l4_max_per_gen;                      // 200（代级变异次数上限·cap 200 多样性饱和）
extern float g_l4_rate_rule;                      // 0.30f（RULE 设计记忆变异率）
inline constexpr size_t L4_EXPR_MAX = 256;         // EXPR 变异产物最大长度（超限丢弃）
inline constexpr int L4_EXPR_DEPTH_MAX = 96;        // EXPR 变异产物最大括号嵌套深度（超限丢弃·
                                                    // 求值栈 st[256] 容量内·防深度漂移逼近栈顶·代码演化预留）
inline constexpr int L4_MUT_MIN_GEN = 8;           // 启动热身：前 8 代不变异（生态稳定后再开）
bool l4_mutate_text(const std::string& in, std::string& out, int gen);   // EXPR: 文本变异入口·成功=out 语法合法（RULE: 域见下）
bool algo_mutate_render(const std::string& render, std::string& out);    // 公式库变异产源（淘汰制·独立生态配额）
bool l4_mutate_rule_text(const std::string& in, std::string& out, int gen);   // RULE: 设计记忆参数微调变异（数值字段扰动·结构不动·预检照旧兜底）
void l4_rule_note(const std::string& rid, int gen);                      // RULE 落盘记录（同 id 冷却用）
bool l4_rule_allow(const std::string& rid, int gen);                     // 同 id 落盘冷却（距上次 ≥20 代）

// dmut 原语级变异（语料 = 14 原语·产物 = 表达式片段进食物·写侧关闭·读侧保留）
// 目标层 prim：6 steps 算子重组 PrimDef.steps（内存临时·不入 primitives.json）；
// 产物中的表达式片段（eval_expr/cond/prob 的 src）渲染成 EXPR: 文本进 g_dmut_exprs，进食点按概率取用。
// 语法合法性兜底 = 片段渲染后再解析（失败即弃）+ eval_toks 解析失败自动跳过；不自造合法性检查。
void dmut_tick(int gen);                             // 代级钩子（post 串行段·任务编排器声明表调度周期·重组原语产片段进池）
bool dmut_pick(std::string& out);                    // 进食点取片段（池空返回 false·调用方回退池文本通路）
long long dmut_stat_prim();                          // status 面：prim 域累计产出
long long dmut_stat_expr();                          // expr 域累计产出
long long dmut_stat_formula();                       // formula 域累计产出

// VM 步数上限（原语步数上限·循环体 body 递归计入·只约束静态体积；循环跑多少轮由 until 说了算）。
// 真源在此（跨 TU 共用：vm 装载校验 / evolve dmut 插步上限）。
inline constexpr int VM_MAX_STEPS = 256;


// 跨模块 inline 热函数（header inline·避免 -flto 依赖）
static inline int eff_lv(int lv) { return std::min(lv, 5); }
// RNG 双流：
// frand/firand 自动路由——当前线程有单位流所有者（g_rng_owner·单位任务边界设置）
// 时走单位派生流（splitmix64(key_id) 播种·结果与调度无关）；
// 无所有者 = 世界流（代级操作的确定性随机·run_gens 每代从 gen 重播种）——变异批/验算/世界 IO 等
// 非单位归属的操作走它。调用点零改动——只在单位任务循环/lambda 边界设置 RngOwnerGuard。
extern bool g_rng_unit_mode;                     // 固定开启：单位随机流
extern bool g_breed_parallel;                    // 固定开启：繁殖并行
extern bool g_feed_parallel;                     // 固定开启：进食并行
inline constexpr uint64_t RNG_GOLDEN = 0x9E3779B97F4A7C15ULL;   // splitmix64 黄金比例常数（编译期结构·hash 派生与流步进共用）
static inline uint64_t splitmix64_mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static inline uint64_t splitmix64_next(uint64_t& s) { s += RNG_GOLDEN; return splitmix64_mix(s); }
static inline float unit_frand(Unit& u) { return (float)((splitmix64_next(u.rng_state) >> 40) * (1.0 / (1ULL << 24))); }
static inline int unit_firand(Unit& u, int a, int b) {
    uint64_t z = splitmix64_next(u.rng_state);
    uint64_t rng = (uint64_t)b - (uint64_t)a + 1ULL;
    return a + (int)((unsigned __int128)(z)*rng >> 64);   // Lemire 无偏近似（__int128 乘高位）
}
extern thread_local Unit* g_rng_owner;           // 当前单位流所有者（单位任务边界设·RAII 清）
static inline float frand() {
    Unit* _o = g_rng_owner;
    if (_o && g_rng_unit_mode) return unit_frand(*_o);
    return std::uniform_real_distribution<float>(0.0f, 1.0f)(g_rng);   // 世界流（代级操作随机·每代 gen 重播种）
}
static inline int firand(int a, int b) {
    Unit* _o = g_rng_owner;
    if (_o && g_rng_unit_mode) return unit_firand(*_o, a, b);
    return std::uniform_int_distribution<int>(a, b)(g_rng);
}
struct RngOwnerGuard {   // 单位任务边界 RAII（嵌套安全·恢复前值）
    Unit* prev;
    explicit RngOwnerGuard(Unit& u) { prev = g_rng_owner; g_rng_owner = &u; }
    ~RngOwnerGuard() { g_rng_owner = prev; }
};
// lv7 能量=上限十分之一
static inline float setpoint_of(int lv) { return (lv == 7) ? (float)(g_cap / 10) : ENERGY_SETPOINT_BASE + eff_lv(lv) * ENERGY_SETPOINT_PER_LEVEL; }
// 能量扣减（单点实现·全仓 12 处调用）：扣 cost，不低过 0
static inline void energy_spend(Unit& u, float cost) { u.energy = std::max(0.0f, u.energy - cost); }
// 学习步（同一算式·2 处调用）：现值向目标靠拢 x ← x + k×(目标 − x)
static inline float step_toward(float cur, float target, float k) { return cur + k * (target - cur); }
// 六权重归一化（同一算式·2 处调用）：累加后逐项除
static inline void weights_normalize6(float* w) { float s = 0; for (int i = 0; i < 6; i++) s += w[i]; for (int i = 0; i < 6; i++) w[i] /= s; }
// 记忆索引辅助：物理删除 + 索引修复（下标 -1）——无 dead 标记·零侵入（全扫点无需修改）
template <class M> static void mem_index_remove(M& idx, int k, std::vector<int>* knowledge) {
    for (auto it = idx.begin(); it != idx.end();) {
        auto& v = it->second;
        v.erase(std::remove(v.begin(), v.end(), k), v.end());
        for (auto& x : v) if (x > k) x--;
        if (v.empty()) it = idx.erase(it); else ++it;
    }
    if (knowledge) {
        knowledge->erase(std::remove(knowledge->begin(), knowledge->end(), k), knowledge->end());
        for (auto& x : *knowledge) if (x > k) x--;
    }
}
// 容量淘汰：取最小权重者踢掉（索引连带修复）·keep_self=自我记忆排最后不踢
template <class Vec, class Idx>
static void evict_overflow(Vec& v, Idx& idx, std::vector<int>* know, int cap, int gen, bool keep_self) {
    auto w = [&](const auto& m) { return m.weight(gen) * (1.0f + m.hits * STD_MUL(HIT_BONUS)); };
    while ((int)v.size() > cap) {
        auto it = std::min_element(v.begin(), v.end(), [&](const auto& a, const auto& b) {
            if (keep_self && a.type == "self") return false;
            if (keep_self && b.type == "self") return true;
            return w(a) < w(b);
        });
        if (keep_self && it->type == "self") break;   // 只剩 self：保底不踢
        mem_index_remove(idx, (int)(it - v.begin()), know);
        v.erase(it);
    }
}
// 记忆追加唯一入口（world_mem）：append + 索引同步 + 容量淘汰内建（全部 world_mem 写入路径统一受 WM cap 约束）
static inline void wmem_add(Unit& u, const Mem& m, int gen, bool idx_who, bool idx_know) {
    int i = (int)u.world_mem.size();
    u.world_mem.push_back(m);
    if (idx_who) u.wmem_idx[m.who].push_back(i);
    if (idx_know) u.wmem_knowledge.push_back(i);
    int cap = cap_of(WM_CAP_BASE, WM_CAP_PER_LEVEL, u.level, u.tier == "advanced");
    evict_overflow(u.world_mem, u.wmem_idx, &u.wmem_knowledge, cap, gen, false);
}
// 记忆追加唯一入口（mem）：append + who 索引 + 容量淘汰内建（keep_self=自我记忆排最后不踢·与 wmem_add 同规格）
static inline void mem_add(Unit& u, const Mem& m, int gen) {
    int i = (int)u.mem.size();
    u.mem.push_back(m);
    u.mem_idx[m.who].push_back(i);
    int cap = cap_of(MEM_CAP_BASE, MEM_CAP_PER_LEVEL, u.level, u.tier == "advanced");
    evict_overflow(u.mem, u.mem_idx, nullptr, cap, gen, true);
}
// 概念名 → intern id（未预驻留兜底 intern·inject 注入/text 落库共用）
static inline uint32_t resolve_concept(const std::string& concept_name) {
    uint32_t id = intern_read(concept_name);
    if (id == INVALID_ID) id = intern(concept_name);
    return id;
}
// text 记忆落库入口（str 算子/http_req 响应体专用·inject/forage 各有写前门控与随机 who 机制语义不经此）：val/decay 由调用方给·
// 空文本不落（垃圾条目拦截·限频错误信号）·容量淘汰在 wmem_add 内建。回执 = 落库文本长度（0 = 未落）
static inline float write_text_mem(Unit& u, const std::string& concept_name, const std::string& text, float val, float decay, int gen) {
    if (text.empty()) {
        static std::atomic<int> sig_gen{-1};
        if (sig_gen.load(std::memory_order_relaxed) != gen) {
            sig_gen.store(gen, std::memory_order_relaxed);
            fprintf(stderr, "[str] text 落库跳过：空文本（concept=%s gen=%d）\n", concept_name.c_str(), gen);
        }
        return 0.0f;
    }
    uint32_t oc = concept_name.empty() ? 0u : resolve_concept(concept_name);
    Mem m; m.type = "text"; m.who = oc; m.val = val; m.gen = gen;
    m.decay = decay; m.log_decay = std::log(decay); m.text = text;
    wmem_add(u, m, gen, oc != 0u, false);
    return (float)text.size();
}

// ── VM 类型层（跨 TU：原语编译/规则装载/执行/固化桥共用）──
// 算子枚举：装载期把原语模板编译成 VmStep 序列，执行期只认枚举不再比字符串
enum VmOp {
    VOP_NONE = 0, VOP_COND, VOP_PROB, VOP_READ_VAR, VOP_WRITE_VAR, VOP_EVAL_EXPR, VOP_PARSE_EXPR,
    VOP_STR_CAT, VOP_STR_SUB, VOP_STR_READ, VOP_STR_ORD, VOP_STR_NUM, VOP_WRITE_NAMED,
    VOP_HTTP_REQ,   // 出口算子（B 类·无白名单）：http(s) 请求·状态码回执+响应体写 text 记忆
    VOP_WRITE_MEM, VOP_SCALE_MEM, VOP_MEASURE, VOP_MEASURE_ALIGN,
    VOP_TRIG_SET, VOP_EXT_LOG,
    VOP_MEM_PARSE, VOP_MEM_EXEC, VOP_ATTACK, VOP_UNIT_FOREACH,
    VOP_PROBE_SENSE,   // 端点探测感知（神经元眼睛·白名单只读探测状态→概念记忆）
    VOP_VERIFY_LIB,    // 公式库验算（per_gen·旧公式库 pending 公式 vs 当前库 verified 基准·并入去重）
    VOP_WRITE_PRIM, VOP_WRITE_RULE,   // 引擎自写原语/规则（B 类·代末结算生效）
    VOP_REMEMBER,   // 全语义记忆写（B 类·W_LOCAL）：长词折扣+情绪修正+relations 饱和裁剪——write_mem 的完整版（remember() 单一源·brain_core.cpp）
    VOP_UNIT_GET, VOP_UNIT_ADD,   // 单位字段读 / 增量写（field 白名单：读 energy/level/x/y/spine/act_shares/act_conflicts·写仅 energy——协议边界）
    VOP_RELATIONS_WEIGHT,   // 单位关系权重（A 类·R_LOCAL）：1 + Σ|relations| + |ensemble|（mech_pipe 网络权重公式单一源）
    VOP_SENSE_OVERWRITE,   // 感知条目原地覆盖（B 类·W_LOCAL）：sense_overwrite() 单一源——感知沉淀的组件通路（mech_coord_sense 同款）
    VOP_WORLD_INFO_GET,   // 上下文只读（A 类·R_LOCAL）：WorldInfo 字段白名单（shortage/emo/macro 等 9 字段——协议边界）
    VOP_COOC_CODE_DECAY,   // 代码线共现衰减（B 类·W_WORLD）：cooc_decay(g_cooc_code) 段算子化（编排声明化·衰减内核 C++ 保留）
    VOP_PIPE_GET, VOP_PIPE_SET,   // 养分管道 g_pipe 读 / 全量写（B 类·R/W_WORLD——g_pipe 单一源保留 C++·不入快照重启自愈·mech_pipe 专用）
    VOP_INSTR_CTL, VOP_INSTR_READ,   // 指令检测开关/清零（B 类·W_WORLD·field 白名单 on/off/clear）与总步数读（A 类·R_WORLD·回执 = 全算子计数和）——instr 设施的 .duy 通路
    VOP_PIPE_UNIT_STATE,   // 养分分配单位状态批量读（A 类·R_LOCAL·MECH_PIPE 遍历3 专用）：energy/level/setpoint/shares/conflicts 五字段一次出（out-out5）——合并 5 次 unit_get 的 VM 调度步
    VOP_OBS_PREDICT, VOP_OBS_CONSOLIDATE,   // 观测呼吸双态（A 类·R_LOCAL+W_LOCAL·OBS_BREATHE 组件专用）：
        //   obs_predict    = 预测学习期整套——src=上限阈值表达式，超出则置归纳相位（归纳期早退）·out=当前 size
        //   obs_consolidate= 归纳期整套——src=淘汰比例表达式，随机起点淘汰一段，归零自动转回学习期·out=剩余 size
    VOP_WHILE, VOP_STOP,   // 循环：while 迭代执行嵌套 body·stop 退出本层循环（运行期轮数上限 = VM_WHILE_MAX_ITER）
    VOP_PRIM_DUMP, VOP_NOW, VOP_SELF_PATH, VOP_ENV_GET,   // 自省与系统信息：读自身定义 / 墙钟 / 工作目录 / 环境变量（白名单）
    VOP_FILE_READ, VOP_FILE_WRITE,   // 文件读写（目录白名单 file_paths.json·受限路径内）
    VOP_CODE_READ,   // 读代码记忆：code_mem（独立载体·进食/演化的落点）→ 本单位 text 记忆
    VOP_PROC_RUN,   // 执行外部程序（命令白名单 proc_allow.json·B 类·不经 shell）
    VOP_CALL,   // 调用原语 / 程序仓程序（A 类·环在装载期检测·运行期深度上限 = VM_CALL_MAX_DEPTH）
    VOP_RAND_VAL,    // 随机数值源（单位流 uniform [min,max] → out）
    VOP_STR_LEN,     // 内容感知：本单位某概念最新 text 记忆长度 → out
    VOP_MEM_COUNT,   // 状态感知：本单位某概念记忆条数 → out
    VOP_CLAMP_VAR,   // 数值稳定器：变量钳制到 [min,max] 写回
    VOP_IF,          // 条件体（cond >0 执行 body·else-less）
    VOP_STR_SLICE,   // 运行期 start+len 取子串（str_sub.len 只吃编译期数值的补位）
    VOP_STR_EQ,      // 寄存器/记忆文本 vs 字面精确匹配（1/0）
    VOP_STR_CHR,     // 码表达式 → 单字符（0-255 截断）
    VOP_STR_FIND,    // 子串定位（-1 未命中）·针支持 rb 寄存器
    VOP_STR_LD,      // 概念记忆 → 寄存器（编译器工作区装卸）
    VOP_STR_ST,      // 寄存器 → 概念记忆
    VOP_STR_ESC,     // JSON 字符串转义（\ " 换行 → \\ \" \n·与 json.dumps 字节同形）——发射器原料
    VOP_POOL_PUT,    // 公共工作池写入（引擎级 KV 草稿·跨步骤跨单位·不持久不淘汰不进认知打包）
    VOP_POOL_GET,    // 公共工作池读取（缺键 out=-1 不写出；命中 → ro 寄存器 | out_concept 记忆）
    VOP_ONCE,        // 引擎级一次性门（静态键集·首单位真执行 out=1·已发火 out=0 中止本序列）——编译器等引擎级管线的执行节流
    VOP_SEG_CALL,    // 段宿主调用（one_gen 编排段调用通路·name=段名查段函数表·per_gen 串行）
    VOP_MEM_DEL_IF   // 条件删除记忆（prefix 前缀+max_len 长阈·erase+rebuild 纪律内建·骨架演化通路宿主）
};
extern const std::map<std::string, int> g_vm_ops;   // 算子名 → 枚举（定义 brain_vm.cpp）

// 编译后的 VM 步骤（每规则 step 一份·load 时编译·执行期零字符串比较）
struct VmStep {
    int op = VOP_NONE;
    std::vector<Tok> src, src2;                  // 表达式（cond/prob/eval_expr src·fallback 静态表达式）
    std::string src_text;                        // parse_expr：原始表达式文本（运行期才 parse——支持函数调用等静态编译不过的形式）
    float lit = 0.0f; bool has_lit = false;      // eval_expr 数值 fallback
    std::string name, out, from, concept_name, target, memtype;   // 变量名/输出槽/来源槽/概念/目标/记忆类型
    std::string text_a, text_b, out_concept;     // str 系列：文本两源/落库概念（out_concept 兼承载 from_concept）
    std::string from_a, from_b;                  // str_cat：a/b 的记忆取指源（可选·非空时该侧改读记忆文本）
    int ra = -1, rb = -1, ro = -1;               // str 家族寄存器三态绑定（-1 未绑·寄存器 > 记忆 > 字面）
    std::string val_from;                        // write_named：值来源概念（读其权重·弹栈语义）
    std::string url, method, req_body, url_concept;  // http_req：目标 URL（字面量/参数）/方法/请求体/运行期 URL 来源概念（text 记忆）
    std::vector<std::string> conc_strs;          // concepts/source 原始名（intern 缓存用）
    std::vector<long long> conc_ids;             // intern id 缓存（-1 未解析·INVALID_ID 不缓存）
    float ratio = 1.0f, coef = 1.0f, cap = 1.0f, decay = STD_MUL(PRIM_DECAY_DEFAULT);
    float vmin = 0.0f, vmax = 1.0f;              // rand_val/clamp_var：区间端点（min/max）
    bool only_if_missing = false, fast_count = false;
    bool rotate = false;                              // 轮换执行（EXEC_MEM 可选·默认 0=第一条位级不变）
    int kind = 0;                                // unit_foreach: 1=scale_mem
    int every = 0;                               // verify_lib: 周期（每 N 代一次·0=每代）
    bool unit_dep = true; float pre = 0.0f;      // 代级预计算（unit_dep=false 时·per_unit 上下文用）
    std::vector<VmStep> body;                    // 循环体（只有 while 有·其余恒空）
    std::string n_out;                           // 第二回执槽（跨单位算子的「作用到的单位数」·其余恒空）
    std::string out2, out3, out4, out5;          // 批量读扩展槽（pipe_unit_state 五字段一次出·其余恒空）
    std::string call_prim;                       // call：被调用的原语 / 程序仓程序 key
    std::string call_ret;                        // call：被调用者的返回值槽（取其值写回 out）
    std::vector<std::pair<std::string, std::string>> call_args;   // call：形参名 → 调用方取值来源（槽名）
    // str_sub 的 start：默认按数值字段编译期绑定（v.ratio）；若源文本含 '_'（局部槽引用）
    // 则编译成表达式·运行期用 vm_eval 求值 ⇒ 循环体内可推进游标（图遍历替代路）
    std::vector<Tok> toks_start;
    bool start_is_expr = false;
};

// 规则结构
struct RuleStep {
    std::string op;
    std::string concept_name; float val = STD_SET(VAL_MID), decay = STD_MUL(PRIM_DECAY_DEFAULT);   // GEN_MEM
    std::vector<Tok> val_expr;                       // GEN_MEM val 表达式（可选·优先于 val 字面量）
    std::vector<Tok> prob, cond;                            // 空 = 恒真
    std::vector<std::string> concepts; float ratio = STD_SET(BIND_RATIO_DEFAULT);  // CLEAR_MEM
    std::string var, boost_var;                             // MEASURE/PRESSURE/BOOST_PROB
    std::vector<std::string> source; float coef = 1.0f;     // MEASURE/PRESSURE
    std::vector<Tok> base, gain; float cap = 1.0f;          // BOOST_PROB
    std::vector<Tok> scale, rate, threshold;                // per_gen
    std::string trig_out;
    std::string skel_file, skel_text;   // SKEL_GEN 骨架生成声明槽（显式扩展）
    std::string out;                                      // 可选：接原语返回值（空=不接）；有了 ret 就不必逐个原语规定"结果写哪个变量"
    int every = 0;                                        // VERIFY_LIB 周期
    RunMode run_mode = RUN_UNIT;                      // 执行时态（prim_run 声明拷入 step·rules_apply 调度路由判据）
    int run_every = 0;                                // run_mode=RUN_EVERY 的周期值
    // 代首放行（声明即调度·代首 pass 串行写·三处执行点只读）：gen_gate=判定代（-1=未判定）·gen_ok=本代放行
    int gen_gate = -1;
    bool gen_ok = false;
    std::string target;                                    // ATTACK_EXT 攻击目标 id（attack_targets.json 目录） // TRIGGER_FIRE：外部触发器名/外部日志开关
    float radius = STD_SET(PRIM_RADIUS_DEFAULT);                                    // MEASURE_ALIGN 半径
    // 性能：概念 id 缓存（首次执行解析·热重载重建规则自动重置）——-1=未解析（INVALID_ID 特判不缓存）
    std::vector<long long> conc_ids, src_ids;
    bool pre_rules = false;       // phase 锚点（继承自原语 pre_rules·pre_rules 执行点在 rules_apply 前）
    bool unit_dependent = true;   // prob/cond/base/gain 是否依赖 $ 单位变量（false → 代级预计算）
    float pre_prob_v = 1.0f, pre_cond_v = 0.0f, pre_base_v = 0.0f, pre_gain_v = 0.0f;   // 代级预计算值（unit_dependent=false 时用）
    std::vector<VmStep> vms;   // 编译后的算子序列（空=原语未实现·规则加载时拒绝）
    std::string ret_vm;        // 编译后的原语返回值变量名（$var 形参已换成规则绑定的实际名；空=无返回值）
    const struct PrimDef* prim_pd = nullptr;   // 原语表节点缓存（独语机世代刷新·std::map 节点稳定）
    int duy_gen = -1;                          // 独语机世代缓存（≠ 当前世代 ⇒ 代首 pass 重查）
    std::shared_ptr<struct DuyFunction> duy_special;   // 调用点特化函数（闭包内联+常量烘焙·NULL=编译失败走解释）
    unsigned eff = 0;          // 步骤效果签名（VmEff 位·vms 展开后算子聚合·装载期算）
};
struct Rule {
    std::string id, desc;
    bool per_unit = true;
    std::vector<RuleStep> steps;
    unsigned eff = 0;          // 规则级效果签名 = steps.eff OR（并行资格判据）
};

// 单位变量表 VarTable 定义在 expr_core.h（求值语义唯一真源）
struct RuleEnv {
    VarTable vars;   // $ 变量（单位级）
    int alive = 0;
    float ux = 0, uy = 0;   // 当前单位坐标（坐标对齐机制）
    int level = 0;          // 当前单位层级（L5+ 坐标计算能力判定）
    float align_rate = 0;   // 坐标符合率（目标点已清出引擎·当前恒 0·待记忆库／规则供给）
    const Unit* u = nullptr;   // 单位上下文（$概念读数·nullptr = 无单位语境恒 0·per_gen 代级求值）
    int gen = 0;               // 当前代（记忆权重衰减计算用）
};

// 规则变量求值（定义 brain_vm.cpp·执行层与超级算子桥共用）
float eval_toks(const std::vector<Tok>& toks, const RuleEnv& env);
// 代码线共现写点（定义 brain_words.cpp）
void cooc_code_note(const std::vector<Unit>& world, const Unit* u, const std::string& text);

// ── VM 执行接口（定义 brain_vm.cpp）──
struct VmCtx {
    std::vector<std::pair<std::string, float>> loc;
    bool fast = false;
    int depth = 0;   // call 嵌套深度（0 = 顶层原语·环由装载期检测·此处只兜运行期深度）
    std::string sreg[8];   // 字符串寄存器组（编译器工作区·调用内存活·不进 wmem 不淘汰）
};
bool vm_compile(const PrimDef& pd, const RuleStep& s, std::vector<VmStep>& out, std::string& ret_out, std::string& err);
bool duy_compile_specialized(const PrimDef& pd, const RuleStep& s, DuyFunction& fn, std::string& err);   // 调用点特化编译（duy_compile.cpp·模式门控·失败=解释路径）
// 规则步取值（duy_compile.cpp 特化用·brain_vm.cpp 实现）
const std::vector<Tok>* rule_expr(const RuleStep& s, const std::string& name);
float rule_num(const RuleStep& s, const std::string& name);
const std::string& rule_str(const RuleStep& s, const std::string& name);
const std::vector<std::string>* rule_arr(const RuleStep& s, const std::string& name);
bool duy_compile_expr(const std::vector<Tok>& toks, DuyFunction& fn, std::string& err);   // 表达式闭包编译（RPN→IR·门控 CALL/局部槽）
bool duy_vm_run(const DuyFunction& fn, DuyFrame& f, const DuyValue* params, int n_params);   // 独语执行机（duy_vm.cpp·寄存器机·宿主表经帧注入）
void vm_step_duy_refresh(RuleStep& s, bool per_unit);   // 独语机特化编译（代首 pass 串行调用·per_unit 门）
void exec_step(std::vector<Unit>& world, Unit& u, int gen, const WorldInfo& wi, RuleStep& s, RuleEnv& env, bool fast = false);
void exec_gen_step(std::vector<Unit>& world, int gen, RuleStep& s, RuleEnv& env);
float vm_eval(const std::vector<Tok>& toks, const RuleEnv& env, const VmCtx& c);
bool fast_has(const std::string& ops, const std::string& op);
bool prim_install_buf(const std::string& buf, int& n_ok_out, int& n_bad_out);
void selfwrite_settle(int gen);   // 自写闭环结算（代末·落盘→热重载）

// ── 跨层工具 / 库装载路径 / 自写导出 ──
double eval_toks_d(const std::vector<Tok>& toks, const RuleEnv& env);   // double 入口（brain_vm.cpp·验算库用）
char step_field_type(const std::string& f);   // 规则 step 字段类型（brain_vm.cpp）
bool atomic_write_path(const std::string& path, const std::string& content);   // tmp+rename 原子写（brain_core.cpp）
extern std::string g_prim_path, g_rules_path;   // 装载路径记录（brain_words.cpp）
extern bool g_advlib_pending;                   // 缓存变更待刷（brain_words.cpp）
int verify_lib_run(int gen, int every);         // 公式库验算（brain_words.cpp）
bool engine_rule_write(const std::string& payload);    // 自写规则落盘（brain_words.cpp）
std::string rule_obj_id(const std::string& obj);       // 规则载荷取 id（brain_words.cpp）

