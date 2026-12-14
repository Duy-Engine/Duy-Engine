// duy_compile.cpp — 独语编译器：调用点特化编译 + 表达式 Tok → 闭包 IR。
// 特化（每规则步·刷新期一次）：组件 IR 模板 + 'e' 闭包内联 + 常量参数烘焙（'n'→CONST_N·
// 's'/'a'→指令立即数 in.str/in.arr）= 零运行期绑定零嵌套——特化经济学与 vm_compile_seq 一致，
// 执行落在独语 IR。模式门控：measure/mem_exec/cond/prob/eval_expr/write_mem 六算子；
// 不识别 = 编译失败 = 该步解释路径（降级永远可用）。
// 语义单一源 = op_* 函数与 eval_var/builtin_apply（HOST 表直挂）；'_' 局部槽编译期定号 = 寄存器。

#include "brain_core.h"
#include "duy_ir.h"

namespace {

// 寄存器分配器：常量/局部/临时全编译期定号（特化函数无参数）
struct Ctx {
    const PrimDef& pd;
    const RuleStep& s;
    DuyFunction& fn;
    std::vector<std::pair<std::string, int>> locals;
    int ret_reg = -1;   // 组件结果寄存器（ret="$param" 落槽名的值来源）
    std::string err;
    Ctx(const PrimDef& p, const RuleStep& r, DuyFunction& f) : pd(p), s(r), fn(f) {}

