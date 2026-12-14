// brain_words.cpp - 原语层：概念域（判据/归类/问答） + 规则引擎
// 分层正交：概念域 = 概念语义层（判据库/语料/文本喂食·语料与喂食外部供给）
//   规则表 = 机制事件/代结算层（brain_rules.json·reload_rules 热重载）
// 两层不互相引用：规则原语（GEN_MEM/...）在代结算段执行
#include "brain_core.h"
#include <cstdlib>
#include <windows.h>
#include <winhttp.h>
#include <unordered_map>
#include <set>

// 前向声明：本文件后部实现（cache_guard 应用路径先用）
static void rebuild_exec_concepts();

// 生态冗余缓存（规则、原语、收编库与验算库共用同一套槽机制）
// 命题：状态活在生态记忆里、文件只是副本。每类关键配置 = 一个槽：加载成功 → 冗余写入 3 个稳定单位记忆
// （等级高优先·decay=1 免衰减·text=原文+#CK=校验和）；加载失败/缺失 → 武装 → 代级入口从生态恢复（256 代节流重试）
// 槽结构 CacheGuardCache/实例/ApplyFn 于 brain_core.h（brain_mem.cpp 组装记忆库需要跨 TU）·函数实现见下
CacheGuardCache g_cache_guard_rule{"rule_cache", "rules", "rules", {}};
CacheGuardCache g_cache_guard_prim{"prim_cache", "prim", "primitives", {}};
CacheGuardCache g_cache_guard_dec{"dec_cache", "dec", "entries", {}};      // 收编库槽（dec_lib.json）
CacheGuardCache g_cache_guard_math{"math_cache", "math", "formulas", {}};  // 验算库槽（只罩当前库 sig_math_lib.json——可重验再生）
static bool g_advlib_ready = false;      // load_adv_lib 完成前禁止 flush（防启动顺序覆盖既有档）
bool g_advlib_pending = false;    // 缓存 src 变更待刷记忆库（与 dirty 解耦——dirty 只属载体 store·flush 不得吞它）

// concept effect 应用层
// 数据驱动：规则域字段按 brain_rules.json 定义校验·执行体在规则引擎内
// 词表字段效应应用（同一份实现·三处调用：who 快路径 / 词根慢路径 / 语法词否定路径）
// 原语化：规则引擎（机制事件层·与词表概念语义层正交）
// brain_rules.json 结构：
//   { "version": 1, "rules": [ { "id": "...", "desc": "...", "scope": "per_unit"|"per_gen",
//   "steps": [ { "op": "...", ...参数... } ] } ] }
// 原子原语集：
//   per_unit（每单位循环内执行·按 steps 顺序·cond 先判→prob 掷骰→执行）：
//   GEN_MEM     {concept, val, decay, prob?, cond?}    生成知识记忆（remember·prob/cond 为表达式）
//   MEASURE     {var, source[]}                        概念权重和 → ctx 变量（$var）
//   BOOST_PROB  {var, base?, boost_var?, gain?, cap}    概率 = min(cap, base + $boost_var×gain) → ctx 变量
//   CLEAR_MEM   {concepts[], ratio, prob?, cond?}      削弱概念记忆（val ×= ratio）
//   per_gen（代级一次·按 steps 顺序）：
// 表达式：数字 | 标识符（$ctx 变量 / ALIVE / 参数表 find_param）| + - * / | min(a,b) max(a,b) | ( ) | 一元负
// 热重载：reload_rules 命令（srv 持 g_lock 代间执行·锁覆盖 EVENT_SIM/post 并行段）


// URL 解析（scheme / host / port / path 切分）——http_get / http_probe_status 共用
// false = URL 不可用（无 :// / 非 http(s) / host 为空）；错误路径归各调用点
static bool parse_url_parts(const std::string& url, std::string& host, std::string& path, int& port, bool& https) {
    size_t p = url.find("://");
    if (p == std::string::npos) return false;
    std::string scheme = url.substr(0, p);
    if (scheme == "https") { https = true; port = 443; }
    else if (scheme == "http") { https = false; port = 80; }
    else return false;
    size_t q = p + 3;
    size_t slash = url.find('/', q);
    std::string hostport = (slash == std::string::npos) ? url.substr(q) : url.substr(q, slash - q);
    path = (slash == std::string::npos) ? "/" : url.substr(slash);
    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(':') == colon) {
        port = atoi(hostport.substr(colon + 1).c_str());
        host = hostport.substr(0, colon);
    } else host = hostport;
    return !host.empty();
}


