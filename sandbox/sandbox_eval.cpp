// sandbox_eval.cpp - 沙箱纯求值器实现
// 求值语义唯一真源 = expr_core.h（词法/变量表/求值器/函数表）——本文件只留沙箱自有观测层
// （函数类别分类 / 判别力采样 / 非确定性检出 / 组装验证），不含求值语义的独立副本。
// 世界依赖：expr_core 钩子（trig/param/concept）沙箱零注册 ⇒ 未命中恒 0，与引擎「未知符号取 0」同口径。
#include "sandbox_eval.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace sbx {

// 0. 可调用函数表（expr_core inline 单实例·每次请求整表替换——认知层随请求送来）
void sbx_set_funcs(std::vector<FuncDef> f) { g_expr_funcs = std::move(f); }

// 1. 函数类别观测（RPN 结构走查·三值栈）——沙箱自有验证手段（不属求值语义）
// poly = 变量上的多项式（+ - * 负号·非负整数次幂·除以常量）——格点完备判定只对 poly 类有意义。
// 保守口径：min/max（分段）、比较算符（分段）、%（非多项式）、超越函数（exp/log/sin/cos）、
// sqrt/abs/floor（分段）、CALL（不递归函数体）一律 other。全常量 ⇒ const。
// const 格带值（按引擎求值语义复算：除零 0·POW 非有限 0·sqrt<0 0·log<=0 0）——供 POW 指数整性判断。
struct ClsCell { std::string cls; double val = 0.0; };

static ClsCell cls_merge2(const ClsCell& a, const ClsCell& b, Tok::T op) {
    bool both_const = (a.cls == "const" && b.cls == "const");
    bool any_other = (a.cls == "other" || b.cls == "other");
    std::string cls = "other";
    double v = 0.0;
    if (both_const) {
        switch (op) {
            case Tok::ADD: v = a.val + b.val; break;
            case Tok::SUB: v = a.val - b.val; break;
            case Tok::MUL: v = a.val * b.val; break;
            case Tok::DIV: v = (b.val == 0.0) ? 0.0 : a.val / b.val; break;
            case Tok::MOD: v = (b.val == 0.0) ? 0.0 : std::fmod(a.val, b.val); break;
            case Tok::POW: { double r = std::pow(a.val, b.val); v = std::isfinite(r) ? r : 0.0; } break;
            case Tok::GT: v = (a.val > b.val) ? 1 : 0; break;
            case Tok::LT: v = (a.val < b.val) ? 1 : 0; break;
            case Tok::GE: v = (a.val >= b.val) ? 1 : 0; break;
            case Tok::LE: v = (a.val <= b.val) ? 1 : 0; break;
            case Tok::EQ: v = (a.val == b.val) ? 1 : 0; break;
            case Tok::NE: v = (a.val != b.val) ? 1 : 0; break;
            case Tok::MIN: v = std::min(a.val, b.val); break;
            case Tok::MAX: v = std::max(a.val, b.val); break;
            default: break;
        }
        return {"const", v};
    }
    switch (op) {
        case Tok::ADD: case Tok::SUB: case Tok::MUL:
            cls = any_other ? "other" : "poly"; break;   // 多项式对 + - * 封闭
        case Tok::DIV:
            // 多项式 ÷ 常量 = 仍多项式（有理系数）；÷ 多项式或含 other = other
            cls = any_other ? "other" : (b.cls == "poly" ? "other" : (a.cls == "poly" ? "poly" : "other"));
            break;
        case Tok::POW:
            // 非全常量的幂：指数非 const 格 = other；指数为 const 格时整性在调用点判断
            cls = (b.cls == "const") ? a.cls : "other"; break;
        default:
            cls = "other"; break;   // MOD/比较/MIN/MAX：非多项式
    }
    return {cls, v};
}

