// sandbox_srv.cpp - 沙箱命令层（**纯求值器**）
//  职责：装载 → **纯求值** → 观测「能不能跑 + 跑出来是什么」
//   ⇒ 无单位、无记忆、无代、无生态；依赖只剩 socket + sandbox_eval.cpp
// 命令面：
//   status                         存活与形态自检
//   sandbox_eval {entries:[{key,ops,parts}], vars:{}, funcs:[{name,render}]}  逐条求值（**装载序列由认知层打包送来**，沙箱不自己拉）
//   query kind=eval_result         取上一次 sandbox_eval 求值结果
#include "sandbox_eval.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define closesocket close
typedef int SOCKET;
#endif

// 极简 JSON（只覆盖沙箱用到的结构）
struct JV {
    enum T { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    double num = 0; bool b = false; std::string str;
    std::vector<JV> arr;
    std::vector<std::pair<std::string, JV>> obj;
    const JV* get(const std::string& k) const {
        for (auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
};
static void json_escape(const std::string& s, std::string& out) {
    out += '"';
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if ((unsigned char)c < 0x20) { char buf[8]; snprintf(buf, sizeof buf, "\\u%04x", (unsigned char)c); out += buf; }
        else out += c;
    }
    out += '"';
}
static void json_dump(const JV& v, std::string& out) {
    switch (v.t) {
        case JV::NUL: out += "null"; break;
        case JV::BOOL: out += v.b ? "true" : "false"; break;
        case JV::NUM: { char b[40]; snprintf(b, sizeof b, "%.10g", v.num); out += b; } break;
        case JV::STR: json_escape(v.str, out); break;
        case JV::ARR: {
            out += '[';
            for (size_t i = 0; i < v.arr.size(); i++) { if (i) out += ','; json_dump(v.arr[i], out); }
            out += ']';
        } break;
        case JV::OBJ: {
            out += '{';
            for (size_t i = 0; i < v.obj.size(); i++) {
                if (i) out += ',';
                json_escape(v.obj[i].first, out); out += ':';
                json_dump(v.obj[i].second, out);
            }
            out += '}';
        } break;
    }
}
struct JParse {
    const char* p; int depth = 0;
    void ws() { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++; }
    bool lit(const char* s) { size_t n = strlen(s); if (strncmp(p, s, n) != 0) return false; p += n; return true; }
    bool val(JV& v) {
        if (depth > 32) return false;
        ws();
        if (*p == '{') {
            v.t = JV::OBJ; p++; depth++; ws();
            if (*p == '}') { p++; depth--; return true; }
            while (true) {
                ws();
                if (*p != '"') return false;
                std::string k; p++;
                while (*p && *p != '"') { if (*p == '\\') { k += p[1]; p += 2; } else k += *p++; }
                if (*p != '"') return false;
                p++;
                ws();
                if (*p != ':') return false;
                p++;
                JV sub;
                if (!val(sub)) return false;
                v.obj.push_back({k, sub});
                ws();
                if (*p == ',') { p++; continue; }
                if (*p == '}') { p++; depth--; return true; }
                return false;
            }
        }
        if (*p == '[') {
            v.t = JV::ARR; p++; depth++; ws();
            if (*p == ']') { p++; depth--; return true; }
            while (true) {
                JV sub; if (!val(sub)) return false;
                v.arr.push_back(sub);
                ws();
                if (*p == ',') { p++; continue; }
                if (*p == ']') { p++; depth--; return true; }
                return false;
            }
        }
        if (*p == '"') {
            v.t = JV::STR; p++;
            while (*p && *p != '"') { if (*p == '\\') { v.str += p[1]; p += 2; } else v.str += *p++; }
            if (*p != '"') return false;
            p++; return true;
        }
        if (lit("true")) { v.t = JV::BOOL; v.b = true; return true; }
        if (lit("false")) { v.t = JV::BOOL; v.b = false; return true; }
        if (lit("null")) { v.t = JV::NUL; return true; }
        char* end = nullptr;
        double d = strtod(p, &end);
        if (end == p) return false;
        p = end; v.t = JV::NUM; v.num = d;
        return true;
    }
};
static bool json_parse(const std::string& s, JV& out) { JParse jp{s.c_str()}; return jp.val(out); }
static JV jv_str(const std::string& s) { JV v; v.t = JV::STR; v.str = s; return v; }
static JV jv_num(double d) { JV v; v.t = JV::NUM; v.num = d; return v; }
static JV jv_arr() { JV v; v.t = JV::ARR; return v; }
static JV jv_obj() { JV v; v.t = JV::OBJ; return v; }
static void jo_set(JV& o, const std::string& k, JV v) { o.obj.push_back({k, v}); }

// 待验条目 / 上一次结果
static JV g_last_result = jv_obj();

static void reply(SOCKET s, const std::string& body) {
    std::string out = body; out += "\n";
    send(s, out.c_str(), (int)out.size(), 0);
}

// 待验条目 = 一个聚簇（组装产物）：连接算子 ops + 两条段 parts
struct EvalItem {
    std::string key;
    std::vector<std::string> ops;
    std::vector<std::string> parts;
};

// 纯求值：装载序列由认知层随 sandbox_eval 请求传入，沙箱不回连主引擎
static JV build_eval_result(const std::vector<EvalItem>& items,
                            const std::vector<sbx::VarBind>& binds) {
    JV arr = jv_arr();
    int bad = 0;
    for (auto& it : items) {
        sbx::AsmResult ar = sbx::eval_asm(it.ops, it.parts, binds);
        JV o = jv_obj();
        jo_set(o, "key", jv_str(it.key));
        jo_set(o, "asm_runnable", jv_num(ar.runnable ? 1 : 0));      // 各段能跑 + 结构合法
        jo_set(o, "asm_wellformed", jv_num(ar.wellformed ? 1 : 0));  // 有供方也有受方 ⇒ 接得上
        jo_set(o, "asm_parts", jv_num(ar.parts));
        jo_set(o, "asm_steps", jv_num(ar.steps));
        jo_set(o, "asm_bad_parts", jv_num(ar.bad_parts));
        jo_set(o, "asm_value", jv_num(ar.value));                    // 接起来之后的值
        JV rs = jv_arr();
        for (const auto& role : ar.roles) {
            JV ra = jv_arr();
            for (const auto& s : role) ra.arr.push_back(jv_str(s));
            rs.arr.push_back(ra);
        }
        jo_set(o, "recur_cut", jv_num(ar.recur_cut ? 1 : 0));   // 有函数调用被环检测剪断（观测）
        jo_set(o, "roles", rs);   // 与 parts 等长·取值 in/out·可两者都有
        JV pcs = jv_arr();
        for (const auto& c : ar.part_classes) pcs.arr.push_back(jv_str(c));
        jo_set(o, "part_classes", pcs);   // 与 parts 等长·每段函数类别（const/poly/other/空=未解析）
        arr.arr.push_back(o);
        if (!ar.runnable) bad++;
    }
    JV r = jv_obj();
    jo_set(r, "ok", jv_num(1));
    jo_set(r, "cmd", jv_str("sandbox_eval"));
    jo_set(r, "entries", arr);
    jo_set(r, "count", jv_num((double)items.size()));
    jo_set(r, "bad", jv_num(bad));
    return r;
}

// 主循环
int main() {
#ifdef _WIN32
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
#endif
    int port = 0;
    {
        FILE* f = fopen("brain_saves/engine.conf", "rb");
        if (f) {
            char b[512]; size_t n = fread(b, 1, sizeof b - 1, f); b[n] = 0; fclose(f);
            const char* pp = strstr(b, "\"port\"");
            if (pp) port = atoi(pp + 6 + 1);
        }
    }
    if (!port) port = 39902;
    fprintf(stderr, "[sandbox] 纯求值器形态启动 port=%d（无世界·无单位·无记忆）\n", port);

    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == INVALID_SOCKET) { fprintf(stderr, "[sandbox] socket 失败\n"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof one);
    sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (sockaddr*)&a, sizeof a) != 0) { fprintf(stderr, "[sandbox] bind 失败 port=%d\n", port); return 1; }
    listen(ls, 8);

    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        std::string req;
        {
            char buf[65536];
            for (int guard = 0; guard < 200; guard++) {
                int n = recv(c, buf, (int)sizeof(buf) - 1, 0);
                if (n <= 0) break;
                buf[n] = 0; req += buf;
                size_t cr = req.find('\n');
                if (cr != std::string::npos) { req.resize(cr); break; }
            }
        }
        JV root; bool ok = json_parse(req, root);
        std::string cmd = ok && root.get("cmd") ? root.get("cmd")->str : std::string();
        std::string out;