// http_req 出口（无白名单）：任意 http(s) 请求——返回状态码 + 响应体（体积上限截断）·引擎唯一 WinHTTP 客户端（feed/probe 共用薄壳）
// 语义分层：probe_sense 白名单管「自主感知」（代级自动）·本算子无白名单管「显式行为」（规则步触发）·出站责任在操作者
int http_req_full(const std::string& url, const std::string& method, const std::string& body,
                  int timeout_ms, int body_max, std::string& resp_body) {
    resp_body.clear();
    std::string host, path; int port = 80; bool https = false;
    if (!parse_url_parts(url, host, path, port, https)) return -1;
    HINTERNET hSession = WinHttpOpen(L"BrainEngine/0.202h", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return -1;
    WinHttpSetTimeouts(hSession, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    int status = -1;
    std::wstring wh(host.begin(), host.end());
    HINTERNET hConn = WinHttpConnect(hSession, wh.c_str(), (INTERNET_PORT)port, 0);
    if (hConn) {
        std::wstring wp(path.begin(), path.end());
        std::wstring wm(method.begin(), method.end());
        HINTERNET hReq = WinHttpOpenRequest(hConn, wm.c_str(), wp.c_str(), NULL, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
        if (hReq) {
            LPCWSTR hdrs = body.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : L"Content-Type: application/json\r\n";
            DWORD hlen = body.empty() ? 0 : (DWORD)wcslen(hdrs);
            const void* bd = body.empty() ? nullptr : (const void*)body.data();
            DWORD bl = (DWORD)body.size();
            if (WinHttpSendRequest(hReq, hdrs, hlen, bd ? (LPVOID)bd : WINHTTP_NO_REQUEST_DATA, bl, bl, 0)
                && WinHttpReceiveResponse(hReq, NULL)) {
                DWORD sc = 0, scl = sizeof(sc);
                if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &sc, &scl, WINHTTP_NO_HEADER_INDEX)) status = (int)sc;
                std::string chunk((size_t)STD_SET(HTTP_IO_BUF), '\0'); DWORD rd;
                while (WinHttpReadData(hReq, &chunk[0], (DWORD)chunk.size(), &rd) && rd > 0) {
                    resp_body.append(chunk, 0, (size_t)rd);
                    if ((int)resp_body.size() >= body_max) { resp_body.resize((size_t)body_max); break; }
                }
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConn);
    }
    WinHttpCloseHandle(hSession);
    return status;
}
static void cooc_code_flush();   // 代码线代末聚合（rules_apply 尾部调用）

int verify_lib_run(int gen, int every);   // 公式库验算（实现于本文件后部）·返回本轮命中数（回执口径）
void verify_lib_dedup(int gen);            // 当前库去重择优（实现于本文件后部）
static void split_rule_objs(const std::string& inner, std::vector<std::string>& out);   // 定义于后部（自写规则区）
std::string g_prim_path, g_rules_path;   // 装载路径记录（代末结算落盘/重载用）
std::string fnv1a_hex(const std::string& s);   // 前向声明（定义见缓存自愈段· 非 static·brain_mem.cpp 共用）


static std::vector<Rule> g_rules;
// prim_run 声明即调度（文件级共享状态·串行+并行段同源）：once=引擎级键集 · every=每代首到者标记
static std::set<std::string> g_prim_run_fired;
static std::unordered_map<std::string, int> g_prim_run_ran;
bool algo_candidate_add(const std::string& render, const std::string& semantic, int gen, std::string& err) {
    // 演化候选通路：演化位 render → VERIFY_LIB 候选批（brain_ready/algo.json pending·文本级插入）
    // ——formula_verify 规则每代验算 vs sig_math_lib 基准（聚簇 refs 入库现役）——纯接线不判分
    std::string ap = brain_ready_path("/algo.json");
    std::string buf;
    bool have = read_file_all(ap, buf);
    // JSON 字符串转义：render 含引号、反斜杠或换行时若未转义会产出非法 JSON，导致候选批整份失效
    auto jesc = [](const std::string& v) {
        std::string o;
        for (char c : v) {
            if (c == '"' || c == '\\') { o += '\\'; o += c; }
            else if (c == '\n') o += "\\n";
            else if (c == '\r') { /* 丢弃 */ }
            else o += c;
        }
        return o;
    };
    static std::atomic<long long> _seq{0};   // id 单调序号（同秒多次 refactor 重 id 防护）
    const std::string Q = "\"";   // JSON 引号（chr(34) 规避字面嵌套）
    std::string entry = " {" + Q + "id" + Q + ": " + Q + "refactor_" + std::to_string((long long)time(nullptr)) +
        "_" + std::to_string(_seq.fetch_add(1)) + Q +
        ", " + Q + "render" + Q + ": " + Q + jesc(render) + Q +
        ", " + Q + "semantic" + Q + ": " + Q + jesc(semantic.empty() ? "refactor 演化候选" : semantic) + Q +
        ", " + Q + "origin" + Q + ": " + Q + "refactor gen=" + std::to_string(gen) + Q + "},\n";
    std::string payload;
    if (have && buf.find(Q + "formulas" + Q) != std::string::npos) {
        size_t a = buf.find('[', buf.find(Q + "formulas" + Q));
        payload = buf.substr(0, a + 1) + "\n" + entry + "\n" + buf.substr(a + 1);   // 文本级插入（条目纪律·零重排）
    } else {
        payload = "{" + Q + "formulas" + Q + ": [\n" + entry + "\n ]}";   // 无文件：单条新建
    }
    if (!mem_atomic_write_at(ap, payload)) { err = "algo 候选批写失败"; return false; }
    return true;
}

int rules_count() { return (int)g_rules.size(); }   // reload 响应（校验后存活规则数）

// 装载感知：skip/拒绝/降级统一收集到报告，status 可见
// 并落盘 brain_ready/load_report.json——漏配置在第一代即被看见，无需人工翻查 stderr
struct LoadIssue { std::string kind, id, reason; };
static std::vector<LoadIssue> g_load_report;
static void load_report_add(const std::string& kind, const std::string& id, const std::string& reason) {
    g_load_report.push_back({kind, id, reason});
    fprintf(stderr, "[load] %s [%s] %s\n", kind.c_str(), id.c_str(), reason.c_str());
}
std::string load_report_json() {
    std::string o = "{\"issues\": [";
    for (size_t i = 0; i < g_load_report.size(); i++) {
        auto& e = g_load_report[i];
        if (i) o += ",";
        o += "{\"kind\": \"" + e.kind + "\", \"id\": \"" + e.id + "\", \"reason\": \"" + e.reason + "\"}";
    }
    o += "], \"n\": " + std::to_string(g_load_report.size()) + "}";
    return o;
}
void load_report_flush() {   // 装载尾感知落盘（probe/status 可读）
    std::string ap = brain_ready_path("/load_report.json");
    mem_atomic_write_at(ap, load_report_json());
}

static void rule_eff_recalc() {   // 规则级效果签名重算（装载/合并后调用·并行资格 = eff ⊆ {R_LOCAL,W_LOCAL,RNG}）
    for (auto& r : g_rules) {
        r.eff = 0;
        for (auto& s : r.steps) r.eff |= s.eff;
    }
}

// 触发器域（外部世界 → 引擎互动通道）
std::map<std::string, float> g_trig;   // 外部触发器状态表（外部 trigger 命令写入·规则 TRIG: 读取）




// 公式库验算（VERIFY_LIB）
// 语义：公式是定义制资产（semantic 来源定义·不做自动淘汰/自动演化——只有验算时处理）。
// 验算 = 候选批（brain_ready/algo.json·pending） vs 当前库（brain_saves/sig_math_lib.json）verified 基准：
//   多采样点等号对比（相对容差 1e-4）·命中任一基准 → verified（refs=全部命中 id·多功能公式）
//   并入当前库（render 去重·尾部追加）；未命中 → 历史库原样保留（不删不标）。
// 触发：规则表 per_gen 规则 VERIFY_LIB every=N（N 代一次·0=每代）；验算周期同时生成候选、去重择优并并入命中项。
struct LibFormula { std::string id, render, semantic, origin; bool pending; };
// 公式对象文本 → 字段（**唯一解析口径**）：
//   有 verified_err 且 ==0.0 才算 verified，缺字段或渲染为空即跳过/判 pending。
static bool verify_lib_parse_text(const std::string& buf, std::vector<LibFormula>& out) {
    Json doc = jparse(buf);
    if (doc.t != Json::OBJ) return false;
    const Json* fs = doc.get("formulas");
    if (!fs || fs->t != Json::ARR) return false;
    for (auto& e : fs->arr) {
        if (e.t != Json::OBJ) continue;
        LibFormula x; x.pending = true;
        const Json* v;
        if ((v = e.get("id")) && v->t == Json::STR) x.id = v->str;
        if ((v = e.get("render")) && v->t == Json::STR) x.render = v->str;
        if ((v = e.get("semantic")) && v->t == Json::STR) x.semantic = v->str;
        if ((v = e.get("origin")) && v->t == Json::STR) x.origin = v->str;
        if ((v = e.get("verified_err")) && v->t == Json::NUM && v->num == 0.0) x.pending = false;
        if (x.render.empty()) continue;
        out.push_back(std::move(x));
    }
    return true;
}
static bool verify_lib_read(const std::string& path, std::vector<LibFormula>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    std::string buf((size_t)sz, '\0'); size_t rd = fread(&buf[0], 1, (size_t)sz, f); fclose(f);
    if (rd != (size_t)sz) return false;
    return verify_lib_parse_text(buf, out);
}

// 可调用函数装载（**启动快照**：运行中不变 ⇒ 解析缓存与热路径都不必考虑函数表变更）
// 两趟：先登记全部名字，再解析 render——公式之间可以互相调用，一趟会让"引用后登记者"解析失败。
// 只收 verified（verified_err==0）：没验算通过的公式不配被调用。内置名优先 ⇒ 撞内置名的公式跳过。
void funcs_load() {
    funcs_clear();
    std::vector<LibFormula> fs;
    if (!verify_lib_read(std::string(BRAIN_SAVE_DIR) + "/sig_math_lib.json", fs)) return;
    for (const auto& f : fs) {
        if (f.pending || f.id.empty() || f.render.empty()) continue;
        if (builtin_func_name(f.id)) continue;
        funcs_add(f.id, f.render);
    }
    funcs_parse();
    fprintf(stderr, "[funcs] 可调用函数 %d 个（验算库 verified 快照）\n", (int)funcs_all().size());
}

// 恢复链哨兵与载荷校验
// 判损哨兵：不能只信 parse 类型——容错解析会把截断文件判成"健康"空/半结构
// dec_lib 哨兵：OBJ + entries ARR（空 entries 合法 = 从未收编）；sig_math_lib 哨兵：OBJ + formulas ARR（镜像 verify_lib_read）
// 收编/验算库载荷结构校验（dec_lib: entries / sig_math_lib: formulas）——哨兵：OBJ + 数组 + render 字符串
static bool cfg_lib_payload_ok(const std::string& raw, const char* key, int& n) {
    Json j = jparse(raw);
    if (j.t != Json::OBJ) return false;
    const Json* es = j.get(key);
    if (!es || es->t != Json::ARR) return false;
    n = 0;
    for (auto& e : es->arr) if (e.t == Json::OBJ && e.get("render") && e.get("render")->t == Json::STR) n++;
    return true;
}
static bool dec_payload_ok(const std::string& raw, int& n) { return cfg_lib_payload_ok(raw, "entries", n); }
static bool math_payload_ok(const std::string& raw, int& n) { return cfg_lib_payload_ok(raw, "formulas", n); }
// cfg 三槽宽松校验（其 loader 拥有完整性·覆盖检查只借非空与全文对照）
static bool cfg_payload_ok(const std::string& raw, int& n) {
    n = (int)raw.size();
    return !raw.empty();
}
// 通用原子写（tmp+rename·对齐 mem_atomic_write）
// 返回是否成功（自写落盘使用本函数，需保留错误语义）
// 切出 JSON 数组对象区间（[ ] 位置）并按需切对象——公式库 dedup 用
static bool json_slice(const std::string& orig, size_t& fb, size_t& fe, std::vector<std::string>* objs = nullptr) {
    fb = orig.find('[');
    fe = orig.rfind(']');
    if (fb == std::string::npos || fe == std::string::npos || fe <= fb) return false;
    if (objs) split_rule_objs(orig.substr(fb + 1, fe - fb - 1), *objs);
    return true;
}

// 文件槽直恢（禁空写纪律）：槽 src（最近成功内容·boot/写点刷新）有效 → 原子写回·解除 armed
static bool cache_guard_file_restore_from_src(CacheGuardCache& ec) {
    if (ec.src.empty()) return false;
    int n = 0;
    bool ok = (&ec == &g_cache_guard_dec) ? dec_payload_ok(ec.src, n)
            : (&ec == &g_cache_guard_math) ? math_payload_ok(ec.src, n) : false;
    if (!ok) return false;
    const char* rel = (&ec == &g_cache_guard_dec) ? "/dec_lib.json" : "/sig_math_lib.json";
    if (!mem_atomic_write(rel, ec.src)) {
        fprintf(stderr, "[%s] 槽缓存直恢失败: %s（磁盘未修复）\n", ec.tag, rel);
        return false;   // 留给 cache_guard_recover 的单位记忆第二层
    }
    ec.last_n = n; ec.armed = false; ec.fail_logged = false;
    fprintf(stderr, "[%s] 槽缓存直恢 %zu 字节 → %s\n", ec.tag, ec.src.size(), rel);
    return true;
}
// 配置槽磁盘回写：
// cfg 三槽（def/prim/rule）恢复链：恢复成功后若磁盘文件缺失/与缓存不一致则回写
// 边界：只走恢复/自举成功路径调用（此时 loader 已在 boot 拒绝过该文件=确属坏文件）；磁盘 == 缓存时不动
static void cache_guard_rewrite_cfg_file(CacheGuardCache& ec) {
    if (ec.src.empty()) return;
    const CacheGuardSlotReg* reg = nullptr;
    for (auto& r : cache_guard_registry()) if (r.ec == &ec) { reg = &r; break; }
    if (!reg || !reg->relpath) return;
    std::string raw = mem_read(reg->relpath);
    if (raw == ec.src) return;                       // 磁盘 == 缓存（含 dec/math apply 已落盘）→ 不碰
    if (!mem_atomic_write(reg->relpath, ec.src)) {
        fprintf(stderr, "[%s] 配置回写失败: %s（缓存已生效·磁盘未修复——下次启动会再次自举）\n",
                ec.tag, reg->relpath);
        return;
    }
    fprintf(stderr, "[%s] 配置回写: 磁盘%s - 用缓存重建 %zu 字节 → %s\n",
            ec.tag, raw.empty() ? "缺失" : "损坏/不一致", ec.src.size(), reg->relpath);
}
// math 当前库写点成功后缓存刷新（写点接缓存：src=落盘原文·armed 解除·pending→flush·cache_guard_flush_advlib 事件驱动）
static void math_cache_note(const std::string& nl) {
    int n = 0;
    math_payload_ok(nl, n);
    g_cache_guard_math.src = nl;
    g_cache_guard_math.armed = false;
    g_cache_guard_math.dirty = true;
    g_cache_guard_math.last_n = n;
    g_cache_guard_math.fail_logged = false;
    g_advlib_pending = true;
    cache_guard_flush_advlib();
}
// 公式库自我演化产批（淘汰制）
// 每 verify 周期：覆盖上一批 algo 候选 → 当前库 verified 全量 × 5 子代变异（algo_mutate_render·代数重写算子族）
// → 批内/库内去重 + parse 双保险 → 落盘 brain_ready/algo.json（候选区·pending）→ verify_lib_run 管线
// 自动验算并入。淘汰制：不等价永不并入；候选区单文件覆盖写，上一批自然被清除；
// 等价并入后 dedup 组内择优（render 最短存活——知识向更简等价形式演化·长展开子代活不下来是正确淘汰）。
static void algo_mutate_round(int gen) {
    // 1) 上一批由本次覆盖写清除（见步骤 4）——单文件管理，无需扫描目录删除文件
    // 2) 读当前库 verified 作变异源
    std::vector<LibFormula> cur;
    if (!verify_lib_read(std::string(BRAIN_SAVE_DIR) + "/sig_math_lib.json", cur)) return;
    std::vector<LibFormula> base;
    for (auto& f : cur) if (!f.pending) base.push_back(f);
    if (base.empty()) return;
    // 3) 变异批（全量 × 5 子代·去重·parse 校验·批上限 200 防膨胀）
    std::unordered_map<std::string, int> seen;
    for (auto& f : cur) seen[f.render] = 1;
    std::string body; int n_new = 0;
    for (auto& b : base) {
        for (int k = 0; k < 5 && n_new < 200; k++) {
            std::string out;
            if (!algo_mutate_render(b.render, out)) continue;
            if (seen.count(out)) continue;
            std::vector<Tok> toks;
            if (!parse_expr(out, toks) || toks.empty()) continue;
            seen[out] = 1;
            if (n_new) body += ",\n  ";
            char bid[64]; snprintf(bid, sizeof bid, "algo_%d_%d", gen, n_new);
            body += std::string("{\"id\": \"") + bid + "\", \"render\": \"" + json_esc(out) +
                    "\", \"semantic\": \"L4-algo 变异子代\", \"origin\": \"algo-mutate gen=" + std::to_string(gen) + "\"}";
            n_new++;
        }
    }
    if (!n_new) return;
    // 4) 落盘（verify 周期随后读取验算）——候选区单文件：本次写入即覆盖上一批（淘汰制无需扫删文件）
    std::string path = brain_ready_path("/algo.json");
    std::string payload = "{\n \"formulas\": [\n " + body + "\n ]\n}\n";
    mem_atomic_write_at(path, payload);
    fprintf(stderr, "[algo] gen=%d 变异批 %d 条 → %s（淘汰制：verify 验算并入·不等价自然淘汰）\n", gen, n_new, path.c_str());
}

// 验算走 double 求值域——xv/yv/rv double + eval_toks_d（常量 2^53 精确·整除判别 fmod 可靠）
static bool verify_lib_eval(const std::string& render, double xv, double yv, double& rv) {
    std::vector<Tok> toks;
    if (!parse_expr(render, toks) || toks.empty()) return false;
    RuleEnv env; env.alive = 1; env.ux = 0; env.uy = 0; env.level = 0;
    env.vars.set("x", static_cast<float>(xv)); env.vars.set("y", static_cast<float>(yv));   // 格点整数·float 精确（显式窄化·设计内）
    double r = eval_toks_d(toks, env);
    if (!std::isfinite(r)) return false;
    rv = r; return true;
}
// 相对容差 1e-9（double 噪声 ~1e-15；较 1e-4f 收紧 5 个量级，缩小伪阳性窗口，与随机采样点配套）
static bool verify_lib_eq(double a, double b) {
    double s = std::max(1.0, std::max(fabs(a), fabs(b)));
    return fabs(a - b) <= 1e-9 * s;
}
static const int VERIFY_NP = 12;
static double VERIFY_XS[VERIFY_NP];   // double（采样点连续化）
static double VERIFY_YS[VERIFY_NP];
// 采样点代级确定性随机：固定 12 点可被巧合命中（双变量多项式可在过采样点的
// 曲线相交）——随机点把等价判定从启发式升级为概率保证（Schwartz-Zippel 精神：真不等者随机点命中等号
// 的概率有界）。随机源 = gen（xorshift64*·不消费全局 RNG 流）·每代采样点不同。
// 整数格——整除判别/模恒等式与 floor 是整数域性质，连续实数采样不可验
// （(x*x)%2≡x%2 在实数域不等·整数域恒等）。整数格 |S|=4001² 对实数恒等式同样有效（Schwartz-Zippel 界不变向），
// 两类公式统一使用该整数格验算域。整数格除法 floor 精确性：a/b 非整数时离最近整数 ≥1/b（b≤2000·距离≥5e-4）>>
// double 误差 1e-15——floor 跨边界零风险。
static void verify_fill_points(int gen) {
    uint64_t s = ((uint64_t)(uint32_t)gen * 2654435761u) ^ RNG_GOLDEN;
    auto nxt = [&]() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return (uint32_t)((s * 2685821657736338717ull) >> 33); };
    for (int i = 0; i < VERIFY_NP; i++) {
        VERIFY_XS[i] = (double)(int)(nxt() % 4001u) - (double)STD_CMP(VERIFY_GRID_SPAN);   // x ∈ [-2000,2000] 整数格（整除/模/floor 精确域）
        VERIFY_YS[i] = (double)(int)(nxt() % 4001u) - (double)STD_CMP(VERIFY_GRID_SPAN);   // y ∈ [-2000,2000]
    }
}
// 周期锚点：**从世界开端起跑是刻意的**（哨兵取极小值，使首代必跑一轮；
//   取值 -1000000 只作"比任何真实代数都小"的哨兵，不参与任何计算）。
static int g_verify_last_gen = -1000000;

// 当前库去重择优
// 语义：验算只判数值等号 → 等价公式 = 同一类型组。每周期（随 VERIFY_LIB）对当前库 verified 公式
//   两两等号验证 → 等价组内保留 cost（render 长度）最低者，其余从当前库淘汰（历史库原样保留）。
//   正确性是入场券，组内效率最高者存活（知识动态性：被淘汰者历史库可重新验证找回）。
// 公式条目的 render / 是否 verified —— **统一走 verify_lib_parse_text**（收编）。
// 用法：先把**同一份**全文解析一次（调用方已有 orig 文本），再按索引取 —— 避免同文件读两遍。
static std::string formula_render_of(const std::vector<LibFormula>& parsed, size_t idx) {
    return idx < parsed.size() ? parsed[idx].render : std::string();
}
static bool formula_is_verified(const std::vector<LibFormula>& parsed, size_t idx) {
    return idx < parsed.size() && !parsed[idx].pending;
}
void verify_lib_dedup(int gen) {
    std::string cp = std::string(BRAIN_SAVE_DIR) + "/sig_math_lib.json";
    FILE* rf = fopen(cp.c_str(), "rb");
    if (!rf) return;
    fseek(rf, 0, SEEK_END); long sz = ftell(rf); fseek(rf, 0, SEEK_SET);
    if (sz <= 0) { fclose(rf); return; }
    std::string orig((size_t)sz, '\0'); size_t rr = fread(&orig[0], 1, (size_t)sz, rf); fclose(rf);
    if (rr != (size_t)sz) return;
    {   // 去重改写前整档校验——半损坏文件上直接做文本改写会造成二次损坏（校验不过 → armed 自愈·跳过改写）
        int _nv = 0;
        if (!math_payload_ok(orig, _nv)) {
            fprintf(stderr, "[dedup] 当前库损坏（哨兵不符·%zu 字节）- 跳过去重·cache recovery armed\n", orig.size());
            g_cache_guard_math.armed = true;
            if (!cache_guard_file_restore_from_src(g_cache_guard_math)) crash_note("MATH CORRUPT dedup-skip");
            return;
        }
    }
    // 切出 formulas 数组内全部对象
    size_t fb = 0, fe = 0;
    std::vector<std::string> objs;
    if (!json_slice(orig, fb, fe, &objs)) return;
    if (objs.size() < 2) return;
    int n = (int)objs.size();
    // 收集 verified 条目的 id/render —— 走**统一解析口径**（同一份全文解析一次，按索引取）
    std::vector<LibFormula> parsed;
    // 一致性守卫：解析**多于**切分 = 口径错位，宁可跳过也不静默错位；
    //   解析**少于**切分是正常的——解析器会跳过 render 为空的条目，此时按索引取到空 render，
    //   这类条目不参与等价分组 ⇒ 不能用 `!=` 把它当成异常整轮跳过。
    if (!verify_lib_parse_text(orig, parsed) || parsed.size() > (size_t)n) {
        fprintf(stderr, "[dedup] 解析与文本切分错位（parsed=%d objs=%d）- 跳过去重\n", (int)parsed.size(), n);
        return;
    }
    struct FItem { std::string render; int idx; bool verified; };
    std::vector<FItem> items;
    for (int i = 0; i < n; i++) {
        FItem it; it.idx = i; it.render = formula_render_of(parsed, (size_t)i);
        it.verified = formula_is_verified(parsed, (size_t)i);
        items.push_back(it);
    }
    // 等价分组（verified 之间两两等号·传递闭包用简单 flood：组标记数组）
    std::vector<int> grp(n, -1);
    int g = 0;
    for (int i = 0; i < n; i++) {
        if (!items[i].verified || grp[i] >= 0) continue;
        std::vector<int> stack{ i }; grp[i] = g;
        while (!stack.empty()) {
            int a = stack.back(); stack.pop_back();
            for (int b = 0; b < n; b++) {
                if (!items[b].verified || grp[b] >= 0) continue;
                // 逐采样点比较，任一点不等即退出
                bool eq = true;
                for (int s = 0; s < VERIFY_NP && eq; s++) {
                    double va = 0, vb = 0;   // 验算 double 域
                    if (!verify_lib_eval(items[a].render, VERIFY_XS[s], VERIFY_YS[s], va)) { eq = false; break; }
                    if (!verify_lib_eval(items[b].render, VERIFY_XS[s], VERIFY_YS[s], vb)) { eq = false; break; }
                    if (!verify_lib_eq(va, vb)) eq = false;
                }
                if (eq) { grp[b] = g; stack.push_back(b); }
            }
        }
        g++;
    }
    // 组内保留最短 render（verified 组）；同组非最短 verified 标记淘汰；pending 永不淘汰
    std::vector<bool> kill(n, false);
    for (int gi = 0; gi < g; gi++) {
        int best = -1;
        for (int i = 0; i < n; i++) if (grp[i] == gi) {
            if (best < 0 || items[i].render.size() < items[best].render.size()) best = i;
        }
        for (int i = 0; i < n; i++) if (grp[i] == gi && i != best) kill[i] = true;
    }
    int nkill = 0;
    for (int i = 0; i < n; i++) if (kill[i]) nkill++;
    if (nkill == 0) return;
    // 文本重组：保留非淘汰对象（含 pending/tree 逐字不动）
    std::string head = orig.substr(0, fb + 1);
    std::string tail = orig.substr(fe);
    std::string body;
    bool first = true;
    for (int i = 0; i < n; i++) {
        if (kill[i]) continue;
        if (!first) body += ",\n  ";
        first = false;
        body += objs[i];
    }
    std::string nl = head + "\n  " + body + "\n " + tail;
    mem_atomic_write("/sig_math_lib.json", nl);   // 原子写：防止写入中断窗口留下截断档
    fprintf(stderr, "[dedup] gen=%d 等价组=%d 淘汰=%d 条 → %s\n", gen, g, nkill, cp.c_str());
    math_cache_note(nl);   // 写点接缓存：去重同属当前库写点，不刷新缓存会触发覆盖检查软不一致误报
}

int verify_lib_run(int gen, int every) {   // 返回本轮验算命中数（回执口径：没跑/没基准/没候选 = 0）
    if (every > 0 && gen - g_verify_last_gen < every) return 0;
    g_verify_last_gen = gen;
    algo_mutate_round(gen);   // 公式库自我演化产批（淘汰制·产源先于验算——本周期子代即被本周期验算）
    verify_fill_points(gen);   // 采样点按代确定性随机（与 dedup 同周期同点）
    verify_lib_dedup(gen);   // 先去重择优（同周期·等价组保留最简）
    std::vector<LibFormula> cur, hist;
    if (!verify_lib_read(std::string(BRAIN_SAVE_DIR) + "/sig_math_lib.json", cur)) {
        // 读失败（缺失/空/损坏）= armed → 生态缓存链自愈（直恢优先·单位记忆次之），避免静默停摆
        fprintf(stderr, "[verify] 当前库缺失/损坏 - cache recovery armed\n");
        g_cache_guard_math.armed = true;
        g_cache_guard_math.fail_logged = false;
        if (!cache_guard_file_restore_from_src(g_cache_guard_math)) crash_note("MATH UNREADABLE armed");
        return 0;
    }
    std::vector<LibFormula> base;
    for (auto& f : cur) if (!f.pending) base.push_back(f);
    if (base.empty()) { fprintf(stderr, "[verify] 当前库无 verified 基准\n"); return 0; }
    // 候选批 = 候选区单文件 brain_ready/algo.json（本周期开头 algo_mutate_round 刚覆盖写过）
    {
        std::vector<LibFormula> hf;
        if (verify_lib_read(brain_ready_path("/algo.json"), hf))
            for (auto& f : hf) if (f.pending) hist.push_back(std::move(f));
    }
    if (hist.empty()) { fprintf(stderr, "[verify] 候选区无 pending 公式\n"); return 0; }
    // render 去重表（当前库已有 render）
    std::unordered_map<std::string, int> seen;
    for (auto& f : cur) seen[f.render] = 1;
    int passed = 0, failed = 0, merged = 0, multi = 0;
    std::vector<LibFormula> addv; std::vector<std::vector<std::string>> addr;
    for (auto& f : hist) {
        std::vector<std::string> refs;
        for (auto& b : base) {
            bool ok = true;
            for (int i = 0; i < VERIFY_NP && ok; i++) {
                double a = 0, bb = 0;   // 验算 double 域
                if (!verify_lib_eval(f.render, VERIFY_XS[i], VERIFY_YS[i], a)) { ok = false; break; }
                if (!verify_lib_eval(b.render, VERIFY_XS[i], VERIFY_YS[i], bb)) { ok = false; break; }
                if (!verify_lib_eq(a, bb)) ok = false;
            }
            if (ok) refs.push_back(b.id);
        }
        if (refs.empty()) { failed++; continue; }
        passed++; if (refs.size() > 1) multi++;
        if (seen.count(f.render)) { merged++; continue; }
        seen[f.render] = 1;
        addv.push_back(f); addr.push_back(refs);
    }
    fprintf(stderr, "[verify] gen=%d 基准=%d pending=%d 通过=%d(多命中%d) 未命中=%d 已存在=%d 新增=%d\n",
            gen, (int)base.size(), (int)hist.size(), passed, multi, failed, merged, (int)addv.size());
    if (addv.empty()) return passed;
    // 并入 = 对象切分式（与 dedup 同构：读文本→切对象→末尾插入→写回·不用 rfind(']')——tree 字段含 ] 会错位）
    std::string cp = std::string(BRAIN_SAVE_DIR) + "/sig_math_lib.json";
    FILE* rf = fopen(cp.c_str(), "rb");
    if (!rf) return passed;
    fseek(rf, 0, SEEK_END); long sz2 = ftell(rf); fseek(rf, 0, SEEK_SET);
    std::string orig((size_t)sz2, '\0'); size_t rr = fread(&orig[0], 1, (size_t)sz2, rf); fclose(rf);
    if (rr != (size_t)sz2) return passed;
    {   // 并入前整档校验（同上·防半损坏文件二次损坏）
        int _nv = 0;
        if (!math_payload_ok(orig, _nv)) {
            fprintf(stderr, "[verify] 并入前校验失败（哨兵不符·%zu 字节）- 跳过并入·cache recovery armed\n", orig.size());
            g_cache_guard_math.armed = true;
            if (!cache_guard_file_restore_from_src(g_cache_guard_math)) crash_note("MATH CORRUPT merge-skip");
            return passed;
        }
    }
    size_t fb = 0, fe = 0;
    std::vector<std::string> objs;
    if (!json_slice(orig, fb, fe, &objs)) return passed;
    std::string addj;
    char merge_ts[16];
    { time_t now = time(nullptr); strftime(merge_ts, sizeof merge_ts, "%Y-%m-%d", localtime(&now)); }
    for (size_t i = 0; i < addv.size(); i++) {
        if (!addj.empty()) addj += ",\n  ";
        std::string refj;
        for (size_t k = 0; k < addr[i].size(); k++) { if (k) refj += ","; refj += "\"" + json_esc(addr[i][k]) + "\""; }
        addj += "{\"id\": \"" + json_esc(addv[i].id) + "\", \"render\": \"" + json_esc(addv[i].render) + "\", \"semantic\": \"" +
                json_esc(addv[i].semantic) + "\", \"origin\": \"" + json_esc(addv[i].origin) + "\", \"verified_err\": 0.0, \"refs\": [" +
                refj + "], \"ts\": \"" + std::string(merge_ts) + "\"}";
    }
    std::string body;
    bool first = true;
    for (auto& o : objs) { if (!first) body += ",\n  "; first = false; body += o; }
    if (!objs.empty()) body += ",\n  ";
    body += addj;
    std::string nl = orig.substr(0, fb + 1) + "\n  " + body + "\n " + orig.substr(fe);
    mem_atomic_write("/sig_math_lib.json", nl);   // 原子写：防止写入中断留下截断档
    fprintf(stderr, "[verify] 已并入 %d 条 → %s\n", (int)addv.size(), cp.c_str());
    math_cache_note(nl);   // 写点接缓存
    return passed;
}

// 引擎自写规则文件（brain_rules_engine.json·按 id 替换/追加）
static int parse_rules_buf(const std::string& buf, std::vector<Rule>& out);   // 前向声明（定义于下方·load/自写共用）
static std::string engine_rules_path() {
    if (g_rules_path.size() > 5 && g_rules_path.compare(g_rules_path.size() - 5, 5, ".json") == 0)
        return g_rules_path.substr(0, g_rules_path.size() - 5) + "_engine.json";
    return g_rules_path + "_engine.json";
}
// 规则对象文本提取 id（"id" 键后的 JSON 字符串）
std::string rule_obj_id(const std::string& obj) {
    size_t p = obj.find("\"id\"");
    if (p == std::string::npos) return "";
    p = obj.find(':', p);
    if (p == std::string::npos) return "";
    // 跳过冒号后空白——自写设计的 JSON 格式不固定（紧凑/美化皆可）
    const char* q = obj.c_str() + p + 1;
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
    std::string out;
    if (!jstr(q, out)) return "";
    return out;
}
// 顶层对象切分（按 {} 深度·引号感知）
static void split_rule_objs(const std::string& inner, std::vector<std::string>& out) {
    out.clear();
    int depth = 0; bool in_str = false, esc = false;
    size_t start = std::string::npos;
    for (size_t i = 0; i < inner.size(); i++) {
        char c = inner[i];
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') { in_str = true; continue; }
        if (c == '{') { if (depth == 0) start = i; depth++; }
        else if (c == '}') {
            depth--;
            if (depth == 0 && start != std::string::npos) { out.push_back(inner.substr(start, i - start + 1)); start = std::string::npos; }
        }
    }
}
// 引擎自写规则落盘：按 id 替换/追加 → 写回 {"rules":[...]}·返回是否实际写入
bool engine_rule_write(const std::string& payload) {
    std::string ep = engine_rules_path();
    std::vector<std::string> objs;
    std::string buf;
    if (read_file_all(ep, buf)) {
        size_t a = buf.find('['), b = buf.rfind(']');
        if (a != std::string::npos && b != std::string::npos && b > a) split_rule_objs(buf.substr(a + 1, b - a - 1), objs);
    }
    std::string new_id = rule_obj_id(payload);
    if (new_id.empty()) { fprintf(stderr, "[selfwrite] 规则落盘失败：payload 无 id\n"); return false; }
    bool replaced = false;
    for (auto& o : objs) if (rule_obj_id(o) == new_id) { o = payload; replaced = true; break; }
    if (!replaced) objs.push_back(payload);
    std::string out = "{\n  \"rules\": [";
    for (size_t i = 0; i < objs.size(); i++) {
        if (i) out += ",";
        out += "\n    " + objs[i];
    }
    out += "\n  ]\n}\n";
    // 原子写（tmp+rename）——截断档会致下次 boot 降级
    if (!atomic_write_path(ep, out)) { fprintf(stderr, "[selfwrite] 规则落盘失败：%s 打不开\n", ep.c_str()); return false; }
    return true;
}
// 引擎自写规则合并加载（按 id 覆盖/追加·文件缺省静默）
static void merge_engine_rules() {
    std::string ep = engine_rules_path();
    std::string buf;
    if (read_file_all(ep, buf)) {
        std::vector<Rule> extra;
        int n = parse_rules_buf(buf, extra);
        if (n < 0) {
            fprintf(stderr, "[rules] engine rules 解析失败 - 忽略\n");
        } else {
            for (auto& er : extra) {
                bool replaced = false;
                for (auto& rr : g_rules) if (rr.id == er.id) { rr = std::move(er); replaced = true; break; }
                if (!replaced) g_rules.push_back(std::move(er));
            }
            fprintf(stderr, "[rules] +%d engine rules (total %d)\n", n, (int)g_rules.size());
        }
    }
    rule_eff_recalc();   // 全表重算规则效果签名——主装载与快照恢复两条路径都以本函数收尾（含 engine rules 缺文件路径），无条件保证签名与规则表一致
}

// 生态冗余缓存实现（槽结构 g_cache_guard_rule/g_cache_guard_prim 定义于文件头，多槽共用同一机制）

// fnv1a 数值核（fnv1a_hex 仅做十六进制包装；代码线共现 id 使用同一哈希核）
static uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
    return h;
}
std::string fnv1a_hex(const std::string& s) {
    char b[24]; snprintf(b, sizeof b, "%016llx", (unsigned long long)fnv1a64(s));
    return std::string(b);
}

