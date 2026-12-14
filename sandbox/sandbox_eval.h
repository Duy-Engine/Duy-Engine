// sandbox_eval.h - 沙箱**纯求值器**（与引擎求值同一套语义·独立于世界）
// 求值语义唯一真源 = expr_core.h（Tok/parse_expr/VarTable/求值器/函数表/世界钩子）——
// 求值语义直接复用 expr_core.h，本头只声明沙箱自有观测层（不含独立副本）。
// 世界依赖口径（expr_core 钩子未注册 = 未命中 0，与引擎「未知符号取 0」同口径）：
//   1. find_param（参数表符号）沙箱取 0——引擎取真值（表达式引用真实参数名时分歧）；
//   2. trig_lookup（外部触发器表）沙箱恒 0；
//   3. VM 局部槽（`_x` 前缀查 vm_loc_get）沙箱不跑 VM——LOC=false 编译期消除。
// 对拍口径：主引擎与沙箱共享同一份求值实现（编译期单源），从结构上排除双实现漂移。
// 后续要加别的验证手段（静态检查/符号扫描/多输入采样…）：往 EvalResult 里加字段即可，
// 求值器本身不用动 —— 这就是预留的扩展口。
#pragma once
#include "expr_core.h"
#include <string>
#include <vector>

namespace sbx {

using ::Tok;                 // 词法单元（expr_core.h 全局·单源）
using ::FuncDef;             // 可调用函数（core 版含 render 字段——沙箱请求装配填 ""）
using ::VarTable;            // 单位变量表（expr_core.h 单源）
using ::builtin_func_name;   // 内置函数名（expr_core.h 单源）

void sbx_set_funcs(std::vector<FuncDef> f);   // 每次求值前由命令层设置（→ expr_core 函数表）

// 单次求值的观测结果（**后续验证手段一律往这里加字段**）
struct EvalResult {
    bool  parsed = false;        // 语法合法（parse_expr 通过）
    bool  ran = false;           // 求值跑完（当前语义：parsed 即 ran）
    bool  finite = true;         // 结果是有限数（NaN / Inf ⇒ false）
    bool  deterministic = false; // 同环境跑两次结果一致（非确定性检出）
    bool  const_only = true;     // 表达式不引用任何变量（纯常量式）
    double value = 0.0;          // 求值结果
    int   tokens = 0;            // Tok 数（规模）
    int   nvars = 0;             // 表达式里出现的变量数
    int   bound = 0;             // 本次求值时**环境里绑定了多少个变量**（0 ⇒ 所有变量按未知符号取 0）
    // 判别力观测：仅靠 parsed∧finite∧deterministic 对任何合法表达式**恒真**
    // （求值器把除零 / 非有限 / 缺操作数 / 栈越界全兜底成 0）⇒ 无法分辨死活。
    // 这里给表达式**自己的变量**喂 0 / 1 / 2 三组输入，看结果随不随输入变：
    // 活代码会变，死式（X*0、X-X、min(X,X)）不变 ⇒ 拒绝。
    std::vector<std::string> vars_used;   // 变量名原文（含 $ 写法）⇒ 调用方据此知道该喂哪些值
    bool varies = false;             // 结果随输入变化（含变量的式子才算"活"）
    std::vector<double> samples;     // 那几组输入下的结果（诊断 / 后续验证用）
    bool recur_cut = false;          // 有函数调用被环检测剪断（取 0）——观测用，不是失败
    std::string fn_class = "";       // 函数类别观测（RPN 结构走查）：const / poly / other；未解析 = 空串
                                     // poly = 变量上的多项式（+ - * 负号·整数次幂·除以常量）——
                                     // 格点完备判定（exact_equiv）只对 poly 类有意义；分段/超越/CALL 一律 other
};

// 变量绑定（调用方给一组环境值；不给 ⇒ 变量一律 0，与引擎对未知符号同口径）
// 名字写法与引擎一致：`$var`（规则变量）或直接写标识符（ENERGY / ALIVE / 参数名…）
struct VarBind { std::string name; float value = 0.0f; };

// 表达式 → Tok：parse_expr 在 expr_core.h（inline 单源）——sbx 内直接用全局版

// 求值入口：src 可带或不带 "EXPR:" 前缀（内部统一处理）
EvalResult eval_expr(const std::string& src);
EvalResult eval_expr(const std::string& src, const std::vector<VarBind>& vars);

// 组装（= 聚簇）验证结果：一段共现对 = 两条 EXPR 用连接算子接起来
// 角色由沙箱按自己的观测填（不是调用方声明）：有变量 = 有槽可填 ⇒ "in"；能求值 = 有值可供 ⇒ "out"。
struct AsmResult {
    bool   runnable = false;    // 各段都能跑（含判别力）∧ 连接序列结构合法
    bool   wellformed = false;  // 结构上至少一端能供、一端能收 ⇒ 接得上
    int    parts = 0;           // 段数
    int    steps = 0;           // 连接算子数
    int    bad_parts = 0;       // 跑不了的段数
    double value = 0.0;         // 接起来之后的值（供方结果喂进受方第一个变量后求值）
    bool   recur_cut = false;   // 有函数调用被环检测剪断（取 0）——观测用，不是失败
    std::vector<std::vector<std::string>> roles;   // 与 parts 等长·每段取值 ∈ {"in","out"}·可两者都有
    std::vector<std::string> part_classes;   // 与 parts 等长·每段的 fn_class（观测）
};

// 组装验证入口：逐段求值 → 填 roles → 判结构 → 接起来再求一次值
AsmResult eval_asm(const std::vector<std::string>& ops,
                   const std::vector<std::string>& parts,
                   const std::vector<VarBind>& vars);

}  // namespace sbx