    char param_type(const std::string& name) const {
        for (auto& p : pd.params) if (p.first == name) return p.second;
        return 0;
    }
    int local_reg(const std::string& name) {
        for (auto& l : locals) if (l.first == name) return l.second;
        int r = fn.n_regs++;
        locals.push_back({name, r});
        return r;
    }
    int temp() { return fn.n_regs++; }
    const VmTplField* field(const VmTplStep& t, const char* k) {
        for (auto& f : t.f) if (f.k == k) return &f;
        return nullptr;
    }
    bool push(DIr in) {
        if (fn.n_regs > DUY_REGS_MAX) { err = "寄存器超上限"; return false; }
        fn.code.push_back(std::move(in));
        return true;
    }
    static DIr host_call(int host, const int* args, int n, int dst) {
        DIr in;
        in.op = DOpi::CALL_HOST;
        in.host = host;
        for (int i = 0; i < n && i < DUY_ARGS_MAX; i++) in.args[i] = args[i];
        in.n_args = n;
        in.dst = dst;
        return in;
    }
    // 'n' 参数 → CONST_N 烘焙寄存器
    bool bake_num(const VmTplStep& t, const char* k, int& reg, const std::string& where) {
        const VmTplField* f = field(t, k);
        if (!f || f->is_num || f->s.empty() || f->s[0] != '$') { err = where + " 缺数值参数 " + k; return false; }
        std::string pn = f->s.substr(1);
        if (param_type(pn) != 'n') { err = where + " 参数 " + pn + " 类型不符"; return false; }
        reg = fn.n_regs++;
        DIr cn; cn.op = DOpi::CONST_N; cn.dst = reg; cn.num = rule_num(s, pn);
        return push(cn);
    }
    // 闭包内联：寄存器平移 · 返回结果寄存器（RET.a 平移）
    int inline_closure(const DuyFunction& cl) {
        const int base = fn.n_regs;
        for (auto& in : cl.code) {
            if (in.op == DOpi::RET) continue;
            DIr cpy = in;
            if (cpy.dst >= 0) cpy.dst += base;
            if (cpy.a >= 0) cpy.a += base;
            if (cpy.b >= 0) cpy.b += base;
            for (auto& r : cpy.args) if (r >= 0) r += base;
            fn.code.push_back(std::move(cpy));
        }
        fn.n_regs += cl.n_regs;
        int ret_a = -1;
        for (auto& in : cl.code) if (in.op == DOpi::RET) ret_a = in.a;
        return (ret_a >= 0) ? base + ret_a : -1;
    }
};

// ---- 算子发射器（语义对齐 vm_run_seq 各 case + 原语级代级预计算口径）----

bool em_measure(Ctx& c, const VmTplStep& t) {
    const VmTplField* src = c.field(t, "source");
    const VmTplField* out = c.field(t, "out");
    if (!src || !out || src->is_num || src->s.empty() || src->s[0] != '$') { c.err = "measure 字段非法"; return false; }
    std::string sn = src->s.substr(1), on = out->s.substr(1);
    if (c.param_type(sn) != 'a' || c.param_type(on) != 's') { c.err = "measure 参数类型不符"; return false; }
    const int r_tmp = c.temp();
    DIr m; m.op = DOpi::CALL_HOST; m.host = DUY_H_MEASURE; m.dst = r_tmp;
    const std::vector<std::string>* pa = rule_arr(c.s, sn);
    if (!pa) { c.err = "measure 概念数组缺失: " + sn; return false; }   // 静默空数组 = 与解释路径语义分歧·编译期拒绝
    m.arr = *pa;   // 概念数组 = 指令立即数（宿主直读·零每调用拷贝）
    if (!c.push(std::move(m))) return false;
    DIr set; set.op = DOpi::CALL_HOST; set.host = DUY_H_ENV_SET; set.str = rule_str(c.s, on); set.args[0] = r_tmp; set.n_args = 1;
    if (!c.push(std::move(set))) return false;   // 落槽名 = 指令立即数
    c.ret_reg = r_tmp;
    return true;
}

bool em_mem_exec(Ctx& c, const VmTplStep& t) {
    const VmTplField* con = c.field(t, "concept");
    const VmTplField* rot = c.field(t, "rotate");
    const VmTplField* out = c.field(t, "out");
    if (!con || !rot || !out || con->is_num || con->s.empty() || con->s[0] != '$' ||
        rot->is_num || rot->s.empty() || rot->s[0] != '$' || out->is_num || out->s.empty() || out->s[0] != '$') {
        c.err = "mem_exec 字段非法"; return false;
    }
    std::string cn = con->s.substr(1), rn = rot->s.substr(1), on = out->s.substr(1);
    if (c.param_type(cn) != 's' || c.param_type(rn) != 'n' || c.param_type(on) != 's') { c.err = "mem_exec 参数类型不符"; return false; }
    const int r_rot = c.temp();
    DIr cnst; cnst.op = DOpi::CONST_N; cnst.dst = r_rot; cnst.num = rule_num(c.s, rn);
    if (!c.push(cnst)) return false;
    const int r_tmp = c.temp();
    DIr m; m.op = DOpi::CALL_HOST; m.host = DUY_H_MEM_EXEC; m.str = rule_str(c.s, cn); m.args[0] = r_rot; m.n_args = 1; m.dst = r_tmp;
    if (!c.push(std::move(m))) return false;
    DIr set; set.op = DOpi::CALL_HOST; set.host = DUY_H_ENV_SET; set.str = rule_str(c.s, on); set.args[0] = r_tmp; set.n_args = 1;
    if (!c.push(std::move(set))) return false;
    c.ret_reg = r_tmp;
    return true;
}

bool em_cond(Ctx& c, const VmTplStep& t) {
    const VmTplField* src = c.field(t, "src");
    if (!src || src->is_num || src->s.empty() || src->s[0] != '$') { c.err = "cond 字段非法"; return false; }
    std::string pn = src->s.substr(1);
    if (c.param_type(pn) != 'e') { c.err = "cond 参数类型不符"; return false; }
    const std::vector<Tok>* toks = rule_expr(c.s, pn);
    if (!toks || toks->empty()) return true;   // 空 cond = 恒真（vm_run_seq：src 空即跳过·不发射）
    DuyFunction cl; std::string e;
    if (!duy_compile_expr(*toks, cl, e)) { c.err = "cond 闭包: " + e; return false; }
    const int r = c.inline_closure(cl);
    if (r < 0) { c.err = "cond 闭包无回执"; return false; }
    DIr g; g.op = DOpi::GUARD; g.a = r;   // fast 跳过口径在执行机（≤0 = 中止无回执）
    return c.push(std::move(g));
}

bool em_prob(Ctx& c, const VmTplStep& t) {
    const VmTplField* src = c.field(t, "src");
    if (!src || src->is_num || src->s.empty() || src->s[0] != '$') { c.err = "prob 字段非法"; return false; }
    std::string pn = src->s.substr(1);
    if (c.param_type(pn) != 'e') { c.err = "prob 参数类型不符"; return false; }
    const std::vector<Tok>* toks = rule_expr(c.s, pn);
    int r_pv;
    if (!toks || toks->empty()) {
        r_pv = c.fn.n_regs++;
        DIr cn; cn.op = DOpi::CONST_N; cn.dst = r_pv; cn.num = 1.0;   // 空 prob = 1.0（仍恒抽 RNG·口径同 vm_run_seq）
        if (!c.push(cn)) return false;
    } else {
        DuyFunction cl; std::string e;
        if (!duy_compile_expr(*toks, cl, e)) { c.err = "prob 闭包: " + e; return false; }
        r_pv = c.inline_closure(cl);
        if (r_pv < 0) { c.err = "prob 闭包无回执"; return false; }
    }
    const int a[1] = {r_pv};
    return c.push(Ctx::host_call(DUY_H_PROB_CHECK, a, 1, -1));   // 宿主：frand() < pv（恒抽·fast 跳过）
}

bool em_eval_expr(Ctx& c, const VmTplStep& t) {
    const VmTplField* src = c.field(t, "src");
    const VmTplField* fb = c.field(t, "fallback");
    const VmTplField* out = c.field(t, "out");
    if (!src || !fb || !out || src->is_num || src->s.empty() || src->s[0] != '$') { c.err = "eval_expr 字段非法"; return false; }
    std::string sn = src->s.substr(1);
    if (c.param_type(sn) != 'e') { c.err = "eval_expr 参数类型不符"; return false; }
    if (out->is_num || out->s.empty()) { c.err = "eval_expr out 缺失"; return false; }
    std::string on = out->s[0] == '$' ? out->s.substr(1) : out->s;
    if (on.empty() || on[0] != '_') { c.err = "eval_expr out 非局部槽"; return false; }
    const int r_out = c.local_reg(on);
    std::string fn2 = fb->s.substr(1);   // fallback 须 'n' 参数（src 空时常量）·'s' 变量名形状不支持 = 降级
    if (c.param_type(fn2) != 'n') { c.err = "eval_expr fallback 须数值参数"; return false; }
    const std::vector<Tok>* toks = rule_expr(c.s, sn);
    if (!toks || toks->empty()) {
        DIr cn; cn.op = DOpi::CONST_N; cn.dst = r_out; cn.num = rule_num(c.s, fn2);   // 空表达式 = fallback（has_lit 口径）
        return c.push(cn);
    }
    DuyFunction cl; std::string e;
    if (!duy_compile_expr(*toks, cl, e)) { c.err = "eval_expr 闭包: " + e; return false; }
    const int r = c.inline_closure(cl);
    if (r < 0) { c.err = "eval_expr 闭包无回执"; return false; }
    if (r == r_out) return true;
    DIr mv; mv.op = DOpi::MOV; mv.a = r; mv.dst = r_out;
    return c.push(std::move(mv));
}

bool em_write_mem(Ctx& c, const VmTplStep& t) {
    const VmTplField* ty = c.field(t, "type");
    const VmTplField* con = c.field(t, "concept");
    const VmTplField* val = c.field(t, "val");
    const VmTplField* dec = c.field(t, "decay");
    const VmTplField* out = c.field(t, "out");
    if (!ty || ty->is_num || ty->s.empty() || ty->s[0] == '$') { c.err = "write_mem type 须字面量"; return false; }
    if (!con || !val || !dec || !out || con->is_num || con->s.empty() || con->s[0] != '$' ||
        val->is_num || val->s.empty() || dec->is_num || dec->s.empty() || dec->s[0] != '$' ||
        out->is_num || out->s.empty()) { c.err = "write_mem 字段非法"; return false; }
    std::string cn = con->s.substr(1), dn = dec->s.substr(1);
    if (c.param_type(cn) != 's' || c.param_type(dn) != 'n') { c.err = "write_mem 参数类型不符"; return false; }
    std::string vn = val->s[0] == '$' ? val->s.substr(1) : val->s;
    if (vn.empty() || vn[0] != '_') { c.err = "write_mem val 非局部槽"; return false; }
    const int r_val = c.local_reg(vn);
    if (out->s[0] != '_') { c.err = "write_mem out 非局部槽"; return false; }
    const int r_out = c.local_reg(out->s);
    const int r_dec = c.temp();
    DIr cnst; cnst.op = DOpi::CONST_N; cnst.dst = r_dec; cnst.num = rule_num(c.s, dn);
    if (!c.push(cnst)) return false;
    const int r_con = c.temp();
    DIr cs; cs.op = DOpi::CONST_S; cs.dst = r_con; cs.str = rule_str(c.s, cn);
    if (!c.push(cs)) return false;   // concept = 烘焙文本寄存器（type = in.str 立即数）
    DIr w; w.op = DOpi::CALL_HOST; w.host = DUY_H_WRITE_MEM;
    w.str = ty->s;
    w.args[0] = r_con; w.args[1] = r_val; w.args[2] = r_dec; w.n_args = 3; w.dst = r_out;
    return c.push(std::move(w));
}

bool compile_step(Ctx& c, const VmTplStep& t) {
    if (t.op == "measure") return em_measure(c, t);
    if (t.op == "mem_exec") return em_mem_exec(c, t);
    if (t.op == "cond") return em_cond(c, t);
    if (t.op == "prob") return em_prob(c, t);
    if (t.op == "eval_expr") return em_eval_expr(c, t);
    if (t.op == "write_mem") return em_write_mem(c, t);
    c.err = "算子模式未识别: " + t.op;
    return false;
}

}  // namespace

