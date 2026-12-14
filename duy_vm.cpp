// duy_vm.cpp — 独语执行机：寄存器机跑 DuyFunction。零引擎依赖（通用机）。
// 瘦执行三件：寄存器值直取（无字符串槽查找）、线性派发、宿主边界
// （HOST 表由引擎注入·语义单一源 = 引擎 op_* 函数/eval_var/builtin_apply）。
// 降级：规则步无特化函数（duy_special 空）= 解释路径（duy_compile.cpp 门控）。
// 算术/比较一律 float 域计算后存 double——与 eval_toks_impl<float> 位级一致（热路径求值口径）。

#include "duy_ir.h"
#include <algorithm>
#include <cmath>

namespace {
inline double fdom(double r) { return (double)(float)r; }   // 运算结果落 float 域
}

// 跑一个特化函数（params = 通用机参数绑定 API·现行调用点全部零参数——特化已常量烘焙）
// true = 走完全部指令（f.ret/f.ret_has = 回执）·false = 中止（无回执·GUARD 落空）
bool duy_vm_run(const DuyFunction& fn, DuyFrame& f, const DuyValue* params, int n_params) {
    // 寄存器堆线程常驻（帧成本摊销）：每线程构造一次·跨调用复用（免清零口径不变——编译器保证先写后读，
    // 残留值不可达）。**不可重入契约**：现行无嵌套调用（闭包已内联进特化函数）——若引入嵌套须改为帧持有。
    // 'a' 向量不拷贝（堆分配热点——'a' 概念源走指令立即数 in.arr·宿主直读）
    static thread_local DuyValue regs[DUY_REGS_MAX];
    const int n = fn.n_regs < DUY_REGS_MAX ? fn.n_regs : DUY_REGS_MAX;
    for (int i = 0; i < n_params && i < n; i++) {
        if (params[i].tag == 'a') { regs[i].tag = 'a'; continue; }
        regs[i] = params[i];
    }

    for (const DIr& in : fn.code) {
        switch (in.op) {
        case DOpi::CONST_N:
            regs[in.dst].tag = 'n';
            regs[in.dst].num = in.num;
            break;
        case DOpi::CONST_S:
            regs[in.dst].tag = 's';
            regs[in.dst].str = in.str;
            break;
        case DOpi::CALL_HOST: {
            if (in.host < 0 || !f.hosts || !f.hosts[in.host]) return false;
            DuyValue dst;
            if (!f.hosts[in.host](f, in, regs, dst)) return false;   // 宿主直读寄存器+指令立即数（零拷贝）
            if (in.dst >= 0 && in.dst < DUY_REGS_MAX) regs[in.dst] = dst;
            break;
        }
        case DOpi::ADD: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom((float)regs[in.a].num + (float)regs[in.b].num); break;
        case DOpi::SUB: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom((float)regs[in.a].num - (float)regs[in.b].num); break;
        case DOpi::MUL: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom((float)regs[in.a].num * (float)regs[in.b].num); break;
        case DOpi::DIV: { float b = (float)regs[in.b].num; regs[in.dst].tag = 'n'; regs[in.dst].num = fdom((b == 0.0f) ? 0.0f : (float)regs[in.a].num / b); break; }
        case DOpi::MOD: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom(std::fmod((float)regs[in.a].num, (float)regs[in.b].num)); break;
        case DOpi::POW: { float r = (float)std::pow((float)regs[in.a].num, (float)regs[in.b].num); regs[in.dst].tag = 'n'; regs[in.dst].num = fdom(std::isfinite(r) ? r : 0.0f); break; }
        case DOpi::MIN: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom(std::min((float)regs[in.a].num, (float)regs[in.b].num)); break;
        case DOpi::MAX: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom(std::max((float)regs[in.a].num, (float)regs[in.b].num)); break;
        case DOpi::NEG: regs[in.dst].tag = 'n'; regs[in.dst].num = fdom(-(float)regs[in.a].num); break;
        case DOpi::GT: regs[in.dst].tag = 'n'; regs[in.dst].num = ((float)regs[in.a].num > (float)regs[in.b].num) ? 1.0 : 0.0; break;
        case DOpi::LT: regs[in.dst].tag = 'n'; regs[in.dst].num = ((float)regs[in.a].num < (float)regs[in.b].num) ? 1.0 : 0.0; break;
        case DOpi::GE: regs[in.dst].tag = 'n'; regs[in.dst].num = ((float)regs[in.a].num >= (float)regs[in.b].num) ? 1.0 : 0.0; break;
        case DOpi::LE: regs[in.dst].tag = 'n'; regs[in.dst].num = ((float)regs[in.a].num <= (float)regs[in.b].num) ? 1.0 : 0.0; break;
        case DOpi::EQ: regs[in.dst].tag = 'n'; regs[in.dst].num = ((float)regs[in.a].num == (float)regs[in.b].num) ? 1.0 : 0.0; break;
        case DOpi::NE: regs[in.dst].tag = 'n'; regs[in.dst].num = ((float)regs[in.a].num != (float)regs[in.b].num) ? 1.0 : 0.0; break;
        case DOpi::MOV:
            regs[in.dst] = regs[in.a];
            break;
        case DOpi::GUARD:
            if (!f.fast && regs[in.a].num <= 0.0) return false;   // cond 落空 = 中止无回执（fast 跳过）
            break;
        case DOpi::RET:
            if (in.a >= 0 && in.a < DUY_REGS_MAX) { f.ret = regs[in.a]; f.ret_has = true; }
            else { f.ret = DuyValue{}; f.ret_has = false; }
            return true;
        }
    }
    return true;
}
