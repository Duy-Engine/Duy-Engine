// expr_core.h —— 独语表达式求值语义唯一真源（零世界依赖·header-only·C++17）
// 主引擎（brain_vm 热路径 / double 验算域 / VM 局部槽）与沙箱（brain_sandbox 纯求值器）共用同一份实现
// ——主引擎与沙箱共用这一份实现，是求值语义的单源（避免手工副本锁步维护）。
// 世界侧依赖（触发器表 / STD 参数表 / $概念读数）走 ExprHooks 钩子注册：
//   主引擎 boot 注册全钩；沙箱不注册（未命中恒 0——与引擎「未知符号取 0」口径一致）——单源无双轨。
// 环检测：chain 调用链剪断一律取 0（与未知符号同口径）；recur_cut 为可选观测出参（沙箱 EvalResult 用·主引擎 nullptr 忽略）。

#pragma once
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

// ── 1. 表达式词法单元（RPN·全仓唯一扫描器消费的载体）──
struct Tok {
    enum T { NUM, VAR, ADD, SUB, MUL, DIV, MOD, POW, MIN, MAX, FUNC, NEG, GT, LT, GE, LE, EQ, NE, CALL } t;
    double num = 0.0;
    std::string var;   // VAR 标识符·"(" 作左括号栈标记·CALL 函数名（num = 实参个数）
};

// 可调用函数 = 验算库里已 verified 的公式（启动快照·运行中不变）。
// 表达式写 fname(a,b) 调它，实参按位置绑到公式自己的变量（第 1 个 → x，第 2 个 → y），没绑到的按未知符号取 0。
struct FuncDef { std::string name; std::string render; std::vector<Tok> toks; };

// 内置函数名（求值器固定函数表）——主引擎、L4 变异器、沙箱共用这一份真源
inline bool builtin_func_name(const std::string& n) {
    return n == "sqrt" || n == "abs" || n == "exp" || n == "log" || n == "sin" || n == "cos" ||
           n == "floor" || n == "min" || n == "max";
}

