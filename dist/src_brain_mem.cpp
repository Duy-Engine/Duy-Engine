// brain_mem.cpp - 记忆载体管理层
// 事实：引擎死后唯一活着的 = 载体文件（advlib 记忆库/crash 黑匣子/.stop_reason/快照/WAL）。
// 本模块统一管理载体：注册表 + 状态探针 + 统一纪律（原子写 tmp+替换·环形上限·瞬态消费）。
// 原则：物理文件保持独立（故障隔离 = 记忆冗余的前提——单文件化会单点全灭）；
//   只收管理层不收格式——快照/WAL 读写留原 TU（BE 格式/流式包袱不动），仅登记状态。
#include "brain_core.h"
#include <windows.h>   // 原子写：MoveFileEx 替换式落盘
#include <ctime>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>

// 载体注册表
static bool g_advlib_corrupt = false;   // 记忆库损坏标志——空内存库不得覆盖损坏原文件（防静默数据丢失）
enum { MEMS_UNKNOWN = 0, MEMS_OK = 1, MEMS_CORRUPT = 2, MEMS_MISSING = 3 };
struct MemCarrier {
    const char* name;     // 逻辑名（报告/标记用）
    const char* relpath;  // brain_saves 下相对路径（"*.bin" = 通配·具体档由 restore 决策 mark）
    int state;
    long size;
};
static MemCarrier g_carriers[] = {
    {"advlib",      "/adv_lib.json",  MEMS_UNKNOWN, 0},
    {"crash",       "/log/crash.log",     MEMS_UNKNOWN, 0},
    {"stop_reason", "/.stop_reason",  MEMS_UNKNOWN, 0},
    {"ckpt",        "/*.bin",         MEMS_UNKNOWN, 0},
    {"wal",         "/log/brain_wal.log", MEMS_UNKNOWN, 0},
    // 库文件入载体表（boot 报告可见·文件层状态；语义覆盖状态 = 槽注册表 cache_guard_registry——显式注册表不做目录扫描）
    {"rules",       "/brain_rules.json",  MEMS_UNKNOWN, 0},
    {"prims",       "/primitives.json",   MEMS_UNKNOWN, 0},
    {"dec_lib",     "/dec_lib.json",      MEMS_UNKNOWN, 0},
    {"sig_math_lib","/sig_math_lib.json", MEMS_UNKNOWN, 0},
    // 两库（认知层条目库）：boot 报告可见
    {"sig_code",    "/sig_code_lib.json",    MEMS_UNKNOWN, 0},
    {"sig_concept", "/sig_concept_lib.json", MEMS_UNKNOWN, 0},
};
static MemCarrier* mem_find(const char* name) {
    for (auto& c : g_carriers) if (strcmp(c.name, name) == 0) return &c;
    return nullptr;
}
static const char* mem_state_label(int s) {
    switch (s) { case MEMS_OK: return "OK"; case MEMS_CORRUPT: return "损坏"; case MEMS_MISSING: return "缺失"; default: return "?"; }
}
static std::string mem_full(const MemCarrier& c) {
    return mem_path(c.relpath);
}

// 状态
void mem_mark(const char* name, int state) {
    MemCarrier* c = mem_find(name);
    if (c) c->state = state;
    if (name && strcmp(name, "advlib") == 0) {
        if (state == MEMS_CORRUPT) g_advlib_corrupt = true;
        else if (state == MEMS_OK) g_advlib_corrupt = false;   // 健康载入（含修复后）解除守卫
    }
}
// 文件层探测（存在/大小）·语义状态（损坏）由消费方 mark（解析/魔数结果）
void mem_probe_all() {
    for (auto& c : g_carriers) {
        if (strcmp(c.name, "ckpt") == 0) continue;   // 通配·由 restore 决策 mark
        std::string p = mem_full(c);
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) { c.state = MEMS_MISSING; c.size = 0; continue; }
        fseek(f, 0, SEEK_END); c.size = ftell(f); fclose(f);
        if (c.state == MEMS_UNKNOWN) c.state = MEMS_OK;
    }
}
// 载体状态表渲染（[boot] 决策报告用）
std::string mem_carrier_report() {
    std::string out;
    for (auto& c : g_carriers) {
        if (!out.empty()) out += " ";
        out += std::string(c.name) + "=" + mem_state_label(c.state);
        if (c.size > 0) out += "(" + std::to_string(c.size / 1024) + "KB)";
    }
    return out;
}

