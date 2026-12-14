// super_bridge.cpp —— 独语超级算子装载器（duy/ 框架目录 → 原语表）
// 职责（组件统称超级算子，装载代码集中在 super_bridge.cpp）：
//   duy_parse_components    .duy 全文 → 组件 PRIM 规范 Json（头声明 prim_key/prim_scope/prim_ret/prim_run/
//                           prim_param + '# 注释 + 步行（裸值=数值·'单引号值'=字符串）+ body_open/close 嵌套）
//   duy_load_authoritative  权威装载：.duy = 超级算子唯一源——JSON 先装（缓存+产物容器）→ .duy 逐组件经
//                           prim_parse_def 同一校验路径后 prim_replace 覆盖同名条目；校验拒绝 → JSON
//                           残留条目兜底在役（渐进降级·不空转）；与 JSON 残留不一致 → WARN（下次写回自动同步）
//   duy_prim_eq/duy_step_eq 等值判定（键序无关·数组序敏感·every 字段不比——调度契约 = run_mode/run_every）
// 覆盖面安全边界：duy/ 框架仅含手写源组件——compiled_*/EV_EXT/SENSE_SELF（引擎自写产物）与
// boot_load（池源特例）不在框架 → 运行期产物更新不被覆盖。架构 = duy/README.md（功能→模块→文件三级·跨模块调用禁止）。
#include "brain_core.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <windows.h>   // FindFirstFileA（duy/ 目录扫描）
#include <sstream>

static Json duy_str(const std::string& s) { Json j; j.t = Json::STR; j.str = s; return j; }

static bool duy_slurp(const std::string& path, std::string& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}

// 行切 token：单引号包裹段内的空白不切分、引号字符原样保留（裸值/引号值的类型判定靠它）
static void duy_tokens(const std::string& line, std::vector<std::string>& out) {
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && isspace((unsigned char)line[i])) i++;
        if (i >= line.size()) break;
        std::string tok; bool in_q = false;
        while (i < line.size()) {
            char c = line[i];
            if (c == '\'') { in_q = !in_q; tok += c; i++; }
            else if (!in_q && isspace((unsigned char)c)) break;
            else { tok += c; i++; }
        }
        out.push_back(tok);
    }
}

// 步字段值：'x' = 字符串（剥引号）；裸值 = 数值（strtod 全消费才认·否则非法——裸字符串值必须加引号）
static bool duy_field_value(const std::string& tokv, Json& j, std::string& err, const std::string& ctx) {
    if (tokv.size() >= 2 && tokv.front() == '\'' && tokv.back() == '\'') {
        j.t = Json::STR; j.str = tokv.substr(1, tokv.size() - 2); return true;
    }
    if (!tokv.empty() && tokv.find('\'') != std::string::npos) { err = ctx + " 引号不闭合: " + tokv; return false; }
    const char* s = tokv.c_str(); char* e = nullptr;
    double d = std::strtod(s, &e);
    if (e == s || *e != '\0') { err = ctx + " 值非法（裸值须数值·字符串加单引号）: " + tokv; return false; }
    j.t = Json::NUM; j.num = d; return true;
}

// 步行序列 → steps Json 数组（body_open/close 驱动嵌套栈·数组序 = 语义序）
static bool duy_parse_steps(const std::vector<std::string>& lines, Json& steps_arr, std::string& err) {
    steps_arr = Json{}; steps_arr.t = Json::ARR;
    std::vector<Json*> stack;
    stack.push_back(&steps_arr);
    for (auto& raw : lines) {
        if (raw == "body_open") {
            if (stack.back()->arr.empty()) { err = "body_open 前没有步"; return false; }
            Json& host = stack.back()->arr.back();
            host.obj.push_back({"body", Json{}}); host.obj.back().second.t = Json::ARR;
            stack.push_back(&host.obj.back().second);
            continue;
        }
        if (raw == "body_close") {
            if (stack.size() <= 1) { err = "body_close 无可闭合的 body_open"; return false; }
            stack.pop_back();
            continue;
        }
        std::vector<std::string> tk;
        duy_tokens(raw, tk);
        if (tk.empty()) continue;
        Json st; st.t = Json::OBJ;
        st.obj.push_back({"op", duy_str(tk[0])});
        for (size_t i = 1; i < tk.size(); i++) {
            const std::string& t = tk[i];
            size_t eq = t.find('=');
            if (eq == std::string::npos || eq == 0) { err = "步字段缺 '=': " + t; return false; }
            Json v;
            if (!duy_field_value(t.substr(eq + 1), v, err, "字段 '" + t.substr(0, eq) + "'")) return false;
            st.obj.push_back({t.substr(0, eq), std::move(v)});
        }
        stack.back()->arr.push_back(std::move(st));
    }
    if (stack.size() != 1) { err = "body_open 未闭合"; return false; }
    return true;
}