// ── 2. 单位变量表（线性·≤8 项·比 unordered_map 快 5-10 倍）──
struct VarTable {
    std::vector<std::pair<std::string, float>> v;
    void clear() { v.clear(); }
    const float* find(const std::string& k) const {   // 单次扫描取值（has+get 双扫的合并形态·未命中 = nullptr）
        for (auto& kv : v) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    void set(const std::string& k, float val) {
        for (auto& kv : v) if (kv.first == k) { kv.second = val; return; }
        v.push_back({k, val});
    }
    float get(const std::string& k) const {
        for (auto& kv : v) if (kv.first == k) return kv.second;
        return 0.0f;
    }
};

// ── 3. 可调用函数表（inline 单实例·启动快照语义）──
inline std::vector<FuncDef> g_expr_funcs;
inline const FuncDef* func_find(const std::string& n) {
    for (const auto& f : g_expr_funcs) if (f.name == n) return &f;
    return nullptr;
}
inline void funcs_clear() { g_expr_funcs.clear(); }                       // 函数表清空（装载前重置）
inline bool funcs_add(const std::string& name, const std::string& render) {
    if (func_find(name)) return false;   // 重名跳过（两趟装载先登记全部名字）
    g_expr_funcs.push_back({name, render, {}});
    return true;
}
inline const std::vector<FuncDef>& funcs_all() { return g_expr_funcs; }   // 只读遍历（变异素材/认知层打包送沙箱）
// （funcs_parse 留在 brain_core.cpp——它依赖 parse_expr 词法，不属于求值语义）

// ── 4. 外部世界钩子（主引擎 boot 注册·沙箱不注册）──
struct ExprHooks {
    float (*trig)(const std::string& name);      // "trig:" 前缀外部触发器状态（主引擎 g_trig）
    const float* (*param)(const char* name);     // STD 参数表（统一 set 入口·表达式符号表共用）
    float (*concept_read)(const void* u, const std::string& name, int gen);   // $概念读数（u 不透明·未驻留 0·弱语义）
};
inline ExprHooks g_expr_hooks;   // 默认全 nullptr = 未命中 0（沙箱零注册即引擎同口径）

// ── 5. 求值环境视图（RuleEnv 的求值切片·u 不透明）──
struct ExprEnv {
    const VarTable* vars = nullptr;
    const void* u = nullptr;    // 单位上下文（不透明·仅 concept 钩子消费·nullptr = 无单位语境恒 0）
    int gen = 0;                // 当前代（记忆权重衰减计算用）
    int alive = 0;
    float ux = 0, uy = 0;       // 当前单位坐标（坐标对齐机制）
    int level = 0;              // 当前单位层级（L5+ 坐标计算能力判定）
    float align_rate = 0;       // 坐标符合率（当前恒 0）
};

// ── 6. 变量解析（brain_vm.cpp eval_var 逐字口径·世界依赖钩子化）──
// 顺序：$ 前缀（trig 钩 → vars → 概念钩[u 非空] → vars 兜底）→ 无 $（vars → trig 钩 → 状态符号 → param 钩）
inline float eval_var_core(const std::string& v, const ExprEnv& env) {
    if (!v.empty() && v[0] == '$') {
        std::string _n = v.substr(1);
        if (_n.rfind("trig:", 0) == 0) return g_expr_hooks.trig ? g_expr_hooks.trig(_n) : 0.0f;
        if (const float* pv = env.vars->find(_n)) return *pv;   // 痕迹/规则变量优先（$exp 当前语义）
        // $概念读数（语义终结符）：钩子内查单位记忆权重和（code: 前缀走独立载体）——
        // 无单位语境（per_gen 代级求值·u==nullptr）或沙箱（未注册）不进此支。
        // 概念未驻留 / 单位无此记忆 = 0（弱语义）。
        if (env.u && !_n.empty() && g_expr_hooks.concept_read)
            return g_expr_hooks.concept_read(env.u, _n, env.gen);
        return env.vars->get(_n);
    }
    if (const float* pv = env.vars->find(v)) return *pv;
    if (v.rfind("trig:", 0) == 0) return g_expr_hooks.trig ? g_expr_hooks.trig(v) : 0.0f;
    if (v == "ALIVE") return (float)env.alive;
    if (v == "UX") return env.ux;
    if (v == "UY") return env.uy;
    if (v == "LEVEL") return (float)env.level;
    if (v == "ALIGN_RATE") return env.align_rate;
    const float* p = g_expr_hooks.param ? g_expr_hooks.param(v.c_str()) : nullptr;
    return p ? *p : 0.0f;
}

// ── 7. 单目内建函数（守卫口径与求值器 FUNC 分支逐字一致）──
template <class T>
inline T builtin_apply(const std::string& fn, T a) {
    T r = (T)0;
    if (fn == "sqrt") r = (a < (T)0) ? (T)0 : (T)std::sqrt(a);
    else if (fn == "abs") r = (T)std::fabs(a);
    else if (fn == "exp") { r = (T)std::exp(a); if (!std::isfinite(r)) r = (T)0; }
    else if (fn == "log") r = (a <= (T)0) ? (T)0 : (T)std::log(a);
    else if (fn == "sin") r = (T)std::sin(a);
    else if (fn == "cos") r = (T)std::cos(a);
    else if (fn == "floor") r = (T)std::floor(a);
    return r;
}

// ── 8. 栈式求值（单一实现·三入口共用）：T = float（热路径/VM）｜double（验算域）
//   LOC=false → VM 局部槽分支编译期消除（热路径零开销·lc/loc_get 可传 nullptr）
//   LOC=true  → lc = VM 上下文·loc_get = 局部槽取值（"_" 前缀与 "$_x" 同判·对齐词法口径）
template <class T, bool LOC = false>
inline T eval_toks_impl(const std::vector<Tok>& toks, const ExprEnv& env,
                        const void* lc = nullptr,
                        float (*loc_get)(const void*, const std::string&) = nullptr,
                        std::vector<std::string>* chain = nullptr, bool* recur_cut = nullptr) {
    if (toks.empty()) return (T)1;
    T st[256]; int sp = 0;   // 深度防护：EXPR 变异产物（最深 ~128 层）越界写栈 = 堆损坏崩溃主源（固定 256 栈容量兜底）
    for (auto& t : toks) {
        switch (t.t) {
            case Tok::NUM: if (sp >= 256) return (T)0; st[sp++] = (T)t.num; break;
            case Tok::VAR: {
                if (sp >= 256) return (T)0;
                // 局部槽判定对齐词法口径：标识符保留 $ 前缀 ⇒ "$_x"（$ 后跟 _）与 "_x" 同为 VM 局部
                const std::string& vn = t.var;
                bool is_loc = vn.size() > 1 && (vn[0] == '_' || (vn[0] == '$' && vn[1] == '_'));
                st[sp++] = (LOC && lc && is_loc) ? (T)loc_get(lc, vn) : (T)eval_var_core(vn, env);
                break;
            }
            case Tok::ADD: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = a + b; } break;
            case Tok::SUB: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = a - b; } break;
            case Tok::MUL: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = a * b; } break;
            case Tok::DIV: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (b == (T)0) ? (T)0 : a / b; } break;
            case Tok::MOD: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (b == (T)0) ? (T)0 : (T)std::fmod(a, b); } break;
            case Tok::POW: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; T r = (T)std::pow(a, b); st[sp++] = std::isfinite(r) ? r : (T)0; } break;
            case Tok::MIN: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = std::min(a, b); } break;
            case Tok::MAX: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = std::max(a, b); } break;
            case Tok::NEG: if (sp < 1) return (T)0; st[sp - 1] = -st[sp - 1]; break;
            case Tok::FUNC: {
                if (sp < 1) return (T)0;   // 缺操作数守卫（畸形 "sqrt()" → st[-1] 越界）
                st[sp - 1] = builtin_apply(t.var, st[sp - 1]);
            } break;
            case Tok::GT: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (a > b) ? (T)1 : (T)0; } break;
            case Tok::LT: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (a < b) ? (T)1 : (T)0; } break;
            case Tok::GE: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (a >= b) ? (T)1 : (T)0; } break;
            case Tok::LE: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (a <= b) ? (T)1 : (T)0; } break;
            case Tok::EQ: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (a == b) ? (T)1 : (T)0; } break;
            case Tok::NE: { if (sp < 2) return (T)0; T b = st[--sp], a = st[--sp]; st[sp++] = (a != b) ? (T)1 : (T)0; } break;
            case Tok::CALL: {
                int k = (int)t.num;
                if (k < 1 || sp < k) return (T)0;
                if (!chain) return (T)0;                    // 未带调用链 ⇒ 本层不展开函数调用
                bool cut = false;
                for (const auto& n : *chain) if (n == t.var) { cut = true; break; }
                const FuncDef* fn = cut ? nullptr : func_find(t.var);
                T r = (T)0;
                if (fn) {
                    VarTable e2v = *env.vars;               // 公式是独立作用域：变量表深拷贝（不污染调用方）
                    e2v.set("x", (float)st[sp - k]);        // 实参按位置绑 x / y
                    if (k >= 2) e2v.set("y", (float)st[sp - k + 1]);
                    ExprEnv e2 = env; e2.vars = &e2v;
                    chain->push_back(t.var);
                    r = eval_toks_impl<T, false>(fn->toks, e2, nullptr, nullptr, chain, recur_cut);
                    chain->pop_back();
                } else if (recur_cut) {
                    *recur_cut = true;                      // 撞环 或 未知函数（悬空引用）⇒ 取 0（观测可选）
                }
                sp = sp - k + 1;
                if (sp < 1 || sp > 256) return (T)0;
                st[sp - 1] = r;
            } break;
            default: return (T)0;
        }
    }
    return sp ? st[0] : (T)0;
}