// 统一写原语
// 原子写：tmp + rename（Windows rename 目标存在失败 → 先删）
// 内核 = 给定**完整路径**（候选区 brain_ready/ 不在 brain_saves 下 ⇒ 不能走 mem_path 解析）；
// mem_atomic_write 是本内核 + mem_path 解析的一层——两者共用同一份实现（不重复实现）。
// 原子写 = 写 tmp → 一条 API 替换目标（不先删目标）。
// 不先删目标的两个理由：① 删掉之后替换若失败，目标就真没了（那不叫原子）；
// ② 每写一次就多一次文件删除 ⇒ 高频落盘的产物（候选区）会往系统回收站堆条目。
bool mem_atomic_write_at(const std::string& path, const std::string& content) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "[mem] %s open fail\n", tmp.c_str());
        return false;
    }
    size_t wr = fwrite(content.data(), 1, content.size(), f);
    bool written = (wr == content.size());
    if (fclose(f) != 0) written = false;
    if (!written) {
        fprintf(stderr, "[mem] %s write fail（%zu/%zu 字节）\n", tmp.c_str(), wr, content.size());
        remove(tmp.c_str());
        return false;
    }
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fprintf(stderr, "[mem] %s 替换失败 (%lu)\n", path.c_str(), (unsigned long)GetLastError());
        remove(tmp.c_str());   // 仅替换失败路径清 .tmp（常态零删除）
        return false;
    }
    return true;
}
bool mem_atomic_write(const char* relpath, const std::string& content) {
    return mem_atomic_write_at(mem_path(relpath), content);
}
// 环形追加：超 cap_bytes 保留尾 cap/2 字节（整行裁剪）——crash.log 用（64KB→保 32KB）
static void mem_ring_append(const char* relpath, const std::string& line, size_t cap_bytes) {
    std::string path = mem_path(relpath);
    FILE* f = fopen(path.c_str(), "ab");
    if (f) { fprintf(f, "%s\n", line.c_str()); fclose(f); }
    long sz = 0;
    FILE* g = fopen(path.c_str(), "rb");
    if (g) { fseek(g, 0, SEEK_END); sz = ftell(g); fclose(g); }
    if ((size_t)sz > cap_bytes) {
        FILE* r = fopen(path.c_str(), "rb");
        if (r) {
            fseek(r, 0, SEEK_END); long rs = ftell(r); fseek(r, 0, SEEK_SET);
            std::string buf(rs, '\0'); fread(&buf[0], 1, rs, r); fclose(r);
            size_t cut = buf.size() > cap_bytes / 2 ? buf.size() - cap_bytes / 2 : 0;
            size_t nl = buf.find('\n', cut);
            if (nl == std::string::npos) nl = cut;
            FILE* w = fopen(path.c_str(), "wb");
            if (w) { fwrite(buf.data() + nl + 1, 1, buf.size() - nl - 1, w); fclose(w); }
        }
    }
}
std::string mem_read(const char* relpath) {
    std::string path = mem_path(relpath);
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    fseek(f, 0, SEEK_END); long rs = ftell(f); fseek(f, 0, SEEK_SET);
    std::string buf(rs, '\0'); fread(&buf[0], 1, rs, f); fclose(f);
    return buf;
}

// 崩溃日志/黑匣子（时间戳行）
static std::string crash_ts() {
    std::time_t t = std::time(nullptr);
    struct tm* lt = std::localtime(&t);   // 低频·竞态可忽略
    char b[32] = "??:??:??";
    if (lt) std::strftime(b, sizeof b, "%H:%M:%S", lt);
    return std::string(b);
}
void crash_note(const std::string& line) {
    mem_ring_append("/log/crash.log", crash_ts() + " " + line, 65536);
}

