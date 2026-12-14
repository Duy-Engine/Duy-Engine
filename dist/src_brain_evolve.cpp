// brain_evolve.cpp - L4 生态自变异模块
// 候选生成内生：单位代码记忆（EXPR: 中缀表达式文本）在繁殖/进食生态环节的结构化变异。
// 设计：
// 变异域 = 表达式树（infix 文本 ↔ 树互转）·树级变异天然语法合法
// 变异产物回渲染 + 再解析自校验（双保险）；失败即弃（不变异不破坏）
// L4 变异无条件生效（无总开关）
// 代级上限 g_l4_max_per_gen + 热身 L4_MUT_MIN_GEN + 日志节流
// 安全：不加原语·不碰 VM/A 类算子语义·安全标签/可死性由调用点继承（变异只改 text 本体）
#include "brain_core.h"
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>


float g_l4_rate_breed = 0.25f;   // 调优默认（多样性推荐区间）
float g_l4_rate_feed = 0.20f;    // 调优默认（多样性推荐区间）
int g_l4_max_per_gen = 200;      // 代级变异上限（cap 200 多样性饱和·参数扫描结论）
float g_l4_rate_rule = 0.30f;    // RULE 设计记忆变异率（VOP_WRITE_RULE 预检前）

// 表达式树（局部 arena·调用即毁）
namespace l4 {

struct Node {
    int kind;      // 0 num 1 var 2 op 3 func 4 call（vtext=函数名·l=第1实参·r=第2实参·可空）
    double val;    // num
    char name;     // var 首字符（本模块只做结构操作不 eval，名字按原样保留：单字符变量用 name，多字符变量名存 vtext）
    std::string vtext;   // var 全名（多字符变量如 ALIVE/x/y 统一存这里·name 冗余首字符）
    char op;       // '+','-','*','/'
    Node* l = nullptr;
    Node* r = nullptr;
};
struct Arena {
    std::deque<Node> pool;
    Node* num(double v) { pool.push_back(Node{}); Node* n = &pool.back(); n->kind = 0; n->val = v; return n; }
    Node* var(const std::string& s) { pool.push_back(Node{}); Node* n = &pool.back(); n->kind = 1; n->vtext = s; return n; }
    Node* op(char o, Node* a, Node* b) { pool.push_back(Node{}); Node* n = &pool.back(); n->kind = 2; n->op = o; n->l = a; n->r = b; return n; }
    Node* func(const std::string& f, Node* a) { pool.push_back(Node{}); Node* n = &pool.back(); n->kind = 3; n->vtext = f; n->l = a; return n; }
    Node* call(const std::string& f, Node* a, Node* b = nullptr) { pool.push_back(Node{}); Node* n = &pool.back(); n->kind = 4; n->vtext = f; n->l = a; n->r = b; return n; }
    Node* clone(Node* t) {
        if (!t) return nullptr;
        if (t->kind == 0) return num(t->val);
        if (t->kind == 1) return var(t->vtext);
        if (t->kind == 4) return call(t->vtext, clone(t->l), t->r ? clone(t->r) : nullptr);
        if (t->kind == 3) return func(t->vtext, clone(t->l));
        return op(t->op, clone(t->l), clone(t->r));
    }
};

// infix → tree（递归下降·引擎 eval_toks 同族文法子集：数字/变量/+-*/括号）
// 引擎表达式可能含比较/函数（EXPR 公式域一般纯算术）——遇到不识别的 token 返回 nullptr（不变异）
struct Parser {
    const std::string& s;
    size_t p = 0;
    Arena& ar;
    explicit Parser(const std::string& str, Arena& a) : s(str), ar(a) {}
    void ws() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) p++; }
    Node* parse() { ws(); Node* n = expr(); ws(); return (p == s.size()) ? n : nullptr; }
    Node* expr() {
        Node* a = term();
        if (!a) return nullptr;
        for (;;) {
            ws();
            if (p >= s.size()) return a;
            char c = s[p];
            if (c == '+' || c == '-') { p++; Node* b = term(); if (!b) return nullptr; a = ar.op(c, a, b); }
            else return a;
        }
    }
    Node* term() {
        Node* a = factor();
        if (!a) return nullptr;
        for (;;) {
            ws();
            if (p >= s.size()) return a;
            char c = s[p];
            if (c == '*' || c == '/' || c == '%') { p++; Node* b = factor(); if (!b) return nullptr; a = ar.op(c, a, b); }
            else return a;
        }
    }
    Node* factor() {
        ws();
        if (p >= s.size()) return nullptr;
        char c = s[p];
        if (c == '(') {
            p++;
            Node* n = expr();
            if (!n) return nullptr;
            ws();
            if (p < s.size() && s[p] == ')') { p++; return power(n); }
            return nullptr;
        }
        if (c >= '0' && c <= '9') {
            size_t st = p;
            while (p < s.size() && ((s[p] >= '0' && s[p] <= '9') || s[p] == '.')) p++;
            if (p > st && p < s.size() && s[p] == 'e') p++;   // 容忍科学计数法（引擎可能输出 1e-07 文本，防御性解析）
            while (p < s.size() && ((s[p] >= '0' && s[p] <= '9') || s[p] == '.' || s[p] == '+' || s[p] == '-')) p++;
            return power(ar.num(std::strtod(s.substr(st, p - st).c_str(), nullptr)));
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$') {   // $ 变量（$exp 种子解析支持）
            size_t st = p;
            // $ 起始的标识符续集放行 UTF-8 多字节（$概念名·语义终结符——概念名含中文）
            while (p < s.size() && ((s[p] >= 'a' && s[p] <= 'z') || (s[p] >= 'A' && s[p] <= 'Z') || (s[p] >= '0' && s[p] <= '9') || s[p] == '_' || s[p] == '$' || (c == '$' && (unsigned char)s[p] >= 0x80))) p++;
            std::string id = s.substr(st, p - st);
            ws();
            if (p < s.size() && s[p] == '(' && (id == "sqrt" || id == "abs" || id == "exp" || id == "log" || id == "sin" || id == "cos" || id == "floor")) {
                p++;
                Node* arg = expr();
                if (!arg) return nullptr;
                ws();
                if (p < s.size() && s[p] == ')') { p++; return power(ar.func(id, arg)); }
                return nullptr;
            }
            if (p < s.size() && s[p] == '(' && !builtin_func_name(id)) {
                bool in_tab = false;
                for (const auto& f : funcs_all()) if (f.name == id) { in_tab = true; break; }
                if (!in_tab) return power(ar.var(id));
                p++;
                Node* a0 = expr();
                if (!a0) return nullptr;
                Node* a1 = nullptr;
                ws();
                if (p < s.size() && s[p] == ',') { p++; a1 = expr(); if (!a1) return nullptr; }
                ws();
                if (p < s.size() && s[p] == ')') { p++; return power(ar.call(id, a0, a1)); }
                return nullptr;
            }

            return power(ar.var(id));
        }
        return nullptr;
    }
    Node* power(Node* atom) {
        ws();
        if (p < s.size() && s[p] == '^') {
            p++;
            Node* rhs = factor();
            if (!rhs) return nullptr;
            return ar.op('^', atom, rhs);
        }
        return atom;
    }
};
Node* infix_to_tree(const std::string& text, Arena& ar) {
    Parser ps(text, ar);
    return ps.parse();
}

// tree → infix（全括号·eval_toks 兼容）
static void num_text(double v, std::string& out) {
    if (v == std::floor(v) && std::fabs(v) < 1e12) {
        char b[32]; snprintf(b, sizeof b, "%lld", (long long)v); out += b;
    } else {
        char b[40]; snprintf(b, sizeof b, "%.6g", v); out += b;
    }
}
static void to_infix(Node* t, std::string& out) {
    if (!t) return;
    if (t->kind == 0) { num_text(t->val, out); return; }
    if (t->kind == 1) { out += t->vtext; return; }
    if (t->kind == 4) { out += t->vtext; out += "("; to_infix(t->l, out); if (t->r) { out += ","; to_infix(t->r, out); } out += ")"; return; }
    if (t->kind == 3) { out += t->vtext; out += "("; to_infix(t->l, out); out += ")"; return; }
    out += "(";
    to_infix(t->l, out);
    out += t->op;
    to_infix(t->r, out);
    out += ")";
}

