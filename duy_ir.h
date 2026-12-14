#ifndef DUY_IR_H
#define DUY_IR_H
// 独语执行机 IR（进程内）
// .duy/PrimDef → duy_compile.cpp 特化编译为 DuyFunction（寄存器 IR·每规则步一份：闭包内联+常量烘焙）
// → duy_vm.cpp 瘦执行机运行。语义单一源 = 引擎 op_* 函数与 eval_var/builtin_apply（HOST 边界直挂·零复制）。
// 现行指令集 = 线性子集：常量/寄存器算术比较/CALL_HOST/MOV/GUARD/RET——cond 守卫 = GUARD 指令，
// 表达式 = 编译期内联，prob 经宿主（恒抽 RNG·fast 跳过）；共享变量落槽走 HOST.env_set
// （与 vm_set_out 非 '_' 路径同口径）。

#include <string>
#include <vector>

// 编译期结构常量（IR 契约·编译器与执行机共用·结构上限常量）
inline constexpr int DUY_REGS_MAX = 32;    // 寄存器堆上限（参数+局部+临时）
inline constexpr int DUY_PARAMS_MAX = 16;  // 组件形参上限
inline constexpr int DUY_ARGS_MAX = 4;     // 单指令宿主实参上限

struct DuyValue {
    char tag = 'n';                  // 'n'=num 's'=str 'a'=str数组
    double num = 0;
    std::string str;
    std::vector<std::string> arr;
};

enum class DOpi : int {
    CONST_N,     // dst = num
    CONST_S,     // dst = str（烘焙文本寄存器·数组常量走指令立即数 in.arr）
    CALL_HOST,   // HOST[host](args)·dst 接回执·宿主 false = 中止
    ADD, SUB, MUL, DIV, MOD, POW, MIN, MAX,   // 双目寄存器算术（dst = a op b·float 域位级对齐 eval_toks_impl<float>）
    NEG,         // 单目：dst = -a
    GT, LT, GE, LE, EQ, NE,                   // 比较（真=1 假=0·float 域）
    MOV,         // dst = a（结果搬运）
    GUARD,       // cond 守卫：!fast && a<=0 ⇒ 中止无回执（fast 跳过口径同 vm_run_seq）
    RET,         // a = 回执寄存器（-1 = 无回执）·写 f.ret/f.ret_has
};

struct DIr {
    DOpi op = DOpi::RET;
    int dst = -1;
    int host = -1;                   // CALL_HOST：宿主函数索引（编译器与 duy_vm 的 HOST 表同一约定序）
    int args[DUY_ARGS_MAX] = {-1, -1, -1, -1};   // CALL_HOST：参数寄存器（序 = 宿主实参序）
    int n_args = 0;
    int a = -1, b = -1;              // 双目/单目/RET：操作数与回执寄存器
    double num = 0;                  // CONST_N
    std::string str;                 // CONST_S / CALL_HOST 文本立即数（落槽名/概念名/type/变量名/内建函数名）
    std::vector<std::string> arr;    // CALL_HOST 数组立即数（'a' 概念源·特化函数内地址恒定 = 缓存键）
};

struct DuyFunction {
    std::string key;                 // 组件 key / 闭包标识
    std::vector<std::pair<std::string, char>> params;   // 名称+类型（序 = 调用绑定序·闭包恒空）
    int n_regs = 0;                  // 寄存器数（参数 + 局部 + 临时）
    std::vector<DIr> code;
};

// 宿主函数型（引擎侧实现·语义单一源 = 引擎 op_* 函数/eval_var/builtin_apply）
// in = 指令上下文（内建立即可读：EVAL_VAR/FUNC1 的名字走 in.str·免每调用字符串拷贝——文本立即数
// 零拷贝口径）；regs = 寄存器堆（宿主经 in.args[i] 下标直读）；返回 false = 中止（无回执）
struct DuyFrame;   // 前置（帧内持有宿主表·解环）
struct DIr;
using DuyHostFn = bool (*)(DuyFrame& f, const DIr& in, const DuyValue* regs, DuyValue& dst);

// 执行帧（逐调用写 unit/gen/fast；world/env/wi/hosts 全代恒定）
struct DuyFrame {
    void* world;                 // 不透明：std::vector<Unit>*（宿主函数解引用）
    void* unit;                  // 不透明：Unit*（per_gen 为 NULL·现行仅 per_unit 组件编译）
    int gen = 0;
    void* env;                   // 不透明：RuleEnv*
    const void* wi;              // 不透明：const WorldInfo*（世界写宿主用）
    const DuyHostFn* hosts = nullptr;   // 宿主函数表（CALL_HOST 派发）
    bool fast = false;           // 单位 fast_ops 命中（GUARD/prob 跳过口径）
    DuyValue ret;                // RET 指令回执
    bool ret_has = false;
};

// 宿主函数表索引契约（duy_compile.cpp 模式表与 brain_vm.cpp kDuyHost 同一约定序）
enum DuyHostId : int {
    DUY_H_MEASURE = 0, DUY_H_MEM_EXEC = 1, DUY_H_ENV_SET = 2, DUY_H_PROB_CHECK = 3,
    DUY_H_WRITE_MEM = 4, DUY_H_EVAL_VAR = 5, DUY_H_FUNC1 = 6,
};

#endif /* DUY_IR_H */