        if (cmd == "status") {
            JV r = jv_obj();
            jo_set(r, "ok", jv_num(1));
            jo_set(r, "cmd", jv_str("status"));
            jo_set(r, "form", jv_str("pure-evaluator"));
            jo_set(r, "port", jv_num(port));
            json_dump(r, out);
        
        } else if (cmd == "sandbox_eval") {
            std::vector<EvalItem> items;
            // 可选：调用方给一组环境变量值（{"ENERGY":25,"$exp":0.5}）；不给 ⇒ 变量按未知符号取 0
            std::vector<sbx::VarBind> binds;
            const JV* vs = root.get("vars");
            if (vs && vs->t == JV::OBJ) {
                for (auto& kv : vs->obj) {
                    if (kv.second.t != JV::NUM) continue;
                    sbx::VarBind vb; vb.name = kv.first; vb.value = (float)kv.second.num;
                    binds.push_back(vb);
                }
            }
            // 可调用函数（认知层打包送来·沙箱读不到主引擎的验算库）
            // 两趟：先登记全部名字再解析 render——公式之间可以互相调用，一趟会让"引用后者"解析失败。
            const JV* fs = root.get("funcs");
            if (fs && fs->t == JV::ARR) {
                std::vector<sbx::FuncDef> fds;
                for (auto& f : fs->arr) {
                    const JV* nm = f.get("name"); const JV* rd = f.get("render");
                    if (!nm || nm->t != JV::STR || !rd || rd->t != JV::STR) continue;
                    bool dup = false;
                    for (auto& x : fds) if (x.name == nm->str) dup = true;
                    if (!dup) fds.push_back({nm->str, "", {}});   // FuncDef 用 core 版（render 占位·srv 侧统一 parse）
                }
                for (auto& x : fds) {
                    for (auto& f : fs->arr) {
                        const JV* nm = f.get("name"); const JV* rd = f.get("render");
                        if (nm && nm->t == JV::STR && nm->str == x.name) { parse_expr(rd->str, x.toks); break; }   // expr_core 全局词法
                    }
                }
                sbx::sbx_set_funcs(std::move(fds));
            }
            const JV* es = root.get("entries");
            if (es && es->t == JV::ARR && !es->arr.empty()) {
                for (auto& e : es->arr) {
                    EvalItem it;
                    const JV* kj = e.get("key");
                    if (kj && kj->t == JV::STR) it.key = kj->str;
                    const JV* oj = e.get("ops");
                    if (oj && oj->t == JV::ARR)
                        for (auto& o : oj->arr) if (o.t == JV::STR) it.ops.push_back(o.str);
                    const JV* pj = e.get("parts");
                    if (pj && pj->t == JV::ARR)
                        for (auto& p : pj->arr) if (p.t == JV::STR) it.parts.push_back(p.str);
                    if (it.parts.empty()) continue;   // 没有段 ⇒ 无从组装
                    items.push_back(it);
                }
            } else {
                ;   // 不带 entries ⇒ 无装载序列（装载序列由认知层送）
            }
            g_last_result = build_eval_result(items, binds);
            json_dump(g_last_result, out);
        } else if (cmd == "query") {
            std::string kind = root.get("kind") ? root.get("kind")->str : std::string();
            if (kind == "eval_result") {
                json_dump(g_last_result, out);
            } else {
                JV r = jv_obj();
                jo_set(r, "ok", jv_num(1));
                jo_set(r, "cmd", jv_str("query"));
                jo_set(r, "error", jv_str("unknown kind: " + kind));
                json_dump(r, out);
            }
        } else {
            JV r = jv_obj();
            jo_set(r, "ok", jv_num(0));
            jo_set(r, "error", jv_str("unknown cmd: " + cmd));
            json_dump(r, out);
        }
        reply(c, out);
        closesocket(c);
    }
    closesocket(ls);
    return 0;
}