// L4 变异源端淘汰门（vet）
// 变异产物树级质量判定：恒等退化/平凡形态不挂载不进日志——换算子重试·全退则本轮变异失败。
// 纯函数零随机（不破坏变异随机消费序）·只读（并发安全）。
static bool same(Node* a, Node* b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind) return false;
    if (a->kind == 0) return a->val == b->val;
    if (a->kind == 1) return a->vtext == b->vtext;
    if (a->kind == 4) return a->vtext == b->vtext && same(a->l, b->l) && same(a->r, b->r);
    if (a->kind == 3) return a->vtext == b->vtext && same(a->l, b->l);
    return a->op == b->op && same(a->l, b->l) && same(a->r, b->r);
}
static bool _is_const(const Node* n, double v) { return n && n->kind == 0 && n->val == v; }
// 递归判定（后序·has_var 收集自由变量）：false = 淘汰
static bool vet_tree_rec(const Node* t, bool& has_var) {
    if (!t) return false;
    if (t->kind == 0) return true;
    if (t->kind == 1) { has_var = true; return true; }
    if (t->kind == 4) {
        if (!vet_tree_rec(t->l, has_var)) return false;
        if (t->r && !vet_tree_rec(t->r, has_var)) return false;
        return true;   // 调用：只要求参数活得下来
    }
    if (t->kind == 3) return vet_tree_rec(t->l, has_var);   // 函数：仅参数（abs(x-0) 内层退化照滤）
    if (!vet_tree_rec(t->l, has_var)) return false;
    if (!vet_tree_rec(t->r, has_var)) return false;
    switch (t->op) {
        case '%':
            if (_is_const(t->r, 0.0) || _is_const(t->r, 1.0)) return false;   // x%0 zoo / x%1 恒 0
            if (same(t->l, t->r)) return false;                             // x%x 恒 0
            break;
        case '^':
            if (_is_const(t->r, 0.0) || _is_const(t->r, 1.0)) return false;   // x^0 / x^1 平凡
            if (_is_const(t->l, 0.0) || _is_const(t->l, 1.0)) return false;   // 0^x / 1^x 平凡
            break;
        case '*':
            if (_is_const(t->l, 0.0) || _is_const(t->r, 0.0)) return false;   // x*0
            if (_is_const(t->l, 1.0) || _is_const(t->r, 1.0)) return false;   // x*1
            break;
        case '+':
            if (_is_const(t->l, 0.0) || _is_const(t->r, 0.0)) return false;   // x+0
            break;
        case '-':
            if (_is_const(t->r, 0.0)) return false;                            // x-0
            if (same(t->l, t->r)) return false;                             // x-x 恒 0
            break;
        case '/':
            if (_is_const(t->r, 1.0)) return false;                            // x/1
            if (same(t->l, t->r)) return false;                             // x/x 恒 1
            break;
    }
    return true;
}
static bool vet_tree(const Node* t) {
    bool has_var = false;
    if (!vet_tree_rec(t, has_var)) return false;
    return has_var;   // 纯常数产物（无自由变量）淘汰
}

static int size(Node* t) {
    if (!t) return 0;
    if (t->kind == 4) return 1 + size(t->l) + size(t->r);   // call 节点
    if (t->kind == 3) return 1 + size(t->l);   // func 节点
    return 1 + size(t->l) + size(t->r);
}
// 表达式重写产物长度守卫（同一上限·5 处调用）：改写后节点数不超过 48
static inline bool expr_fits(int a, int b, int extra) { return a + b + extra <= 48; }
static void collect(Node* t, std::vector<Node*>& out) {
    if (!t) return;
    out.push_back(t);
    if (t->kind == 3) { collect(t->l, out); return; }
    collect(t->l, out);
    collect(t->r, out);
}
static bool is_sq(Node* n) { return n && n->kind == 2 && n->op == '*' && same(n->l, n->r); }
// 树内所有叶子（num/var）与所有二元节点
static void leaves(Node* t, std::vector<Node*>& out) {
    if (!t) return;
    if (t->kind == 4) { leaves(t->l, out); if (t->r) leaves(t->r, out); return; }
    if (t->kind == 3) { leaves(t->l, out); return; }
    if (t->kind != 2) { out.push_back(t); return; }
    leaves(t->l, out); leaves(t->r, out);
}
// 树内变量名集合（去重·表达式变异保持变量引用合法）
static void collect_vars(Node* t, std::vector<std::string>& out) {
    if (!t) return;
    if (t->kind == 1) {
        for (auto& v : out) if (v == t->vtext) return;
        out.push_back(t->vtext);
        return;
    }
    if (t->kind == 4) { collect_vars(t->l, out); collect_vars(t->r, out); return; }
    if (t->kind != 2) return;
    collect_vars(t->l, out);
    collect_vars(t->r, out);
}
// 二元运算符全集（rand_small 造新子树 / op_opmut 换运算符共用一份）
static const char BIN_OPS[6] = { '+', '-', '*', '/', '%', '^' };
// 深度 ≤ 2 的随机小树（变异替换源·变量从 vars 池取·池空则纯常数树）
Node* rand_small(Arena& ar, int d, const std::vector<std::string>& vars) {
    if (d > 1 || frand() < STD_CMP(MUT_DEEP_P)) {
        if (!vars.empty() && frand() < STD_CMP(MUT_VAR_REUSE_P)) return ar.var(vars[firand(0, (int)vars.size() - 1)]);
        static const double cv[4] = { 1, 2, 3, 0 };
        return ar.num(cv[firand(0, 3)]);
    }
    return ar.op(BIN_OPS[firand(0, 5)], rand_small(ar, d + 1, vars), rand_small(ar, d + 1, vars));
}

// 变异算子（全部返回新树或 nullptr=该算子不适用·调用方换算子/放弃）
// 收集变量叶子（kind==1）——op_sq_var 用
static void leaf_vars(Node* t, std::vector<Node*>& vs) {
    std::vector<Node*> ls; leaves(t, ls);
    for (auto* l : ls) if (l->kind == 1) vs.push_back(l);
}

// 结构重建：命中 hit 的节点位置替换为 mk() 子树，其余结构克隆——变异/重写算子共用（12 处）
// 模板参数直接内联（零额外间接调用）；rep 保持 std::function（与各算子实现一致）
template <class Hit, class Mk>
static Node* rebuild_with(Arena& ar, Node* t, Hit hit, Mk mk) {
    std::function<Node*(Node*)> rep = [&](Node* cur) -> Node* {
        if (!cur) return nullptr;
        if (hit(cur)) return mk();
        if (cur->kind == 3) return ar.func(cur->vtext, rep(cur->l));
        if (cur->kind != 2) return ar.clone(cur);
        return ar.op(cur->op, rep(cur->l), rep(cur->r));
    };
    return rep(t);
}