static std::string classify_toks(const std::vector<Tok>& toks) {
    std::vector<ClsCell> st;
    for (auto& t : toks) {
        if (t.t == Tok::NUM) { st.push_back({"const", t.num}); continue; }
        if (t.t == Tok::VAR) { st.push_back({"poly", 0.0}); continue; }
        if (t.t == Tok::NEG) {
            if (st.empty()) return "other";
            st.back().cls = (st.back().cls == "const") ? "const" : st.back().cls;
            continue;
        }
        if (t.t == Tok::FUNC) {
            if (st.empty()) return "other";
            ClsCell a = st.back(); st.pop_back();
            if (a.cls == "const") {
                double r = 0.0, x = a.val;
                if (t.var == "sqrt") r = (x < 0) ? 0.0 : std::sqrt(x);
                else if (t.var == "abs") r = std::fabs(x);
                else if (t.var == "exp") { r = std::exp(x); if (!std::isfinite(r)) r = 0.0; }
                else if (t.var == "log") r = (x <= 0) ? 0.0 : std::log(x);
                else if (t.var == "sin") r = std::sin(x);
                else if (t.var == "cos") r = std::cos(x);
                else if (t.var == "floor") r = std::floor(x);
                st.push_back({"const", r});
            } else {
                st.push_back({"other", 0.0});   // 超越/分段 ⇒ other（保守口径）
            }
            continue;
        }
        if (t.t == Tok::POW) {
            if (st.size() < 2) return "other";
            ClsCell b = st.back(); st.pop_back();
            ClsCell a = st.back(); st.pop_back();
            if (a.cls == "const" && b.cls == "const") {
                double r = std::pow(a.val, b.val);
                st.push_back({"const", std::isfinite(r) ? r : 0.0});
            } else if (a.cls == "poly" && b.cls == "const" &&
                       std::isfinite(b.val) && b.val == std::floor(b.val) && b.val >= 0) {
                st.push_back({"poly", 0.0});   // 非负整数次幂 ⇒ 多项式
            } else {
                st.push_back({"other", 0.0});  // b=poly（x^y）· 负/小数次幂 ⇒ other
            }
            continue;
        }
        if (t.t == Tok::CALL) {
            int k = (int)t.num;
            if (k < 1 || (int)st.size() < k) return "other";
            for (int i = 0; i < k; i++) st.pop_back();
            st.push_back({"other", 0.0});      // 不递归函数体 ⇒ 一律 other
            continue;
        }
        // 其余二元算子
        if (st.size() < 2) return "other";
        ClsCell b = st.back(); st.pop_back();
        ClsCell a = st.back(); st.pop_back();
        st.push_back(cls_merge2(a, b, t.t));
    }
    return st.size() == 1 ? st[0].cls : "other";
}

// 2. 求值环境桥（VarTable 栈表 + ExprEnv 视图·u=nullptr=无单位语境·钩子零注册）
static void env_bind(VarTable& tbl, ExprEnv& env, const std::vector<VarBind>& vars) {
    for (const auto& vb : vars) {
        // 变量表内的键**不带 $**（eval_var_core 取 `$x` 时剥掉前缀再查）⇒ 这里同样剥掉，
        // 于是调用方写 "$exp" 或 "exp" 都能命中。
        std::string n = (!vb.name.empty() && vb.name[0] == '$') ? vb.name.substr(1) : vb.name;
        tbl.set(n, vb.value);
    }
    env.vars = &tbl;
}