bool duy_parse_components(const std::string& text, Json& out_arr, std::string& err) {
    out_arr = Json{}; out_arr.t = Json::ARR;
    struct DuyComp {
        std::string key, scope, ret, run, phase, precision, desc;
        std::vector<std::pair<std::string, std::string>> params;   // 名 → 类型字串（num/str/arr/expr）
        std::vector<std::string> step_lines;
    };
    std::vector<DuyComp> comps;
    std::string first_err;                  // 首个错误（全失败时经 err 通道返回·部分成功只进 stderr）
    int n_rej = 0;
    bool cur_bad = false;                   // 当前组件已坏（解析器逐件降级：跳过其行直到下一 prim_key）
    // desc 归属规则：若把「本组件之后、下一个 prim_key 之前」的注释判给当前组件，该注释实为
    //   **下一个组件的头注释**（拼接装载下甚至可能是另一个文件的头注释）⇒ prim_search 判别面拿到错位描述。
    //   判据：只有**紧贴组件指令、未被空行隔开**的注释块才算本组件 desc；空行隔开的块
    //   一律视为「下一个组件 / 文件」的头注释，不归属当前组件（文件级说明同样排除）。
    bool blank_seen = true;                 // 上一有效行之后是否出现过空行（初始 = 文件头注释不作 desc）
    bool block_open = false;                // 当前是否处于注释块内（连续 '#' 行）
    bool block_owned = false;               // 当前注释块是否归属「上一个已声明组件」
    auto comp_fail = [&](const std::string& why) {
        cur_bad = true; n_rej++;
        if (first_err.empty()) first_err = why;
        if (!comps.empty()) fprintf(stderr, "[duy] %s 解析拒绝（逐件降级）: %s\n", comps.back().key.c_str(), why.c_str());
        else fprintf(stderr, "[duy] 解析拒绝: %s\n", why.c_str());
    };
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        size_t b = line.find_first_not_of(" \t\r");
        if (b == std::string::npos) { blank_seen = true; continue; }   // 空行 = 注释块分隔（desc 归属断点）
        bool had_blank = blank_seen;         // 本行之前刚被空行隔开？
        blank_seen = false;
        line = line.substr(b, line.find_last_not_of(" \t\r") - b + 1);
        std::vector<std::string> tk;
        duy_tokens(line, tk);
        if (tk.empty()) continue;
        const std::string& h = tk[0];
        // 注释块归属（以**块为单位**判定，而不是块内逐行）：连续 '#' 行构成一个块，
        //   块的整体归属由**块首行**是否被空行隔开决定；块内后续行沿用该判定。
        //   （坑点：若按行判定，块首行被空行隔开跳过 desc 赋值后 had_blank 已复位，
        //    块内第 2 行起 had_blank=false ⇒ 头注释的后半段会被当前组件吃掉，故以块首行为准）
        if (h[0] == '#') {
            if (!block_open) { block_owned = !had_blank; block_open = true; }   // 块首行定归属
        } else {
            block_open = false;                                                 // 非注释行 = 块结束
        }
        if (h == "prim_key") {
            if (tk.size() != 2) { comp_fail("prim_key 需组件名"); continue; }   // 降级：单组件失败不影响其余组件
            comps.push_back(DuyComp{}); comps.back().key = tk[1];
            cur_bad = false;                                                     // 新组件重置坏标记
            continue;
        }
        if (cur_bad) continue;                                                   // 坏组件的行全部跳过
        DuyComp* cur = comps.empty() ? nullptr : &comps.back();
        if (h[0] == '#' && !cur) continue;   // 文件头/组件间注释（框架声明·duy/README 架构）——组件外合法跳过
        if (!cur) { comp_fail("组件内容出现在 prim_key 之前: " + line); continue; }
        if (h == "prim_scope") { if (tk.size() != 2) { comp_fail("prim_scope 需单值"); continue; } cur->scope = tk[1]; }
        else if (h == "prim_ret") { if (tk.size() != 2) { comp_fail("prim_ret 需单值"); continue; } cur->ret = tk[1]; }
        else if (h == "prim_run") { if (tk.size() != 2) { comp_fail("prim_run 需单值（unit/once/everyN）"); continue; } cur->run = tk[1]; }
        else if (h == "prim_phase") { if (tk.size() != 2) { comp_fail("prim_phase 需单值（pre_rules）"); continue; } cur->phase = tk[1]; }
        else if (h == "prim_precision") { if (tk.size() != 2) { comp_fail("prim_precision 需单值（有效位数）"); continue; } cur->precision = tk[1]; }
        else if (h == "prim_param") {
            if (tk.size() != 3) { comp_fail("prim_param 需 名 类型(n/s/a/e)"); continue; }
            cur->params.push_back({tk[1], tk[2]});
        }
        else if (h[0] == '#') {
            // 仅「紧贴组件体、未被空行隔开的整个注释块」= 本组件 desc
            if (block_owned && cur->desc.empty()) {   // 首条注释 = desc（'#' 后剥一个分隔空格·与 JSON desc 原文对齐）
                cur->desc = line.substr(1);
                if (!cur->desc.empty() && cur->desc[0] == ' ') cur->desc.erase(0, 1);
            }
        }
        else cur->step_lines.push_back(line);                                          // 步行（body_open/close 亦然）
    }
    for (auto& c : comps) {
        Json comp; comp.t = Json::OBJ;
        comp.obj.push_back({"key", duy_str(c.key)});
        comp.obj.push_back({"scope", duy_str(c.scope.empty() ? "per_unit" : c.scope)});
        if (!c.ret.empty()) comp.obj.push_back({"ret", duy_str(c.ret)});
        if (!c.run.empty()) comp.obj.push_back({"run", duy_str(c.run)});
        if (!c.phase.empty()) comp.obj.push_back({"phase", duy_str(c.phase)});
        if (!c.precision.empty()) comp.obj.push_back({"precision", duy_str(c.precision)});
        if (!c.desc.empty()) comp.obj.push_back({"desc", duy_str(c.desc)});
        if (!c.params.empty()) {
            Json pa; pa.t = Json::OBJ;
            for (auto& pn : c.params) pa.obj.push_back(std::make_pair(pn.first, duy_str(pn.second)));
            comp.obj.push_back(std::make_pair(std::string("params"), std::move(pa)));
        }
        Json steps;
        if (!duy_parse_steps(c.step_lines, steps, err)) {
            // 步体错 = 单组件弃（逐件降级·不影响其余组件）——好组件照常在列
            fprintf(stderr, "[duy] %s 步体解析拒绝（逐件降级）: %s\n", c.key.c_str(), err.c_str());
            if (first_err.empty()) first_err = "[" + c.key + "] " + err;
            n_rej++;
            err.clear();
            continue;
        }
        comp.obj.push_back({"steps", std::move(steps)});
        out_arr.arr.push_back(std::move(comp));
    }
    if (out_arr.arr.empty()) {
        err = first_err.empty() ? "无组件（prim_key 零命中）" : ("全部拒绝: " + first_err);
        return false;                                                            // 全失败才 false（兜底基线机制接管）
    }
    if (n_rej > 0) fprintf(stderr, "[duy] 逐件降级：%d 组件拒绝·%d 组件在列\n", n_rej, (int)out_arr.arr.size());
    return true;                                                                 // ≥1 组件成功 = 整体成功
}