// M1 变量平方化：随机叶变量 v → v*v
Node* op_sq_var(Arena& ar, Node* t) {
    std::vector<Node*> vs; leaf_vars(t, vs);
    if (vs.empty()) return nullptr;
    Node* v = vs[firand(0, (int)vs.size() - 1)];
    // 重建树：把与 v 相同的叶子替换为 v*v（复制路径）
    return rebuild_with(ar, t, [&](Node* n){ return same(n, v); }, [&]{ return ar.op('*', ar.clone(v), ar.clone(v)); });
}
// M2 常数微调：随机叶常数 c（0..9 内）→ ±1（clamp 0..9）
Node* op_nudge(Arena& ar, Node* t) {
    std::vector<Node*> ls; leaves(t, ls);
    std::vector<Node*> cs;
    for (auto* l : ls) if (l->kind == 0 && l->val >= 0 && l->val <= 9 && l->val == std::floor(l->val)) cs.push_back(l);
    if (cs.empty()) return nullptr;
    Node* c = cs[firand(0, (int)cs.size() - 1)];
    double nv = std::max(0.0, std::min((double)STD_MIN(MUT_VAR_MAX), c->val + (frand() < STD_CMP(MUT_DIR_P) ? -1.0 : 1.0)));
    return rebuild_with(ar, t, [&](Node* n){ return same(n, c); }, [&]{ return ar.num(nv); });
}
// 运算符替换：随机二元节点 → 换一个运算符（不换子树 ⇒ 语法必合法·深度/长度不变）。
// 「换算子」维度——其余算子做加删结构/恒等变形/改叶子内容，没有一个能改已存在的运算符；
// 与 op_nudge 对称：nudge 管叶子常数、opmut 管运算符。仅生态代码域启用（公式域换运算符破坏验算基线）。
// 变量的「换读域」不做：ALIVE/ENERGY/METAB 等是引擎注入的环境读数（env.vars + eval_var），
// 不是变异可产出的变量域——变异换到它们只是回到同一批读数 = 变异空间锁死；
// 产物引用它们由原表达式自带。变异对象 = 原语表达式 ⇒ 变量域跟原语表达式走（保持原树变量池）。
Node* op_opmut(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    if (ns.empty()) return nullptr;
    Node* T = nullptr;
    for (int tries = 0; tries < 6 && !T; tries++) {   // 无运算符的纯叶子树快速放弃
        Node* c = ns[firand(0, (int)ns.size() - 1)];
        if (c->kind == 2 && c->op) T = c;
    }
    if (!T) return nullptr;
    const char old = T->op;
    char nc = old;
    for (int tries = 0; nc == old && tries < 6; tries++) nc = BIN_OPS[firand(0, 5)];
    if (nc == old) return nullptr;
    return rebuild_with(ar, t, [&](Node* n){ return same(n, T); },
                        [&]{ return ar.op(nc, ar.clone(T->l), ar.clone(T->r)); });
}
// M3 包裹：随机节点 → (node)+1 / (node)*2（外层结构增长）
Node* op_wrap(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    if (ns.empty()) return nullptr;
    Node* n = ns[firand(0, (int)ns.size() - 1)];
    return rebuild_with(ar, t, [&](Node* cur){ return cur == n; }, [&]{
        if (frand() < STD_CMP(MUT_WRAP_P)) return ar.op('+', ar.clone(n), ar.num(1));
        return ar.op('*', ar.clone(n), ar.num(2));
    });
}
// M4 子树替换：随机节点 → 随机小树（变量池=树内变量·池空则常数小树）
Node* op_swap(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    if (ns.empty()) return nullptr;
    std::vector<std::string> vars; collect_vars(t, vars);
    Node* n = ns[firand(0, (int)ns.size() - 1)];
    return rebuild_with(ar, t, [&](Node* cur){ return cur == n; }, [&]{ return rand_small(ar, 0, vars); });
}
// M5 平方差展开 (A*A)-(B*B) → (A+B)*(A-B)
Node* op_sq_expand(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    for (auto* n : ns) {
        if (n->kind == 2 && n->op == '-' && is_sq(n->l) && is_sq(n->r)) {
            Node* A = n->l->l; Node* B = n->r->l;
            if (expr_fits(size(A), size(B), 4)) {
                return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{ return ar.op('*', ar.op('+', ar.clone(A), ar.clone(B)), ar.op('-', ar.clone(A), ar.clone(B))); });
            }
        }
    }
    return nullptr;
}
// M6 平方差合并 (A+B)*(A-B) → (A*A)-(B*B)
Node* op_sq_merge(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    for (auto* n : ns) {
        if (n->kind == 2 && n->op == '*') {
            Node* L = n->l; Node* R = n->r;
            if (L->kind == 2 && R->kind == 2 && L->op == '+' && R->op == '-' &&
                same(L->l, R->l) && same(L->r, R->r)) {
                Node* A = L->l; Node* B = L->r;
                if (expr_fits(size(A), size(B), 4)) {
                    return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{ return ar.op('-', ar.op('*', ar.clone(A), ar.clone(A)), ar.op('*', ar.clone(B), ar.clone(B))); });
                }
            }
        }
    }
    return nullptr;
}
// M7 完全平方展开 (A+B)*(A+B) → (A*A)+((2*A)*B)+(B*B)（size 控制）
Node* op_binom(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    for (auto* n : ns) {
        if (n->kind == 2 && n->op == '*' && same(n->l, n->r) &&
            n->l->kind == 2 && n->l->op == '+') {
            Node* A = n->l->l; Node* B = n->l->r;
            if (expr_fits(size(A), size(B), 10)) {
                return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{
                    return ar.op('+', ar.op('+', ar.op('*', ar.clone(A), ar.clone(A)),
                                            ar.op('*', ar.op('*', ar.num(2), ar.clone(A)), ar.clone(B))),
                                 ar.op('*', ar.clone(B), ar.clone(B)));
                });
            }
        }
    }
    return nullptr;
}

// M10 除模改写·mod→floor 展开：A%B → A - B*floor(A/B)
// ——整除判别积木：模的实现展开（整数格下 floor(A/B)*B = A - A%B 精确恒等）
Node* op_mod_floor(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    for (auto* n : ns) {
        if (n->kind == 2 && n->op == '%') {
            Node* A = n->l; Node* B = n->r;
            if (expr_fits(size(A), size(B), 8)) {
                return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{
                    return ar.op('-', ar.clone(A),
                                 ar.op('*', ar.clone(B),
                                       ar.func("floor", ar.op('/', ar.clone(A), ar.clone(B)))));
                });
            }
        }
    }
    return nullptr;
}
// M11 除模改写·floor 合并→mod（反向）：A - B*floor(A/B) → A%B（模式匹配三处 A 一致）
Node* op_floor_mod(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    for (auto* n : ns) {
        if (n->kind == 2 && n->op == '-') {
            Node* A = n->l; Node* X = n->r;
            if (X->kind == 2 && X->op == '*' && X->r->kind == 3 && X->r->vtext == "floor" &&
                X->r->l->kind == 2 && X->r->l->op == '/' &&
                same(X->l, X->r->l->r) && same(A, X->r->l->l) && same(A, X->r->l->l)) {
                Node* B = X->l;
                if (expr_fits(size(A), size(B), 3)) {
                    return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{ return ar.op('%', ar.clone(A), ar.clone(B)); });
                }
            }
        }
    }
    return nullptr;
}

// M9 符号微分（对 x 求导·y/常量当常数·%/abs/floor 不可导跳过）
static bool contains_x(Node* t) {
    if (!t) return false;
    if (t->kind == 1) return t->vtext == "x";
    if (t->kind == 3) return contains_x(t->l);
    return contains_x(t->l) || contains_x(t->r);
}
static Node* derive(Node* t, Arena& ar) {
    if (!t) return nullptr;
    if (t->kind == 0) return ar.num(0);
    if (t->kind == 1) return (t->vtext == "x") ? ar.num(1) : ar.num(0);
    if (t->kind == 3) {
        Node* du = derive(t->l, ar);
        if (!du) return nullptr;
        Node* u = ar.clone(t->l);
        const std::string& f = t->vtext;
        if (f == "sqrt") return ar.op('*', du, ar.op('/', ar.num(1), ar.op('*', ar.num(2), ar.func("sqrt", u))));
        if (f == "exp")  return ar.op('*', du, ar.func("exp", u));
        if (f == "log")  return ar.op('*', du, ar.op('/', ar.num(1), u));
        if (f == "sin")  return ar.op('*', du, ar.func("cos", u));
        if (f == "cos")  return ar.op('*', du, ar.op('*', ar.num(-1), ar.func("sin", u)));
        return nullptr;   // abs/floor 不可导
    }
    char o = t->op;
    if (o == '+' || o == '-') {
        Node* a = derive(t->l, ar); Node* b = derive(t->r, ar);
        if (!a || !b) return nullptr;
        return ar.op(o, a, b);
    }
    if (o == '*') {
        bool lx = contains_x(t->l), rx = contains_x(t->r);
        if (!lx && !rx) return ar.num(0);
        Node* da = derive(t->l, ar); Node* db = derive(t->r, ar);
        if (!da || !db) return nullptr;
        if (!lx) return ar.op('*', da, ar.clone(t->r));          // c' = 0: a' b (b 常数)
        if (!rx) return ar.op('*', ar.clone(t->l), db);          // a b'
        return ar.op('+', ar.op('*', da, ar.clone(t->r)), ar.op('*', ar.clone(t->l), db));
    }
    if (o == '/') {
        bool lx = contains_x(t->l), rx = contains_x(t->r);
        if (!lx && !rx) return ar.num(0);
        Node* da = derive(t->l, ar); Node* db = derive(t->r, ar);
        if (!da || !db) return nullptr;
        // 通用：(a'b - ab') / b^2；简化分支：
        Node* b2 = ar.op('*', ar.clone(t->r), ar.clone(t->r));
        if (!rx) return ar.op('/', da, ar.clone(t->r));          // b 常数: a'/b
        if (!lx) return ar.op('/', ar.op('*', ar.num(-1), ar.op('*', ar.clone(t->l), db)), b2); // a 常数: -a b'/b^2
        return ar.op('/', ar.op('-', ar.op('*', da, ar.clone(t->r)), ar.op('*', ar.clone(t->l), db)), b2);
    }
    if (o == '^') {
        bool lx = contains_x(t->l), rx = contains_x(t->r);
        if (!lx && !rx) return ar.num(0);
        if (lx && !rx) {   // 幂法则 d(a^c) = c a^(c-1) a'
            Node* da = derive(t->l, ar);
            if (!da) return nullptr;
            return ar.op('*', ar.op('*', ar.clone(t->r),
                    ar.op('^', ar.clone(t->l), ar.op('-', ar.clone(t->r), ar.num(1)))), da);
        }
        if (!lx && rx) {   // 底常数 d(c^b) = c^b log(c) b'
            Node* db = derive(t->r, ar);
            if (!db) return nullptr;
            return ar.op('*', ar.op('*', ar.clone(t), ar.func("log", ar.clone(t->l))), db);
        }
        return nullptr;    // x^x 类跳过
    }
    return nullptr;        // % 不可导
}
Node* op_derive(Arena& ar, Node* t) {
    // 选含 x 子树求导替换（失败换节点重试·最多 6 次）
    for (int attempt = 0; attempt < 6; attempt++) {
        std::vector<Node*> ns; collect(t, ns);
        std::vector<Node*> cand;
        for (auto* n : ns) if (contains_x(n)) cand.push_back(n);
        if (cand.empty()) return nullptr;
        Node* n = cand[firand(0, (int)cand.size() - 1)];
        Node* d = derive(n, ar);
        if (!d) continue;
        if (size(d) > 30) continue;
        Node* r = rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{ return ar.clone(d); });
        if (r) return r;
    }
    return nullptr;
}