// 3. 对外入口
EvalResult eval_expr(const std::string& src) {
    std::vector<VarBind> none;
    return eval_expr(src, none);
}
EvalResult eval_expr(const std::string& src, const std::vector<VarBind>& vars) {
    EvalResult r;
    std::string body = (src.rfind("EXPR:", 0) == 0) ? src.substr(5) : src;
    std::vector<Tok> toks;
    if (!parse_expr(body, toks)) {          // 语法非法 ⇒ 唯一能观察到的「不能跑」（expr_core 词法·含 RPN 平衡校验）
        r.parsed = false; r.ran = false;
        r.finite = false; r.deterministic = false;   // 没跑 ⇒ 这两个属性无意义（置 false·不误报）
        return r;
    }
    VarTable tbl;
    ExprEnv env;
    env_bind(tbl, env, vars);
    r.bound = (int)vars.size();
    r.parsed = true;
    r.ran = true;
    r.tokens = (int)toks.size();
    r.fn_class = classify_toks(toks);
    for (auto& t : toks) if (t.t == Tok::VAR) { r.nvars++; r.vars_used.push_back(t.var); }
    r.const_only = (r.nvars == 0);
    // 判别力采样：给表达式自己的变量喂 0 / 1 / 2 三组输入，看结果随不随输入变。
    // 不依赖调用方给的环境值（那段只影响 value），只看"这条式子是不是死的"。
    if (!r.const_only) {
        // 三档输入值 0 / 1 / 2：只为看"结果随不随输入变"，不是引擎机制的数值。
        // **沙箱是独立进程、不编本体参数库** ⇒ 样例输入直接内联在代码中，不进 STD_LIB_LIST。
        for (double g : {0.0, 1.0, 2.0}) {
            VarTable t2;
            ExprEnv e2;
            for (const auto& nm : r.vars_used) {
                std::string n = (!nm.empty() && nm[0] == '$') ? nm.substr(1) : nm;
                t2.set(n, (float)g);
            }
            e2.vars = &t2;
            std::vector<std::string> ch;
            r.samples.push_back((double)eval_toks_impl<double>(toks, e2, nullptr, nullptr, &ch, &r.recur_cut));
        }
        for (size_t i = 1; i < r.samples.size(); i++) if (r.samples[i] != r.samples[0]) r.varies = true;
    } else {
        r.samples.push_back(0.0);   // 占位（常量式不看 varies）
    }
    {
        std::vector<std::string> ch;
        double v1 = eval_toks_impl<double>(toks, env, nullptr, nullptr, &ch, &r.recur_cut);
        double v2 = eval_toks_impl<double>(toks, env, nullptr, nullptr, &ch, &r.recur_cut);   // 跑第二次：检出非确定性
        r.value = v1;
        r.finite = std::isfinite(v1);
        r.deterministic = (std::isnan(v1) && std::isnan(v2)) ? true : (v1 == v2);
    }
    return r;
}

// 4. 组装验证（聚簇 = 两条 EXPR 用连接算子接起来）
// 角色是**观测结果**不是调用方声明：能求值 ⇒ 有值可供（out）；有变量 ⇒ 有槽可填（in）。
// 判别力沿用单条那套（const_only ∨ varies）——少了它任何合法表达式都恒真，验证会失去分辨力。
AsmResult eval_asm(const std::vector<std::string>& ops,
                   const std::vector<std::string>& parts,
                   const std::vector<VarBind>& vars) {
    AsmResult r;
    r.parts = (int)parts.size();
    r.steps = (int)ops.size();
    if (parts.empty()) return r;
    std::vector<EvalResult> ers;
    for (const auto& p : parts) {
        EvalResult e = eval_expr(p, vars);
        std::vector<std::string> role;
        if (e.parsed) role.push_back("out");
        if (e.nvars > 0) role.push_back("in");
        r.roles.push_back(role);
        r.part_classes.push_back(e.fn_class);
        if (e.recur_cut) r.recur_cut = true;
        if (!(e.parsed && e.finite && e.deterministic && (e.const_only || e.varies))) r.bad_parts++;
        ers.push_back(e);
    }
    bool has_out = false, has_in = false;
    for (const auto& role : r.roles)
        for (const auto& s : role) { if (s == "out") has_out = true; else has_in = true; }
    r.runnable = (r.bad_parts == 0) && !ops.empty();
    r.wellformed = r.runnable && has_out && has_in;
    if (!r.wellformed) return r;
    // 接起来：供方的值喂进受方第一个变量，再求一次值
    int src = -1, dst = -1;
    for (size_t i = 0; i < r.roles.size(); i++) {
        bool is_out = false;
        for (const auto& s : r.roles[i]) if (s == "out") is_out = true;
        if (is_out) { src = (int)i; break; }
    }
    for (size_t i = 0; i < r.roles.size(); i++) {
        if ((int)i == src) continue;
        bool is_in = false;
        for (const auto& s : r.roles[i]) if (s == "in") is_in = true;
        if (is_in) { dst = (int)i; break; }
    }
    if (src < 0 || dst < 0 || ers[dst].vars_used.empty()) return r;
    std::vector<VarBind> bs = vars;
    VarBind vb; vb.name = ers[dst].vars_used.front(); vb.value = (float)ers[src].value;
    bs.push_back(vb);
    r.value = eval_expr(parts[dst], bs).value;
    return r;
}

}  // namespace sbx