// PrimDef 等值（键序无关·数组序敏感）：头字段 + params + steps 递归。
// every 字段不比：无运行期消费点，调度契约 = run_mode/run_every（.duy 只声明 run）。
static bool duy_step_eq(const VmTplStep& a, const VmTplStep& b, std::string& why) {
    if (a.op != b.op) { why = "op " + a.op + "/" + b.op; return false; }
    if (a.f.size() != b.f.size()) { why = a.op + " 字段数 " + std::to_string(a.f.size()) + "/" + std::to_string(b.f.size()); return false; }
    for (auto& fa : a.f) {
        const VmTplField* fb = nullptr;
        for (auto& x : b.f) if (x.k == fa.k) { fb = &x; break; }
        if (!fb) { why = a.op + " 缺字段 " + fa.k; return false; }
        if (fa.is_num != fb->is_num) { why = a.op + "." + fa.k + " 类型"; return false; }
        if (fa.is_num ? (fa.num != fb->num) : (fa.s != fb->s)) { why = a.op + "." + fa.k + " 值"; return false; }
    }
    if (a.body.size() != b.body.size()) { why = a.op + " body 数 " + std::to_string(a.body.size()) + "/" + std::to_string(b.body.size()); return false; }
    for (size_t i = 0; i < a.body.size(); i++)
        if (!duy_step_eq(a.body[i], b.body[i], why)) return false;
    return true;
}
static bool duy_prim_eq(const PrimDef& a, const PrimDef& b, std::string& why) {
    if (a.key != b.key || a.desc != b.desc || a.per_unit != b.per_unit ||
        a.run_mode != b.run_mode || a.run_every != b.run_every || a.ret != b.ret) { why = "头字段"; return false; }
    if (a.params != b.params) { why = "params"; return false; }
    if (a.steps.size() != b.steps.size()) { why = "步数 " + std::to_string(a.steps.size()) + "/" + std::to_string(b.steps.size()); return false; }
    for (size_t i = 0; i < a.steps.size(); i++)
        if (!duy_step_eq(a.steps[i], b.steps[i], why)) return false;
    return true;
}