// 代码线共现（同单位同代被执行的 EXPR 组合·认知层归纳原料）
// 零行为影响：只写 g_cooc_code；写点含并行上下文（des worker eval_expr·rules 并行段）——
// per-线程缓冲（tls 槽）零锁热路径·代末 flush 主线程全槽合并。
// 强度口径 STD_ADD(COOC_DELTA)。
// 衰减与门限同概念线：cooc_decay(g_cooc_code)（brain_core.cpp·每代）。
// **键就是文本对** cooc_key(sa,sb) ⇒ 不存在"id 查不到文本"这回事，
//   注册表 / 落盘 / 回收 / id↔text 反查 全部不需要。
static std::vector<std::vector<std::pair<uint32_t, std::string>>> g_cooc_code_pend_tls;   // per-线程缓冲（槽 0=串行主线程·1+ = 并行 worker·des 与 rules 分段复用零冲突——不同时执行）
static thread_local int g_note_tid = -1;   // 当前线程槽 id（worker 任务边界经 cooc_note_tid 设置·主线程 -1 → 槽 0）
void cooc_note_tid(int tid) { g_note_tid = tid; }
void cooc_pend_tls_reserve(int worker_n) {   // 启动单线程期预分配槽容量（init_thread_pool 调用）——运行期 worker 侧零扩容
    g_cooc_code_pend_tls.resize((size_t)worker_n + 1);
}
void cooc_code_note(const std::vector<Unit>& world, const Unit* u, const std::string& text) {
    if (!u) return;   // per_gen 语境无单位（防御·现存调用点 per_unit 必非空）
    int slot = g_note_tid < 0 ? 0 : g_note_tid;
    if ((size_t)slot >= g_cooc_code_pend_tls.size()) g_cooc_code_pend_tls.resize((size_t)slot + 1);   // 防御（预分配后正常运行永不触发）
    g_cooc_code_pend_tls[(size_t)slot].emplace_back((uint32_t)(u - world.data()), text);   // 索引代内唯一（name 可重）
}
static void cooc_code_flush() {
    std::vector<std::pair<uint32_t, std::string>> pend;
    for (auto& tls : g_cooc_code_pend_tls) {
        if (tls.empty()) continue;
        pend.insert(pend.end(), tls.begin(), tls.end());
        tls.clear();
    }
    if (pend.empty()) return;
    std::unordered_map<uint32_t, std::vector<std::string>> by_unit;
    for (auto& p : pend) by_unit[p.first].push_back(p.second);
    // 共现原料只收单元记忆的自产内容（包括原语执行产物与 L4 变异产物），排除固定文本来源。
    //   code_lib 装载 / inject / feed 等外部进食均不计入；自产内容（含原语片段）保留。
    //   fixed 集写点 = 装载/inject/feed（启动与 srv 持锁段），
    //   此处串行段只读，同 pool 的安全模型。
    for (auto& kv : by_unit) {
        auto& v = kv.second;
        std::sort(v.begin(), v.end()); v.erase(std::unique(v.begin(), v.end()), v.end());   // 同单位同文本多次执行记一次
        v.erase(std::remove_if(v.begin(), v.end(), [](const std::string& t) {
            const std::string body = (t.rfind("EXPR:", 0) == 0) ? t.substr(5) : t;
            return g_code_pool_fixed.find(body) != g_code_pool_fixed.end();
        }), v.end());   // 固定文本（code_lib/inject/feed 来源）不作原料；自产内容（原语片段/变异体）收
        for (size_t i = 0; i + 1 < v.size(); i++)
            for (size_t j = i + 1; j < v.size(); j++)
                g_cooc_code[cooc_key(v[i], v[j])] += STD_ADD(COOC_DELTA);   // 键规范化：小者在前
    }
}