// M12 函数调用：随机节点 → fname(节点)（把子树当实参喂给一条已 verified 的公式）。
// 它是表达式里能长出函数调用的唯一生产者：没有它，语法层的 CALL 就是死的。
// 语料 = funcs_all()（验算库 verified 快照）；实参最多 2 个（公式变量域只有 x/y）。
Node* op_call(Arena& ar, Node* t) {
    const std::vector<FuncDef>& fns = funcs_all();
    if (fns.empty()) return nullptr;
    std::vector<Node*> ns; collect(t, ns);
    if (ns.empty()) return nullptr;
    Node* n = ns[firand(0, (int)ns.size() - 1)];
    const std::string& fname = fns[firand(0, (int)fns.size() - 1)].name;
    return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{ return ar.call(fname, ar.clone(n)); });
}

// M8 函数包裹：随机节点 n → func(n)（引入 sqrt/abs/exp/log/sin/cos/floor）
static const char* FUNC_POOL[7] = { "sqrt", "abs", "exp", "log", "sin", "cos", "floor" };
Node* op_funcwrap(Arena& ar, Node* t) {
    std::vector<Node*> ns; collect(t, ns);
    if (ns.empty()) return nullptr;
    Node* n = ns[firand(0, (int)ns.size() - 1)];
    const char* fn = FUNC_POOL[firand(0, 6)];
    return rebuild_with(ar, t, [&](Node* c){ return c == n; }, [&]{ return ar.func(fn, ar.clone(n)); });
}

// 代级节流
static std::atomic<int> g_l4_gen{-1};   // 原子化（并行繁殖多线程变异·cap 近似防风暴语义）
static std::atomic<int> g_l4_count{0};
static std::atomic<long long> g_l4_total{0};

} // namespace l4

// 对外接口

// 纯表达式变异核心（同时供 RULE 表达式字段复用）：body → 新 body；失败返回 false。
// 13 算子池随机洗牌·每轮试 7 个（结构/恒等式/函数/微分/运算符替换）·变量引用保持原树变量池·产物再解析双保险。
static bool mutate_expr_body(const std::string& body, std::string& out, bool cache_guard_domain = false) {
    // cache_guard_domain：生态代码域=13 算子（含函数调用/运算符替换）；公式域=11 算子（x/y 代数域排除函数调用/运算符替换——防污染验算）
    if (body.empty() || body.size() > L4_EXPR_MAX) return false;
    l4::Arena ar;
    l4::Node* t = l4::infix_to_tree(body, ar);
    if (!t || l4::size(t) < 2) return false;
    using OpFn = l4::Node* (*)(l4::Arena&, l4::Node*);
    // 除模改写算子（op_mod_floor/op_floor_mod·目标锚定向——整除判别积木探索）与函数调用 op_call、运算符替换 op_opmut
    // 变量域 = 被变异表达式自己的变量池（原语表达式 → 形参 $xxx/局部 _xxx）——不设变量迁移算子（理由见 op_opmut 注）
    static const OpFn ops[13] = { l4::op_sq_var, l4::op_nudge, l4::op_wrap, l4::op_swap,
                                  l4::op_sq_expand, l4::op_sq_merge, l4::op_binom, l4::op_funcwrap, l4::op_derive,
                                  l4::op_mod_floor, l4::op_floor_mod, l4::op_call, l4::op_opmut };
    const int nops = cache_guard_domain ? 13 : 11;  // 公式域不参与函数调用/运算符替换（x/y 代数域·防污染验算）
    int order[13] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    for (int i = 0; i < nops; i++) std::swap(order[i], order[firand(i, nops - 1)]);
    for (int attempt = 0; attempt < 4; attempt++) {
        for (int oi = 0; oi < 7; oi++) {
            l4::Arena ar2;
            l4::Node* nt = ops[order[oi]](ar2, t);
            if (!nt) continue;
            if (l4::size(nt) > 40) continue;
            if (!l4::vet_tree(nt)) continue;   // L4 vet：退化/平凡形态淘汰（换算子重试·全退则本轮失败）
            std::string txt;
            l4::to_infix(nt, txt);
            if (txt.empty() || txt.size() > L4_EXPR_MAX) continue;
            l4::Arena ar3;
            if (!l4::infix_to_tree(txt, ar3)) continue;
            if (txt == body) continue;
            out = txt;
            return true;
        }
        for (int i = 0; i < 9; i++) std::swap(order[i], order[firand(i, 8)]);
    }
    return false;
}

// ============ dmut 统一变异体系：expr/formula 域统一入口与观测 ============
// 统一观测口径：expr 域计数与 [dmut][expr] 日志 total 同源（l4::g_l4_total）·formula 域独立计数
namespace dmut {
static std::atomic<long long> g_stat_formula{0};   // formula 域累计产出
long long stat_expr() { return l4::g_l4_total.load(std::memory_order_relaxed); }
long long stat_formula() { return g_stat_formula.load(std::memory_order_relaxed); }

// formula 域：公式 render 变异（sig_math_lib 素材·x/y 代数域·11 算子——排除变量迁移/函数调用/运算符替换·防污染验算）
// 淘汰制哲学：变异随便产（无候选门控）·验算淘汰（verify 等价并入·不等价永不并入）。
bool mutate_formula(const std::string& render, std::string& out) {
    bool ok = mutate_expr_body(render, out);
    if (ok) g_stat_formula.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

// expr 域：生态 EXPR 变异（l4_mutate_text 转发至此·配额/深度闸/EXPR: 前缀随域）
bool mutate_expr(const std::string& in, std::string& out, int gen) {
    // 只处理 EXPR: 代码记忆
    if (in.rfind("EXPR:", 0) != 0) return false;
    if (in.size() <= 5) return false;
    if (l4::g_l4_gen.load(std::memory_order_relaxed) != gen) { l4::g_l4_gen.store(gen, std::memory_order_relaxed); l4::g_l4_count.store(0, std::memory_order_relaxed); }
    if (gen < L4_MUT_MIN_GEN) return false;
    if (l4::g_l4_count.load(std::memory_order_relaxed) >= g_l4_max_per_gen) return false;
    std::string nbody;
    if (!mutate_expr_body(in.substr(5), nbody, true)) return false;   // 生态代码域（含函数调用/运算符替换，13 算子）
    // 深度闸（源头防深度漂移）：产物括号嵌套超 L4_EXPR_DEPTH_MAX 丢弃（与长度超限同语义——
    // 变异失败零副作用·求值栈 st[256] 容量内留余量·代码演化长期方向）
    {
        int _d = 0, _md = 0;
        for (char _c : nbody) {
            if (_c == '(') { if (++_d > _md) _md = _d; }
            else if (_c == ')') _d--;
        }
        if (_md > L4_EXPR_DEPTH_MAX) return false;
    }
    out = "EXPR:" + nbody;
    int c = l4::g_l4_count.fetch_add(1, std::memory_order_relaxed) + 1;
    long long t = l4::g_l4_total.fetch_add(1, std::memory_order_relaxed) + 1;
    static int _log_gen = -1;
    if (gen % 100 == 0 && _log_gen != gen) { _log_gen = gen;
        fprintf(stderr, "[dmut][expr] gen=%d mut#%d total=%lld: %s\n", gen, c, t, nbody.c_str()); }
    return true;
}
} // namespace dmut

// 转发层（外部调用点零改动·入口归 dmut 总入口）
bool algo_mutate_render(const std::string& render, std::string& out) {
    return dmut::mutate_formula(render, out);
}

bool l4_mutate_text(const std::string& in, std::string& out, int gen) {
    return dmut::mutate_expr(in, out, gen);
}

// RULE 设计记忆参数微调变异
// RULE:{...} 设计文本 → 引号感知扫描，扰动一个数值参数（val/decay/ratio/radius/coef/cap/gain/base/rate/threshold）
// 只碰裸数字字面量（引号内表达式/概念名不动）→ 结构零风险，VOP_WRITE_RULE 预检照常兜底。
namespace l4rule {
// 数值参数键集合（出现于 steps 的 num 参数）
static const char* NUM_KEYS[] = { "val", "decay", "ratio", "radius", "coef", "cap", "gain", "base", "rate", "threshold" };
static bool key_in_set(const std::string& k) {
    for (auto* kk : NUM_KEYS) if (k == kk) return true;
    return false;
}
// 从 pos 向前找最近的键名（引号串内容）·失败返回空
static std::string prev_key(const std::string& s, size_t pos) {
    // pos 指向数字起点；向前跳过空白与 ':'，找 '"' 开始回溯字符串
    size_t p = pos;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) p--;
    if (p == 0 || s[p - 1] != ':') return "";
    p--;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) p--;
    if (p == 0 || s[p - 1] != '"') return "";
    size_t e = p - 1;
    size_t st = e;
    while (st > 0) {
        st--;
        if (s[st] == '\\') { if (st > 0) st--; continue; }
        if (s[st] == '"') { st++; break; }
    }
    if (st >= e) return "";
    std::string k = s.substr(st, e - st);
    // 反转义（键名一般无转义·防御）
    return k;
}
} // namespace l4rule