// 记忆库整份落盘（advlib：lib+生态缓存 caches 段·原子写）
// 格式保持既有布局（旧档兼容）
std::string json_esc(const std::string& s) {   // 库文件写盘共用（声明见 brain_core.h；srv 的 jesc 保持 TU 私有）
    std::string o;
    for (unsigned char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o;
}
bool save_memory_lib() {
    // 守卫：记忆库损坏且内存库仍空（未载入/未重新长出）→ 不覆盖损坏原文件（防静默数据丢失·保留待人工/恢复）
    // 生态重新沉淀内容（g_adv_lib 非空）后守卫自然放行——旧条目损失一次·新记忆开始积累
    if (g_advlib_corrupt && g_adv_lib.empty()) {
        fprintf(stderr, "[mem] 记忆库损坏守卫：空内存库不覆盖原文件（保留待恢复）\n");
        return true;   // 主动跳过，不是落盘失败
    }
    std::string out = "{\"lib\":[";
    for (size_t i = 0; i < g_adv_lib.size(); i++) {
        if (i) out += ",";
        char b[160]; snprintf(b, sizeof b, "{\"who\": \"%s\", \"val\": %.3f, \"gen\": %d, \"mood\": %.2f, \"nw\": %.1f}",
                json_esc(g_rev[g_adv_lib[i].who]).c_str(), g_adv_lib[i].val, g_adv_lib[i].gen, g_adv_lib[i].mood, (double)g_adv_lib[i].n_win);
        out += b;
    }
    out += "],\"caches\":{";
    bool first = true;
    for (auto& r : cache_guard_registry()) {                 // 注册表化（5 槽：rule/prim/def/dec/math·键=槽 cid）
        CacheGuardCache* ec = r.ec;
        if (ec->src.empty()) continue;
        if (!first) out += ",";
        first = false;
        out += "\"" + std::string(ec->cid) + "\":{\"text\":\"" + json_esc(ec->src) + "\",\"ck\":\"" + fnv1a_hex(ec->src) +
               "\",\"n\":" + std::to_string(ec->last_n) + "}";   // n = 条目数（启动缺失检测基线）
    }
    out += "}}\n";
    return mem_atomic_write("/adv_lib.json", out);
}

// 记忆库 JSON 解析
// 文件解析归载体层（jparse 在本文件·与 save_memory_lib 序列化成对）
// struct Json 定义见 brain_core.h；序列化面（jdump/jesc/jobj/jnumv/jstrv）留在 srv.cpp（命令响应专用·不公共化）
static const char* jskip(const char* p) { while (*p && isspace((unsigned char)*p)) p++; return p; }
static bool jnum(const char*& p, double& out) {
    char* end = nullptr;
    out = strtod(p, &end);
    if (end == p) return false;
    p = end;
    return true;
}
bool jstr(const char*& p, std::string& out) {   // 公共 JSON 字符串解析（声明见 brain_core.h）
    if (*p != '"') return false;
    p++;
    out.clear();
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (!*p) return false;   // 末尾反斜杠
            switch (*p) {
                case '"': out += '"'; p++; break;
                case '\\': out += '\\'; p++; break;
                case '/': out += '/'; p++; break;
                case 'n': out += '\n'; p++; break;
                case 't': out += '\t'; p++; break;
                case 'r': out += '\r'; p++; break;
                case 'b': out += '\b'; p++; break;
                case 'f': out += '\f'; p++; break;
                case 'u': {
                    p++;
                    unsigned cp = 0;
                    for (int i = 0; i < 4; i++) { if (!*p) return false; char c = *p++; cp = (cp << 4) | (c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10)); }
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                        p += 2;
                        unsigned lo = 0;
                        for (int i = 0; i < 4; i++) { if (!*p) return false; char c = *p++; lo = (lo << 4) | (c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10)); }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                    else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                    break;
                }
                default: out += *p; p++; break;
            }
        } else {
            out += *p; p++;
        }
    }
    if (*p == '"') p++;
    return true;
}
// 解析边界由调用方给（end = 缓冲区末·不含）；递归状态只在栈上，并发解析互不干扰。
// 到界 / 未闭合 / 深度超限 = 解析未走完（trunc），由调用方判定，不再 abort 整台引擎。
static Json jparse_span(const char*& p, const char* end, int depth) {
    Json j;
    if (p >= end) { j.trunc = (depth > 0); return j; }   // 到界：嵌套调用 = 上一级没写完
    if (depth > 64) {   // 深度上限：防栈溢出（对齐 RJson 防御）
        while (p < end && *p && *p != ',' && *p != '}' && *p != ']' &&
               *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        j.trunc = true; return j;
    }
    p = jskip(p);
    if (!*p) { j.trunc = (p < end); return j; }   // 到界正常结束 / 内嵌 NUL = 截断
    if (*p == '{') {
        j.t = Json::OBJ;
        p++;
        p = jskip(p);
        if (p < end && *p == '}') { p++; return j; }
        bool closed = false;
        while (p < end && *p) {
            p = jskip(p);
            std::string k;
            if (!jstr(p, k)) break;
            p = jskip(p);
            if (p < end && *p == ':') p++;
            Json child = jparse_span(p, end, depth + 1);
            if (child.trunc) j.trunc = true;   // 不完整向上传播：调用方只读顶层
            j.obj.push_back({k, std::move(child)});
            p = jskip(p);
            if (p >= end) break;
            if (*p == ',') { p++; continue; }
            if (*p == '}') { p++; closed = true; break; }
        }
        if (!closed) j.trunc = true;
    } else if (*p == '[') {
        j.t = Json::ARR;
        p++;
        p = jskip(p);
        if (p < end && *p == ']') { p++; return j; }
        bool closed = false;
        while (p < end && *p) {
            Json child = jparse_span(p, end, depth + 1);
            if (child.trunc) j.trunc = true;   // 不完整向上传播：调用方只读顶层
            j.arr.push_back(std::move(child));
            p = jskip(p);
            if (p >= end) break;
            if (*p == ',') { p++; continue; }
            if (*p == ']' || *p == '}') { p++; closed = true; break; }   // } 容错
        }
        if (!closed) j.trunc = true;
    } else if (*p == '"') {
        j.t = Json::STR;
        if (!jstr(p, j.str)) j.trunc = true;
    } else if (strncmp(p, "true", 4) == 0) { j.t = Json::BOOL; j.b = true; p += 4; }
    else if (strncmp(p, "false", 5) == 0) { j.t = Json::BOOL; j.b = false; p += 5; }
    else if (strncmp(p, "null", 4) == 0) { p += 4; }
    else {
        double d;
        if (jnum(p, d)) { j.t = Json::NUM; j.num = d; }
        else {   // 未知 token：跳过到可消费分隔符（失败返回不崩溃）
            while (p < end && *p && *p != ',' && *p != '}' && *p != ']' &&
                   *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        }
    }
    return j;
}

Json jparse(const char*& p, const char* end, int depth) {
    return jparse_span(p, end, depth);
}

Json jparse(const std::string& s) {   // 便利重载：范围 = 全串（末尾 NUL 不计入）
    const char* p = s.c_str();
    return jparse(p, s.c_str() + s.size(), 0);
}

// 记忆库整份装载
// 与 save_memory_lib 成对（落盘/装载同层·文件方向）；
// 函数内数据直操全走 core 数据层 API（mem 装载豁免不成立——写点同样走函数）；
// world/gen 参数化（缺失注入需要——g_world/g_gen 为 srv TU static·不公共化）
// 单条 adv_lib 条目解析（旧 ARR 格式 / 新 OBJ.lib 格式共用）：false = 无主条目拒绝装载（who 是记忆归属主键）
static bool adv_entry_parse(const Json& e, AdvEntry& a) {
    const Json* w = e.get("who");
    const Json* v = e.get("val");
    const Json* gg = e.get("gen");
    const Json* m = e.get("mood");
    const Json* nw = e.get("nw");
    if (!(w && w->t == Json::STR)) return false;   // 无主条目拒绝装载
    a.who = intern(w->str);
    if (v) a.val = (float)v->num;
    if (gg) a.gen = (int)gg->num;
    if (m) a.mood = (float)m->num;
    if (nw) a.n_win = (float)nw->num;
    return true;
}
void load_adv_lib(std::vector<Unit>& world, int gen) {
    FILE* f = fopen(mem_path("/adv_lib.json").c_str(), "rb");
    if (!f) {
        // 无记忆库文件 → 仍解锁 flush（启动加载器已置 pending·本函数末尾落盘创建）
        // 载体状态登记（缺失）——[boot] 报告可见
        mem_mark("advlib", 3);
        cache_guard_advlib_note_loaded();
        cache_guard_flush_advlib();
        return;
    }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    std::string buf(sz, '\0');
    fread(&buf[0], 1, sz, f);
    fclose(f);
    Json j = jparse(buf);
    // 损坏判定：非 ARR/OBJ 或 OBJ 无任何已知键（lib/caches）= 损坏（jparse 对截断 JSON 容错返回 OBJ——须按内容判别防静默空库）
    bool obj_empty = (j.t == Json::OBJ) && !j.get("lib") && !j.get("caches");
    if ((j.t != Json::ARR && j.t != Json::OBJ) || obj_empty) {
        // 记忆库损坏显式降级——跳过自举·单位记忆层兜底（256 代重试·eco 链仍活）·不覆盖损坏原文件
        mem_mark("advlib", 2);
        fprintf(stderr, "[boot] WARN advlib 损坏（解析失败 %d 字节·%s）- 跳过记忆自举·单位记忆层兜底·原文件保留待恢复\n",
                (int)sz, j.t == Json::OBJ ? "内容为空/未知结构" : "结构非法");
        crash_note("WARN advlib CORRUPT skip-bootstrap");
        cache_guard_advlib_note_loaded();
        cache_guard_flush_advlib();
        return;
    }
    mem_mark("advlib", 1);
    if (j.t == Json::ARR) {
        adv_lib_clear();
        for (auto& e : j.arr) {
            AdvEntry a;
            if (!adv_entry_parse(e, a)) continue;
            adv_lib_push(a);
        }
    } else if (j.t == Json::OBJ) {
        adv_lib_clear();
        const Json* lib = j.get("lib");
        if (lib && lib->t == Json::ARR) {
            for (auto& e : lib->arr) {
                AdvEntry a;
                if (!adv_entry_parse(e, a)) continue;
                adv_lib_push(a);
            }
        }
    }
    lib_postload_fix(gen);   // 人称权重修正 + 文化层代数校正（数据语义归数据之家）
    adv_rebuild_idx();   // 索引化：load 后初始化索引（启动必调·否则 adv_lib 索引全 miss）
    // 生态缓存自举：记忆库 caches 段 → armed 槽直接生效（配置文件只是副本·损坏/缺失不再影响启动）
    // 依赖序 = 注册表序 def→prim→rule→dec→math（原语 apply 内部触发规则重校验·规则必须最后装·dec/math 无交叉依赖排尾）
    if (j.t == Json::OBJ) {
        const Json* cs = j.get("caches");
        if (cs && cs->t == Json::OBJ) {
            for (auto& r : cache_guard_registry()) {
                const Json* ce = cs->get(r.ec->cid);
                if (!ce || ce->t != Json::OBJ) continue;
                const Json* cn = ce->get("n");
                if (cn && cn->t == Json::NUM) cache_guard_advlib_note_baseline(r.ec->cid, (int)cn->num);   // 基线登记（无条件）
                const Json* tx = ce->get("text");
                const Json* ck = ce->get("ck");
                if (tx && tx->t == Json::STR && ck && ck->t == Json::STR)
                    cache_guard_advlib_ingest(r.ec->cid, tx->str, ck->str);
            }
        }
    }
    // 启动缺失检测：文件健康装载但条目 < 记忆库基线 = 文件是降级副本（目标参照对照·非破坏）
    // 注入 缺失:<槽> 认知 → 生态知情（补偿宿主规则引用它自写·动作在规则层）
    {
        std::string dev = cache_guard_deviation_report();
        if (!dev.empty()) {
            fprintf(stderr, "[m5] 缺失检测: %s（文件是降级副本·记忆库为权威）\n", dev.c_str());
            crash_note("DEVIATION " + dev);
            std::string names;
            if (dev.find("rules ") != std::string::npos) names = "缺失:规则";
            if (dev.find("prim ") != std::string::npos) names += (names.empty() ? "" : ";") + std::string("缺失:原语");
            if (dev.find("def ") != std::string::npos) names += (names.empty() ? "" : ";") + std::string("缺失:词表");
            if (dev.find("dec ") != std::string::npos) names += (names.empty() ? "" : ";") + std::string("缺失:dec_lib");
            if (dev.find("math ") != std::string::npos) names += (names.empty() ? "" : ";") + std::string("缺失:sig_math_lib");
            // 逐概念注入（分号分隔）
            size_t p0 = 0;
            while (p0 < names.size()) {
                size_t p1 = names.find(';', p0);
                if (p1 == std::string::npos) p1 = names.size();
                inject_knowledge_broadcast(world, gen, names.substr(p0, p1 - p0));
                p0 = p1 + 1;
            }
        }
    }
    cache_guard_advlib_note_loaded();
    cache_guard_flush_advlib();   // 启动加载器/自举置的 pending 在此落盘（原子写·含 caches 段）
}


// 聚簇条目库·三库
// 按条目类型分两个库：0=代码 1=概念。存 brain_saves/；只保存和调用，不执行。
// 公式不入条目库：它有专门的验算库（sig_math_lib.json·验算自动并入·不走人工放行）。
// 文件形状与记忆库同族：{"lib":[ … ]}
// 条目：id / src / slots / refs / gen / state
// id = 序号（与内容解耦）
//   src   = 本体（代码条目=表达式片段｜公式条目=公式文本｜概念条目=概念名）
//   slots = 槽表：[{"dir":"in"|"out","kind":"num"}]
//   refs  = 跨条目参照：[{"lib":"code|concept","id":…}]
//   gen   = 入库代数
//   state = pending（待放行）｜admitted（成品）
void sig_lib_save();       // 前向声明（本 TU 定义在后）
int sig_admit_entry(const std::string& lib, const Json& e, int gen, std::string& err, std::string& id_out,
                    bool defer_save);
int sig_link_refs(const std::string& lib, const std::string& id,
                  const std::vector<std::pair<std::string, std::string>>& add,
                  const std::vector<std::pair<std::string, std::string>>& del,
                  int& n_add, int& n_del, std::string& err, bool defer_save);
int sig_lib_count(int t);
static const char* SIG_LIB_REL[2]  = {"/sig_code_lib.json", "/sig_concept_lib.json"};
static const char* SIG_LIB_NAME[2] = {"code", "concept"};
// id 前缀（库缩写）：让 id 全局唯一、日志里一眼能分出是哪个库
static const char* SIG_LIB_IDPFX[2] = {"co", "cp"};

struct SigSlot { std::string dir, kind; };
struct SigRef { std::string lib, id; };
struct SigEntry { std::string id, src; std::vector<SigSlot> slots; std::vector<SigRef> refs; int gen = 0; std::string state; };

static std::vector<SigEntry> g_sig_lib[2];
static std::mutex g_sig_lib_mu;   // 库结构锁：mini 绑定使 qa（act 并行段）出现写点——sig_lib 家族读写全走锁
static unsigned g_sig_seq[2] = {0, 0};      // **下一个 id 计数器**（序号分配）——id 与内容解耦，
                                            // 内容变（演化/变异）不会让 id 漂移 ⇒ refs 不会悬空。
static bool g_sig_corrupt[2] = {false, false};   // 自检未过 → 不覆盖原文件（对齐记忆库损坏守卫）
static bool g_sig_loaded[2] = {false, false};
static bool g_sig_dirty[2] = {false, false};   // 需落盘的库（只写 dirty）

static const Json* sig_jget(const Json& j, const char* k) { return j.get(k); }
static bool sig_lib_name_ok(const std::string& s) {
    for (int i = 0; i < 2; i++) if (s == SIG_LIB_NAME[i]) return true;
    return false;
}

// 条目自检：结构 + id 形态（`<库前缀>-<8 位序号>`）；返回错误描述（空串 = 通过）
static std::string sig_entry_check(const Json& e) {
    const Json* id = sig_jget(e, "id");
    if (!id || id->t != Json::STR || id->str.empty()) return "id 缺失/空";
    {
        size_t dash = id->str.find('-');
        bool pfx_ok = false;
        if (dash == 2) for (int i = 0; i < 2; i++) if (id->str.compare(0, 2, SIG_LIB_IDPFX[i]) == 0) pfx_ok = true;
        if (!pfx_ok) return "id 前缀非库缩写（co|cp）";
        if (id->str.size() - dash - 1 != 8) return "id 序号非 8 位";
        for (size_t k = dash + 1; k < id->str.size(); k++)
            if (id->str[k] < '0' || id->str[k] > '9') return "id 序号含非数字";
    }
    const Json* src = sig_jget(e, "src");
    if (!src || src->t != Json::STR || src->str.empty()) return "src 缺失/空";
    const Json* slots = sig_jget(e, "slots");
    if (!slots || slots->t != Json::ARR) return "slots 非数组";
    for (auto& s : slots->arr) {
        if (s.t != Json::OBJ) return "槽非对象";
        const Json* d = sig_jget(s, "dir");
        const Json* k = sig_jget(s, "kind");
        if (!d || d->t != Json::STR || (d->str != "in" && d->str != "out")) return "槽 dir 非法";
        if (!k || k->t != Json::STR || k->str.empty()) return "槽 kind 缺失";
    }
    const Json* refs = sig_jget(e, "refs");
    if (!refs || refs->t != Json::ARR) return "refs 非数组";
    for (auto& r : refs->arr) {
        if (r.t != Json::OBJ) return "参照非对象";
        const Json* rl = sig_jget(r, "lib");
        const Json* ri = sig_jget(r, "id");
        if (!rl || rl->t != Json::STR || !sig_lib_name_ok(rl->str)) return "参照 lib 非法";
        if (!ri || ri->t != Json::STR || ri->str.empty()) return "参照 id 缺失";
    }
    const Json* gen = sig_jget(e, "gen");
    if (!gen || gen->t != Json::NUM) return "gen 非数";
    const Json* st = sig_jget(e, "state");
    if (!st || st->t != Json::STR || (st->str != "pending" && st->str != "admitted")) return "state 非法";
    return "";
}

// 载入 + 自检（启动调一次）：缺文件 → 建空库；文件坏 → 标记不覆盖
void sig_lib_load_and_check() {
    for (int t = 0; t < 2; t++) {
        g_sig_lib[t].clear(); g_sig_corrupt[t] = false; g_sig_loaded[t] = false; g_sig_dirty[t] = false;
        std::string raw = mem_read(SIG_LIB_REL[t]);
        if (raw.empty()) {
            g_sig_loaded[t] = true; g_sig_dirty[t] = true;
            fprintf(stderr, "[sig] %s：缺文件 → 建空库\n", SIG_LIB_NAME[t]);
            continue;
        }
        Json root = jparse(raw);
        if (root.t != Json::OBJ) { g_sig_corrupt[t] = true; fprintf(stderr, "[sig] %s：解析失败 → 不覆盖原文件\n", SIG_LIB_NAME[t]); continue; }
        const Json* lib = sig_jget(root, "lib");
        if (!lib || lib->t != Json::ARR) { g_sig_corrupt[t] = true; fprintf(stderr, "[sig] %s：缺 lib 数组 → 不覆盖原文件\n", SIG_LIB_NAME[t]); continue; }
        int bad = 0;
        for (auto& e : lib->arr) {
            if (e.t != Json::OBJ) { bad++; continue; }
            std::string err = sig_entry_check(e);
            if (!err.empty()) { bad++; continue; }
            SigEntry se;
            se.id = sig_jget(e, "id")->str; se.src = sig_jget(e, "src")->str;
            se.gen = (int)sig_jget(e, "gen")->num; se.state = sig_jget(e, "state")->str;
            for (auto& s : sig_jget(e, "slots")->arr) se.slots.push_back({sig_jget(s, "dir")->str, sig_jget(s, "kind")->str});
            for (auto& r : sig_jget(e, "refs")->arr) se.refs.push_back({sig_jget(r, "lib")->str, sig_jget(r, "id")->str});
            g_sig_lib[t].push_back(se);
        }
        std::unordered_map<std::string, int> _seen;   // id 唯一（序号分配）·重复 = 不合规
        for (auto& se2 : g_sig_lib[t]) if (++_seen[se2.id] > 1) bad++;
        // 条目级不合规 ⇒ 跳过（它们没进内存）·其余照常可用。
        // corrupt 只标记**文件级损坏**（解析失败 / 缺 lib 数组·见上）——那种情况整库不可信，不覆盖原文件。
        // 引擎自写路径产出的条目恒合规（admit 校验 + 序号 id / release 只改 state / link_refs 校验，
        // save 按同一套字段落盘）⇒ 坏条目只来自文件被外部改动；对它不连坐、不拒写，只告警。
        if (bad)
            fprintf(stderr, "[sig] %s：%d 条不合规 → 已跳过·其余 %d 条可用（原文件未改动）\n",
                    SIG_LIB_NAME[t], bad, (int)g_sig_lib[t].size());
        // 下一个 id 计数器：从已有条目的最大序号续上（否则重启后新条目会与已有的撞号）
        for (auto& se3 : g_sig_lib[t]) {
            size_t dash = se3.id.rfind('-');
            if (dash == std::string::npos) continue;
            unsigned long long v = strtoull(se3.id.c_str() + dash + 1, nullptr, 10);
            if (v + 1 > g_sig_seq[t]) g_sig_seq[t] = (unsigned)(v + 1);
        }
        g_sig_loaded[t] = true;
        fprintf(stderr, "[sig] %s：自检 OK（%d 条）\n", SIG_LIB_NAME[t], (int)g_sig_lib[t].size());
    }
    sig_lib_save();   // 建库落盘（只写 dirty 库；不重写已有文件——防脏写丢未知字段）
    fprintf(stderr, "[sig] 两库合计 %d 条\n", sig_lib_count(0) + sig_lib_count(1));
}

// 落盘（三库各自写；自检未过的库不覆盖）
void sig_lib_save() {
    for (int t = 0; t < 2; t++) {
        if (g_sig_corrupt[t] || !g_sig_loaded[t] || !g_sig_dirty[t]) continue;
        std::string out = "{\"lib\":[";
        for (size_t i = 0; i < g_sig_lib[t].size(); i++) {
            if (i) out += ",";
            const SigEntry& e = g_sig_lib[t][i];
            out += "{\"id\":\"" + json_esc(e.id) + "\",\"src\":\"" + json_esc(e.src) + "\",\"slots\":[";
            for (size_t k = 0; k < e.slots.size(); k++) { if (k) out += ","; out += "{\"dir\":\"" + json_esc(e.slots[k].dir) + "\",\"kind\":\"" + json_esc(e.slots[k].kind) + "\"}"; }
            out += "],\"refs\":[";
            for (size_t k = 0; k < e.refs.size(); k++) { if (k) out += ","; out += "{\"lib\":\"" + json_esc(e.refs[k].lib) + "\",\"id\":\"" + json_esc(e.refs[k].id) + "\"}"; }
            out += "],\"gen\":" + std::to_string(e.gen) + ",\"state\":\"" + json_esc(e.state) + "\"}";
        }
        out += "]}\n";
        mem_atomic_write(SIG_LIB_REL[t], out);
        g_sig_dirty[t] = false;
    }
}

int sig_lib_count(int t) { std::lock_guard<std::mutex> _sl(g_sig_lib_mu); return (t >= 0 && t < 2) ? (int)g_sig_lib[t].size() : 0; }

// 概念链聚簇入库：链 (X,Y) → 两个概念节点条目 + refs 接线（正边）
// 语料命中的链由 concept_cluster_pass（post 串行段）调入——同 src 去重·refs 幂等·无重复接线
int concept_cluster_admit(uint32_t Xid, uint32_t Yid, int gen) {
    if (Xid == INVALID_ID || Yid == INVALID_ID || Xid == Yid) return 0;
    if (Xid >= g_rev.size() || Yid >= g_rev.size()) return 0;
    std::string sx = g_rev[Xid], sy = g_rev[Yid];
    if (sx.empty() || sy.empty()) return 0;
    std::string err, idx, idy;
    {   // X 节点条目
        Json e; e.t = Json::OBJ;
        Json sv; sv.t = Json::STR; sv.str = sx;
        e.obj.push_back({"src", sv});
        Json sl; sl.t = Json::ARR;
        e.obj.push_back({"slots", sl});
        Json rf; rf.t = Json::ARR;
        e.obj.push_back({"refs", rf});
        int rc = sig_admit_entry("concept", e, gen, err, idx, true);   // defer_save：攢批
        if (rc < 0) return 0;
    }
    {   // Y 节点条目
        Json e; e.t = Json::OBJ;
        Json sv; sv.t = Json::STR; sv.str = sy;
        e.obj.push_back({"src", sv});
        Json sl; sl.t = Json::ARR;
        e.obj.push_back({"slots", sl});
        Json rf; rf.t = Json::ARR;
        e.obj.push_back({"refs", rf});
        int rc = sig_admit_entry("concept", e, gen, err, idy, true);
        if (rc < 0) return 0;
    }
    // X → Y 正边接线（幂等）
    int na = 0, nd = 0;
    std::vector<std::pair<std::string, std::string>> add = {{"concept", idy}};
    sig_link_refs("concept", idx, add, {}, na, nd, err, true);
    sig_lib_save();   // 攢批收尾统一落盘
    return 1;
}

// 槽取值源（code 库）
// code 条目的槽表 {dir, kind} 取值源 = **从 EXPR 文本解析**：
//   out（恒 1 个）—— EXPR 求值产出一个数值；kind 恒 "num"（EXPR 是纯数值表达式·调不到原语）。
//   in（每个外部量 1 个）—— 标识符 token 且后面不跟 '('（= 变量，不是函数名）。
//   判据**复用引擎既有词法助手** `expr_toks_cached`（brain_words.cpp）——不自创扫描器。
// 放在库层的原因：任何入库路径（sig_admit 命令 / 认知层 / 外部 rpc）都自动带上槽，调用方不必各自解析。
static void code_slots_of(const std::string& src, std::vector<std::pair<std::string, std::string>>& out) {
    out.clear();
    std::string text = (src.rfind("EXPR:", 0) == 0) ? src : ("EXPR:" + src);   // 该助手内部按 substr(5) 剥前缀
    const std::vector<Tok>* toks = expr_toks_cached(text);
    if (toks) {
        std::unordered_set<std::string> seen;   // 同名变量是同一个输入量 ⇒ 只记一个 in
        for (size_t i = 0; i < toks->size(); i++) {
            if ((*toks)[i].t != Tok::VAR) continue;
            const std::string& v = (*toks)[i].var;
            if (v == "(") continue;                                   // 左括号栈标记，不是变量
            bool is_call = (i + 1 < toks->size() && (*toks)[i + 1].t == Tok::VAR && (*toks)[i + 1].var == "(");
            if (is_call) continue;                                     // 后面跟 '(' ⇒ 函数名，不是输入变量
            if (seen.insert(v).second) out.push_back({"in", "num"});
        }
    }
    out.push_back({"out", "num"});   // 求值产出 ⇒ 输出槽（恒 1 个；解析失败也保留，作为兜底）
}

// 入库申请：三库唯一写入口——state 恒 "pending"（待放行）。
// 引擎与认知层最多推到「待放行」——本函数没有写 admitted 的路径。
// id = 序号分配（与内容解耦）；同 src 重复 = 不新增（回已有 id）；库自检未过拒写（对齐损坏守卫）；落盘只写 dirty 库。
int sig_admit_entry(const std::string& lib, const Json& e, int gen, std::string& err, std::string& id_out,
                    bool defer_save) {
    int t = lib == SIG_LIB_NAME[0] ? 0 : lib == SIG_LIB_NAME[1] ? 1 : -1;
    if (t < 0) { err = "lib 非法（code|formula|concept）"; return -1; }
    if (g_sig_corrupt[t]) { err = "库自检未过·拒写"; return -1; }
    if (e.t != Json::OBJ) { err = "entry 须为对象"; return -1; }
    const Json* src = sig_jget(e, "src");
    if (!src || src->t != Json::STR || src->str.empty()) { err = "src 空"; return -1; }
    SigEntry ne;
    ne.src = src->str;
    const Json* slots = sig_jget(e, "slots");
    if (slots) {
        if (slots->t != Json::ARR) { err = "slots 须为数组"; return -1; }
        for (auto& s : slots->arr) {
            const Json* d = sig_jget(s, "dir"); const Json* k = sig_jget(s, "kind");
            if (!d || d->t != Json::STR || (d->str != "in" && d->str != "out") || !k || k->t != Json::STR || k->str != "num") { err = "槽非法（dir=in|out·kind=num）"; return -1; }
            ne.slots.push_back({d->str, k->str});
        }
    } else if (t == 0) {   // code 条目未带槽 ⇒ 按取值源自动填
        std::vector<std::pair<std::string, std::string>> sv;
        code_slots_of(ne.src, sv);
        for (auto& s : sv) ne.slots.push_back({s.first, s.second});
    }
    const Json* refs = sig_jget(e, "refs");
    if (refs) {
        if (refs->t != Json::ARR) { err = "refs 须为数组"; return -1; }
        for (auto& r : refs->arr) {
            const Json* rl = sig_jget(r, "lib"); const Json* ri = sig_jget(r, "id");
            if (!rl || rl->t != Json::STR || !sig_lib_name_ok(rl->str) || !ri || ri->t != Json::STR) { err = "参照 lib 非法"; return -1; }
            ne.refs.push_back({rl->str, ri->str});
        }
    }
    // id = 序号（与内容解耦）。
    // 去重改为**按 src 查重**：同 src 已有条目 ⇒ 不新增，但把已有 id 回给调用方（调用方要用它接 refs / 放行）。
    // **返回值三态**：>0 = 新增成功（库大小）；==0 = 已在库**未新增**（id_out 给已有 id）；
    for (auto& x : g_sig_lib[t]) if (x.src == ne.src) {
        id_out = x.id; err = "重复 src（同条目已在库）⇒ 未新增";
        return 0;
    }
    char _idb[24]; snprintf(_idb, sizeof _idb, "%s-%08u", SIG_LIB_IDPFX[t], g_sig_seq[t]++);
    // 形如 co-00000001：前缀=库缩写，序号定宽 8 位（同一前缀内字典序 = 数值序）
    ne.id = _idb;
    ne.gen = gen; ne.state = "pending";
    g_sig_lib[t].push_back(ne);
    g_sig_dirty[t] = true;
    // defer_save：攒批调用方（一次操作写多条）用它把落盘推到闸门末统一写一次；
    // 命令面（人工 admit / 放行）必须立即落盘——放行结果不能只留在内存里（现存调用方均不 defer）。
    if (!defer_save) sig_lib_save();
    id_out = ne.id; err.clear();
    return (int)g_sig_lib[t].size();
}

// 放行：pending → admitted——三库唯一写 admitted 的路径。
// 本函数只经 srv 的 sig_release 命令（人下命令=放行）触达。
// 出参：src（调用方作用引擎）｜t（0=code｜1=formula｜2=concept·作用分流在 srv：code 回注池·其余广播 L5）。
// 返回：0 成功；**-2 终态失败**（已放行过·不可重试 ⇒ 调用方撤标记）；-1 其他失败（可重试）。
int sig_release_entry(const std::string& lib, const std::string& id, std::string& err, std::string& src_out, int& t_out) {
    int t = lib == SIG_LIB_NAME[0] ? 0 : lib == SIG_LIB_NAME[1] ? 1 : -1;
    t_out = t;
    if (t < 0) { err = "lib 非法（code|formula|concept）"; return -1; }
    if (g_sig_corrupt[t]) { err = "库自检未过·拒写"; return -1; }
    for (auto& e : g_sig_lib[t]) {
        if (e.id != id) continue;
        // **-2 = 终态失败**：已放行过，重试也不可能成功 ⇒ 调用方应撤掉「预定放行」标记。
        // 其余 -1 是可重试的（不在库 ⇒ 先 admit；库自检未过 ⇒ 等自检过）⇒ 标记留着。
        if (e.state != "pending") { err = "state 非 pending（已放行过）"; return -2; }
        e.state = "admitted";
        g_sig_dirty[t] = true;
        sig_lib_save();   // 只写 dirty 库（守卫在 save 内）
        src_out = e.src; err.clear();
        return 0;
    }
    err = "id 不在库中";
    return -1;
}

// 按 src 反查条目 id（序号 id 与内容无关 ⇒ 只能按内容找；放行按 key 找 id 用）
// 找到 0（id_out = 条目 id）／不在 -1
int sig_lib_find_src(const std::string& lib, const std::string& src, std::string& id_out) {
    int t = lib == SIG_LIB_NAME[0] ? 0 : lib == SIG_LIB_NAME[1] ? 1 : -1;
    if (t < 0) return -1;
    for (auto& e : g_sig_lib[t]) if (e.src == src) { id_out = e.id; return 0; }
    return -1;
}

// 库内条目查询：按 id 取条目结构（只读，不改状态）
// 出参 = 槽表 slots（接口）+ 跨条目参照 refs（活写字段·本函数是唯一读入点）；出参可传 nullptr。
// 找到返回 0；不在库中返回 -1（不算错误·不填 err）。
int sig_lib_find(const std::string& lib, const std::string& id,
                 std::vector<std::pair<std::string, std::string>>* slots,
                 std::vector<std::pair<std::string, std::string>>* refs) {
    int t = lib == SIG_LIB_NAME[0] ? 0 : lib == SIG_LIB_NAME[1] ? 1 : -1;
    if (t < 0) return -1;
    for (auto& e : g_sig_lib[t]) {
        if (e.id != id) continue;
        if (slots) { slots->clear(); for (auto& s : e.slots) slots->push_back({s.dir, s.kind}); }
        if (refs)  { refs->clear();  for (auto& r : e.refs)  refs->push_back({r.lib, r.id}); }
        return 0;
    }
    return -1;
}

// refs 唯一写入口（地基）
// 建 refs / 改 refs / 删 refs 三者共用本函数。
// **共现对 = 聚簇**——
//   现存唯一调用方 = 概念簇**入库**时建接线（brain_srv.cpp sig_admit marked 分支）。
//   ⇒ 本函数**只改接线**，不新建条目、不改 state（state 只由放行改：sig_release_entry）。
// 幂等：add 里已存在的 refs 不重复加；del 里不存在的 refs 不算错（只计数）。
// 落盘：只写 dirty 库（corrupt 守卫在 sig_lib_save 内）。
// 不加"目标条目存在性"校验：refs 只在库内条目间建 ⇒ 悬空 refs 不可能产生（勿在此补）。
// 校验顺序：lib/id 先判，再整批校验 add（任一非法 ⇒ 整批拒，对齐 sig_admit_entry 的整批语义）。
int sig_link_refs(const std::string& lib, const std::string& id,
                  const std::vector<std::pair<std::string, std::string>>& add,
                  const std::vector<std::pair<std::string, std::string>>& del,
                  int& n_add, int& n_del, std::string& err, bool defer_save) {
    n_add = 0; n_del = 0;
    int t = lib == SIG_LIB_NAME[0] ? 0 : lib == SIG_LIB_NAME[1] ? 1 : -1;
    if (t < 0) { err = "lib 非法（code|formula|concept）"; return -1; }
    if (g_sig_corrupt[t]) { err = "库自检未过·拒写"; return -1; }
    SigEntry* pe = nullptr;
    for (auto& e : g_sig_lib[t]) if (e.id == id) { pe = &e; break; }
    if (!pe) { err = "id 不在库中"; return -1; }
    for (auto& r : add)
        if (!sig_lib_name_ok(r.first) || r.second.empty()) { err = "参照 lib 非法"; return -1; }
    for (auto& r : add) {   // 建 refs（幂等）
        bool has = false;
        for (auto& x : pe->refs) if (x.lib == r.first && x.id == r.second) { has = true; break; }
        if (has) continue;
        pe->refs.push_back({r.first, r.second}); n_add++;
    }
    for (auto& r : del) {   // 删 refs（不存在不算错）
        for (size_t k = 0; k < pe->refs.size(); k++) {
            if (pe->refs[k].lib == r.first && pe->refs[k].id == r.second) {
                pe->refs.erase(pe->refs.begin() + (long)k); n_del++; break;
            }
        }
    }
    if (n_add || n_del) { g_sig_dirty[t] = true; if (!defer_save) sig_lib_save(); }
    err.clear();
    return 0;
}