int duy_framework_count() {   // 框架基线计数（duy/*.duy 的 prim_key 行数·降级载荷检测用）
    int n = 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("duy/*.duy", &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string p = std::string("duy/") + fd.cFileName;
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) continue;
        char buf[65536];
        size_t rn = fread(buf, 1, sizeof buf - 1, f);
        buf[rn] = 0;
        fclose(f);
        for (char* q = buf; (q = strstr(q, "prim_key ")) != nullptr; q++) if (q == buf || q[-1] == '\n') n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

int duy_load_authoritative(int& n_rejected, std::string& err) {
    n_rejected = 0;
    // 框架装载：duy/ 目录 *.duy 字母序拼接（单元文件=域·单元模块=域内功能聚合·架构见 duy/README.md）——
    // 无目录/无文件 = 回退读取 brain_saves/components.duy（单文件兼容）·再无 = 纯 JSON 兼容态
    std::string text;
    bool have = false;
    {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA("duy/*.duy", &fd);
        if (h != INVALID_HANDLE_VALUE) {
            std::vector<std::string> names;
            do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) names.push_back(fd.cFileName); } while (FindNextFileA(h, &fd));
            FindClose(h);
            std::sort(names.begin(), names.end());
            for (auto& nm : names) {
                std::string one;
                std::string p = "duy/" + nm;
                if (!duy_slurp(p, one)) { err = "duy/" + nm + " 读取失败"; return 0; }
                text += one; text += "\n";
                have = true;
            }
        }
    }
    if (!have && !duy_slurp("brain_saves/components.duy", text)) return -1;   // 框架与单文件均缺席 = 纯 JSON 兼容态
    Json arr;
    if (!duy_parse_components(text, arr, err)) return 0;
    int n = 0;
    for (auto& comp : arr.arr) {
        const Json* kj = comp.get("key");
        PrimDef d;
        std::string perr;
        if (!prim_parse_def(kj->str, comp, d, perr, false)) {
            n_rejected++;
            fprintf(stderr, "[duy] %s 校验拒绝（JSON 兜底在役）: %s\n", kj->str.c_str(), perr.c_str());
            continue;
        }
        const PrimDef* old = prim_find(kj->str);
        if (old) {
            std::string why;
            if (!duy_prim_eq(d, *old, why))
                fprintf(stderr, "[duy] %s 与 JSON 缓存残留不一致（%s）→ 以 .duy 为准（下次写回自动同步）\n", kj->str.c_str(), why.c_str());
        }
        prim_replace(kj->str, std::move(d));
        n++;
    }
    fprintf(stderr, "[duy] 权威装载 %d 超级算子 (%d 拒绝兜底)\n", n, n_rejected);
    return n;
}