// 解析规则 JSON 内容 → out；返回成功规则数，-1=结构失败（parse fail / 无 rules[]）
static int parse_rules_buf(const std::string& buf, std::vector<Rule>& out) {
    out.clear();
    const char* p = buf.c_str();
    fprintf(stderr, "[rules] parse start: %d bytes\n", (int)strlen(p));
    Json j = jparse(p, buf.c_str() + buf.size(), 0);
    fprintf(stderr, "[rules] parse done: t=%d pos=%d\n", (int)j.t, (int)strlen(p));
    if (j.t != Json::OBJ) { fprintf(stderr, "[rules] parse fail\n"); return -1; }
    const Json* rules = j.get("rules");
    if (!rules || rules->t != Json::ARR) { fprintf(stderr, "[rules] no rules[]\n"); return -1; }
    int n_ok = 0;
    for (auto& rj : rules->arr) {
        if (rj.t != Json::OBJ) continue;
        Rule r;
        const Json* id = rj.get("id");
        if (id && id->t == Json::STR) r.id = id->str;
        const Json* desc = rj.get("desc");
        if (desc && desc->t == Json::STR) r.desc = desc->str;
        const Json* scope = rj.get("scope");
        if (scope && scope->t == Json::STR) r.per_unit = (scope->str == "per_unit");
        const Json* steps = rj.get("steps");
        if (!steps || steps->t != Json::ARR) {
            fprintf(stderr, "[rules] rule [%s] no steps[] - skip\n", r.id.c_str());
            load_report_add("rule", r.id, "no steps[]");   // 装载感知与失败分支同块（审计注入点纪律）
            continue;
        }
        bool ok = true;
        for (auto& sj : steps->arr) {
            RuleStep s;
            const Json* op = sj.get("op");
            if (!op || op->t != Json::STR) { ok = false; break; }
            s.op = op->str;
            // 原语定义校验（op → primitives.json key·字段 schema）
            // 未知 op / 字段未声明于原语 params / 字段类型不符 → 拒绝该规则条目并记录日志（明确拒绝，不静默忽略）
            {
                const PrimDef* pd = prim_find(s.op);
                if (!pd) {
                    fprintf(stderr, "[rules] rule [%s] op '%s' 无原语定义 - skip\n", r.id.c_str(), s.op.c_str());
                    load_report_add("rule", r.id, "op 无原语定义: " + s.op);
                    ok = false; break;
                }
                s.run_mode = pd->run_mode; s.run_every = pd->run_every;   // 执行时态拷入 step（声明即调度·rules_apply 路由判据·规则文件不重复声明）
                bool _sfail = false;
                for (auto& kv : sj.obj) {
                    if (kv.first == "op") continue;
                    if (kv.first == "out") continue;   // 通用字段：接原语返回值，不进原语 params 校验
                    char ft = step_field_type(kv.first);
                    char pt = pd->param_type(kv.first);
                    if (!ft || !pt) {
                        fprintf(stderr, "[rules] rule [%s] op=%s 字段 '%s' 未声明于原语 params - skip\n", r.id.c_str(), s.op.c_str(), kv.first.c_str());
                        load_report_add("rule", r.id, "字段未声明: " + s.op + "." + kv.first);
                        _sfail = true; break;
                    }
                    bool t_ok = (ft == 'n') ? (kv.second.t == Json::NUM) : (ft == 'a') ? (kv.second.t == Json::ARR) : (kv.second.t == Json::STR);
                    if (!t_ok || pt != ft) {
                        fprintf(stderr, "[rules] rule [%s] op=%s 字段 '%s' 类型不符（schema=%c 实际=%c）- skip\n", r.id.c_str(), s.op.c_str(), kv.first.c_str(), pt, kv.second.t == Json::NUM ? 'n' : kv.second.t == Json::ARR ? 'a' : 's');
                        load_report_add("rule", r.id, "字段类型不符: " + s.op + "." + kv.first);   // 同步登记装载报告
                        _sfail = true; break;
                    }
                }
                if (_sfail) { ok = false; break; }
            }
            const Json* v;
            if ((v = sj.get("concept")) && v->t == Json::STR) s.concept_name = v->str;
            if ((v = sj.get("val")) && v->t == Json::NUM) s.val = (float)v->num;
            if ((v = sj.get("decay")) && v->t == Json::NUM) s.decay = (float)v->num;
            if ((v = sj.get("ratio")) && v->t == Json::NUM) s.ratio = (float)v->num;
            if ((v = sj.get("coef")) && v->t == Json::NUM) s.coef = (float)v->num;
            if ((v = sj.get("cap")) && v->t == Json::NUM) s.cap = (float)v->num;
            if ((v = sj.get("every")) && v->t == Json::NUM) s.every = (int)v->num;
            if ((v = sj.get("out")) && v->t == Json::STR) s.out = v->str;   // 通用：接原语返回值写到哪个变量
            if ((v = sj.get("var")) && v->t == Json::STR) s.var = v->str;
            if ((v = sj.get("target")) && v->t == Json::STR) s.target = v->str;
            if ((v = sj.get("boost_var")) && v->t == Json::STR) s.boost_var = v->str;
            if ((v = sj.get("skel_file")) && v->t == Json::STR) s.skel_file = v->str;   // SKEL_GEN 声明槽
            if ((v = sj.get("skel_text")) && v->t == Json::STR) s.skel_text = v->str;
            if ((v = sj.get("concepts")) && v->t == Json::ARR)
                for (auto& cv : v->arr) if (cv.t == Json::STR) s.concepts.push_back(cv.str);
            if ((v = sj.get("source")) && v->t == Json::ARR)
                for (auto& cv : v->arr) if (cv.t == Json::STR) s.source.push_back(cv.str);
            const Json* e;
            if ((e = sj.get("val_expr")) && e->t == Json::STR && !parse_expr(e->str, s.val_expr)) { fprintf(stderr, "[rules] [%s] val_expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((e = sj.get("prob")) && e->t == Json::STR && !parse_expr(e->str, s.prob)) { fprintf(stderr, "[rules] [%s] prob expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((e = sj.get("cond")) && e->t == Json::STR && !parse_expr(e->str, s.cond)) { fprintf(stderr, "[rules] [%s] cond expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((e = sj.get("base")) && e->t == Json::STR && !parse_expr(e->str, s.base)) { fprintf(stderr, "[rules] [%s] base expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((e = sj.get("gain")) && e->t == Json::STR && !parse_expr(e->str, s.gain)) { fprintf(stderr, "[rules] [%s] gain expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((e = sj.get("scale")) && e->t == Json::STR && !parse_expr(e->str, s.scale)) { fprintf(stderr, "[rules] [%s] scale expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((v = sj.get("radius")) && v->t == Json::NUM) s.radius = (float)v->num;
            if ((e = sj.get("rate")) && e->t == Json::STR && !parse_expr(e->str, s.rate)) { fprintf(stderr, "[rules] [%s] rate expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((e = sj.get("threshold")) && e->t == Json::STR && !parse_expr(e->str, s.threshold)) { fprintf(stderr, "[rules] [%s] threshold expr fail: %s\n", r.id.c_str(), e->str.c_str()); ok = false; break; }
            if ((v = sj.get("trig_out")) && v->t == Json::STR) s.trig_out = v->str;
            s.conc_ids.assign(s.concepts.size(), -1);
            s.src_ids.assign(s.source.size(), -1);
            auto _is_unit_var = [](const std::string& sv) {
                if (sv.empty()) return false;
                if (sv[0] == '$') return true;
                if (sv == "ALIVE") return false;
                return find_param(sv.c_str()) == nullptr;
            };
            auto _has_unit_var = [&](const std::vector<Tok>& toks) {
                for (auto& _t : toks) if (_t.t == Tok::VAR && _is_unit_var(_t.var)) return true;
                return false;
            };
            s.unit_dependent = _has_unit_var(s.prob) || _has_unit_var(s.cond) || _has_unit_var(s.base) || _has_unit_var(s.gain);
// 原语算子序列编译（按本 step 参数绑定）·无算子序列 = 原语未实现 → 拒绝该规则条目
            {
                const PrimDef* pd2 = prim_find(s.op);
                if (pd2) {
                    s.pre_rules = pd2->pre_rules;   // phase 锚点继承（pre_rules 组件 → pre_rules 执行点）
                    if (pd2->steps.empty()) {
                        fprintf(stderr, "[rules] rule [%s] op=%s 无算子序列（原语未实现）- skip\n", r.id.c_str(), s.op.c_str());
                        load_report_add("rule", r.id, "原语未实现: " + s.op);
                        ok = false; break;
                    }
                    std::string verr;
                    if (!vm_compile(*pd2, s, s.vms, s.ret_vm, verr)) {
                        fprintf(stderr, "[rules] rule [%s] op=%s VM 编译失败: %s - skip\n", r.id.c_str(), s.op.c_str(), verr.c_str());
                        load_report_add("rule", r.id, "VM 编译失败: " + s.op + " " + verr);   // 同步登记装载报告
                        ok = false; break;
                    }
                    s.eff = 0;   // 步骤效果签名 = 展开后算子序列聚合（vms 是真实执行体）
                    for (auto& vm : s.vms) s.eff |= vm_op_effects(vm.op);
                }
            }
            if (s.eff == 0) {   // 算子直书步骤（无 vms）——按算子表效果
                auto _oit = g_vm_ops.find(s.op);
                s.eff = _oit != g_vm_ops.end() ? vm_op_effects(_oit->second) : EFF_CALL_DYN;
            }
            r.steps.push_back(s);
        }
        if (!ok) {
            fprintf(stderr, "[rules] rule [%s] parse fail - skip\n", r.id.c_str());
            load_report_add("rule", r.id, "parse fail");
            continue;
        }
        out.push_back(r);
        n_ok++;
    }
    return n_ok;
}

// 生态缓存写入：payload 冗余 3 份到稳定载体（等级高优先·lv6/7 豁免寿终+豁免裁剪·同级记忆少=驱逐风险低）
// 各缓存槽共用（同一套存储逻辑参数化）
static void cache_guard_store(CacheGuardCache& ec, std::vector<Unit>& world, int gen) {
    ec.dirty = false;
    if (ec.src.empty()) return;
    uint32_t cid = intern_read(ec.cid);
    if (cid == INVALID_ID) cid = intern(ec.cid);
    std::string payload = ec.src + "\n#CK=" + fnv1a_hex(ec.src);
    std::vector<Unit*> cands;
    for (auto& u : world) if (u.alive) cands.push_back(&u);
    std::sort(cands.begin(), cands.end(), [](Unit* a, Unit* b) {
        if (a->level != b->level) return a->level > b->level;
        return a->world_mem.size() < b->world_mem.size();
    });
    int n_written = 0;
    for (size_t i = 0; i < cands.size() && n_written < 3; i++) {
        Unit& u = *cands[i];
        auto it = u.wmem_idx.find(cid);
        if (it != u.wmem_idx.end() && !it->second.empty()) {
            Mem& m = u.world_mem[it->second[0]];
            m.text = payload; m.val = 1.0f; m.gen = gen; m.decay = 1.0f; m.log_decay = 0.0f;
        } else {
            Mem m; m.type = "knowledge"; m.who = cid; m.val = 1.0f; m.gen = gen; m.decay = 1.0f; m.log_decay = 0.0f;
            m.text = payload;
            wmem_add(u, m, gen, true, true);
        }
        n_written++;
    }
    fprintf(stderr, "[%s] cache stored x%d (%d bytes)\n", ec.tag, n_written, (int)payload.size());
    if (n_written == 0) ec.dirty = true;   // 无存活单位（生态灭绝）→ 下次再试
}

// 生态缓存恢复：扫存活单位·CK 验证 → apply（校验+生效）·成功即收
// 仅成功解除武装——失败保持 armed（由 cache_guard_maintain 按 256 代节流重试）·失败日志只打状态跃迁
// 成功置 dirty（同代重散布·恢复内容回流生态）+ src 写回（store 依赖·load 失败路径 src 为空否则重散布被吞）
static bool cache_guard_recover(CacheGuardCache& ec, std::vector<Unit>& world, CacheGuardApplyFn apply) {
    uint32_t cid = intern_read(ec.cid);
    if (cid == INVALID_ID) return false;
    // 文件权威：恢复前先读现行文件——文件可装载 = 文件权威（用文件内容装表，不用缓存快照；快照随之刷新重散布）；
    // 文件确实损坏/缺失才走单位记忆快照恢复，避免外部编辑的新规则/新原语被缓存快照整表替换。
    {
        const CacheGuardSlotReg* reg = nullptr;
        for (auto& r : cache_guard_registry()) if (r.ec == &ec) { reg = &r; break; }
        if (reg && reg->relpath) {
            std::string raw = mem_read(reg->relpath);
            if (!raw.empty()) {
                int n_file = 0;
                if (apply(ec, raw, n_file)) {
                    ec.src = raw; ec.armed = false; ec.fail_logged = false;
                    ec.dirty = true; ec.last_n = n_file;
                    g_advlib_pending = true;
                    fprintf(stderr, "[%s] 文件权威：现行文件可装载 %d 项 · 快照已刷新（不替换）\n", ec.tag, n_file);
                    cache_guard_flush_advlib();
                    return true;
                }
                fprintf(stderr, "[%s] 文件验证失败（不可装载）- 走快照恢复\n", ec.tag);
            }
        }
    }
    for (auto& u : world) if (u.alive) {
        auto it = u.wmem_idx.find(cid);
        if (it == u.wmem_idx.end() || it->second.empty()) continue;
        const Mem& m = u.world_mem[it->second[0]];
        std::string txt = m.text;
        size_t ck = txt.rfind("\n#CK=");
        if (ck == std::string::npos) continue;
        std::string payload = txt.substr(0, ck);
        std::string sum = txt.substr(ck + 5);
        if (fnv1a_hex(payload) != sum) { fprintf(stderr, "[%s] cache CKSUM MISMATCH at %s - ignore\n", ec.tag, u.name.c_str()); continue; }
        int n = 0;
        if (!apply(ec, payload, n)) { fprintf(stderr, "[%s] cache content invalid at %s - ignore\n", ec.tag, u.name.c_str()); continue; }
        ec.src = payload;            // 恢复文本写回缓存源（store 重散布依赖）
        ec.armed = false;            // 仅成功解除武装
        ec.fail_logged = false;      // 新周期·失败日志复位
        ec.dirty = true;             // 恢复内容回流生态（同代 rules_apply 重散布·防单点载体）
        ec.last_n = n;               // 恢复后条目数（= 基线）
        cache_guard_rewrite_cfg_file(ec);     // cfg 槽磁盘回写（单位记忆恢复路径）
        g_advlib_pending = true;     // src 变更待刷记忆库
            fprintf(stderr, "[%s] RECOVERED %d %s from unit memory (%s)%s\n", ec.tag, n, ec.noun, u.name.c_str(),
                n == 0 ? " - WARN: 空缓存（文件本应为空？）" : "");   // n=0 明示
        cache_guard_flush_advlib();          // 恢复改变缓存内容 → 记忆库同步（事件驱动）
        return true;
    }
    if (!ec.fail_logged) {
        fprintf(stderr, "[%s] recover fail - no valid %s cache in population\n", ec.tag, ec.noun);
        ec.fail_logged = true;   // 本武装周期只报一次（持续失败静默·状态跃迁纪律）
    }
    return false;
}

// 代级维护入口（rules_apply 开头调用·先恢复后写入——恢复成功置 dirty 需同代落地）
static void cache_guard_maintain(CacheGuardCache& ec, std::vector<Unit>& world, int gen, CacheGuardApplyFn apply) {
    if (ec.armed && gen >= ec.next_try_gen) {
        ec.next_try_gen = gen + (int)STD_CMP(ECO_RETRY_GENS);
        cache_guard_recover(ec, world, apply);
    }
    if (ec.dirty) cache_guard_store(ec, world, gen);
}

// 各槽 apply（校验 + 生效·供 cache_guard_recover/cache_guard_advlib_ingest 调用）
// 规则槽：解析成功（含 0 条·空规则数组合法）→ 装表 + 引擎自写规则合并 + 执行概念池重建
static bool cache_guard_apply_rule(const CacheGuardCache& /*ec*/, const std::string& payload, int& n) {
    std::vector<Rule> tmp;
    n = parse_rules_buf(payload, tmp);
    if (n < 0) return false;
    g_rules = std::move(tmp);
    merge_engine_rules();   // 恢复后补载引擎自写规则
    rebuild_exec_concepts();
    return true;
}
// 原语槽：结构校验+装表 → 触发规则重校验（启动时可能以降级原语表解析过规则·必须纠正）
static bool cache_guard_apply_prim(const CacheGuardCache& /*ec*/, const std::string& payload, int& n) {
    int nb = 0;
    if (!prim_install_buf(payload, n, nb)) return false;
    if (!g_rules_path.empty()) load_rules(g_rules_path);   // 新原语表下规则按新 schema 重校验
    return true;
}


// 收编/验算槽 apply：文件型库无内存表——"安装" = 哨兵校验 + 原子落盘恢复（自举/单位层恢复共用）
static bool cache_guard_apply_dec(const CacheGuardCache& /*ec*/, const std::string& payload, int& n) {
    if (!dec_payload_ok(payload, n)) return false;
    mem_atomic_write("/dec_lib.json", payload);
    return true;
}
static bool cache_guard_apply_math(const CacheGuardCache& /*ec*/, const std::string& payload, int& n) {
    if (!math_payload_ok(payload, n)) return false;
    mem_atomic_write("/sig_math_lib.json", payload);
    return true;
}

// 缓存进记忆库：adv_lib.json caches 段
// 语义：缓存自带记忆跨进程——槽载荷随记忆库（adv_lib.json·引擎既有跨进程知识库）持久化；
//   启动时 armed 槽直接从记忆库自举（配置文件只是副本·损坏/缺失不再影响启动）；单位记忆恢复降为第二层
// 注册表化：4 槽（prim→rule→dec→math·依赖序）——save_memory_lib/ingest/deviation/cache_guard_maintain 全走注册表
static const CacheGuardSlotReg g_cache_guard_slots[] = {
    {&g_cache_guard_prim, cache_guard_apply_prim, cfg_payload_ok,  "/primitives.json",  "缺失:原语"},
    {&g_cache_guard_rule, cache_guard_apply_rule, cfg_payload_ok,  "/brain_rules.json", "缺失:规则"},
    {&g_cache_guard_dec,  cache_guard_apply_dec,  dec_payload_ok,  "/dec_lib.json",     "缺失:dec_lib"},
    {&g_cache_guard_math, cache_guard_apply_math, math_payload_ok, "/sig_math_lib.json",    "缺失:sig_math_lib"},
};
const std::vector<CacheGuardSlotReg>& cache_guard_registry() {
    static const std::vector<CacheGuardSlotReg> v(g_cache_guard_slots, g_cache_guard_slots + (sizeof(g_cache_guard_slots) / sizeof(g_cache_guard_slots[0])));
    return v;
}
static CacheGuardCache* cache_guard_slot_by_cid(const std::string& cid_name) {
    for (auto& r : cache_guard_registry()) if (cid_name == r.ec->cid) return r.ec;
    return nullptr;
}
static CacheGuardApplyFn cache_guard_apply_of(const CacheGuardCache& ec) {
    for (auto& r : cache_guard_registry()) if (r.ec == &ec) return r.apply;
    return nullptr;
}
void cache_guard_advlib_note_loaded() { g_advlib_ready = true; }
// 事件驱动 flush：任一槽 src 变更（load_* 成功/cache_guard_recover/自举）后调用·无变更零成本·启动顺序门控
// 只清 g_advlib_pending——绝不动 ec.dirty（那是载体 store 的待办·flush 吞掉会中断重散布）
void cache_guard_flush_advlib() {
    if (!g_advlib_ready || !g_advlib_pending) return;
    g_advlib_pending = false;
    if (!save_memory_lib())
        fprintf(stderr, "[advlib] 缓存刷盘失败：变更只在本进程内存（下次启动可能回退旧缓存）\n");
}
// 启动自举：armed 槽从记忆库 caches 段生效（CK 验证 → apply → 状态同恢复成功·下代重散布载体）
void cache_guard_advlib_ingest(const std::string& cid_name, const std::string& text, const std::string& ck) {
    CacheGuardCache* ec = cache_guard_slot_by_cid(cid_name);
    if (!ec) return;
    if (!ec->armed) return;              // 配置文件健康已加载 → 记忆库缓存只是待刷新副本
    if (fnv1a_hex(text) != ck) { fprintf(stderr, "[%s] advlib caches CKSUM MISMATCH - ignore\n", ec->tag); return; }
    int n = 0;
    if (!cache_guard_apply_of(*ec)(*ec, text, n)) { fprintf(stderr, "[%s] advlib caches content invalid - ignore\n", ec->tag); return; }
    ec->src = text;
    ec->armed = false;
    ec->fail_logged = false;
    ec->dirty = true;
    ec->last_n = n;                  // 自举后条目数（= 基线）
    cache_guard_rewrite_cfg_file(*ec);       // cfg 槽磁盘回写（记忆库自举路径）
    g_advlib_pending = true;   // 自举内容待刷记忆库（下次 flush 落盘）
    fprintf(stderr, "[%s] advlib 自举: %d %s\n", ec->tag, n, ec->noun);
}
// 记忆库基线登记（load_adv_lib 解析 caches 段时无条件调用·armed 与否都要记——目标参照）
void cache_guard_advlib_note_baseline(const std::string& cid_name, int n) {
    CacheGuardCache* ec = cache_guard_slot_by_cid(cid_name);
    if (ec) ec->baseline_n = n;
}
// 启动缺失检测（目标参照对照·非破坏）——文件健康装载但条目 < 记忆库基线 = 文件是降级副本
// 返回偏差描述（空 = 一致）·调用点：load_adv_lib 末尾（flush 前——flush 会更新 caches 基线·须先对照）
std::string cache_guard_deviation_report() {
    std::string out;
    for (auto& r : cache_guard_registry()) {                 // 覆盖注册表全部槽（含 dec/math）统一做缺失检测
        CacheGuardCache* ec = r.ec;
        if (ec->armed) continue;                       // 已走恢复链·不算偏差
        if (ec->baseline_n <= 0 || ec->last_n <= 0) continue;   // 无基线或本 boot 未装载
        if (ec->last_n < ec->baseline_n) {
            if (!out.empty()) out += ";";
            out += std::string(ec->tag) + " " + std::to_string(ec->last_n) + "<" + std::to_string(ec->baseline_n);
        }
    }
    return out;
}

// 收编/验算库 boot 校验 + 覆盖清单检查
// boot 探针：dec/math 无 loader——启动校验（健康=缓存刷新·缺失/损坏=armed→load_adv_lib caches 段自举）
void cache_guard_boot_probe_file_libs() {
    for (auto& r : cache_guard_registry()) {
        if (r.ec == &g_cache_guard_rule || r.ec == &g_cache_guard_prim) continue;   // 两槽由各自 loader 武装
        CacheGuardCache* ec = r.ec;
        std::string raw = mem_read(r.relpath);
        int n = 0;
        if (!raw.empty() && r.validate(raw, n)) {
            if (ec->src != raw) { ec->src = raw; ec->dirty = true; g_advlib_pending = true; }   // 缓存刷新（防每次 boot 重写）
            ec->armed = false; ec->last_n = n; ec->fail_logged = false;
            fprintf(stderr, "[%s] boot 校验 OK（%zu 字节·%d 条）\n", ec->tag, raw.size(), n);
        } else {
            // 缺失/损坏 = 武装：随后 load_adv_lib caches 段 ingest 自举（有缓存恢复·无则静默等首轮写点解除）
            ec->armed = true; ec->dirty = false; ec->last_n = 0;
            ec->fail_logged = !raw.empty();   // 缺失且无缓存将静默（首轮 collect/verify 创建文件并解除武装）
            fprintf(stderr, "[%s] boot %s（%zu 字节）- cache recovery armed\n", ec->tag,
                    raw.empty() ? "文件缺失" : "损坏", raw.size());
        }
    }
}
// 覆盖告警注入（缺失:XX 概念沉淀生态·固定名族·原地刷新防堆积·上限 200 新写对齐广播纪律）
static void cov_inject_concept(std::vector<Unit>& world, int gen, const WorldInfo& wi, const char* name) {
    uint32_t cid = intern(name);
    int n_new = 0;
    for (auto& u : world) {
        if (!u.alive) continue;
        auto it = u.wmem_idx.find(cid);
        if (it != u.wmem_idx.end() && !it->second.empty()) {
            Mem& m = u.world_mem[it->second[0]];
            m.val = 1.0f; m.gen = gen; m.decay = STD_MUL(GROW_KNOW_DECAY); m.log_decay = std::log(STD_MUL(GROW_KNOW_DECAY));
        } else {
            if (n_new >= 200) break;
            remember(u, "knowledge", name, 1.0f, STD_MUL(GROW_KNOW_DECAY), false, 0, 0, "", 0, gen, wi);
            n_new++;
        }
    }
}
// 覆盖清单检查（显式注册表×缓存覆盖×全文对照·周期与相位由任务编排器声明表调度·引擎直报 + 注入·只报不修）
// 三态：未覆盖（文件在·槽无缓存）·硬损坏（文件坏·有缓存→armed 自愈·无缓存→报）·软不一致（文件健康但 ≠ 缓存→报·含外部改动或版本控制切换）
static void cache_guard_coverage_check(std::vector<Unit>& world, int gen, const WorldInfo& wi) {
    std::string alarm;
    for (auto& r : cache_guard_registry()) {
        CacheGuardCache* ec = r.ec;
        std::string raw = mem_read(r.relpath);
        if (raw.empty()) continue;                     // 缺失：恢复链自动处理（armed/直恢/首轮创建）·不报
        int n = 0;
        if (!r.validate(raw, n)) {
            if (!ec->src.empty()) {                    // 有缓存 → 武装自愈（cache_guard_maintain 下代恢复）
                ec->armed = true;
                fprintf(stderr, "[%s] 覆盖检查: 文件损坏 - armed 自愈\n", ec->tag);
            } else {
                alarm += std::string(" ") + ec->tag + "=硬损坏且无缓存(只报)";
            }
            continue;
        }
        if (ec->src.empty()) {                         // 未覆盖（文件在·无缓存——注册表内库必有缓存·此态=异常）
            alarm += std::string(" ") + ec->tag + "=未覆盖(无缓存)";
            cov_inject_concept(world, gen, wi, r.cov_concept);
            continue;
        }
        if (raw != ec->src) {                          // 软不一致（外部改动/版本控制切换/写后崩溃窗口——只报不覆盖）
            alarm += std::string(" ") + ec->tag + "=软不一致(文件≠缓存·只报)";
            cov_inject_concept(world, gen, wi, r.cov_concept);
        }
    }
    if (alarm.empty()) return;
    // L1 见证统计（规则 cov_l1_witness 沉淀固定标记概念 缺失:覆盖·引擎交叉验证当前清单后才报·陈旧记忆不触发）
    uint32_t wcid = intern_read("缺失:覆盖");
    int witnesses = 0;
    if (wcid != INVALID_ID)
        for (auto& u : world) if (u.alive) {
            auto it = u.wmem_idx.find(wcid);
            if (it != u.wmem_idx.end() && !it->second.empty()) witnesses++;
        }
    std::string line = "COV gen=" + std::to_string(gen) + ":" + alarm +
                       (witnesses ? " L1见证=" + std::to_string(witnesses) : " L1见证=0");
    fprintf(stderr, "[cov] %s\n", line.c_str());
    crash_note(line);
}

// 规则表加载（brain_rules.json + brain_rules_engine.json·热重载复用）
// 执行=消化：吃代码不直接给能量——代码被 EXEC_MEM 执行才发放
// 吃代码挂载记忆时打标签（从规则表 EXEC_MEM 的 concept 池随机选）→ 标签匹配才可被执行 → 才有能量
// 因果闭环：食物(代码)→入胃(挂载)→消化(EXEC_MEM 执行)→能量；不执行=白吃=无能量
std::vector<uint32_t> g_exec_concepts;
// 决策代码下沉：
// 单位 code:decision EXPR 记忆直接调制放电净信号——discharge 决策点（brain_core.cpp 钩子）
// 并行段纯读（只读 world_mem + 冻结 intern 表）·统计原子
// 环境变量：ENERGY/METAB/SIG（放电信号）·ALIVE 在并行段不可 O(n) 数活体 → 语义退化为 0（决策种子勿依赖）
static constexpr int DEC_RING_N = 64;
static char g_dec_ring[DEC_RING_N][L4_EXPR_MAX + 1];
static std::atomic<int> g_dec_ring_seq{0};

// 决策代码下沉的采样环（无开关：不设常设开关）
// 钩子：单位 code:decision EXPR 记忆 → 调制放电净信号（brain_core.cpp discharge 决策点调用·并行段纯读·零 RNG）
// 收编采样：执行成功的代码内容入环（撕裂内容由 dec_body_ok 语法校验滤除·代末串行 flush）
static void dec_ring_note(const char* body, size_t len) {
    if (len > (size_t)L4_EXPR_MAX) len = (size_t)L4_EXPR_MAX;
    int seq = g_dec_ring_seq.fetch_add(1, std::memory_order_relaxed);
    char* slot = g_dec_ring[seq & (DEC_RING_N - 1)];
    memcpy(slot, body, len);
    slot[len] = '\0';
}
float unit_decide_mod(Unit& u, int gen, float sig) {
    uint32_t cid = intern_read("code:decision");
    if (cid == INVALID_ID) return 0.0f;
    // 决策代码从独立载体 code_mem 读取（单权重，无需扫描概念记忆）
    // 确定性轮换（反位置垄断）：收集全部匹配 → 起点 gen % n（零状态·每代轮换一条）
    std::vector<const CodeMem*> hits;
    for (auto& cm : u.code_mem) if (cm.tag == cid) hits.push_back(&cm);
    if (hits.empty()) return 0.0f;
    const CodeMem& m = *hits[gen % (int)hits.size()];
    // 决策通道解析缓存（共用助手 expr_toks_cached·零拷贝指针）
    const std::vector<Tok>* _ptoks = expr_toks_cached(m.text);
    if (!_ptoks || _ptoks->empty()) return 0.0f;
    const std::vector<Tok>& toks = *_ptoks;
    RuleEnv env;
    env.u = &u; env.gen = gen;   // $概念读数上下文（decide 通道·单位级）
    env.vars.set("ENERGY", u.energy);
    env.vars.set("METAB", u.metab);
    env.vars.set("SIG", sig);
    {   // 学习环痕迹注入（code:exp = 独立载体条数·单权重语义）
        float _ws = 0.0f;
        uint32_t _exp_cid = intern_read("code:exp");
        for (auto& cm : u.code_mem) if (cm.tag == _exp_cid) _ws += 1.0f;
        env.vars.set("exp", _ws);
    }
    float vv = eval_toks(toks, env);
    dec_ring_note(m.text.c_str() + 5, m.text.size() - 5);
    float mod = vv - 0.5f;   // 数学常量：中心化（值域中点）
    if (mod > 1.0f) mod = 1.0f; else if (mod < -1.0f) mod = -1.0f;
    return mod;
}

// 决策代码收编：
// 定位：收编=记忆不是选择——被执行且宿主存活的 code:decision 代码沉淀 dec_lib.json（只增+履历）
// 采样：并行段原子环（64 槽×L4_EXPR_MAX+1 静态——撕裂内容由收编语法校验滤除）·代末串行 flush
// 持久化：mem_atomic_write（brain_saves/dec_lib.json·tmp+rename 原子写·跨进程持久）
// 周期：任务编排器声明表调度（代末 rules_apply 尾部调用·只读生态零行为影响）
static std::unordered_map<std::string, int> g_declib_pending;   // 本收编周期：render → 执行次数
static bool dec_body_ok(const std::string& body) {
    if (body.empty() || body.size() > (size_t)L4_EXPR_MAX) return false;
    std::vector<Tok> toks;
    return parse_expr(body, toks) && !toks.empty();   // 执行同款解析器校验（撕裂/非法滤除）
}
void dec_lib_collect(std::vector<Unit>& world, int gen) {
    // 1) 环 → pending 去重计数（代末串行·环内容 = 本代尾部采样）
    int base = g_dec_ring_seq.load(std::memory_order_relaxed) - DEC_RING_N;
    if (base < 0) base = 0;
    for (int i = base; i < base + DEC_RING_N; i++) {
        const char* slot = g_dec_ring[i & (DEC_RING_N - 1)];
        if (!slot[0]) continue;
        std::string body(slot);
        if (!dec_body_ok(body)) continue;
        g_declib_pending[body]++;
    }
    if (g_declib_pending.empty()) return;
    // 2) 读现有库（verify 同款周期重读——免启动加载点）
    struct LibE { std::string render; int first_gen = 0, last_seen_gen = 0, exec_count = 0; };
    std::vector<LibE> lib;
    std::unordered_map<std::string, size_t> lib_idx;
    std::string raw = mem_read("/dec_lib.json");
    if (raw.empty()) {
        // 文件缺失/0 字节——有槽缓存则重建（误删/截断恢复）·无缓存 = 全新首轮（正常创建）
        if (!g_cache_guard_dec.src.empty()) {
            mem_atomic_write("/dec_lib.json", g_cache_guard_dec.src);
            raw = g_cache_guard_dec.src;
            fprintf(stderr, "[dec-lib] gen=%d 文件缺失 - 从槽缓存重建 %zu 字节\n", gen, g_cache_guard_dec.src.size());
        }
    } else {
        int _nv = 0;
        if (!dec_payload_ok(raw, _nv)) {
            // 判损（硬）+ 禁空写：损坏文件不得被"修好"成空/半结构——先自举再合并
            fprintf(stderr, "[dec-lib] gen=%d 库文件损坏（哨兵不符·%zu 字节）- 自举尝试中\n", gen, raw.size());
            g_cache_guard_dec.armed = true;
            crash_note("DECLIB CORRUPT armed");
            if (!cache_guard_file_restore_from_src(g_cache_guard_dec) && !cache_guard_recover(g_cache_guard_dec, world, cache_guard_apply_dec)) {
                fprintf(stderr, "[dec-lib] 自举失败（无有效缓存）- 跳过本轮合并·保留损坏文件待重启自举\n");
                g_declib_pending.clear();
                return;
            }
            raw = mem_read("/dec_lib.json");
            fprintf(stderr, "[dec-lib] 自举成功·继续本轮合并（%zu 字节）\n", raw.size());
        }
    }
    if (!raw.empty()) {
        Json j = jparse(raw);
        if (j.t == Json::OBJ) {
            const Json* es = j.get("entries");
            if (es && es->t == Json::ARR) {
                for (auto& e : es->arr) {
                    if (e.t != Json::OBJ) continue;
                    LibE x;
                    const Json* r = e.get("render");
                    const Json* fg = e.get("first_gen");
                    const Json* lg = e.get("last_seen_gen");
                    const Json* ec = e.get("exec_count");
                    if (!r || r->t != Json::STR) continue;
                    x.render = r->str;
                    if (fg && fg->t == Json::NUM) x.first_gen = (int)fg->num;
                    if (lg && lg->t == Json::NUM) x.last_seen_gen = (int)lg->num;
                    if (ec && ec->t == Json::NUM) x.exec_count = (int)ec->num;
                    lib_idx[x.render] = lib.size();
                    lib.push_back(std::move(x));
                }
            }
        }
    }
    // 3) merge（只增·更新履历）
    int added = 0;
    for (auto& kv : g_declib_pending) {
        auto it = lib_idx.find(kv.first);
        if (it != lib_idx.end()) {
            LibE& x = lib[it->second];
            x.last_seen_gen = gen;
            x.exec_count += kv.second;
        } else {
            LibE x;
            x.render = kv.first;
            x.first_gen = gen;
            x.last_seen_gen = gen;
            x.exec_count = kv.second;
            lib_idx[x.render] = lib.size();
            lib.push_back(std::move(x));
            added++;
        }
    }
    // 4) 落盘（render 字符集安全：字母数字/_$:.+-*/%^()空格比较符——无引号换行控制符·免转义）
    std::string out = "{\"entries\":[";
    for (size_t i = 0; i < lib.size(); i++) {
        if (i) out += ",";
        out += "{\"render\":\"" + lib[i].render + "\",\"first_gen\":" + std::to_string(lib[i].first_gen) +
               ",\"last_seen_gen\":" + std::to_string(lib[i].last_seen_gen) +
               ",\"exec_count\":" + std::to_string(lib[i].exec_count) + "}";
    }
    out += "]}";
    mem_atomic_write("/dec_lib.json", out);
    // 写点接缓存（对齐 load 成功路径 src→dirty→pending→flush·armed 解除）
    g_cache_guard_dec.src = out;
    g_cache_guard_dec.armed = false;
    g_cache_guard_dec.dirty = true;
    g_cache_guard_dec.last_n = (int)lib.size();
    g_cache_guard_dec.fail_logged = false;
    g_advlib_pending = true;
    cache_guard_flush_advlib();
    fprintf(stderr, "[dec-lib] gen=%d new=%d total=%d sampled=%d\n", gen, added, (int)lib.size(), (int)g_declib_pending.size());
    // 内容回注（设计）：当代采样代码按活性（exec 次数）降序回注食物池
    // 生态内基因流动唯一通道（外部 feed 断供）·pending 本身去重（map）·限幅 50/轮
    // 只回变异的：回池前查池快照，在池=原样=不回（与共现原料排除同构·变异产物按构造不在池中）
    {
        std::unordered_set<std::string> pool_snap(g_code_pool.begin(), g_code_pool.end());
        std::vector<std::pair<int, std::string>> act;
        act.reserve(g_declib_pending.size());
        for (auto& kv : g_declib_pending)
            if (kv.first.size() <= 64) act.push_back({kv.second, kv.first});
        std::sort(act.begin(), act.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int n_inject = 0, n_skip = 0;
        for (auto& kv : act) {
            if (n_inject >= 50) break;
            if (pool_snap.count(kv.second)) { n_skip++; continue; }   // 原样文本不占名额
            g_code_pool.push_back(kv.second);
            n_inject++;
        }
        if (n_inject > 0 || n_skip > 0)
            fprintf(stderr, "[dec-lib] reinject=%d skip=%d pool=%d\n", n_inject, n_skip, (int)g_code_pool.size());
    }
    g_declib_pending.clear();
}

// 环境食物安全概念：攻击/投毒类概念不允许成为食物标签——食物天然无毒
// 原因：code:attack 标签的食物会让单位在执行代码时等同于摄入投毒，能量骤降并可导致生态灭绝
static bool exec_concept_safe(const std::string& c) {
    if (c == "code:attack" || c == "code:strike") return false;   // 攻击类：威胁制造/对外攻击
    return true;
}
static void rebuild_exec_concepts() {
    g_exec_concepts.clear();
    for (auto& r : g_rules)
        for (auto& s : r.steps)
            if (s.op == "EXEC_MEM" && !s.concept_name.empty() && exec_concept_safe(s.concept_name)) {
                uint32_t id = intern_read(s.concept_name);
                if (id == INVALID_ID) id = intern(s.concept_name);
                bool dup = false;
                for (auto x : g_exec_concepts) if (x == id) { dup = true; break; }
                if (!dup) g_exec_concepts.push_back(id);
            }
    fprintf(stderr, "[exec] concepts: %d (safe)\n", (int)g_exec_concepts.size());
}

void load_rules(const std::string& path) {
    g_rules.clear();
    g_load_report.clear();   // 每次装载重置报告
    g_rules_path = path;   // 记录装载路径（自写规则文件路径派生）
    // run 调度状态跨重载连续（契约）：g_prim_run_fired（once=引擎级生命周期·重载不重发火）与
    // g_prim_run_ran（every 周期节奏）不清——清空会让 cache_guard 生态恢复后的首个 500 点立即
    // 全量执行引擎级管线（恢复风暴）；once/every 的声明语义本来就属于引擎而非规则实例。
    g_cache_guard_rule.armed = false;
    g_cache_guard_rule.dirty = false;
    g_cache_guard_rule.next_try_gen = 0;         // 任何装载（含 reload）后下代立即可试恢复
    g_cache_guard_rule.fail_logged = false;      // 新武装周期·失败日志复位
    std::string buf;
    if (!read_file_all(path, buf)) {
        fprintf(stderr, "[rules] no brain_rules.json - 规则表空（机制停用）\n");
        g_cache_guard_rule.armed = true;
        g_cache_guard_rule.last_n = 0;
        crash_note("LOAD rules=NOFILE armed");   // 黑匣子
    } else {
        int n = parse_rules_buf(buf, g_rules);
        if (n < 0) {
            fprintf(stderr, "[rules] load fail from %s - cache recovery armed\n", path.c_str());
            g_cache_guard_rule.armed = true;
            g_cache_guard_rule.last_n = 0;
            crash_note("LOAD rules=FAIL armed");   // 黑匣子
        } else {
            fprintf(stderr, "[rules] loaded %d rules from %s\n", n, path.c_str());
            load_report_flush();   // 装载感知落盘（brain_ready/load_report.json·skip/拒绝明细）
            g_cache_guard_rule.src = buf;
            g_cache_guard_rule.dirty = true;
            g_cache_guard_rule.last_n = n;
            g_advlib_pending = true;   // src 变更待刷记忆库
            crash_note("LOAD rules=" + std::to_string(n));   // 黑匣子
        }
    }
    merge_engine_rules();   // 引擎自写规则（按 id 覆盖/追加·缺省静默）
    rebuild_exec_concepts();   // 概念池重建（启动+热重载共用）
    cache_guard_flush_advlib();   // 缓存内容变更 → 记忆库同步（事件驱动·g_advlib_ready 前 no-op）
}

// ==================== 任务编排器（引擎级尾部任务声明表）====================
// 表 = brain_saves/orchestrator.json：表序即依赖序（覆盖检查先于收编——同代收编会刷新缓存
// 掩盖"未覆盖"态），每项 name/every/phase，门 = gen % every == phase（绝对相位·IO 写点相位错开防同代齐发）。
// 引擎级尾部任务（coverage/collect/dmut_tick 等）的周期与相位唯一来源 = 声明表，
// 不在各任务内另行维护滑窗计数或固定周期门。
struct OrchTask {
    std::string name;
    int every, phase;
    void (*fn)(std::vector<Unit>&, int, const WorldInfo&);
};
static std::vector<OrchTask> g_orch_tasks;

static void orch_run_cooc(std::vector<Unit>&, int, const WorldInfo&) { cooc_code_flush(); }
static void orch_run_selfwrite(std::vector<Unit>&, int gen, const WorldInfo&) { selfwrite_settle(gen); }
static void orch_run_coverage(std::vector<Unit>& w, int gen, const WorldInfo& wi) { cache_guard_coverage_check(w, gen, wi); }
static void orch_run_collect(std::vector<Unit>& w, int gen, const WorldInfo&) { dec_lib_collect(w, gen); }
static void orch_run_dmut(std::vector<Unit>& world, int gen, const WorldInfo&) {
    // 变异仅作用于 L4 单位：无存活 L4 单位时直接跳过
    int l4_n = 0;
    for (auto& u : world) if (u.alive && u.level == 4) l4_n++;
    if (l4_n == 0) return;
    dmut_tick(gen);
}
static void orch_run_distill(std::vector<Unit>&, int gen, const WorldInfo&) { text_distill_pass(gen); }
static void orch_run_cluster(std::vector<Unit>&, int gen, const WorldInfo&) { concept_cluster_pass(gen); }

static const struct { const char* name; void (*fn)(std::vector<Unit>&, int, const WorldInfo&); } g_orch_registry[] = {
    {"cooc_code_flush",            orch_run_cooc},
    {"selfwrite_settle",           orch_run_selfwrite},
    {"cache_guard_coverage_check", orch_run_coverage},
    {"dec_lib_collect",            orch_run_collect},
    {"dmut_tick",                  orch_run_dmut},
    {"text_distill_pass",          orch_run_distill},
    {"concept_cluster_pass",       orch_run_cluster},
};

// 声明表装载（校验拒绝兜底）：缺文件/坏结构/未知任务/重复名/相位越界/未知字段 = 拒载
static bool orchestrator_load(std::string& err) {
    const std::string path = std::string(BRAIN_SAVE_DIR) + "/orchestrator.json";
    std::string buf;
    if (!read_file_all(path, buf)) { err = "声明表缺失 " + path; return false; }
    {   // 括号配对粗检（同 engine.conf——防截断 JSON 被当空配置静默吞掉）
        size_t b = buf.find_first_not_of(" \t\r\n");
        size_t e = buf.find_last_not_of(" \t\r\n");
        if (b == std::string::npos || buf[b] != '{' || buf[e] != '}') { err = "声明表格式损坏（首尾括号不配对）"; return false; }
    }
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { err = "声明表解析失败（根须为对象）"; return false; }
    const Json* tasks = j.get("tasks");
    if (!tasks || tasks->t != Json::ARR || tasks->arr.empty()) { err = "缺 tasks 非空数组"; return false; }
    std::vector<OrchTask> next;
    for (auto& el : tasks->arr) {
        if (el.t != Json::OBJ) { err = "tasks 元素须为对象"; return false; }
        const Json *name = el.get("name"), *every = el.get("every"), *phase = el.get("phase");
        if (!name || name->t != Json::STR || !every || every->t != Json::NUM || !phase || phase->t != Json::NUM) {
            err = "任务字段须为 name(str)/every(num)/phase(num)"; return false;
        }
        if (el.obj.size() != 3) { err = name->str + " 存在未知字段（只收 name/every/phase）"; return false; }
        void (*fn)(std::vector<Unit>&, int, const WorldInfo&) = nullptr;
        for (auto& r : g_orch_registry) if (name->str == r.name) { fn = r.fn; break; }
        if (!fn) { err = "未知任务名 " + name->str; return false; }
        int ev = (int)every->num, ph = (int)phase->num;
        if (ev < 1) { err = name->str + " every 须 >= 1"; return false; }
        if (ph < 0 || ph >= ev) { err = name->str + " phase 越界（须 0 <= phase < every）"; return false; }
        for (auto& t : next) if (t.name == name->str) { err = "重复任务 " + name->str; return false; }
        next.push_back(OrchTask{name->str, ev, ph, fn});
    }
    g_orch_tasks = std::move(next);
    return true;
}

// 装载总入口（启动必装·reload rules 可热换）——缺表/坏表 = 拒绝启动（不静默回退，避免带着缺失配置运行）
void orchestrator_tables_load() {
    std::string err;
    if (!orchestrator_load(err)) {
        fprintf(stderr, "[orchestrator] %s —— 拒绝启动\n", err.c_str());
        exit(1);
    }
    fprintf(stderr, "[orchestrator] %d 任务装载（表序即依赖序）\n", (int)g_orch_tasks.size());
}

// 代尾统一入口（rules_apply 尾部唯一调用）：表序执行·gen % every == phase 放行
static void orchestrator_run(std::vector<Unit>& world, int gen, const WorldInfo& wi) {
    for (auto& t : g_orch_tasks)
        if (gen % t.every == t.phase) t.fn(world, gen, wi);
}

// 规则 id → 超级算子下标（装载期一次性建表·此后每单位每规则一次查表）
// 总入口：one_gen 结算段调用（行为冻结）
void rules_apply_pre(std::vector<Unit>& world, int gen) {
    // pre_rules 执行点（phase 锚点）：prim_phase=pre_rules 的 per_gen 组件在 rules_apply 前跑——
    // one_gen 前段计算核的 .duy 编排通路（编排进 .duy 计算留宿主）。run=unit 每代必跑（once/every 暂不支持 pre）。
    RuleEnv env;
    env.u = nullptr;   // 无单位语境（$概念读数恒 0）
    for (auto& r : g_rules) {
        if (r.per_unit) continue;
        for (auto& s : r.steps) {
            if (!s.pre_rules) continue;
            exec_gen_step(world, gen, s, env);
        }
    }
}

void rules_apply(std::vector<Unit>& world, int gen, const WorldInfo& wi) {
    // 生态冗余缓存维护（注册表覆盖 rule/prim/dec/math 槽）
    // 顺序 = 依赖序（注册表序 prim→rule→dec→math：原语恢复内部触发规则重校验·规则解析依赖原语表）
    for (auto& r : cache_guard_registry()) cache_guard_maintain(*r.ec, world, gen, r.apply);
    if (g_rules.empty()) return;
    // 代首调度 pass（声明即调度·串行单线程写·执行点只读）：run 声明步的本代放行性一次判定——
    // once=静态键集首到者（fired = 引擎生命周期·跨重载连续：重载不重发火，恢复场景不重复执行引擎级管线）；
    // every N=gen%N==0 且本代首个到达者记入 ran。并行段只读判定 ⇒ 无锁（写全在本 pass·消除 std::set 并发写）。
    for (auto& r : g_rules)
        for (auto& s : r.steps) {
            s.gen_gate = gen;
            vm_step_duy_refresh(s, r.per_unit);   // 独语机特化编译（装载/热重载后·本 pass 串行写安全·per_unit 门）
            if (s.run_mode == RUN_UNIT) { s.gen_ok = true; continue; }
            if (s.run_mode == RUN_ONCE) { s.gen_ok = g_prim_run_fired.insert(s.op).second; continue; }
            if (gen % s.run_every != 0 || g_prim_run_ran[s.op] == gen) { s.gen_ok = false; continue; }
            g_prim_run_ran[s.op] = gen;
            s.gen_ok = true;
        }
    RuleEnv env;
    int alive = 0;
    for (auto& u : world) if (u.alive) alive++;
    env.alive = alive;
    // 性能：代级预计算（prob/cond/base/gain 不依赖 $ 单位变量 → 每代一次·替代每单位 eval）
    for (auto& r : g_rules) {
        if (!r.per_unit) continue;
        for (auto& s : r.steps) {
            if (!s.unit_dependent) {
                if (!s.prob.empty()) s.pre_prob_v = eval_toks(s.prob, env);
                if (!s.cond.empty()) s.pre_cond_v = eval_toks(s.cond, env);
                if (!s.base.empty()) s.pre_base_v = eval_toks(s.base, env);
                if (!s.gain.empty()) s.pre_gain_v = eval_toks(s.gain, env);
            }
            // VM 步骤代级预计算：按 VM 步骤自身 unit_dep 判定——prob 纯参数走 pre·含单位变量则运行时求值
            for (auto& v : s.vms) {
                if (v.unit_dep || v.src.empty()) continue;
                static const VmCtx _pc{};
                v.pre = vm_eval(v.src, env, _pc);
            }
        }
    }
    // 性能：fast_ops 提升到规则循环外（由每单位×每规则约 15 次 intern_read + wmem_idx 查找降为代级一次 + 单位级一次；语义不变）
    uint32_t _fast_cid = intern_read("code:fast");   // 代级一次（词表冻结后恒定）
    cooc_note_tid(-1);   // 串行段 = 主线程槽 0（并行段 lambda 内各自登记）
    auto _fast_of = [&](Unit& u) {
        std::string fast_ops;
        if (_fast_cid != INVALID_ID) {
            auto _it = u.wmem_idx.find(_fast_cid);
            if (_it != u.wmem_idx.end() && !_it->second.empty()) {
                const std::string& _ft = u.world_mem[_it->second[0]].text;
                if (_ft.rfind("FAST:", 0) == 0) fast_ops = _ft.substr(5);
            }
        }
        return fast_ops;
    };
    auto _rule_par_ok = [](const Rule& r) {
        return (r.eff & ~(EFF_R_LOCAL | EFF_W_LOCAL | EFF_RNG)) == 0;   // 纯局部 = 批量资格
    };
    // 两段式：作用型规则（W_WORLD/EXTERNAL）串行先行（跳过纯局部）→ 纯局部规则并行分片后行。
    // 实现选择：纯局部规则统一后置（区别于按单位外层穿插全部规则的顺序）——若调整该顺序，须以宏观生态对拍验收。
    for (auto& u : world) {
        if (!u.alive) continue;
        RngOwnerGuard _og(u);   // 单位随机流所有者（per_unit 规则步骤/自写变异随机归 u）
        env.ux = u.x; env.uy = u.y;   // 当前单位坐标
        env.level = u.level;            // 当前单位层级
        env.u = &u; env.gen = gen;      // $概念读数上下文（单位级·语义终结符）
        std::string fast_ops = _fast_of(u);
        for (auto& r : g_rules) {
            if (!r.per_unit) continue;
            if (_rule_par_ok(r)) continue;   // 纯局部规则转并行段（恒开·效果签名即并行安全证明）
            env.vars.clear();   // $ 变量单位级作用域
            // 执行点只读代首放行结果（判定逻辑统一在代首 pass·见 rules_apply 开头）
            for (auto& s : r.steps) {
                if (s.gen_gate == gen && !s.gen_ok) continue;
                exec_step(world, u, gen, wi, s, env, !fast_ops.empty() && fast_has(fast_ops, s.op));
            }
        }
    }
    // 并行段：纯局部规则（eff ⊆ {R_LOCAL,W_LOCAL,RNG}）× 单位分片——效果签名即并行安全证明
    //（无锁无归并：单位写私有·单位流隔离·无跨单位副作用；per-worker env 副本·vars ≤8 项轻拷贝；
    //  cooc 写点 tls 槽零锁·代末主线程合并）。并行段恒开（净收益约 12%·以效果签名守门适应规则集演化——
    //  作用型规则新增自动留在串行段·纯局部自动入并行段）。
    if (POST_THREADS > 1) {
        bool _any_par = false;
        for (auto& r : g_rules) if (r.per_unit && _rule_par_ok(r)) { _any_par = true; break; }
        if (_any_par) {
            run_parallel_tasks((int)world.size(), [&](int _i, int _tid) {
                cooc_note_tid(_tid);   // worker 槽登记
                Unit& u = world[(size_t)_i];
                if (!u.alive) return;
                RuleEnv lenv = env;   // per-worker 副本（串行段基态）
                lenv.u = &u; lenv.ux = u.x; lenv.uy = u.y; lenv.level = u.level; lenv.gen = gen;
                RngOwnerGuard _og(u);
                std::string fast_ops = _fast_of(u);
                for (auto& r : g_rules) {
                    if (!r.per_unit || !_rule_par_ok(r)) continue;
                    lenv.vars.clear();
                    // 执行点只读代首放行结果（判定在代首 pass·并行段零写零锁）
                    for (auto& s : r.steps) {
                        if (s.gen_gate == gen && !s.gen_ok) continue;
                        exec_step(world, u, gen, wi, s, lenv, !fast_ops.empty() && fast_has(fast_ops, s.op));
                    }
                }
            });
        }
    }
    env.u = nullptr;   // per_gen 段无单位语境（$概念读数恒 0·防上一循环残留）
    for (auto& r : g_rules) {
        if (r.per_unit) continue;
        for (auto& s : r.steps) {
            if (s.pre_rules) continue;                      // pre_rules 规则在 rules_apply 前执行点跑（phase 锚点）
            if (s.gen_gate == gen && !s.gen_ok) continue;   // per_gen 段同走代首放行（once/every 声明对引擎级管线同样生效）
            exec_gen_step(world, gen, s, env);
        }
    }
    orchestrator_run(world, gen, wi);   // 任务编排器：引擎级尾部任务按声明表执行（表序即依赖序·gen%every==phase 放行·IO 写点相位错开防同代齐发）
}