// 调用点特化编译（每规则步·刷新期一次）：组件模板 + 闭包内联 + 常量烘焙 = 零运行期绑定专属函数。
// 失败 = 该步解释路径（降级永远可用）。
bool duy_compile_specialized(const PrimDef& pd, const RuleStep& s, DuyFunction& fn, std::string& err) {
    if (pd.steps.empty()) { err = "空模板体"; return false; }
    fn = DuyFunction{};
    fn.key = pd.key + "@" + s.op;
    fn.n_regs = 0;
    Ctx c(pd, s, fn);
    for (auto& t : pd.steps)
        if (!compile_step(c, t)) { err = c.err; return false; }
    if (fn.n_regs > DUY_REGS_MAX) { err = "寄存器超上限"; return false; }
    // 回执寄存器：ret = "_local" → 局部寄存器；"$param"（落槽名）→ 组件结果寄存器；空 = 无回执
    DIr ret; ret.op = DOpi::RET; ret.a = -1;
    if (!pd.ret.empty()) {
        std::string rn = pd.ret[0] == '$' ? pd.ret.substr(1) : pd.ret;
        bool hit = false;
        if (rn[0] == '_') {
            for (auto& l : c.locals) if (l.first == rn) { ret.a = l.second; hit = true; break; }
        } else if (c.ret_reg >= 0) {
            ret.a = c.ret_reg;
            hit = true;
        }
        if (!hit) { err = "ret 槽未定号: " + pd.ret; return false; }
    }
    fn.code.push_back(ret);
    return true;
}