static std::unordered_map<std::string, int> g_rule_last_gen;   // RULE id → 上次落盘 gen（冷却）

bool l4_rule_allow(const std::string& rid, int gen) {
    auto it = g_rule_last_gen.find(rid);
    if (it == g_rule_last_gen.end()) return true;
    return (gen - it->second) >= 20;   // 同 id 落盘冷却 ≥20 代（防每代热重载风暴）
}
void l4_rule_note(const std::string& rid, int gen) {
    g_rule_last_gen[rid] = gen;
}

namespace l4rule {
// 表达式字符串键（值内容可走 EXPR 树变异——仅纯算术·含比较/函数者解析失败自动跳过）
static const char* EXPR_KEYS[] = { "cond", "prob", "val_expr" };
static bool expr_key_in_set(const std::string& k) {
    for (auto* kk : EXPR_KEYS) if (k == kk) return true;
    return false;
}
} // namespace l4rule

bool l4_mutate_rule_text(const std::string& in, std::string& out, int gen) {
    if (in.rfind("RULE:", 0) != 0) return false;
    if (in.size() <= 5 || in.size() > 5 + 8192) return false;
    if (gen < L4_MUT_MIN_GEN) return false;
    std::string body = in.substr(5);
    // 候选 A：数值参数（非引号内数字 + 前键 ∈ NUM_KEYS）
    struct NCand { size_t st, len; double v; };
    std::vector<NCand> ncands;
    // 候选 B：表达式字段值（键 ∈ EXPR_KEYS 的字符串·无转义·纯算术可变异）
    struct ECand { size_t st, len; std::string val; };   // st/len = 引号内内容区间
    std::vector<ECand> ecands;
    bool in_str = false, esc = false, str_has_esc = false;
    std::string cur_str;
    size_t str_open = 0;
    std::string last_key;   // 最近"键名"（其后随 ':' 的字符串）
    for (size_t i = 0; i < body.size(); i++) {
        char c = body[i];
        if (in_str) {
            if (esc) { esc = false; cur_str += c; }   // 转义字符原样保留（内容含转义者整体跳过）
            else if (c == '\\') { esc = true; str_has_esc = true; }
            else if (c == '"') {
                in_str = false;
                size_t j = i + 1;
                while (j < body.size() && (body[j] == ' ' || body[j] == '\t')) j++;
                if (j < body.size() && body[j] == ':') { last_key = cur_str; }   // 键名
                else if (!last_key.empty() && l4rule::expr_key_in_set(last_key)) {
                    // 值字符串：键 ∈ 表达式集 → 候选（含转义者内容不可靠·跳过）
                    if (!str_has_esc) ecands.push_back({ str_open + 1, i - str_open - 1, cur_str });
                    last_key.clear();
                } else last_key.clear();
                cur_str.clear(); str_has_esc = false;
            } else cur_str += c;
            continue;
        }
        if (c == '"') { in_str = true; str_open = i; cur_str.clear(); str_has_esc = false; continue; }
        if ((c >= '0' && c <= '9') || (c == '-' && i + 1 < body.size() && body[i + 1] >= '0' && body[i + 1] <= '9')) {
            size_t st = i;
            if (c == '-') i++;
            while (i < body.size() && ((body[i] >= '0' && body[i] <= '9') || body[i] == '.')) i++;
            if (i < body.size() && (body[i] == 'e' || body[i] == 'E')) {
                i++;
                if (i < body.size() && (body[i] == '+' || body[i] == '-')) i++;
                while (i < body.size() && body[i] >= '0' && body[i] <= '9') i++;
            }
            size_t end = i;
            i = end;
            std::string key = l4rule::prev_key(body, st);
            if (!key.empty() && l4rule::key_in_set(key)) {
                double v = strtod(body.substr(st, end - st).c_str(), nullptr);
                if (std::isfinite(v) && std::fabs(v) <= 1e6) ncands.push_back({ st, end - st, v });
            }
            i--;
            continue;
        }
    }
    // 生成扰动候选：数值扰动 或 表达式变异
    struct OutCand { std::string nbody; };
    std::vector<OutCand> outs;
    if (!ncands.empty()) {
        NCand& c = ncands[firand(0, (int)ncands.size() - 1)];
        double nv;
        if (c.v == std::floor(c.v) && std::fabs(c.v) <= STD_CMP(MUT_INT_CEIL)) nv = c.v + (frand() < STD_CMP(MUT_DIR_P) ? -1.0 : 1.0);
        else nv = c.v * (1.0 + (frand() < STD_CMP(MUT_DIR_P) ? -STD_MUL(MUT_FLOAT_STEP) : STD_MUL(MUT_FLOAT_STEP)));
        if (std::isfinite(nv)) {
            if (nv > 1e6) nv = 1e6;
            if (nv < -1e6) nv = -1e6;
            if (nv == c.v) nv += (nv >= 0 ? 1.0 : -1.0);
            char buf[48];
            snprintf(buf, sizeof buf, "%.10g", nv);
            outs.push_back({ body.substr(0, c.st) + buf + body.substr(c.st + c.len) });
        }
    }
    if (!ecands.empty()) {
        // 随机打乱选一个表达式候选尝试树变异（最多试 3 个）
        for (int k = 0; k < 3 && k < (int)ecands.size(); k++) {
            ECand& e = ecands[firand(0, (int)ecands.size() - 1)];
            std::string nv;
            if (!e.val.empty() && mutate_expr_body(e.val, nv) && nv != e.val) {
                outs.push_back({ body.substr(0, e.st) + nv + body.substr(e.st + e.len) });
                break;
            }
        }
    }
    if (outs.empty()) return false;
    std::string nbody = outs[firand(0, (int)outs.size() - 1)].nbody;
    if (nbody == body) return false;
    // 完整性自检：引号/括号平衡
    int br = 0; bool bq = false;
    for (char ch : nbody) {
        if (bq) { if (ch == '"') bq = false; continue; }
        if (ch == '"') bq = true;
        else if (ch == '{' || ch == '[') br++;
        else if (ch == '}' || ch == ']') br--;
    }
    if (bq || br != 0) return false;
    out = "RULE:" + nbody;
    return true;
}