// ── 9. 词法（中缀 → RPN）——主引擎与沙箱共用（含 RPN 平衡校验，以本实现为准）──
inline bool parse_expr(const std::string& s, std::vector<Tok>& out) {
    out.clear();
    std::vector<Tok> ops;
    std::vector<size_t> call_idx;   // 未闭合的函数调用在 ops 里的下标（实参个数随逗号/闭括号累加）
    size_t i = 0; const size_t n = s.size();
    bool expect_operand = true;
    auto skipws = [&]() { while (i < n && (s[i] == ' ' || s[i] == '\t')) i++; };
    while (true) {
        skipws();
        if (i >= n) break;
        char c = s[i];
        if ((c >= '0' && c <= '9') || c == '.') {
            char* end = nullptr;
            double v = strtod(s.c_str() + i, &end);   // double 常量（经 Tok.num 以 double 保存，不截断为 float）
            if (end == s.c_str() + i) return false;   // strtod 无进展（孤立 '.'）→ 拒绝，防死循环+无界增长
            i = (size_t)(end - s.c_str());
            out.push_back({Tok::NUM, v, ""});
            expect_operand = false;
        } else if (isalpha((unsigned char)c) || c == '_' || c == '$') {
            size_t j = i;
            // $ 起始的标识符续集放行 UTF-8 多字节（$概念名·语义终结符——概念名含中文）
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_' || s[j] == '$' || s[j] == ':' || (c == '$' && (unsigned char)s[j] >= 0x80))) j++;   // TRIG:name 外部触发器变量（冒号入变量字符集）
            std::string id = s.substr(i, j - i);
            i = j;
            if ((id == "min" || id == "max") && i < n && s[i] == '(') {
                ops.push_back({id == "min" ? Tok::MIN : Tok::MAX, 0, ""});
                i++;
                expect_operand = true;
            } else if ((id == "sqrt" || id == "abs" || id == "exp" || id == "log" || id == "sin" || id == "cos" || id == "floor") && i < n && s[i] == '(') {
                // 一元函数：压 FUNC 标记（作用域同左括号），')' 弹出时应用
                ops.push_back({Tok::FUNC, 0, id});
                ops.push_back({Tok::NEG, 0, "("});
                i++;
                expect_operand = true;
            } else if (!builtin_func_name(id) && func_find(id) && i < n && s[i] == '(') {
                // 函数调用：只压调用标记（不压左括号）⇒ 逗号/闭括号都能认出参数边界。
                // 内置名已在上两支命中 ⇒ 这里天然「内置优先」，撞内置名的公式永不可调用。
                call_idx.push_back(ops.size());
                ops.push_back({Tok::CALL, 0, id});   // num = 实参个数
                i++;
                expect_operand = true;
            } else {
                out.push_back({Tok::VAR, 0, id});
                expect_operand = false;
            }
        } else if (c == '(') {
            ops.push_back({Tok::NEG, 0, "("});
            i++;
            expect_operand = true;
        } else if (c == ')') {
            i++;
            bool popped = false;
            while (!ops.empty()) {
                Tok t = ops.back(); ops.pop_back();
                if (t.var == "(") { popped = true; break; }
                if (t.t == Tok::MIN || t.t == Tok::MAX) { out.push_back(t); popped = true; break; }
                if (t.t == Tok::CALL) {   // 末个实参：计数 +1 后收口
                    t.num += 1;
                    out.push_back(t);
                    if (!call_idx.empty()) call_idx.pop_back();
                    popped = true; break;
                }
                out.push_back(t);
            }
            if (!popped) return false;
            // 闭括号后若栈顶是 FUNC（一元函数）→ 应用之
            if (!ops.empty() && ops.back().t == Tok::FUNC) {
                out.push_back(ops.back()); ops.pop_back();
            }
            expect_operand = false;
        } else if (c == ',') {
            i++;
            if (!call_idx.empty()) ops[call_idx.back()].num += 1;
            while (!ops.empty() && ops.back().var != "(" && ops.back().t != Tok::MIN && ops.back().t != Tok::MAX && ops.back().t != Tok::CALL) {
                out.push_back(ops.back()); ops.pop_back();
            }
            expect_operand = true;
        } else if (c == '>' || c == '<' || c == '=' || c == '!') {
            Tok::T op;
            if (c == '>' && i + 1 < n && s[i + 1] == '=') { op = Tok::GE; i += 2; }
            else if (c == '<' && i + 1 < n && s[i + 1] == '=') { op = Tok::LE; i += 2; }
            else if (c == '=' && i + 1 < n && s[i + 1] == '=') { op = Tok::EQ; i += 2; }
            else if (c == '!' && i + 1 < n && s[i + 1] == '=') { op = Tok::NE; i += 2; }
            else if (c == '>') { op = Tok::GT; i++; }
            else if (c == '<') { op = Tok::LT; i++; }
            else return false;
            // 比较优先级低于 + -：弹所有运算符（除括号/函数/NEG）直到空
            while (!ops.empty() && ops.back().var != "(" && ops.back().t != Tok::MIN && ops.back().t != Tok::MAX && ops.back().t != Tok::NEG && ops.back().t != Tok::CALL) {
                out.push_back(ops.back()); ops.pop_back();
            }
            ops.push_back({op, 0, ""});
            expect_operand = true;
        } else if (c == '+' || c == '-') {
            i++;
            if (c == '-' && expect_operand) {
                ops.push_back({Tok::NEG, 0, ""});
            } else {
                // +/- 弹尽更高优先级（* / % ^）与同级另一加减（左结合）；
                // 比较算符（更低优先级）与括号/函数/NEG/CALL 不弹
                while (!ops.empty() && ops.back().var != "(" && ops.back().t != Tok::MIN && ops.back().t != Tok::MAX && ops.back().t != Tok::NEG && ops.back().t != Tok::CALL &&
                       ops.back().t != Tok::GT && ops.back().t != Tok::LT && ops.back().t != Tok::GE && ops.back().t != Tok::LE && ops.back().t != Tok::EQ && ops.back().t != Tok::NE) {
                    out.push_back(ops.back()); ops.pop_back();
                }
                ops.push_back({c == '+' ? Tok::ADD : Tok::SUB, 0, ""});
            }
            expect_operand = true;
        } else if (c == '*' || c == '/' || c == '%') {
            i++;
            while (!ops.empty() && (ops.back().t == Tok::MUL || ops.back().t == Tok::DIV || ops.back().t == Tok::MOD)) {
                out.push_back(ops.back()); ops.pop_back();
            }
            ops.push_back({c == '*' ? Tok::MUL : (c == '/' ? Tok::DIV : Tok::MOD), 0, ""});
            expect_operand = true;
        } else if (c == '^') {
            i++;
            // power binds tighter than * / %; left-assoc here: pop same-level POW
            while (!ops.empty() && ops.back().t == Tok::POW) {
                out.push_back(ops.back()); ops.pop_back();
            }
            ops.push_back({Tok::POW, 0, ""});
            expect_operand = true;
        } else return false;
    }
    while (!ops.empty()) {
        Tok t = ops.back(); ops.pop_back();
        if (t.var == "(" || t.t == Tok::MIN || t.t == Tok::MAX) return false;   // 未闭合
        out.push_back(t);
    }
    // RPN 操作数平衡校验——畸形表达式（"1^"、"^1"、"sqrt()"）
    // 会让求值器在空栈上取操作数（st[-1] 越界读+写）；此处按 RPN 模拟求值栈：全程不欠栈且终态恰为 1
    {
        int depth = 0;
        for (auto& t : out) {
            if (t.t == Tok::NUM || t.t == Tok::VAR) { depth++; continue; }
            if (t.t == Tok::NEG || t.t == Tok::FUNC) { if (depth < 1) return false; continue; }
            if (t.t == Tok::CALL) {   // 元数由实参个数定（1 或 2）
                int k = (int)t.num;
                if (k < 1 || depth < k) return false;
                depth = depth - k + 1;
                continue;
            }
            if (depth < 2) return false;
            depth--;
        }
        if (depth != 1) return false;
    }
    return true;
}