// ---- 表达式闭包编译：Tok RPN → 线性 IR（寄存器栈·语义对齐 eval_toks_impl<float>）----
// 门控：Tok::CALL（verified 公式调用）与局部槽 VAR（"$x"/"_x"·闭包作用域无局部）不支持 → fail = 解释路径。

bool duy_compile_expr(const std::vector<Tok>& toks, DuyFunction& fn, std::string& err) {
    fn = DuyFunction{};
    fn.key = "expr";
    fn.n_regs = 0;
    std::vector<int> st;
    auto fail = [&](const std::string& w) { err = "表达式闭包: " + w; return false; };
    for (auto& t : toks) {
        switch (t.t) {
        case Tok::NUM: {
            const int r = fn.n_regs++;
            DIr cn; cn.op = DOpi::CONST_N; cn.dst = r; cn.num = t.num;
            fn.code.push_back(cn);
            st.push_back(r);
            break;
        }
        case Tok::VAR: {
            const std::string& vn = t.var;
            if (vn.size() > 1 && (vn[0] == '_' || (vn[0] == '$' && vn[1] == '_'))) return fail("局部槽引用不支持");
            const int r_v = fn.n_regs++;
            DIr ev; ev.op = DOpi::CALL_HOST; ev.host = DUY_H_EVAL_VAR; ev.str = vn; ev.dst = r_v;
            fn.code.push_back(ev);   // 名字 = 指令立即数（零拷贝）
            st.push_back(r_v);
            break;
        }
        case Tok::NEG: {
            if (st.empty()) return fail("栈下溢");
            const int r = fn.n_regs++;
            DIr ng; ng.op = DOpi::NEG; ng.a = st.back(); ng.dst = r;
            fn.code.push_back(ng);
            st.back() = r;
            break;
        }
        case Tok::FUNC: {   // 单目内建：经 HOST 走 builtin_apply（单一语义源）·函数名 = 指令立即数
            if (st.empty()) return fail("栈下溢");
            const int r_a = st.back();
            const int r_v = fn.n_regs++;
            const int a[1] = {r_a};
            DIr fc = Ctx::host_call(DUY_H_FUNC1, a, 1, r_v);
            fc.str = t.var;
            fn.code.push_back(fc);
            st.back() = r_v;
            break;
        }
        case Tok::CALL:
            return fail("公式调用不支持");
        case Tok::ADD: case Tok::SUB: case Tok::MUL: case Tok::DIV: case Tok::MOD:
        case Tok::POW: case Tok::MIN: case Tok::MAX:
        case Tok::GT: case Tok::LT: case Tok::GE: case Tok::LE: case Tok::EQ: case Tok::NE: {
            if (st.size() < 2) return fail("栈下溢");
            const int rb = st.back(); st.pop_back();
            const int ra = st.back(); st.pop_back();
            const int r = fn.n_regs++;
            static const DOpi bin[] = {
                DOpi::ADD, DOpi::SUB, DOpi::MUL, DOpi::DIV, DOpi::MOD, DOpi::POW, DOpi::MIN, DOpi::MAX,
                DOpi::GT, DOpi::LT, DOpi::GE, DOpi::LE, DOpi::EQ, DOpi::NE,
            };
            static const Tok::T bin_t[] = {
                Tok::ADD, Tok::SUB, Tok::MUL, Tok::DIV, Tok::MOD, Tok::POW, Tok::MIN, Tok::MAX,
                Tok::GT, Tok::LT, Tok::GE, Tok::LE, Tok::EQ, Tok::NE,
            };
            DOpi op = DOpi::ADD;
            for (size_t i = 0; i < sizeof(bin) / sizeof(bin[0]); i++) if (t.t == bin_t[i]) { op = bin[i]; break; }
            DIr b; b.op = op; b.a = ra; b.b = rb; b.dst = r;
            fn.code.push_back(b);
            st.push_back(r);
            break;
        }
        default:
            return fail("未知 token");
        }
        if (fn.n_regs > DUY_REGS_MAX) return fail("寄存器超上限");
    }
    if (st.size() != 1) return fail("栈残量 " + std::to_string(st.size()));
    DIr ret; ret.op = DOpi::RET; ret.a = st[0];
    fn.code.push_back(ret);
    return true;
}