// ============ dmut 原语级变异 ============
// 与上面的表达式树变异是两个层次：
//   expr 层改「表达式内容」——产物是表达式文本
//   dmut（这里）改「原语的算子序列」——重组 PrimDef.steps，产物中的表达式片段渲染后进食物
// 语料 = 引擎现有 14 个原语（prim_list/prim_find·只读）——人工写的代码惯用法。
// 产物 = 内存临时 PrimDef，**不入 primitives.json**（只读原语语料，不写原语库）；
// 落地路径 = steps 里的表达式片段（eval_expr/cond/prob 的 src）渲染成 EXPR: 文本进片段池，
// 进食点按 DMUT_RATE_FEED 概率取用（默认 0 = 位级兼容）。
// 合法性兜底 = 现成机制：纯算术片段树变异后过再解析双保险，eval_toks 解析失败自动跳过；不自造合法性检查。
namespace dmut {

// 单位名概念判定：自动单位名的共同特征 = 「G<数字> 后紧跟 [_-]」——覆盖四种形态：
// world:G<代>_<槽>（出生）/ world:W0_G0_<序号>（初始 600）/ world:G<代>-<槽> /
// G<代>_L7（L7 管理者）。它们是社交记忆的 who 概念（世界的居民），不是语言的词汇——dmut 渲染挑概念时排除。
// 名称含 '-' 会被求值词法切成减法（$0:G26-56 = 概念查不到 + 常数 56 = 恒负值）。

// 可换算子 = VM 算子表（dmut 变异域·C 语言原语为原料）。
// A 类白名单是 write_prim 落库通路的安全约束——dmut 产物不入原语库、不整体执行，不适用。
// 语料 step 里的非 op 字段归属算子 ⇒ 不能跨算子乱换字段；必需字段在前，可选项（decay/fallback/every 等）不借。
struct OpSpec { const char* op; const char* fields[5]; };
static const OpSpec OPS[] = {
    { "cond",         { "src", nullptr, nullptr, nullptr, nullptr } },
    { "prob",         { "src", nullptr, nullptr, nullptr, nullptr } },
    { "eval_expr",    { "src", "out", nullptr, nullptr, nullptr } },
    { "read_var",     { "name", "out", nullptr, nullptr, nullptr } },
    { "write_var",    { "name", "from", nullptr, nullptr, nullptr } },
    { "write_mem",    { "type", "concept", "val", "out", nullptr } },
    { "scale_mem",    { "concepts", "ratio", "out", nullptr, nullptr } },
    { "measure",      { "source", "out", nullptr, nullptr, nullptr } },
    { "measure_align",{ "radius", nullptr, nullptr, nullptr, nullptr } },
    { "trig_set",     { "name", "src", "out", nullptr, nullptr } },
    { "ext_log",      { "src", nullptr, nullptr, nullptr, nullptr } },
    { "mem_parse",    { "concept", nullptr, nullptr, nullptr, nullptr } },
    { "mem_exec",     { "concept", "out", nullptr, nullptr, nullptr } },
    { "code_read",    { "concept", "out_concept", "out", nullptr, nullptr } },
    { "attack",       { "src", "target", "coef", "cap", "out" } },
    { "unit_foreach", { "kind", "concepts", "ratio", "out", "n_out" } },
    { "probe_sense",  { "out", nullptr, nullptr, nullptr, nullptr } },
    { "verify_lib",   { "out", nullptr, nullptr, nullptr, nullptr } },
    { "write_prim",   { "out", nullptr, nullptr, nullptr, nullptr } },
    { "write_rule",   { "out", nullptr, nullptr, nullptr, nullptr } },
    { "while",        { "until", "out", nullptr, nullptr, nullptr } },
    { "stop",         { "src", nullptr, nullptr, nullptr, nullptr } },
};
static const int OPS_SZ = (int)(sizeof(OPS) / sizeof(OPS[0]));

// 造一个 step：按目标算子的字段规格从源 step 借同名字段；一个都借不到时按首个字段兜底——
// out/n_out 兜底名 = 产物返回值命名序列（_d<seq>·唯一递增——C 语言临时变量声明式）；
// src 兜底优先引用产物已有 out（数据流真实化：后面的步消费前面的产出），无 out 可引用才落形参。
// 产物不作为原语执行，字段不全无碍片段提取。
// while 的最小合法 body = 一条无条件 stop（跑一轮即停）——「C 语言 while{break}」的最小实例。
static VmTplStep make_step(const VmTplStep& src, const OpSpec& spec,
                           const std::string& out_name, const std::vector<std::string>& avail_outs) {
    VmTplStep st; st.op = spec.op;
    for (int i = 0; i < 5 && spec.fields[i]; i++) {
        const char* want = spec.fields[i];
        for (const auto& f : src.f)
            if (f.k == want) { st.f.push_back(f); break; }   // 借源 step 的同名字段
    }
    if (st.f.empty()) {
        std::string w = spec.fields[0];
        VmTplField f;
        if (w == "out") { f.k = "out"; f.s = out_name; }
        else if (w == "ratio") { f.k = "ratio"; f.s = "$ratio"; }
        else if (w == "radius") { f.k = "radius"; f.s = "$radius"; }
        else if (w == "concepts") { f.k = "concepts"; f.s = "$concepts"; }
        else if (w == "type") { f.k = "type"; f.s = "knowledge"; }
        else if (w == "concept") { f.k = "concept"; f.s = "$concept"; }
        else if (w == "val") { f.k = "val"; f.s = "$_v"; }
        else if (w == "from") { f.k = "from"; f.s = out_name; }
        else if (w == "name") { f.k = "name"; f.s = "$var"; }
        else if (w == "target") { f.k = "target"; f.s = "$target"; }
        else if (w == "coef") { f.k = "coef"; f.s = "$coef"; }
        else if (w == "kind") { f.k = "kind"; f.s = "scale_mem"; }
        else if (w == "until") { f.k = "until"; f.s = "$cond"; }
        else if (w == "n_out") { f.k = "n_out"; f.s = out_name + "n"; }
        else {
            f.k = "src";
            // src：优先引用产物已有 out（返回值体系的数据流），无 out 可引用才落形参
            f.s = avail_outs.empty() ? "$cond" : avail_outs[firand(0, (int)avail_outs.size() - 1)];
        }
        st.f.push_back(f);
    }
    if (st.op == std::string("while")) {
        VmTplStep stop; stop.op = "stop";   // 最小循环体：无条件停
        st.body.push_back(std::move(stop));
    }
    return st;
}

// 产物返回值命名序列（跨产物唯一递增——_d<seq>·C 语言临时变量声明式）
static std::atomic<long long> g_dvar_seq{0};
// 产物已有 out 名集合（数据流引用池）
static void collect_out_names(const PrimDef& d, std::vector<std::string>& out) {
    out.clear();
    for (const auto& st : d.steps)
        for (const auto& f : st.f)
            if (f.k == "out" && !f.s.empty()) out.push_back(f.s);
}

// D1 换算子：随机一步 → 换成另一个算子（字段迁移·out 落产物返回值命名序列）
static bool d1_swap_op(PrimDef& d) {
    if (d.steps.empty()) return false;
    int i = firand(0, (int)d.steps.size() - 1);
    int j = firand(0, OPS_SZ - 1);
    if (d.steps[(size_t)i].op == OPS[j].op) return false;
    std::vector<std::string> outs;
    collect_out_names(d, outs);
    std::string on = "_d" + std::to_string(g_dvar_seq.fetch_add(1, std::memory_order_relaxed));
    d.steps[(size_t)i] = make_step(d.steps[(size_t)i], OPS[j], on, outs);
    return true;
}
// D2 删步：保 steps 非空（空序列不构成原语）
static bool d2_del_step(PrimDef& d) {
    if (d.steps.size() < 2) return false;
    d.steps.erase(d.steps.begin() + firand(0, (int)d.steps.size() - 1));
    return true;
}
// D3 插步：随机位置插一个新算子步（字段形态借自现有 step·out 落返回值命名序列·src 可引用已有 out）
static bool d3_ins_step(PrimDef& d) {
    if (d.steps.size() >= VM_MAX_STEPS) return false;   // 与加载校验同一上限（真源 brain_core.h）
    std::vector<std::string> outs;
    collect_out_names(d, outs);
    const VmTplStep& donor = d.steps[(size_t)firand(0, (int)d.steps.size() - 1)];
    std::string on = "_d" + std::to_string(g_dvar_seq.fetch_add(1, std::memory_order_relaxed));
    d.steps.insert(d.steps.begin() + firand(0, (int)d.steps.size()), make_step(donor, OPS[firand(0, OPS_SZ - 1)], on, outs));
    return true;
}
// D4 换形参：某个 $param 占位 → 语料另一原语的形参（引用重定向·产物片段的变量域仍来自原语集）
static bool d4_retarget(PrimDef& d, const std::vector<const PrimDef*>& corpus) {
    if (corpus.empty() || d.steps.empty()) return false;
    const PrimDef& src = *corpus[(size_t)firand(0, (int)corpus.size() - 1)];
    if (src.params.empty()) return false;
    std::string want = "$" + src.params[(size_t)firand(0, (int)src.params.size() - 1)].first;
    for (auto& st : d.steps)
        for (auto& f : st.f)
            if (!f.s.empty() && f.s[0] == '$' && f.s != want) { f.s = want; return true; }
    return false;
}
// D5 交叉重组：语料另一原语的 steps 前缀拼进来（两条原语句式拼一条新的）
static bool d5_crossover(PrimDef& d, const std::vector<const PrimDef*>& corpus) {
    if (corpus.empty() || d.steps.empty()) return false;
    const PrimDef& src = *corpus[(size_t)firand(0, (int)corpus.size() - 1)];
    if (src.steps.empty()) return false;
    int cut = firand(0, (int)d.steps.size());
    std::vector<VmTplStep> tail(src.steps.begin(), src.steps.begin() + firand(0, (int)src.steps.size() - 1));
    d.steps.insert(d.steps.begin() + cut, tail.begin(), tail.end());
    if (d.steps.size() > 256) d.steps.resize(256);
    return true;
}
// D6 提取收敛：收敛为单步（最小可复用单元）
static bool d6_extract(PrimDef& d) {
    if (d.steps.size() < 2) return false;
    d.steps = { d.steps[(size_t)firand(0, (int)d.steps.size() - 1)] };
    return true;
}
// D7 基因重复：随机一步原样复制一份插入其后（演化生物学：重复后两份拷贝可各自分化 = 新颖性来源；
// 与 D3 的区别——D3 造新步，D7 复制已有步）
static bool d7_dup(PrimDef& d) {
    if (d.steps.empty() || d.steps.size() >= VM_MAX_STEPS) return false;
    int i = firand(0, (int)d.steps.size() - 1);
    d.steps.insert(d.steps.begin() + i + 1, d.steps[(size_t)i]);
    return true;
}
// D8 步序重排：随机两步互换位置（语句顺序交换——语句式语言的重排维度）
static bool d8_reorder(PrimDef& d) {
    if (d.steps.size() < 2) return false;
    int i = firand(0, (int)d.steps.size() - 1);
    int j = firand(0, (int)d.steps.size() - 1);
    if (i == j) return false;
    std::swap(d.steps[(size_t)i], d.steps[(size_t)j]);
    return true;
}
// D9 公共步提取（CSE·字面级）：两个 eval_expr 步 src 字面相同 → 一方改为引用另一方的 out
// （语句级重构——纯表达式域无变量声明机制，CSE 的家在 steps 层）
static bool d9_cse(PrimDef& d) {
    std::vector<size_t> ee;
    for (size_t i = 0; i < d.steps.size(); i++) if (d.steps[i].op == "eval_expr") ee.push_back(i);
    if (ee.size() < 2) return false;
    size_t a = ee[(size_t)firand(0, (int)ee.size() - 1)], b = ee[(size_t)firand(0, (int)ee.size() - 1)];
    if (a == b) return false;
    const std::string* sa = nullptr, *sb = nullptr;
    for (auto& f : d.steps[a].f) if (f.k == "src") sa = &f.s;
    for (auto& f : d.steps[b].f) if (f.k == "src") sb = &f.s;
    if (!sa || !sb || sa->empty() || *sa != *sb) return false;
    std::string on;
    for (auto& f : d.steps[a].f) if (f.k == "out" && !f.s.empty()) { on = f.s; break; }
    if (on.empty()) {
        VmTplField nf; nf.k = "out"; nf.s = "_d" + std::to_string(g_dvar_seq.fetch_add(1, std::memory_order_relaxed));
        d.steps[a].f.push_back(nf);
        on = nf.s;
    }
    for (auto& f : d.steps[b].f) if (f.k == "src") { f.s = on; break; }   // b 引用 a 的产出
    return true;
}
// D10 内联化简：某 eval_expr 步的 src 纯为另一 eval_expr 步的 out 名 → 以定义式替换；
// 定义步的 out 若全产物再无引用则删除该定义步（CSE 的逆——抽象-展开循环的另一端）
static bool d10_inline(PrimDef& d) {
    std::unordered_map<std::string, size_t> def;
    for (size_t i = 0; i < d.steps.size(); i++) {
        if (d.steps[i].op != "eval_expr") continue;
        const std::string* o = nullptr, *s = nullptr;
        for (auto& f : d.steps[i].f) { if (f.k == "out" && !o) o = &f.s; if (f.k == "src" && !s) s = &f.s; }
        if (o && !o->empty() && (*o)[0] == '_' && s && !s->empty()) def[*o] = i;
    }
    if (def.empty()) return false;
    for (size_t bi = 0; bi < d.steps.size(); bi++) {
        if (d.steps[bi].op != "eval_expr") continue;
        std::string* sb = nullptr;
        for (auto& f : d.steps[bi].f) if (f.k == "src" && sb == nullptr) sb = &f.s;
        if (!sb || sb->empty() || (*sb)[0] != '_') continue;
        auto dit = def.find(*sb);
        if (dit == def.end() || dit->second == bi) continue;
        size_t ai = dit->second;
        std::string a_src, a_out = *sb;
        for (auto& f : d.steps[ai].f) if (f.k == "src") { a_src = f.s; break; }
        if (a_src.empty()) return false;
        *sb = a_src;   // 内联展开
        // a 的 out 若全产物再无引用（排除 a 自身 out 槽）→ 删定义步
        bool referenced = false;
        for (size_t i = 0; i < d.steps.size() && !referenced; i++)
            for (auto& f : d.steps[i].f)
                if (f.s == a_out && !(i == ai && f.k == "out")) { referenced = true; break; }
        if (!referenced) d.steps.erase(d.steps.begin() + ai);
        return true;
    }
    return false;
}

// 取语料：引擎已加载原语（只读）
static bool load_corpus(std::vector<const PrimDef*>& out) {
    out.clear();
    std::vector<std::string> keys;
    if (prim_list(keys) <= 0) return false;
    for (const auto& k : keys) { const PrimDef* p = prim_find(k); if (p && !p->steps.empty()) out.push_back(p); }
    return !out.empty();
}

// 十算子轮转（随机起点·首个适用者生效）
static bool mutate_prim(const PrimDef& src, PrimDef& out, const std::vector<const PrimDef*>& corpus) {
    PrimDef d = src;   // 值语义深拷贝（steps 含嵌套一并拷）
    int start = firand(0, 9);
    for (int k = 0; k < 10; k++) {
        bool ok = false;
        switch ((start + k) % 10) {
            case 0: ok = d1_swap_op(d); break;
            case 1: ok = d2_del_step(d); break;
            case 2: ok = d3_ins_step(d); break;
            case 3: ok = d4_retarget(d, corpus); break;
            case 4: ok = d5_crossover(d, corpus); break;
            case 5: ok = d6_extract(d); break;
            case 6: ok = d7_dup(d); break;
            case 7: ok = d8_reorder(d); break;
            case 8: ok = d9_cse(d); break;
            case 9: ok = d10_inline(d); break;
        }
        if (ok) { out = std::move(d); return true; }
    }
    return false;
}

// ——片段渲染（变量池内联 + 接口符号翻译）——
// 表达式域可解析符号（引擎接口·真源 = eval_var 硬编码与内置函数处理点）：ENERGY/METAB/ALIVE + $exp + 9 函数
static bool cache_guard_symbol(const std::string& bare) {
    static const char* V[] = { "ENERGY", "METAB", "ALIVE" };
    static const char* F[] = { "min", "max", "sqrt", "abs", "exp", "log", "sin", "cos", "floor" };
    for (auto* v : V) if (bare == v) return true;
    for (auto* f : F) if (bare == f) return true;
    return false;
}
// 标识符分类扫描：_xxx 在产物变量池（out 槽定义）→ 递归内联展开（depth 防环）；
// 无定义 _xxx / 形参 $xxx → 引擎接口符号（随机映射·同一产物内同名著同落点）。
// 接口符号（ENERGY/METAB/ALIVE/$exp/函数）与数字、运算符原样。
static std::string render_fragment(const std::string& frag,
                                   const std::unordered_map<std::string, std::string>& defs,
                                   std::unordered_map<std::string, std::string>& remap,
                                   int depth) {
    std::string out; out.reserve(frag.size() + 16);
    size_t i = 0;
    while (i < frag.size()) {
        char c = frag[i];
        if (isalpha((unsigned char)c) || c == '_' || c == '$') {
            size_t j = i + 1;
            while (j < frag.size() && (isalnum((unsigned char)frag[j]) || frag[j] == '_')) j++;
            std::string id = frag.substr(i, j - i);
            i = j;
            bool dollar = (id[0] == '$');
            std::string bare = dollar ? id.substr(1) : id;
            if (dollar && bare == "exp") { out += id; continue; }        // $exp 痕迹·接口原样
            if (!dollar && cache_guard_symbol(bare)) { out += id; continue; }    // 接口变量/函数原样
            if (!dollar && depth < 4) {
                auto dit = defs.find(id);
                if (dit != defs.end()) { out += render_fragment(dit->second, defs, remap, depth + 1); continue; }
            }
            auto rit = remap.find(id);
            if (rit != remap.end()) { out += rit->second; continue; }
            // 未解析变量一律落 $exp 痕迹兜底——代码域词法纯化：不采概念名（概念域删除后
            // $概念读数恒 0，采了即死词汇；概念重设计后终结符可凭概念域词汇表复活）。
            std::string t = "$exp";
            remap[id] = t;
            out += t;
            continue;
        }
        out += c; i++;
    }
    return out;
}

// 片段提取：一切带 src 的步（eval_expr 算式 / cond·prob 等条件式位置）。
// 渲染管线：变量池内联（out 槽返回值体系·定义-引用链折叠）→ 残余形参/局部翻译成引擎接口符号
// → 再解析验证（真算式门槛：树 size≥2，纯占位引用不进池）→ 可选 expr 层点突变（复用 MUT_DIR_P）。
static void harvest_fragments(const PrimDef& d, std::vector<std::string>& out) {
    std::unordered_map<std::string, std::string> defs;   // 产物变量池：eval_expr 的 '_' out → src
    for (const auto& st : d.steps) {
        if (st.op != "eval_expr") continue;
        std::string o, s;
        for (const auto& f : st.f) { if (f.k == "out" && o.empty()) o = f.s; if (f.k == "src" && s.empty()) s = f.s; }
        if (!o.empty() && o[0] == '_' && !s.empty()) defs[o] = s;
    }
    std::unordered_map<std::string, std::string> remap;  // 同一产物内翻译一致性
    for (const auto& st : d.steps) {
        const VmTplField* src = nullptr;
        for (const auto& f : st.f) if (f.k == "src") { src = &f; break; }
        if (!src || src->s.empty() || src->s.size() > L4_EXPR_MAX) continue;
        std::string frag = render_fragment(src->s, defs, remap, 0);
        if (frag.empty()) continue;
        // 真算式门槛：叶子级 token（标识符/数字）≥2——纯占位引用（单 token）不进池。
        // 用 token 计数而非 l4 解析判定：l4 文法不含 min/max（双参内置只在规则域解析器），
        // 含它们的算式照样进食物（eval_toks 认）——文法差异不该拦截合法片段。
        int toks = 0;
        for (size_t i = 0; i < frag.size() && toks < 2; ) {
            char c = frag[i];
            if (isdigit((unsigned char)c)) { toks++; while (i < frag.size() && (isdigit((unsigned char)frag[i]) || frag[i] == '.')) i++; continue; }
            if (isalpha((unsigned char)c) || c == '_' || c == '$') { toks++; while (i < frag.size() && (isalnum((unsigned char)frag[i]) || frag[i] == '_')) i++; continue; }
            i++;
        }
        if (toks < 2) continue;
        std::string nv;
        if (frand() < STD_CMP(MUT_DIR_P) && mutate_expr_body(frag, nv, true)) {
            l4::Arena ar2;
            if (!nv.empty() && l4::infix_to_tree(nv, ar2)) frag = nv;   // 点突变产物再解析双保险（l4 文法内才替换）
        }
        out.push_back(std::move(frag));
    }
}

// 跨树嫁接（GP subtree crossover·expr 层核心缺口）：两棵片段树各随机选一子树互换，双产物返回。
// 与 13 单树算子池分离——graft 需要 donor 上下文（两树），不进单树签名池。
// 同 Arena 克隆互换（避免跨 Arena 悬垂）；互换不改变总节点数，只需守单产物尺寸上限。
static bool graft_crossover(const std::string& frag, const std::string& donor, std::string& outA, std::string& outB) {
    l4::Arena ar;
    l4::Node* t1 = l4::infix_to_tree(frag, ar);
    l4::Node* t2 = l4::infix_to_tree(donor, ar);
    if (!t1 || !t2) return false;
    std::vector<l4::Node*> n1, n2;
    l4::collect(t1, n1);
    l4::collect(t2, n2);
    if (n1.empty() || n2.empty()) return false;
    l4::Node* p1 = n1[(size_t)firand(0, (int)n1.size() - 1)];
    l4::Node* p2 = n2[(size_t)firand(0, (int)n2.size() - 1)];
    l4::Node* a = l4::rebuild_with(ar, t1, [&](l4::Node* n) { return n == p1; }, [&] { return ar.clone(p2); });
    l4::Node* b = l4::rebuild_with(ar, t2, [&](l4::Node* n) { return n == p2; }, [&] { return ar.clone(p1); });
    if (!a || !b) return false;
    if (l4::size(a) > 40 || l4::size(b) > 40) return false;   // 与单树算子同款尺寸守卫
    l4::to_infix(a, outA);
    l4::to_infix(b, outB);
    return !outA.empty() && !outB.empty() && outA != frag && outB != donor;
}

// 片段池：post 串行段写（dmut_tick）·进食并行段读（dmut_pick）——与 g_code_pool 同款安全模型
static std::vector<std::string> g_dmut_exprs;
static std::atomic<long long> g_dmut_total{0};

long long stat_prim() { return g_dmut_total.load(std::memory_order_relaxed); }   // status 面：prim 域累计产出
}  // namespace dmut

// 对外接口（brain_core.h 全局声明·定义留在 namespace 外——同 l4_mutate_text 惯例）
void dmut_tick(int gen) {
    // 周期与相位由任务编排器声明表调度（brain_saves/orchestrator.json）
    // 文法范例注入（首次 tick·单一真源 code_lib.txt）：嫁接 donor 池由自产片段 + 优秀文法范例组成
    static bool _grammar_injected = false;
    if (!_grammar_injected) {
        _grammar_injected = true;
        std::string gbuf;
        if (read_file_all(std::string(BRAIN_SAVE_DIR) + "/code_lib.txt", gbuf)) {
            size_t gp = 0; int gn = 0;
            while (gp < gbuf.size()) {
                size_t ge = gbuf.find('\n', gp);
                if (ge == std::string::npos) ge = gbuf.size();
                std::string gline = gbuf.substr(gp, ge - gp); gp = ge + 1;
                while (!gline.empty() && (gline[0] == ' ' || gline[0] == '\t' || gline[0] == '\r')) gline.erase(0, 1);
                while (!gline.empty() && (gline.back() == ' ' || gline.back() == '\t' || gline.back() == '\r')) gline.pop_back();
                if (!gline.empty() && gline[0] != '#' && gline.rfind("EXPR:", 0) == 0) {
                    std::string frag = gline.substr(5);
                    if (expr_toks_cached("EXPR:" + frag)
                        && std::find(dmut::g_dmut_exprs.begin(), dmut::g_dmut_exprs.end(), frag) == dmut::g_dmut_exprs.end()) {
                        dmut::g_dmut_exprs.push_back(frag); gn++;
                    }
                }
            }
            if (gn > 0) fprintf(stderr, "[dmut] grammar exemplars gen=%d +%d (donor pool=%d)\n", gen, gn, (int)dmut::g_dmut_exprs.size());
        }
    }
    std::vector<const PrimDef*> corpus;
    if (!dmut::load_corpus(corpus)) { fprintf(stderr, "[dmut][diag] gen=%d corpus EMPTY\n", gen); return; }   // 诊断输出
    static int _diag = 0;   // 诊断输出：前 5 个 tick 打印语料面
    if (_diag++ < 5) fprintf(stderr, "[dmut][diag] gen=%d corpus=%d\n", gen, (int)corpus.size());
    size_t cap = (size_t)STD_MIN(DMUT_POOL_CAP);
    if (cap == 0) return;
    int added = 0;
    std::string sample;   // 本轮首条新片段（观测面：片段内容随日志可见）
    for (const PrimDef* p : corpus) {
        if (frand() >= STD_CMP(MUT_DIR_P)) continue;   // 抽选本轮变异对象
        PrimDef out;
        if (!dmut::mutate_prim(*p, out, corpus)) continue;
        std::vector<std::string> frags;
        dmut::harvest_fragments(out, frags);
        for (auto& frag : frags) {
            // 跨树嫁接（GP subtree crossover）：与池内随机 donor 各互换一子树，双产物进池
            if (!dmut::g_dmut_exprs.empty() && frag.size() <= L4_EXPR_MAX && frand() < STD_CMP(MUT_DIR_P)) {
                const std::string& donor = dmut::g_dmut_exprs[(size_t)firand(0, (int)dmut::g_dmut_exprs.size() - 1)];
                std::string outA, outB;
                if (dmut::graft_crossover(frag, donor, outA, outB)) {
                    for (const std::string* g : { &outA, &outB }) {
                        if (std::find(dmut::g_dmut_exprs.begin(), dmut::g_dmut_exprs.end(), *g) != dmut::g_dmut_exprs.end()) continue;
                        if (sample.empty()) sample = *g;
                        if (dmut::g_dmut_exprs.size() < cap) dmut::g_dmut_exprs.push_back(*g);
                        else dmut::g_dmut_exprs[(size_t)firand(0, (int)dmut::g_dmut_exprs.size() - 1)] = *g;
                        added++;
                        dmut::g_dmut_total.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (std::find(dmut::g_dmut_exprs.begin(), dmut::g_dmut_exprs.end(), frag) != dmut::g_dmut_exprs.end()) continue;
            if (sample.empty()) sample = frag;
            if (dmut::g_dmut_exprs.size() < cap) dmut::g_dmut_exprs.push_back(std::move(frag));
            else dmut::g_dmut_exprs[(size_t)firand(0, (int)dmut::g_dmut_exprs.size() - 1)] = std::move(frag);   // 池满随机替换
            added++;
            dmut::g_dmut_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (added > 0)
        fprintf(stderr, "[dmut] gen=%d new=%d pool=%d total=%lld sample=%s\n", gen, added, (int)dmut::g_dmut_exprs.size(), dmut::g_dmut_total.load(std::memory_order_relaxed), sample.c_str());
}

bool dmut_pick(std::string& out) {
    if (dmut::g_dmut_exprs.empty()) return false;
    out = dmut::g_dmut_exprs[(size_t)firand(0, (int)dmut::g_dmut_exprs.size() - 1)];
    return true;
}

// 统一观测导出（srv status 面·三域产出累计）
long long dmut_stat_prim() { return dmut::stat_prim(); }
long long dmut_stat_expr() { return dmut::stat_expr(); }
long long dmut_stat_formula() { return dmut::stat_formula(); }


