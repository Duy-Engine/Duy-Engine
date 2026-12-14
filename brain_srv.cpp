#include "brain_core.h"
#include <chrono>
#include <cstdlib>

// C++ brain server（JSON 行协议服务端）
#ifdef _WIN32
#include <winsock2.h>   // 必须在 windows.h 之前（MSVC 下顺序错会报重定义）
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <deque>
#include <thread>
#include <mutex>
#include <sstream>
#include <condition_variable>
#include <atomic>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

static const char* g_save_dir = BRAIN_SAVE_DIR;
static std::vector<Unit> g_world;
static int g_gen = 0, g_target_n = 600, g_total_gens = 0;
static StatsMap g_stats = {
    {"shares",0},{"conflicts",0},{"withdraws",0},{"observes",0},{"wins",0},{"losses",0},
    {"restructures",0}
};
static std::map<int, Inject> g_injects;
static std::mutex g_lock;
static std::chrono::steady_clock::time_point g_start;
static FILE* g_walf = nullptr;
// WAL 大小上限：超限自动轮转 brain_wal.log → .old 并重开新文件·0=不限
static std::string g_wal_path;
static long long g_wal_max_bytes = 0;
static long long g_wal_rotations = 0;
// 周期任务节流：WAL、心跳、诊断与淘汰共用统一周期 STD_CMP(INTERVAL_SEC)（60 秒）。
// 间隔一律由 STD_CMP(...) 统一读取，不另设独立周期变量。
static std::chrono::steady_clock::time_point g_last_wal_t;
static std::atomic<long long> g_wal_bytes_atomic{0};   // 写线程维护·status 无锁读（防跨线程 ftell(FILE*)）
static long long g_ckpt_sec = 0;
static std::chrono::steady_clock::time_point g_last_ckpt_t;
static bool save_state(const std::string& tag, std::string* why = nullptr);   // 前置声明（run_gens 内自动存档用）·false = 快照/记忆库落盘失败


// 迷你 JSON
static std::string jesc(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o;
}
static std::string jdump(const Json& j) {
    switch (j.t) {
        case Json::NUL: return "null";
        case Json::NUM: {
            if (!std::isfinite(j.num)) return "null";   // 非有限浮点（inf/nan）无 JSON 字面量——回执位输出 null（协议合法性·防整条回执不可解析）
            char b[32]; snprintf(b, sizeof b, "%.10g", j.num); return b;
        }
        case Json::BOOL: return j.b ? "true" : "false";
        case Json::STR: return "\"" + jesc(j.str) + "\"";
        case Json::ARR: {
            std::string o = "[";
            for (size_t i = 0; i < j.arr.size(); i++) { if (i) o += ","; o += jdump(j.arr[i]); }
            return o + "]";
        }
        case Json::OBJ: {
            std::string o = "{";
            for (size_t i = 0; i < j.obj.size(); i++) { if (i) o += ","; o += "\"" + jesc(j.obj[i].first) + "\":" + jdump(j.obj[i].second); }
            return o + "}";
        }
    }
    return "null";
}
static Json jobj() { Json j; j.t = Json::OBJ; return j; }
static Json jnumv(double v) { Json j; j.t = Json::NUM; j.num = v; return j; }
static Json jstrv(const std::string& s) { Json j; j.t = Json::STR; j.str = s; return j; }

// 引擎操作
// WAL 轮转检查：ftell 即当前写入位置（追加模式单写者）·超限 → 关闭当前文件 → 转存为 .old → 重开新文件
static void wal_rotate_check() {
    if (!g_walf) return;
    long pos = ftell(g_walf);
    g_wal_bytes_atomic.store((long long)pos);   // 每代同步字节位（写线程持锁内·读方走 atomic）
    if (g_wal_max_bytes <= 0 || pos < g_wal_max_bytes) return;
    fclose(g_walf);
    std::string old = g_wal_path + ".old";
    remove(old.c_str());   // Windows rename 目标存在会失败，先删除已有 .old
    if (rename(g_wal_path.c_str(), old.c_str()) != 0) {
        fprintf(stderr, "[srv] WAL rotate rename failed: %s -> %s\n", g_wal_path.c_str(), old.c_str());
        g_walf = fopen(g_wal_path.c_str(), "ab");   // 重开并直接返回，避免继续落到下方再次 fopen 导致句柄泄漏
        return;
    }
    g_walf = fopen(g_wal_path.c_str(), "ab");
    g_wal_rotations++;
    fprintf(stderr, "[srv] WAL rotated #%lld at %.1f MB -> %s\n", g_wal_rotations, pos / STD_SET(BYTES_PER_MB), old.c_str());
}

// 崩溃日志/黑匣子
// 语义：引擎无常驻退出路径（for(;;) accept·无信号处理）——「干净退出」只能由外部工具杀前写 .stop_reason 标记
// 用途：让神经元了解崩溃病因（缺什么代码/是否内存溢出）→ 注入 崩溃:<病因> 认知 →
//   生态自行应对（自写缺失代码=WRITE_RULE 链·吞溢出的单元=生态行为——动作在规则层，本层只供病因）
// 病因来源：① OOM/未捕获异常处理器抢写 ② 心跳内存水位（MEM_HIGH 预警）③ LOAD 结果行（配置/代码缺失线索）
// 行类型：BOOT/HB(每 25 代)/STOP/CRASH/LOAD/INJECT·环形 64KB（crash_note·brain_core.cpp）
#include <psapi.h>
#include <new>
#include <exception>
static long mem_ws_mb() {   // 进程工作集（MB）·OOM 趋势预警用
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) return (long)(pmc.WorkingSetSize / 1048576);
    return -1;
}
// 死因抢写处理器：内存分配失败（bad_alloc → new_handler）·未捕获异常（terminate）——死亡瞬间留病因
static void crash_oom_handler() { crash_note("CRASH cause=OOM bad_alloc（内存溢出）"); std::abort(); }
static void crash_term_handler() { crash_note("CRASH cause=TERM 未捕获异常"); std::abort(); }
static void inject_crash_knowledge(const std::string& cause) {
    inject_knowledge_broadcast(g_world, g_gen, "崩溃:" + cause);
}
static std::string g_boot_source = "新生";   // restore 决策结果（报告用）——"快照<tag>" / "autosave" / "新生 genesis"
static long g_crash_prefix = -1;             // loaders 前 crash.log 字节数——崩溃检查只解析该前缀区段（防本次 LOAD 行污染病因分类）
// 启动自检：.stop_reason 消费（mem 载体层）+ 崩溃判定 + 病因分类 + 注入 + [boot] 决策报告
// 调用点：restore/genesis + adv_lib 自举之后·banner 之前（此时 LOAD/自举行已入黑匣子·计数可用）
static void crash_boot_check() {
    std::string reason;
    {
        reason = mem_read("/.stop_reason");   // 载体层统一读写
        remove((std::string(g_save_dir) + "/.stop_reason").c_str());
        while (!reason.empty() && (reason.back() == '\n' || reason.back() == '\r' || reason.back() == ' ')) reason.pop_back();
    }
    // 上次运行状态机（行 = "HH:MM:SS <内容>"·按子串匹配）：BOOT→OPEN·STOP→STOPPED·CRASH cause=（处理器死因·OOM/TERM）→CRASHED
    // 检测器自写 "CRASH cause=未知…" 后必跟 BOOT → 状态被 BOOT 覆盖为 OPEN（不误判·不重复注入）
    int st = 0;   // 0=NONE 1=OPEN 2=STOPPED 3=CRASHED
    std::string crashed_cause;
    int last_hb_gen = -1;   // 上次心跳 gen（丢失窗口量化）
    std::vector<std::string> tail;
    {
        std::string buf = mem_read("/log/crash.log");   // 载体层统一读
        if (g_crash_prefix >= 0 && (long)buf.size() > g_crash_prefix) buf.resize((size_t)g_crash_prefix);   // 只解析 loaders 前既有区段（防本次 LOAD 行污染病因分类）
        if (!buf.empty()) {
            size_t pos = 0;
            while (pos < buf.size()) {
                size_t eol = buf.find('\n', pos);
                if (eol == std::string::npos) eol = buf.size();
                std::string l = buf.substr(pos, eol - pos); pos = eol + 1;
                if (l.find(" BOOT ") != std::string::npos) st = 1;
                else if (l.find(" STOP ") != std::string::npos) st = 2;
                else if (l.find(" CRASH cause=") != std::string::npos) {
                    st = 3;
                    crashed_cause = (l.find("OOM") != std::string::npos) ? "内存溢出" : "未知(异常)";
                } else if (l.find(" HB gen=") != std::string::npos) {
                    size_t gp = l.find("gen=");
                    if (gp != std::string::npos) last_hb_gen = atoi(l.c_str() + gp + 4);
                }
                tail.push_back(l);
                if (tail.size() > 24) tail.erase(tail.begin());
            }
        }
    }
    // 病因分类（强杀无处理器死因时·扫黑匣子尾线索）：OOM/MEM_HIGH → 内存溢出；LOAD FAIL/NOFILE → 缺失
    std::string cause = "未知";
    for (auto& l : tail) {
        if (l.find("OOM") != std::string::npos || l.find("MEM_HIGH") != std::string::npos) { cause = "内存溢出"; break; }
        if (l.find("LOAD rules=FAIL") != std::string::npos || l.find("LOAD rules=NOFILE") != std::string::npos ||
            l.find("LOAD prims=FAIL") != std::string::npos || l.find("LOAD prims=NOFILE") != std::string::npos ||
            l.find("LOAD defs=FAIL") != std::string::npos || l.find("LOAD defs=NOFILE") != std::string::npos) cause = "缺失";
    }
    std::string last_state = "首次";
    if (!reason.empty()) {
        fprintf(stderr, "[crash] 上次停止: %s（预期·外部标记）\n", reason.c_str());
        crash_note("STOP reason=" + reason);
        last_state = "预期停止(" + reason + ")";
    } else if (st == 3) {
        // 处理器已留死因（OOM/未捕获异常）→ 注入已知病因·无需追加 CRASH 行
        fprintf(stderr, "[crash] 上次运行死于处理器记录病因: %s\n", crashed_cause.c_str());
        inject_crash_knowledge(crashed_cause);
        last_state = "崩溃(" + crashed_cause + ")";
    } else if (st == 1) {
        // 上次 BOOT 后无 STOP/无处理器死因 → 强杀/崩溃·按线索分类
        fprintf(stderr, "[crash] 检测到非干净退出（崩溃/强杀）·cause=%s\n", cause.c_str());
        crash_note("CRASH cause=" + cause);
        inject_crash_knowledge(cause);
        last_state = "崩溃(" + cause + ")";
    }
    int alive = 0;
    for (auto& u : g_world) if (u.alive) alive++;
    char b[256];
    snprintf(b, sizeof b, "BOOT gen=%d units=%zu alive=%d rules=%d prims=%d adv=%zu ws=%ldMB",
             g_gen, g_world.size(), alive, rules_count(), prim_count(), g_adv_lib.size(), mem_ws_mb());
    crash_note(b);
    // [boot] 决策报告（载体状态表 + 上次状态 + 配置来源 + 生态来源 + 丢失窗口）
    {
        int lost = (last_hb_gen > g_gen) ? last_hb_gen - g_gen : 0;
        std::string cfg;
        {
            auto slot_desc = [](CacheGuardCache& ec) {
                std::string s;
                if (!ec.src.empty()) s = "文件" + std::to_string(ec.last_n);
                if (ec.armed) s += "+武装";
                return s;
            };
            cfg = "rules=" + (g_cache_guard_rule.src.empty() ? std::string("空") : slot_desc(g_cache_guard_rule)) +
                  " prims=" + (g_cache_guard_prim.src.empty() ? std::string("内置") : slot_desc(g_cache_guard_prim));
        }
        char rb[512];
        snprintf(rb, sizeof rb, "[boot] 载体: %s | 上次: %s | 配置: %s | 生态: %s(gen=%d) | 丢失窗口: %d 代",
                 mem_carrier_report().c_str(), last_state.c_str(), cfg.c_str(), g_boot_source.c_str(), g_gen, lost);
        fprintf(stderr, "%s\n", rb);
        crash_note("BOOT-REPORT " + std::string(rb + 7));   // 去掉 [boot] 前缀·黑匣子行
    }
}

// 诊断行时间节流（本 TU 自持·惯例同 words 的 cache_guard_log_ok / core 的 distill_log_ok·不进公共头）：
// 60 秒窗口为主 + 代制兜底（短跑仍出图）。仅用于周期性诊断行·事件行（[dec-lib]/[HEALTH]…）不得套用。

static void run_gens(int n) {
    for (int i = 0; i < n; i++) {
        int g = g_gen + 1;
        g_rng.seed((uint64_t)g ^ RNG_GOLDEN);   // 世界流每代重播种（gen 派生）：代级操作（变异批/验算/世界 IO）的确定性随机
        one_gen(g_world, g, g_stats, g_injects);
        g_injects.erase(g);   // 已触发的注入即弃·防映射无限增长
        for (auto& u : g_world) u.gen = g;
        // [phase] neurogenesis 分段计时（与 one_gen [phase] 同口径·每 500 代汇总）
        static double _neuro_us = 0; static long long _neuro_n = 0;
        auto _t0n = std::chrono::steady_clock::now();
        g_world = neurogenesis(g_world, g_target_n, g, g_cap);
        _neuro_us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - _t0n).count();
        if (++_neuro_n >= 500) {
            fprintf(stderr, "[phase] n=%lld neurogenesis=%.2fms/gen\n", _neuro_n, _neuro_us / 1000.0 / _neuro_n);
            _neuro_us = 0; _neuro_n = 0;
        }
        g_gen = g;
        g_total_gens++;
        // 崩溃日志心跳（每 25 代·内存水位 + 生态画像——死前最近状态 = 病因/诊断线索）
        if (g_intern_new_since_gc > 30000u) gc_unit_keys(g_world, g_gen);   // 增长触发 GC（自适应演化速度）
        {
            static std::chrono::steady_clock::time_point _last_hb = std::chrono::steady_clock::now();
            auto _now_hb = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(_now_hb - _last_hb).count() >= STD_CMP(INTERVAL_SEC)) {
                _last_hb = _now_hb;
                int _alive = 0, _l6 = 0;
                for (auto& _u : g_world) if (_u.alive) { _alive++; if (_u.level >= 6) _l6++; }
                long _ws = mem_ws_mb();
                char _b[256];
                snprintf(_b, sizeof _b, "HB gen=%d alive=%d l6=%d units=%zu ws=%ldMB rules=%d prims=%d adv=%zu pipe=%.1f",
                         g_gen, _alive, _l6, g_world.size(), _ws, rules_count(), prim_count(), g_adv_lib.size(), g_pipe);
                crash_note(_b);
                if (_ws > 2048) crash_note("MEM_HIGH ws=" + std::to_string(_ws) + "MB");   // OOM 趋势预警（病因线索）
            }
        }
        // wal 按时间降频（每代写纯浪费）；间隔走统一周期 STD_CMP(INTERVAL_SEC)
        {
            auto _now_w = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(_now_w - g_last_wal_t).count() >= STD_CMP(INTERVAL_SEC)) {
                append_wal(g_walf, g_gen, g_stats);
                wal_rotate_check();   // WAL 大小上限检查（随写检查）
                g_last_wal_t = _now_w;
            }
        }
        // 周期自动存档：时间制（--ckpt-sec N 秒）
        bool _do_ckpt = false;
        if (g_ckpt_sec > 0) {
            auto _now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(_now - g_last_ckpt_t).count() >= (double)g_ckpt_sec) {
                _do_ckpt = true;
                g_last_ckpt_t = _now;
            }
        }
        if (_do_ckpt) {
            std::string why;
            if (!save_state("autosave", &why))
                fprintf(stderr, "[snap] autosave failed（gen=%d）: %s\n", g_gen, why.c_str());
        }
        // 机制存活巡检（与 autosave 同周期）：pred_err 聚合/self_err——机制死了日志报警
        if (_do_ckpt) {
            if (g_gen > (int)STD_CMP(HEALTH_CHECK_GEN) && g_stats["pred_checks"] <= 0.0)   // 预测机制存活在运行期检查（启动期尚无预测结算，检查会误报）
                fprintf(stderr, "[HEALTH] WARN: 预测结算计数为 0（gen=%d）——预测机制可能失效\n", g_gen);
        }
    }
}


// 宏观快照（L5/L6/L7 摘要·观察/归档·不用于恢复）：false = 写盘失败（调用方报错·不静默成功）
static bool save_macro_checkpoint(const std::string& path, const std::vector<Unit>& world, int gen) {
    FILE* f = fopen(path.c_str(), "w");
    if (!f) { fprintf(stderr, "[macro] open fail: %s\n", path.c_str()); return false; }
    int alive_n = 0; long long lvl_n[8] = {0}; double lvl_e[8] = {0};
    for (const auto& u : world) {
        if (!u.alive) continue;
        alive_n++;
        if (u.level >= 0 && u.level <= 7) { lvl_n[u.level]++; lvl_e[u.level] += u.energy; }
    }
    fprintf(f, "{\n\"format\":\"MACRO1\",\n\"gen\":%d,\n\"alive\":%d,\n\"units\":[", gen, alive_n);
    bool first = true;
    for (const auto& u : world) {
        if (!u.alive || u.level < 5) continue;
        if (!first) { fprintf(f, ",\n"); }
        first = false;
        double rel_w = 0; for (const auto& kv : u.relations) rel_w += std::abs(kv.second);
        float km_w = 0; if (u.level == 5) for (int _i : u.wmem_knowledge) km_w += u.world_mem[_i].weight(gen);
        fprintf(f, "{\"name\":\"%s\",\"level\":%d,\"tier\":\"%s\",\"spine\":%.1f,\"energy\":%.1f,\"age\":%d,\"act\":%.3f,\"val\":%.1f,\"x\":%.1f,\"y\":%.1f,\"rel_n\":%d,\"rel_w\":%.1f,\"mem_n\":%d,\"wm_n\":%d,\"km_n\":%d,\"km_w\":%.1f}",
                jesc(u.name).c_str(), u.level, u.tier.c_str(), u.spine, u.energy, u.age, u.activation, u.val_bias, u.x, u.y,
                (int)u.relations.size(), rel_w, (int)u.mem.size(), (int)u.world_mem.size(),
                u.level == 5 ? (int)u.wmem_knowledge.size() : 0, km_w);
    }
    fprintf(f, "],\n\"levels\":{");
    for (int i = 0; i <= 7; i++) {
        if (i) fprintf(f, ",");
        fprintf(f, "\"L%d\":{\"n\":%lld,\"avg_e\":%.1f}", i, lvl_n[i], lvl_n[i] ? lvl_e[i] / lvl_n[i] : 0.0);
    }
    fprintf(f, "},\n\"global\":{\"adv_lib\":%d,\"pred_hist\":%d,\"pipe\":%.1f}\n}\n",
            (int)g_adv_lib.size(), (int)g_pred_hist.size(), g_pipe);
    bool ok = !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        fprintf(stderr, "[macro] write fail: %s\n", path.c_str());
        std::remove(path.c_str());
        return false;
    }
    fprintf(stderr, "[macro] saved %s (gen %d)\n", path.c_str(), gen);
    return true;
}

static bool save_state(const std::string& tag, std::string* why) {
    std::string path = std::string(g_save_dir) + "/ckpt_" + tag + ".bin";
    bool ok_ckpt = save_checkpoint(path, g_world, g_gen);
    bool ok_mem = save_memory_lib();   // 记忆库整份落盘（lib + 生态缓存 caches 段·原子写；实现位于 brain_words.cpp 供共用）
    if (why) {
        if (!ok_ckpt) *why = "checkpoint write failed: " + tag;
        else if (!ok_mem) *why = "memory lib write failed";
    }
    return ok_ckpt && ok_mem;
}


// 命令处理
// 运行时装载体装载（启动装载 + reload rules 共用）：规则 / 攻击目标 / 代码库 / 进食定义
// 三库（聚簇条目库）载入 + 自检：定义在 brain_mem.cpp（文件解析归载体层）
void sig_lib_load_and_check();
void sig_status_report();   // 认知层骨架（brain_signals.cpp）：状态面
void sig_ready_load();      // 候选区载入（brain_signals.cpp·启动时）
int sig_lib_find_src(const std::string& lib, const std::string& src, std::string& id_out);   // 按 src 反查条目 id
int sig_link_refs(const std::string& lib, const std::string& id,
                  const std::vector<std::pair<std::string, std::string>>& add,
                  const std::vector<std::pair<std::string, std::string>>& del,
                  int& n_add, int& n_del, std::string& err, bool defer_save = false);   // refs 唯一写入口
int sig_admit_entry(const std::string& lib, const Json& e, int gen, std::string& err, std::string& id_out, bool defer_save = false);   // 三库唯一写入口：只写 pending（brain_mem.cpp）
int sig_release_entry(const std::string& lib, const std::string& id, std::string& err, std::string& src_out, int& t_out);   // 放行 pending→admitted（brain_mem.cpp·唯一 admitted 写路径·人经命令触达）。返回 0 成功 / -2 终态失败（已放行过）/ -1 可重试失败
void sig_code_cands_top(std::vector<std::pair<std::string, float>>& out, int n);   // 代码线待验批次暴露（brain_signals.cpp·按强度 top N）
int sig_code_ready_count();                                // 候选区计数（验过的代码对）
// 标记：人工 / 人格层 LA 打「预定放行」标志，不落盘（候选区条目上的标志位）
void sig_mark_ready(const std::string& lib, const std::string& key, bool on);
void sig_marked_keys(const std::string& lib, std::vector<std::string>& out);
int sig_marked_count(const std::string& lib);
// 候选区无自动淘汰——清理由人/人格层按需发命令（可保护 marked）
int sig_clear_ready(const std::string& lib, bool keep_marked);
bool sig_is_marked(const std::string& lib, const std::string& key);
void sig_ready_list(const std::string& lib, std::vector<std::pair<std::string, float>>& out);
int sig_ready_count(const std::string& lib);
int sig_sandbox_verify(bool load,
                       std::unordered_map<std::string, int>& exec_n, std::string& err);   // 纯求值器：认知层判定（brain_signals.cpp）
static void load_runtime_tables() {
    load_rules(std::string(g_save_dir) + "/brain_rules.json");
    load_attack_targets(std::string(g_save_dir) + "/attack_targets.json");
    load_code_lib(std::string(g_save_dir) + "/code_lib.txt");
    load_feed_targets(std::string(g_save_dir) + "/feed_targets.json");
    orchestrator_tables_load();   // 任务编排器声明表（缺表/坏表 = 拒绝启动·reload rules 可热换）
}

// 【通道归属】两条装载形态各绑一个岗位，**不可互换**：
//   v1 = 命令态/离散事件（inject）→ 绑「放行后 → 真引擎」的作用接口。
//   v2 = 文件态/持久初始条件（code_lib.txt）→ 绑「认知层 → 沙箱」的验证装载（沙箱非引擎·不受放行约束）。
//   硬约束：① v1 的触发者只能是**人/人格层 LA**；
//   ② v1 **不得挂进启动序列**（= 引擎自己作用自己 = 绕过放行）·启动序列不得回填；
//   ③ v2 文件态**不得绕过放行用于作用岗**——判据是「**写入动作是否经放行**」，**不是「是否持久」**
//   （放行走 code_lib.txt 才是正规通道；写一次永久生效 = 放行决定的延续，
//   与 concept 挂 wmem 随快照 restore 恢复同构 ⇒ 不算绕过。落地见本函数 code 分支的双写）；
//   ④ v1 命令态**不得用于验证岗**（运行期事件不可复现 + 施加状态 ⇒ 判别力失效）。
//   候选暴露线（引擎 → 认知层·归纳原料）走代码线暴露 sig_code_cands_top，**不是 inject**，别算进 v1。
// code → g_code_pool：片段级回注（ 术语「内容回注」·形态对齐 dec_lib reinject——brain_words.cpp [dec-lib] 段裸 src 入池）
// concept/formula → inject level=5 错代排程：组装级广播（定向注入既有机制·mech_inject 广播挂载全部 L5 单位
//   = 层级的财产·效应由群体涌现）。与片段级回注是两条线：广播载荷不带 EXPR: 前缀（mech_inject 前缀入池属片段级行为）。
// 唯一调用方 = sig_release 命令（人下命令=放行·即时作用）；启动序列不调用本函数，重启后仍复用该命令入口。
// 候选区 key → 两端 src。**入库**与**放行**两处共用。
// 键 = cooc_key(a,b)：code ⇒ 两条 EXPR 原文；concept ⇒ 两个 intern id 的十进制串（再查 g_rev）。
static bool ready_srcs(const std::string& rlib, const std::string& k, std::string& sa, std::string& sb) {
    std::string a, b;
    if (!cooc_key_split(k, a, b)) return false;
    if (rlib == "code") { sa = a; sb = b; return true; }   // 键里就是原文，无需反查
    uint32_t ia = (uint32_t)strtoul(a.c_str(), nullptr, 10), ib = (uint32_t)strtoul(b.c_str(), nullptr, 10);
    if (ia >= g_rev.size() || ib >= g_rev.size()) return false;
    sa = g_rev[ia]; sb = g_rev[ib];   // intern 反转表里的概念原文
    return true;
}

// wire = 接线标签（可空）。**只在组装级（concept/formula 的 inject 广播）生效**：
// 片段级 code 走 code_lib.txt 文件态装载——该格式不带标签，挂载时由引擎随机打标签 ⇒ 无法定向。
// 若要让 code 也按接线标签挂载，需引擎侧扩展装载格式（改动既有机制），当前不支持。
static void sig_apply_admitted(int t, const std::string& src_raw, const std::string& wire) {
    std::string src;
    src.reserve(src_raw.size());
    for (char ch : src_raw) src += (ch == '\n' || ch == '\r') ? ' ' : ch;   // 换行→空格（单行文本记忆·对齐装载 v2 code_lib 行式）
    // 库条目 src = 含 "EXPR:" 的原文（与共现/组装算 id 同口径）；池里与 code_lib 行需要**裸代码文本**
    // ⇒ 此处剥掉一次前缀（重复前缀会变成 EXPR:EXPR:xxx）。
    std::string body = (src.rfind("EXPR:", 0) == 0) ? src.substr(5) : src;
    if (t == 0) {   // 0=code（SIG_LIB_NAME 序·brain_mem.cpp）
        // 放行后 code 的作用 = 写入引擎**既有的正规代码库** code_lib.txt：
        //   ① 这是引擎既有入口：启动时 load_code_lib 将文件内容读入代码池；
        //      修改文件后执行 `reload code` 即时生效。
        //   ② code_lib.txt **不在 feed_targets 里** ⇒ 不会被 consume 删除 ⇒ 内容持久；
        //   ③ 内容持久并在重启时自动装载 ⇒ 「成品以三个库为准」**自动成立**（不需要额外回填动作）。
        //   合规判据是「**写入动作是否经放行**」——写入发生在本函数（唯一调用方 = sig_release，由人/LA 放行）即合规；
        //   "持续生效" ≠ "绕过放行"（与 concept 挂入 wmem 后随快照 restore 恢复同构：一次放行、持续有效）。
        //   形态 = **双写**：追加一行落盘（持久）+ 该行入池（当下生效）。
        //   注意：**只追加新行**——load_code_lib 是整文件入池，整文件 reload 会把已有条目重复灌一遍。
        //   不会重复：sig_release_entry 有 state 守卫（非 pending 拒放行）⇒ 同一条目只会放行一次。
        //   沙箱使用的 code_lib.txt 位于**子进程私有 CWD**，属引擎外试验场，与生产目录中的文件隔离。
        {
            std::string buf;
            read_file_all(std::string(g_save_dir) + "/code_lib.txt", buf);   // 读不到 = 文件还不存在·从空开始
            std::string line = "EXPR:" + body;   // body 已剥前缀（库条目 src 带 EXPR:·不剥会重复）
            // 去重：整文件 reload 是**全量入池**，重复行会把同一段代码灌两遍 ⇒ 已有该行就不追加。
            // 按行解析并容忍行尾 '\r'：若按整段文本匹配，文件一旦被 Windows 编辑器存成 CRLF，
            //   检测会失效并让重复静默回涨；因此按 '\n' 切行、剥掉行尾 '\r' 后再整行比较。
            bool exists = false;
            for (size_t p = 0; p < buf.size();) {
                size_t nl = buf.find('\n', p);
                if (nl == std::string::npos) nl = buf.size();
                size_t e = nl;
                if (e > p && buf[e-1] == '\r') e--;   // 行尾 CRLF → 剥 '\r'
                if (buf.compare(p, e - p, line) == 0) { exists = true; break; }
                p = nl + 1;
            }
            if (!exists) {
                if (!buf.empty() && buf.back() != '\n') buf += '\n';
                buf += line + "\n";
                mem_atomic_write("/code_lib.txt", buf);
                // **池入点必须与落盘同一条件**（push_back 须在 if 之内）
                //   ⇒ 内容已在库里时仍往 `g_code_pool` 塞一份。而池是**带重复的 vector**、采集按
                //   `pool[firand(0, size-1)]` 均匀取样（brain_mech.cpp）⇒ 重复条目 = 该段代码被吃到的
                //   概率被放大。触发路径：候选区按 60 秒整批重建后，已放行的同一内容会被反复重新确认、
                //   重新放行（`sig_lib_entry` 的 state 守卫只防"同一条目放两次"，不防"同一内容再次成为候选"）。
                g_code_pool.push_back(body);   // 池里是裸代码文本
                fprintf(stderr, "[sig] release code -> code_lib.txt (+1 line)\n");
            } else {
                // **放行要排除重复内容** ⇒ 已在库里 = 内容已生效，池里也不再叠一份
                fprintf(stderr, "[sig] release code -> 内容已在 code_lib.txt·跳过（落盘与入池都不重复）\n");
            }
        }
        return;
    }
    Inject inj;   // mval/mdecay 用结构默认（0.5/0.9·同 inject 命令无 memory 段时的挂载值）
    inj.has = true; inj.type = "text"; inj.text = src;
    // **必须**置 has_memory + mtype：`mech_inject` 只在这条分支里 remember() 挂载记忆
    inj.has_memory = true; inj.mtype = "text";
    if (!wire.empty()) inj.mwho = wire;   // 定向接线标签（`brain_mech.cpp` 既有通道）
    inj.level = 5;   // 广播到 L5 层（L5=认知层位置·引擎层级使用裸数字惯例）
    fprintf(stderr, "[sig] release -> inject L5 广播（wire=%s）\n", wire.empty() ? "-" : wire.c_str());
    int g = g_gen + 1;
    while (g_injects.find(g) != g_injects.end()) g++;   // 错代排程：每条独立挂载（独立衰减/蒸馏）·不覆盖既有排程
    g_injects[g] = inj;
}

// 命令应答样板（命令面共用·仍留本 TU static·序列化面不公共化）
// 成功应答：{ok:1, cmd, ...extras}
static std::string reply_json(const char* cmdname, const std::vector<std::pair<const char*, Json>>& extra = {}) {
    Json r = jobj();
    r.obj.push_back({"ok", jnumv(1)});
    if (cmdname) r.obj.push_back({"cmd", jstrv(cmdname)});
    for (auto& kv : extra) r.obj.push_back({kv.first, kv.second});
    return jdump(r);
}
// 失败应答：{ok:0, cmd, error}
static std::string reply_err(const char* cmdname, const std::string& error) {
    Json r = jobj();
    r.obj.push_back({"ok", jnumv(0)});
    r.obj.push_back({"cmd", jstrv(cmdname)});
    r.obj.push_back({"error", jstrv(error)});
    return jdump(r);
}
// 长应答起头（字段间夹语句/循环时用）：{ok:1, cmd}
static Json reply_begin(const char* cmdname) {
    Json r = jobj();
    r.obj.push_back({"ok", jnumv(1)});
    if (cmdname) r.obj.push_back({"cmd", jstrv(cmdname)});
    return r;
}
// reload 域表：what → 装载动作（返回回执附加字段）——新增域只加一行
struct ReloadEntry {
    const char* what;
    Json (*extra)();
};
static const ReloadEntry RELOAD_TABLE[] = {
    {"corpus",     []{ load_corpus_isa(std::string(g_save_dir) + "/corpus_isa.txt"); return jobj(); }},
    {"rules",      []{ load_runtime_tables(); return jobj(); }},
    {"primitives", []{ load_primitives(std::string(g_save_dir) + "/primitives.json");
                       load_rules(std::string(g_save_dir) + "/brain_rules.json");
                       Json j = jobj();
                       j.obj.push_back({"primitives", jnumv(prim_count())});
                       j.obj.push_back({"rules", jnumv(rules_count())});
                       return j; }},
    {"code",       []{ load_code_lib(std::string(g_save_dir) + "/code_lib.txt");
                       load_feed_targets(std::string(g_save_dir) + "/feed_targets.json");
                       Json j = jobj(); j.obj.push_back({"pool", jnumv((int)g_code_pool.size())}); return j; }},
    {"feed",       []{ load_feed_targets(std::string(g_save_dir) + "/feed_targets.json");
                       Json j = jobj(); j.obj.push_back({"targets", jnumv((int)g_feed_targets.size())}); return j; }},
    {"probe",      []{ int n = load_probe_targets(std::string(g_save_dir) + "/probe_targets.json");
                       Json j = jobj(); j.obj.push_back({"targets", jnumv(n)}); return j; }},
    {"env",        []{ int n = load_env_allow(std::string(g_save_dir) + "/env_allow.json");
                       Json j = jobj(); j.obj.push_back({"keys", jnumv(n)}); return j; }},
    {"file",       []{ int n = load_file_paths(std::string(g_save_dir) + "/file_paths.json");
                       Json j = jobj(); j.obj.push_back({"roots", jnumv(n)}); return j; }},
    {"proc",       []{ int n = load_proc_allow(std::string(g_save_dir) + "/proc_allow.json");
                       Json j = jobj(); j.obj.push_back({"cmds", jnumv(n)}); return j; }},
};
static std::string handle_shadow(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "shadow") {
        // 组件沙箱（shadow）：{text} → 隔离执行 .duy 组件（临时 Unit+世界副作用守门）→ 观测回执
        const Json* _st = req.get("text");
        if (!_st || _st->t != Json::STR) return reply_err("shadow", "missing text（完整 .duy 组件内容）");
        const Json* _sn = req.get("n");   // 可选：n≥2 = 指纹采样模式（N 组固定种子随机输入→行为指纹）
        Json _rj;
        std::string _serr;
        bool _sok = false;
        {
            std::lock_guard<std::mutex> _rlk(g_lock);   // 持 g_lock（读表/合成单位不进真 world）
            _sok = (_sn && _sn->t == Json::NUM && _sn->num >= 2)
                       ? shadow_fingerprint_run(_st->str, (int)_sn->num, req.get("args"), _rj, _serr)
                       : shadow_component_run(_st->str, req.get("args"), _rj, _serr);
        }
        if (!_sok) {
            Json r = reply_begin("shadow");
            r.obj.push_back({"error", jstrv(_serr)});
            if (_rj.t == Json::OBJ) r.obj.push_back({"detail", std::move(_rj)});   // 守门拒绝时带 rejected_vops 明细
            return jdump(r);
        }
        Json r = reply_begin("shadow");
        if (_rj.t == Json::OBJ) for (auto& kv : _rj.obj) r.obj.push_back({kv.first, std::move(kv.second)});
        return jdump(r);   // 观测回执：key/steps/vops/eff/ret_slot/ret_has/ret_value/shadow_mem/precision
    }
    return "";
}
static std::string handle_refactor(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "refactor") {
        // 重构命令（refactor）：{file, text} → 白名单写 duy/gen_*.duy → 重载生效——reply = 完成声明
        const Json* _rf = req.get("file");
        const Json* _rt = req.get("text");
        if (!_rf || _rf->t != Json::STR || !_rt || _rt->t != Json::STR)
            return reply_err("refactor", "missing file+text（file=gen_*.duy·text=完整 .duy 内容）");
        const Json* _rr = req.get("render");   // 可选：演化位表达式 → VERIFY_LIB 候选批（复用候选与验算管线）
        const Json* _rs = req.get("semantic");
        const Json* _rc = req.get("cases");    // 可选：锚点验收（TSV：输入<TAB>期望 \n...——shadow 逐条跑·回执通过数）
        std::string _rerr;
        std::string _rkey;
        bool _rok = false;
        {
            std::lock_guard<std::mutex> _rlk(g_lock);   // 持 g_lock 代间执行
            _rok = refactor_apply(_rf->str, _rt->str, g_gen,
                                  (_rr && _rr->t == Json::STR) ? _rr->str : "",
                                  (_rs && _rs->t == Json::STR) ? _rs->str : "",
                                  (_rc && _rc->t == Json::STR) ? _rc->str : "", _rkey, _rerr);
        }
        if (!_rok) return reply_err("refactor", _rerr);
        Json r = reply_begin("refactor");
        r.obj.push_back({"written", jnumv((double)_rt->str.size())});
        r.obj.push_back({"file", jstrv(_rf->str)});
        r.obj.push_back({"primitives", jnumv((double)prim_count())});
        r.obj.push_back({"gen", jnumv((double)g_gen)});
        // 锚点验收：gen 件发布即验收——shadow 逐条执行 cases，回执通过数 + 失败明细
        if (_rc && _rc->t == Json::STR && !_rc->str.empty()) {
            const PrimDef* _pd = prim_find(_rkey);
            std::vector<std::pair<std::string, char>> _ps;
            if (_pd) _ps = _pd->params;   // 形参序（args 键名 = 形参名·shadow_apply_args 同映射）
            int _n = 0, _pass = 0;
            Json _fail; _fail.t = Json::ARR;
            std::istringstream _cs(_rc->str);
            std::string _cl;
            while (std::getline(_cs, _cl)) {
                if (!_cl.empty() && _cl[0] == '#') continue;   // 注释行
                size_t _tab = _cl.find('\t');
                if (_tab == std::string::npos) continue;
                std::string _inp = _cl.substr(0, _tab), _want = _cl.substr(_tab + 1);
                float _wv = (float)atof(_want.c_str());
                Json _args; _args.t = Json::OBJ;
                {
                    std::istringstream _is(_inp);
                    std::string _tok;
                    size_t _pi = 0;
                    while (_is >> _tok && _pi < _ps.size()) {
                        const std::string& _pn = _ps[_pi].first;
                        Json _v;
                        if (_ps[_pi].second == 'n') { _v.t = Json::NUM; _v.num = atof(_tok.c_str()); }
                        else { _v.t = Json::STR; _v.str = _tok; }
                        _args.obj.push_back({_pn, std::move(_v)});
                        _pi++;
                    }
                }
                Json _rj;
                std::string _serr;
                if (shadow_component_run(_rt->str, &_args, _rj, _serr)) {
                    const Json* _gv = _rj.get("ret_value");
                    const Json* _gh = _rj.get("ret_has");
                    float _got = (_gh && _gh->num > 0.5 && _gv) ? (float)_gv->num : 0.0f;
                    _n++;
                    if (std::fabs(_got - _wv) < 1e-6) { _pass++; continue; }
                    Json _f; _f.t = Json::OBJ;
                    _f.obj.push_back({"inp", jstrv(_inp)});
                    _f.obj.push_back({"want", jnumv((double)_wv)});
                    _f.obj.push_back({"got", jnumv((double)_got)});
                    if (_fail.arr.size() < 5) _fail.arr.push_back(std::move(_f));
                } else {
                    _n++;
                    Json _f; _f.t = Json::OBJ;
                    _f.obj.push_back({"inp", jstrv(_inp)});
                    _f.obj.push_back({"error", jstrv(_serr)});
                    if (_fail.arr.size() < 5) _fail.arr.push_back(std::move(_f));
                }
            }
            Json _cj; _cj.t = Json::OBJ;
            _cj.obj.push_back({"n", jnumv((double)_n)});
            _cj.obj.push_back({"passed", jnumv((double)_pass)});
            if (!_fail.arr.empty()) _cj.obj.push_back({"failed", std::move(_fail)});
            r.obj.push_back({"key", jstrv(_rkey)});
            r.obj.push_back({"cases", std::move(_cj)});
        }
        return jdump(r);   // 完成声明：written/file/primitives/gen[/key/cases]
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_reload(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    // reload 统一入口：按 RELOAD_TABLE 的 what 域分发装载（corpus/rules/primitives/code/feed/probe/env/file/proc）
    std::string _reload_what;
    if (cmd == "reload") {
        const Json* _rw = req.get("what");
        if (!_rw || _rw->t != Json::STR) {
            return reply_err("reload", "missing what=concept|corpus|dims|rules|primitives|code|feed|probe");
        }
        _reload_what = _rw->str;
    }
    for (auto& e : RELOAD_TABLE) {
        if (_reload_what == e.what) {
            std::lock_guard<std::mutex> _rlk(g_lock);   // 持 g_lock 代间执行（覆盖 EVENT_SIM/post 并行段）
            Json extra = e.extra();
            Json r = reply_begin("reload");
            r.obj.insert(r.obj.end(), extra.obj.begin(), extra.obj.end());
            return jdump(r);
        }
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_write_prim(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "write_prim") {   // 引擎自写接口：原语定义落盘 + 入内存 + 规则重校验（路径限 brain_saves/）
        const Json* k = req.get("key");
        const Json* sc = req.get("scope");
        const Json* pa = req.get("params");
        const Json* de = req.get("desc");
        PrimDef d;
        if (k && k->t == Json::STR) d.key = k->str;
        if (de && de->t == Json::STR) d.desc = de->str;
        if (sc && sc->t == Json::STR) {
            if (sc->str == "per_unit") d.per_unit = true;
            else if (sc->str == "per_gen") d.per_unit = false;
            else {
                return reply_err("write_prim", "scope 非法（须 per_unit/per_gen）");
            }
        }
        // 执行时态（prim_run·与 prim_parse_def 同一粘连语法）：unit 缺省 / once / everyN
        const Json* rn = req.get("run");
        if (rn) {
            if (rn->t != Json::STR) return reply_err("write_prim", "run 非字符串");
            if (rn->str == "once") d.run_mode = RUN_ONCE;
            else if (rn->str.rfind("every", 0) == 0) {
                d.run_mode = RUN_EVERY;
                d.run_every = atoi(rn->str.c_str() + 5);
                if (d.run_every <= 0) return reply_err("write_prim", "run every 周期非法（须正整数·如 every500）");
            }
            else if (rn->str != "unit") return reply_err("write_prim", "run 非法（unit/once/everyN）");
        }
        if (pa && pa->t == Json::OBJ)
            for (auto& kv : pa->obj) {
                char t = 0;
                if (kv.second.t == Json::STR) {
                    const std::string& ts = kv.second.str;
                    if (ts == "num") t = 'n'; else if (ts == "str") t = 's'; else if (ts == "arr") t = 'a'; else if (ts == "expr") t = 'e';
                }
                d.params.push_back({kv.first, t});
            }
        std::lock_guard<std::mutex> _lk(g_lock);
        // 只新增不覆盖：命令契约 = key/scope/params/desc/run，表达不了 ret/steps；
        // 覆盖会抹掉未提交的字段（ret 空 ⇒ 规则 step 的 ret_vm 为空 ⇒ 运行期取不到返回值）。
        if (prim_find(d.key))
            return reply_err("write_prim", "原语已存在（write_prim 只新增；覆盖请改 primitives.json 后 reload primitives）: " + d.key);
        std::string err = prim_upsert_save(std::string(g_save_dir) + "/primitives.json", d);
        if (!err.empty()) return reply_err("write_prim", err);
        Json r = reply_begin("write_prim");
        r.obj.push_back({"primitives", jnumv(prim_count())});
        load_primitives(std::string(g_save_dir) + "/primitives.json");   // 自写原语后重载——缓存 src 与记忆库随文件同步，避免生态缓存滞后
        load_rules(std::string(g_save_dir) + "/brain_rules.json");   // 新 schema 生效（新原语可被规则引用/字段收紧即时拒绝）
        r.obj.push_back({"rules", jnumv(rules_count())});
        return jdump(r);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_priority(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "priority") {   // 进程优先级热调（引擎自我管理）：level=high|normal|below|?（?=查询当前）
        const Json* lv = req.get("level");
        std::string want = lv && lv->t == Json::STR ? lv->str : "?";
        HANDLE _self = GetCurrentProcess();
        if (want == "high") SetPriorityClass(_self, HIGH_PRIORITY_CLASS);
        else if (want == "normal") SetPriorityClass(_self, NORMAL_PRIORITY_CLASS);
        else if (want == "below") SetPriorityClass(_self, BELOW_NORMAL_PRIORITY_CLASS);
        DWORD _now = GetPriorityClass(_self);
        const char* _lbl = "other";
        if (_now == HIGH_PRIORITY_CLASS) _lbl = "high";
        else if (_now == NORMAL_PRIORITY_CLASS) _lbl = "normal";
        else if (_now == BELOW_NORMAL_PRIORITY_CLASS) _lbl = "below";
        return reply_json("priority", {{"level", jstrv(_lbl)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_status(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "status") {
        // 无锁近似快照：只读标量/容器 size，不解引用；写侧在 g_lock 内（auto 每代让锁、step n 整段持锁）。
        // 不抢 g_lock——否则 step n 会让状态查询阻塞整条命令。允许落后一代或瞬时值；要 TSan 干净走原子发布，不在此加锁。
        Json r = reply_begin("status");
        r.obj.push_back({"gen", jnumv(g_gen)});
        r.obj.push_back({"units", jnumv((int)g_world.size())});
        double up = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
        r.obj.push_back({"uptime_s", jnumv(up)});
        r.obj.push_back({"total_gens", jnumv(g_total_gens)});
        r.obj.push_back({"primitives", jnumv(prim_count())});   // 原语定义数（primitives.json）
        // 装载感知：暴露 skip/拒绝明细，让漏配置在第一代即被看见
        {
            std::string _lrj = load_report_json();
            Json lr = jparse(_lrj);
            if (lr.t == Json::OBJ) r.obj.push_back({"load_report", std::move(lr)});
        }
        r.obj.push_back({"rules", jnumv(rules_count())});       // 存活规则数（schema 校验后）
        // WAL 状态：当前写入位置/上限/轮转次数（atomic 读·不碰 FILE*）
        r.obj.push_back({"wal_bytes", jnumv((double)g_wal_bytes_atomic.load())});
        r.obj.push_back({"wal_max_bytes", jnumv((double)g_wal_max_bytes)});
        r.obj.push_back({"wal_rotations", jnumv((double)g_wal_rotations)});
        return jdump(r);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_trigger(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "trigger") {
        const Json* op = req.get("op");
        const Json* nm = req.get("name");
        std::lock_guard<std::mutex> lk(g_lock);
        if (op && op->str == "set" && nm && !nm->str.empty()) {
            const Json* vl = req.get("val");
            g_trig[nm->str] = vl ? (float)(vl->t == Json::STR ? atof(vl->str.c_str()) : vl->num) : 1.0f;
        } else if (op && op->str == "clear" && nm) {
            g_trig.erase(nm->str);
        } else if (op && op->str == "list") {
            Json r = reply_begin("trigger");
            for (auto& kv : g_trig) r.obj.push_back({"trig_" + kv.first, jnumv(kv.second)});
            return jdump(r);
        }
        return reply_json("trigger");
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_step(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "step") {
        const Json* n = req.get("n");
        int ngen = n ? (int)n->num : 1;
        std::lock_guard<std::mutex> lk(g_lock);
        run_gens(ngen);
        return reply_json("step", {{"gen", jnumv(g_gen)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

// 快照 tag 直接拼文件名：先挡非法路径字符/控制符/超长，避免把可校验的错误拖到 fopen 才暴露。
// 允许中文等 UTF-8 字节；只禁 Windows 保留字符与首尾空格/尾点。
static constexpr size_t TAG_MAX_BYTES = 64;   // 操作面协议上限（文件名长度约束）·非引擎机制参数
static bool tag_valid(const std::string& tag, std::string& err) {
    if (tag.empty()) { err = "empty tag"; return false; }
    if (tag.size() > TAG_MAX_BYTES) { err = "tag too long (max " + std::to_string(TAG_MAX_BYTES) + " bytes)"; return false; }
    if (tag.front() == ' ' || tag.back() == ' ' || tag.back() == '.') { err = "tag has leading/trailing space or trailing dot"; return false; }
    for (unsigned char c : tag) {
        if (c < 0x20 || c == 0x7f) { err = "tag contains control character"; return false; }
        if (strchr("<>:\"/\\|?*", (int)c)) { err = "tag contains reserved character"; return false; }
    }
    return true;
}

static std::string handle_save(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "save") {
        const Json* t = req.get("tag");
        std::string tag = t && t->t == Json::STR ? t->str : "t";
        std::string err;
        if (!tag_valid(tag, err)) return reply_err("save", err);
        std::lock_guard<std::mutex> lk(g_lock);
        std::string why;
        if (!save_state(tag, &why)) return reply_err("save", why);
        return reply_json("save", {{"path", jstrv(std::string(g_save_dir) + "/ckpt_" + tag + ".bin")}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_save_macro(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "save_macro") {
        const Json* t = req.get("tag");
        std::string tag = t && t->t == Json::STR ? t->str : "macro";
        std::string err;
        if (!tag_valid(tag, err)) return reply_err("save_macro", err);
        std::lock_guard<std::mutex> lk(g_lock);
        std::string path = std::string(g_save_dir) + "/macro_" + tag + ".json";
        if (!save_macro_checkpoint(path, g_world, g_gen)) return reply_err("save_macro", "macro write failed: " + tag);
        return reply_json("save_macro", {{"path", jstrv(path)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_load(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "load") {
        const Json* t = req.get("tag");
        std::string tag = t && t->t == Json::STR ? t->str : "t";
        std::string err;
        if (!tag_valid(tag, err)) return reply_err("load", err);
        std::lock_guard<std::mutex> lk(g_lock);
        std::string path = std::string(g_save_dir) + "/ckpt_" + tag + ".bin";
        if (!load_checkpoint(path, g_world, g_gen)) {
            FILE* tf = fopen(path.c_str(), "rb");
            bool exists = (tf != nullptr);
            if (tf) fclose(tf);
            return reply_err("load", (exists ? "snapshot corrupt: " : "snapshot missing: ") + tag);
        }
        g_target_n = 0;
        for (auto& u : g_world) if (u.alive) g_target_n++;

        return reply_json("load", {{"path", jstrv(path)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_inject(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "inject") {
        const Json* d = req.get("data");
        Json scheds = Json(); scheds.t = Json::ARR;
        Json rejected = Json(); rejected.t = Json::ARR;
        int cg_seen = -1;
        if (d && d->t == Json::OBJ) {
            std::lock_guard<std::mutex> lk(g_lock);
            int cg = g_gen;
            cg_seen = cg;
            for (auto& kv : d->obj) {
                int gen = atoi(kv.first.c_str());
                // 过期目标拒绝式处理：过去不可追送·不插入不虚报（调用方按 engine_gen 自行重排）
                if (gen <= cg) { rejected.arr.push_back(jnumv(gen)); continue; }
                const Json& v = kv.second;
                Inject inj;
                inj.has = true;
                const Json* tp = v.get("type");
                if (tp && tp->t == Json::STR) inj.type = tp->str;
                const Json* tx = v.get("text");
                if (tx && tx->t == Json::STR) inj.text = tx->str;
                const Json* mem = v.get("memory");
                if (mem && mem->t == Json::OBJ) {
                    inj.has_memory = true;
                    const Json* mt = mem->get("type");
                    if (mt && mt->t == Json::STR) inj.mtype = mt->str;
                    const Json* mw = mem->get("who");
                    if (mw && mw->t == Json::STR) inj.mwho = mw->str;
                    const Json* mv = mem->get("val");
                    if (mv) inj.mval = (float)mv->num;
                    const Json* md = mem->get("decay");
                    if (md) inj.mdecay = (float)md->num;
                }
                const Json* ef = v.get("effect");
                if (ef && ef->t == Json::OBJ) {
                    const Json* sh = ef->get("shortage");
                    if (sh) inj.effect_shortage = (float)sh->num;
                }
                const Json* lv = v.get("level");
                if (lv) inj.level = (int)lv->num;   // 定向注入
                g_injects[gen] = inj;
                scheds.arr.push_back(jnumv(gen));
            }
        }
        Json r = reply_begin("inject");
        r.obj.push_back({"engine_gen", jnumv(cg_seen >= 0 ? (double)cg_seen : 0.0)});   // 受理时刻引擎代数
        r.obj.push_back({"scheduled", scheds});   // 实际排入的代数（未来才收）
        r.obj.push_back({"rejected", rejected});  // 过期被拒的代数（调用方自行重排）
        return jdump(r);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_resetlib(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "resetlib") {
        std::lock_guard<std::mutex> _rlk(g_lock);   // 改数据·须与代执行互斥
        lib_reset_stats(g_gen);   // 命令事务归库层：由 lib_reset_stats 统一处理，srv 不直接操作 g_adv_lib
        return reply_json("resetlib");
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_sig_admit(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "sig_admit") {   // 聚簇入库申请——事务归库层（brain_mem.cpp）：只写 pending，放行权在人
        const Json* lib = req.get("lib");
        // 批量入库：候选区**已标记**项 → 三库（pending），**不作用引擎**（放行由 sig_release 单独做）
        const Json* amk = req.get("marked");
        if (amk && (amk->t == Json::BOOL ? amk->b : (amk->num != 0))) {
            std::string alib = (lib && lib->t == Json::STR) ? lib->str : "code";
            if (alib != "code" && alib != "concept") return reply_err("sig_admit", "marked 批量入库只支持 lib=code|concept");
            std::lock_guard<std::mutex> _amk(g_lock);
            std::vector<std::string> keys; sig_marked_keys(alib, keys);
            int n_ok = 0, n_fail = 0, n_dup = 0;
            for (const std::string& k : keys) {
                std::string sa, sb;
                if (!ready_srcs(alib, k, sa, sb)) { n_fail++; continue; }
                std::vector<std::string> ids; bool allok = true;
                for (const std::string* sp : { &sa, &sb }) {
                    Json e; e.t = Json::OBJ;
                    Json sv; sv.t = Json::STR; sv.str = *sp;
                    e.obj.push_back({"src", sv});
                    std::string err, id;
                    int rc = sig_admit_entry(alib, e, g_gen, err, id);   // 只入库（pending）
                    if (rc < 0) { fprintf(stderr, "[sig] admit 失败：%s\n", err.c_str()); allok = false; break; }
                    if (rc == 0) n_dup++; else n_ok++;   // 0 = 同 src 已在库（未新增）⇒ 不计入 admitted
                    ids.push_back(id);
                }
                // 概念簇的接线在**入库**时建（聚簇 = 条目 + refs；组装只做 code 库 ⇒ concept 的 refs 无人建）
                if (allok && alib == "concept" && ids.size() == 2) {
                    std::string err2; int na = 0, nd = 0;
                    sig_link_refs("concept", ids[0], {{"concept", ids[1]}}, {}, na, nd, err2);
                }
                if (!allok) n_fail++;
            }
            return reply_json("sig_admit", {{"marked", jnumv(1)}, {"lib", jstrv(alib)},
                {"admitted", jnumv(n_ok)}, {"existed", jnumv(n_dup)}, {"failed", jnumv(n_fail)}, {"state", jstrv("pending")},
                {"marked_left", jnumv((double)sig_marked_count(alib))}});
        }
        const Json* entry = req.get("entry");
        if (!lib || lib->t != Json::STR || !entry) return reply_err("sig_admit", "须给 lib(code|formula|concept) 与 entry{src,slots?,refs?}");
        std::string err, id;
        std::lock_guard<std::mutex> _sak(g_lock);   // 与代执行互斥（同 resetlib 口径）
        int cnt = sig_admit_entry(lib->str, *entry, g_gen, err, id);
        if (cnt < 0) return reply_err("sig_admit", err);
        if (cnt == 0)   // 同 src 已在库 ⇒ 未新增；id 是已有条目的 id（可能已 admitted）
            return reply_json("sig_admit", {{"id", jstrv(id)}, {"existed", jnumv(1)},
                {"note", jstrv("重复 src：未新增，id 为已有条目（可能已放行过）")}});
        return reply_json("sig_admit", {{"id", jstrv(id)}, {"state", jstrv("pending")}, {"count", jnumv(cnt)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_sig_release(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "sig_release") {   // 人放行（人格层后置·人下命令=放行）——admitted 成品经正规接口作用引擎
        const Json* lib = req.get("lib");
        // 批量：放行全部**已标记**的候选——一条命令统一放行；主体仍是人工 / LA
        const Json* mk = req.get("marked");
        if (mk && (mk->t == Json::BOOL ? mk->b : (mk->num != 0))) {
            std::string rlib = (lib && lib->t == Json::STR) ? lib->str : "code";
            if (rlib != "code" && rlib != "concept")
                return reply_err("sig_release", "marked 批量放行只支持 lib=code|concept");
            std::lock_guard<std::mutex> _bk(g_lock);   // 与代执行互斥（同 sig_admit 口径）
            std::vector<std::string> keys; sig_marked_keys(rlib, keys);
            int n_ok = 0, n_fail = 0;
            for (const std::string& k : keys) {
                std::string sa, sb;
                if (!ready_srcs(rlib, k, sa, sb)) { n_fail++; continue; }
                bool allok = true;
                std::vector<std::string> ids;
                for (const std::string* sp : { &sa, &sb }) {
                    std::string id, err;
                    // 只放行**已在库里**的条目（pending → admitted）；没入库的须先 sig_admit marked
                    if (sig_lib_find_src(rlib, *sp, id) != 0 || id.empty()) {
                        fprintf(stderr, "[sig] 放行失败：%s 不在库里（须先 sig_admit marked）\n", sp->c_str());
                        allok = false; break;
                    }
                    std::string rsrc; int t = -1;
                    int rc = sig_release_entry(rlib, id, err, rsrc, t);
                    if (rc < 0) {
                        fprintf(stderr, "[sig] 放行失败（id=%s）：%s\n", id.c_str(), err.c_str());
                        if (rc == -2) sig_mark_ready(rlib, k, false);   // 终态（已放行过）⇒ 撤销标记，避免残留
                        allok = false; break;
                    }
                    // 接线标签：同一聚簇的两条打**同一个** wire（`wire:<首条 id>`）⇒ 同一通道被执行
                    sig_apply_admitted(t, rsrc, (rlib == "concept" && ids.size()) ? ("wire:" + ids[0]) : "");
                    ids.push_back(id);
                    n_ok++;
                }
                if (allok) sig_mark_ready(rlib, k, false);   // 放行成功 ⇒ 撤标记（防重复放行）
                else n_fail++;
            }
            return reply_json("sig_release", {{"marked", jnumv(1)}, {"lib", jstrv(rlib)},
                {"released", jnumv(n_ok)}, {"failed", jnumv(n_fail)},
                {"marked_left", jnumv((double)sig_marked_count(rlib))}});
        }
        const Json* id = req.get("id");
        if (!lib || lib->t != Json::STR || !id || id->t != Json::STR) return reply_err("sig_release", "须给 lib(code|formula|concept) 与 id");
        std::string err, src; int t = -1;
        std::lock_guard<std::mutex> _srk(g_lock);   // 与代执行互斥（同 sig_admit 口径）
        if (sig_release_entry(lib->str, id->str, err, src, t) < 0) return reply_err("sig_release", err);
        const Json* wj = req.get("wire");   // 可选：定向接线标签（组装级生效）
        sig_apply_admitted(t, src, (wj && wj->t == Json::STR) ? wj->str : "");   // code→池（片段级回注）·concept/formula→广播挂载 L5（组装级广播）——两条作用线
        return reply_json("sig_release", {{"lib", jstrv(lib->str)}, {"id", jstrv(id->str)},
            {"state", jstrv("admitted")}, {"action", jstrv(t == 0 ? "pool" : "broadcast-l5")}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_sig_verify(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "sig_verify") {   // 命令面手动触发一次验证（沙箱 = 纯求值器 ⇒ 装载 → 求值 → 按判据收判定）
        // 装载序列 = 待验批次第一条（真实被验物·code 对的两条原料）
        std::vector<std::pair<std::string, float>> top; sig_code_cands_top(top, 1);
        std::vector<std::string> srcs;
        if (!top.empty()) {
            std::string a, b;
            if (cooc_key_split(top[0].first, a, b)) { srcs.push_back(a); srcs.push_back(b); }
        }
        if (srcs.empty()) return reply_err("sig_verify", "待验批次为空（无可送验的装载序列）");
        std::string err;
        std::unordered_map<std::string, int> en;   // 聚簇 key → 可跑(1) / 不可跑(0)
        int rc = sig_sandbox_verify(true, en, err);
        if (rc < 0) return reply_err("sig_verify", err);
        long long nok = 0; for (const auto& kv : en) if (kv.second > 0) nok++;
        return reply_json("sig_verify", {{"verdict", jstrv(nok > 0 ? "可跑" : "拒绝")},
            {"clusters", jnumv((double)en.size())}, {"runnable", jnumv((double)nok)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_sig_mark(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "sig_mark") {   // 人工 / 人格层 LA 给候选打「预定放行」标记（**标记 ≠ 放行**·不落盘；重启后需重新标记）
        const Json* key = req.get("key");
        const Json* on = req.get("on");
        const Json* mlib = req.get("lib");
        std::string mlib_s = (mlib && mlib->t == Json::STR) ? mlib->str : "code";
        if (mlib_s != "code" && mlib_s != "concept") return reply_err("sig_mark", "lib 只支持 code|concept");
        if (!key || key->t != Json::STR || !key->str.size()) return reply_err("sig_mark", "须给 key（取自 query sig_ready 的 key 原串）");
        bool b = on ? (on->t == Json::BOOL ? on->b : (on->num != 0)) : true;
        std::lock_guard<std::mutex> _mk(g_lock);   // 同 sig_admit 口径
        sig_mark_ready(mlib_s, key->str, b);
        return reply_json("sig_mark", {{"lib", jstrv(mlib_s)}, {"key", jstrv(key->str)}, {"marked", jnumv(b ? 1 : 0)},
            {"marked_count", jnumv((double)sig_marked_count(mlib_s))}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_sig_clear(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "sig_clear") {
        const Json* mlib = req.get("lib");
        const Json* km = req.get("keep_marked");
        std::string mlib_s = (mlib && mlib->t == Json::STR) ? mlib->str : "all";
        if (mlib_s != "concept" && mlib_s != "all") return reply_err("sig_clear", "lib 只支持 concept|all（code 候选区由周期闸门自动重建）");
        bool km_b = (km && km->t == Json::BOOL) ? km->b : true;   // 默认保护已标记条目
        std::lock_guard<std::mutex> _mk(g_lock);   // 同 sig_mark 口径
        int n = sig_clear_ready(mlib_s, km_b);
        fprintf(stderr, "[signals] 候选区清理：lib=%s cleared=%d keep_marked=%d\n", mlib_s.c_str(), n, (int)km_b);
        return reply_json("sig_clear", {{"lib", jstrv(mlib_s)}, {"cleared", jnumv(n)}, {"keep_marked", jnumv(km_b ? 1 : 0)},
            {"code_ready", jnumv((double)sig_code_ready_count())}, {"concept_ready", jnumv((double)sig_ready_count("concept"))}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_resetmem(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "resetmem") {
        // full memory wipe: lib/cooc + all unit knowledge
        std::lock_guard<std::mutex> _rlk(g_lock);   // clear + 遍历改 g_world·须与代执行互斥
        lib_resetmem(g_world);   // 事务含单位记忆连带清（world 参数化·保持数据访问边界）
        Json r2 = jobj();
        r2.obj.push_back({"ok", jnumv(1)});
        r2.obj.push_back({"cmd", jstrv("resetmem")});
        r2.obj.push_back({"lib", jnumv((int)g_adv_lib.size())});   // 只读访问：响应统计
        return jdump(r2);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

// 指令检测（instr）：开关 + 按算子计数表——性能观测设施（vm_run_seq 每步按 VmOp 计数·关 = 零开销）
static std::string handle_instr(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "instr") {
        const Json* op = req.get("op");
        std::string act = op && op->t == Json::STR ? op->str : "?";
        if (act == "on") g_instr_on.store(1);
        else if (act == "off") g_instr_on.store(0);
        else if (act == "clear") { for (int i = 0; i < 64; i++) g_instr_count[i].store(0); }
        long long total = 0;
        std::vector<std::pair<long long, std::string>> rows;   // (计数, 算子名)——非零项升序排
        for (auto& kv : g_vm_ops) {
            long long n = g_instr_count[kv.second & 63].load();
            if (n > 0) { rows.push_back({n, kv.first}); total += n; }
        }
        std::sort(rows.begin(), rows.end());
        Json arr; arr.t = Json::ARR;
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
            Json e = jobj();
            e.obj.push_back({"op", jstrv(it->second.c_str())});
            e.obj.push_back({"n", jnumv((double)it->first)});
            arr.arr.push_back(e);
        }
        Json r = reply_begin("instr");
        r.obj.push_back({"on", jnumv(g_instr_on.load())});
        r.obj.push_back({"total", jnumv((double)total)});
        r.obj.push_back({"counts", arr});
        return jdump(r);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_delmem(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "delmem") {
        // 单条删除：按 who 删记忆库条目（清理带符号记忆）
        std::lock_guard<std::mutex> _rlk(g_lock);   // erase + 遍历改 g_world·须与代执行互斥
        const Json* w = req.get("who");
        std::string _who = w ? w->str : "";
        int _n = 0;
        if (!_who.empty()) {
            uint32_t _id = intern(_who);
            // lib_delmem = adv_lib 删除 + 单位记忆连带清（事务归库层·返回 adv_lib 删除数）
            _n = (int)lib_delmem(g_world, _id);
        }
        return reply_json("delmem", {{"deleted", jnumv(_n)}});
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_query(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "query") {
        std::lock_guard<std::mutex> _qk(g_lock);   // 每代让锁机制保证最多等一代
        const Json* k = req.get("kind");
        std::string kind = k ? k->str : "存活";
        const Json* cq = req.get("concept");   // + query concept 过滤（按概念名精确查·不靠前缀）
        std::string qconcept = cq ? cq->str : "";
        Json r = reply_begin("query");
        bool _stat = (kind == "统计");   // 统计：汇总全部聚合面
        bool _known = _stat;   // 命中即置位：兜底只认「一个分支都没命中」⇒ 加新 kind 不会再漏进排除名单
        Json _statres = jobj();
        if (_stat) {
            int alive = 0;
            for (auto& u : g_world) if (u.alive) alive++;
            double t = g_stats["shares"], f = g_stats["conflicts"];   // 保持 double：避免超过 2^24 后转 float 引入量化噪声
            Json& res = _statres;
            res.obj.push_back({"alive", jnumv(alive)});
            res.obj.push_back({"total", jnumv((int)g_world.size())});
            res.obj.push_back({"gen", jnumv(g_gen)});
            res.obj.push_back({"prim_exec", jnumv(g_prim_exec_count.load())});   // 观测：原语实际执行次数（判断周期是否生效的验收指标）
            res.obj.push_back({"shares", jnumv(t)});
            res.obj.push_back({"conflicts", jnumv(f)});
            res.obj.push_back({"resist", jnumv(f / std::max(1.0, t))});
            res.obj.push_back({"accept", jnumv(STD_SET(PERCENT) * t / std::max(1.0, t + f))});
            res.obj.push_back({"emo", jnumv(g_stats["emo"])});
            res.obj.push_back({"pred_err", jnumv(g_stats["pred_err_mean"])});
            res.obj.push_back({"self_err", jnumv(g_stats["self_err_mean"])});
        }
        if (_stat) {
            int lv[8] = {0,0,0,0,0,0,0,0};
            for (auto& u : g_world) if (u.alive) lv[u.level]++;
            Json& res = _statres;
            Json levels = jobj();
            for (int i = 0; i < 8; i++) levels.obj.push_back({std::to_string(i), jnumv(lv[i])});
            res.obj.push_back({"levels", levels});
            res.obj.push_back({"top", jnumv(lv[5] + lv[6] + lv[7])});
        }
        if (_stat) {
            int ss = 0, alive = 0;
            for (auto& u : g_world) if (u.alive) {
                alive++;
                for (auto& m : u.mem) if (m.type == "self") { ss++; break; }
            }
            Json& res = _statres;
            res.obj.push_back({"self_rate", jnumv(alive ? STD_SET(PERCENT) * ss / alive : 0)});
            res.obj.push_back({"self_n", jnumv(ss)});
        }
        if (_stat) {
            int alive = 0; float am = 0, aw = 0;
            int adv_alive = 0; float adv_am = 0, adv_aw = 0, adv_km = 0; int adv_km_n = 0;
            for (auto& u : g_world) if (u.alive) {
                alive++; am += (float)u.mem.size(); aw += (float)u.world_mem.size();
                if (u.tier == "advanced" || u.level >= 5) {
                    adv_alive++; adv_am += (float)u.mem.size(); adv_aw += (float)u.world_mem.size();
                    for (auto& m : u.world_mem) if (m.type == "knowledge") { adv_km += m.weight(g_gen); adv_km_n++; }
                }
            }
            Json& res = _statres;
            res.obj.push_back({"avg_mem", jnumv(alive ? am / alive : 0)});
            res.obj.push_back({"avg_wm", jnumv(alive ? aw / alive : 0)});
            // 高级单元记忆分层：lv5+/advanced 的记忆/知识权重
            res.obj.push_back({"adv_n", jnumv(adv_alive)});
            res.obj.push_back({"adv_avg_mem", jnumv(adv_alive ? adv_am / adv_alive : 0)});
            res.obj.push_back({"adv_avg_wm", jnumv(adv_alive ? adv_aw / adv_alive : 0)});
            res.obj.push_back({"adv_km_items", jnumv(adv_km_n)});
            res.obj.push_back({"adv_km_weight", jnumv(adv_km)});
        
        }
        if (kind == "sig_cands") {   // 代码线：代码聚簇候选（认知层成形·待沙箱验证——外部拉取口）
            _known = true;
            const Json* nq = req.get("n");
            std::vector<std::pair<std::string, float>> cands;
            sig_code_cands_top(cands, nq ? (int)nq->num : 0);   // 0 = 不限条数（由调用方控制请求量）
            Json _ca = Json(); _ca.t = Json::ARR;
            for (auto& kv : cands) {
                std::string sa, sb;
                if (!cooc_key_split(kv.first, sa, sb)) continue;
                Json _e = jobj();
                _e.obj.push_back({"a", jstrv(sa)});   // 含 "EXPR:" 前缀的原文（剥离归调用方）
                _e.obj.push_back({"b", jstrv(sb)});
                _e.obj.push_back({"w", jnumv(kv.second)});
                // key = 待验批次标识（十六进制字符串）——uint64 超 JSON 安全整数范围，故走字符串；
                // 认知层用这个 key 定位是哪一对（判定在认知层，沙箱只回观测）。
                _e.obj.push_back({"key", jstrv(kv.first)});
                _ca.arr.push_back(_e);
            }
            Json _cr = jobj();
            _cr.obj.push_back({"cands", _ca});
            _cr.obj.push_back({"count", jnumv((double)_ca.arr.size())});
            r.obj.push_back({"result", _cr});
        }
        // 待验批次 / 聚簇状态探针（只读观测：待验批次 + 每个聚簇的 key / 条目 / 强度）
        // 主路径不用它：认知层走 sbx_pack_entries 直接打包送出（见 brain_signals.cpp）。
        // 留作只读诊断面（查看当前待验内容）；**沙箱不回连主引擎** ⇒ 不是沙箱的取数口。
        if (kind == "assemble_state") {
            _known = true;
            // 共现对 **就是聚簇** ⇒ 原样吐出（key / 强度 / 两条条目），不做可接性过滤、不带 wire
            const Json* lim = req.get("n");
            int nmax = lim ? (int)lim->num : 0;   // 0 = 不限
            std::vector<std::pair<std::string, float>> tops;
            sig_code_cands_top(tops, nmax);
            Json ca = Json(); ca.t = Json::ARR;
            for (const auto& t : tops) {
                std::string sa, sb;
                if (!cooc_key_split(t.first, sa, sb)) continue;
                Json c2 = jobj();
                c2.obj.push_back({"key", jstrv(t.first)});
                c2.obj.push_back({"w", jnumv(t.second)});
                Json es = Json(); es.t = Json::ARR;
                es.arr.push_back(jstrv(sa)); es.arr.push_back(jstrv(sb));
                c2.obj.push_back({"entries", es});
                ca.arr.push_back(c2);
            }
            Json rs = jobj();
            rs.obj.push_back({"clusters", ca});
            rs.obj.push_back({"count", jnumv((double)ca.arr.size())});
            rs.obj.push_back({"gen", jnumv(g_gen)});
            r.obj.push_back({"result", rs});
        }
        if (kind == "sig_ready") {   // 候选区清单（人/LA 过目 → sig_mark 打标 → sig_release marked 批量放行）
            _known = true;
            const Json* rlib = req.get("lib");
            std::string rlib_s = (rlib && rlib->t == Json::STR) ? rlib->str : "code";   // code|concept
            // 默认只回**可动作**的（加）：候选区整批重建后清单可能上千条，
            //   全量回包会超出单次读取预算，也难以逐条审阅。可动作 = 这一对的两条都还不在三库里
            //   （在库里 = 已入库待放行/已放行，对"当前可放行项"没有信息量）。
            //   口径：`all=1` 回全量；`limit=N` 限量（0 = 不限，默认 50）。
            const Json* qall = req.get("all");
            const bool want_all = (qall && (qall->t == Json::BOOL ? qall->b : (qall->num != 0)));
            const Json* qlim = req.get("limit");
            int lim = qlim ? (int)qlim->num : 50;
            std::vector<std::pair<std::string, float>> lst;
            sig_ready_list(rlib_s, lst);
            Json _ra = Json(); _ra.t = Json::ARR;
            int skipped_inlib = 0, emitted = 0;
            for (auto& kv : lst) {
                std::string sa, sb;
                if (!ready_srcs(rlib_s, kv.first, sa, sb)) continue;
                if (!want_all) {
                    std::string _id;   // 只读查库：本处理器整体在 g_lock 下（见 query 入口），与写侧互斥
                    if (sig_lib_find_src(rlib_s, sa, _id) == 0 || sig_lib_find_src(rlib_s, sb, _id) == 0) { skipped_inlib++; continue; }
                    if (lim > 0 && emitted >= lim) break;
                }
                Json _e = jobj();
                _e.obj.push_back({"key", jstrv(kv.first)});
                _e.obj.push_back({"a", jstrv(sa)});
                _e.obj.push_back({"b", jstrv(sb)});
                _e.obj.push_back({"w", jnumv(kv.second)});
                _e.obj.push_back({"marked", jnumv(sig_is_marked(rlib_s, kv.first) ? 1 : 0)});
                _ra.arr.push_back(_e);
                emitted++;
            }
            Json _rr = jobj();
            _rr.obj.push_back({"lib", jstrv(rlib_s)});
            _rr.obj.push_back({"ready", _ra});
            _rr.obj.push_back({"count", jnumv((double)_ra.arr.size())});
            _rr.obj.push_back({"total", jnumv((double)lst.size())});           // 候选区总数（过滤前）
            _rr.obj.push_back({"skipped_inlib", jnumv((double)skipped_inlib)});   // 其中"已在三库"被跳过的
            _rr.obj.push_back({"filtered", jnumv(want_all ? 0 : 1)});          // 0 = all=1 全量
            _rr.obj.push_back({"marked_count", jnumv((double)sig_marked_count(rlib_s))});
            r.obj.push_back({"result", _rr});
        }
        if (kind == "概念") {   // 诊断：knowledge 概念在生态中的票况（条目数/权重和·只读·可按 who 精确过滤）
            _known = true;
            // 票 = 外部验证结果以概念记忆回注（ext:达标/ext:失准）——条目数+weight 权重 = 生态持有的票
            const Json* wq = req.get("who");
            std::string _wq = wq && wq->t == Json::STR ? wq->str : "";
            std::map<std::string, std::pair<long long, double>> _conc;   // 概念 → (条目数, weight 和)
            for (auto& u : g_world)
                for (auto& m : u.world_mem) {
                    if (m.type != "knowledge") continue;
                    const std::string& _wn = g_rev[m.who];
                    if (!_wq.empty() && _wn != _wq) continue;
                    auto& e = _conc[_wn];
                    e.first++;
                    e.second += m.weight(g_gen);
                }
            Json _carr = Json(); _carr.t = Json::ARR;
            for (auto& kv : _conc) {
                Json _e = jobj();
                _e.obj.push_back({"who", jstrv(kv.first.c_str())});
                _e.obj.push_back({"n", jnumv((double)kv.second.first)});
                _e.obj.push_back({"w", jnumv(kv.second.second)});
                _carr.arr.push_back(_e);
            }
            Json _cres = jobj();
            _cres.obj.push_back({"concepts", _carr});
            _cres.obj.push_back({"total", jnumv((double)_conc.size())});
            r.obj.push_back({"result", _cres});
        }
        if (kind == "探测") {   // unit-level probe concept stats
            _known = true;
    struct PC { int units = 0; int last_gen = -1; int n = 0; };
    std::unordered_map<std::string, PC> pc;
    for (auto& u : g_world) if (u.alive) {
        std::unordered_set<std::string> seen;
        for (auto& m : u.world_mem) {
            const std::string& w = g_rev[m.who];
            bool hit = false;
            if (!qconcept.empty()) hit = (w == qconcept);   // + query concept: 按概念名精确查（代码查询）
            else if (w.size() > 4 && (w.rfind("拒绝_", 0) == 0 || w.rfind("开放_", 0) == 0 || w.rfind("连通_", 0) == 0 || w.rfind("盲区_", 0) == 0)) hit = true;
            if (hit) {
                auto& e = pc[w];
                if (seen.insert(w).second) e.units++;
                e.n++;
                if (m.gen > e.last_gen) e.last_gen = m.gen;
            }
        }
    }
    Json arr = Json(); arr.t = Json::ARR;
    for (auto& kv : pc) {
        Json e = jobj();
        e.obj.push_back({"name", jstrv(kv.first)});
        e.obj.push_back({"units", jnumv(kv.second.units)});
        e.obj.push_back({"n", jnumv(kv.second.n)});
        e.obj.push_back({"last_gen", jnumv(kv.second.last_gen)});
        arr.arr.push_back(e);
    }
    Json res = jobj();
    res.obj.push_back({"probe_concepts", arr});
    r.obj.push_back({"result", res});
        }
        if (_stat) {   // diag: 容器尺寸点名（内存膨胀定位）
    size_t n_alive = 0, n_mem = 0, n_wm = 0, n_rel = 0, n_pi = 0, n_pa = 0, n_po = 0;
    size_t txt_bytes = 0, wm_txt = 0;
    for (auto& u : g_world) {
        if (u.alive) n_alive++;
        n_mem += u.mem.size(); n_wm += u.world_mem.size();
        n_rel += u.relations.size();
        n_pi += u.pred_inds.size(); n_pa += u.pred_acc.size(); n_po += u.pred_obsv.size();
        for (auto& m : u.world_mem) { txt_bytes += m.text.size(); if (!m.text.empty()) wm_txt++; }
        for (auto& m : u.mem) txt_bytes += m.text.size();
    }
    Json e = jobj();
    e.obj.push_back({"gen", jnumv(g_gen)});
    e.obj.push_back({"units_alive", jnumv(n_alive)});
    e.obj.push_back({"mem", jnumv(n_mem)});
    e.obj.push_back({"wm", jnumv(n_wm)});
    e.obj.push_back({"wm_txt", jnumv(wm_txt)});
    e.obj.push_back({"text_bytes", jnumv(txt_bytes)});
    e.obj.push_back({"relations", jnumv(n_rel)});
    e.obj.push_back({"pred_inds", jnumv(n_pi)});
    e.obj.push_back({"pred_acc", jnumv(n_pa)});
    e.obj.push_back({"pred_obsv", jnumv(n_po)});
    e.obj.push_back({"intern", jnumv(g_rev.size())});
    e.obj.push_back({"adv_lib", jnumv(g_adv_lib.size())});
    e.obj.push_back({"cooc", jnumv(g_cooc.size())});
    e.obj.push_back({"pred_hist", jnumv(g_pred_hist.size())});
    e.obj.push_back({"shared_obs", jnumv(mem_diag_shared_obs_size())});
    e.obj.push_back({"code_pool", jnumv(g_code_pool.size())});
    e.obj.push_back({"dmut_prim", jnumv((double)dmut_stat_prim())});
    e.obj.push_back({"dmut_expr", jnumv((double)dmut_stat_expr())});
    e.obj.push_back({"dmut_formula", jnumv((double)dmut_stat_formula())});
    e.obj.push_back({"concept_lib", jnumv(sig_lib_count(1))});
    e.obj.push_back({"concept_qa", jnumv((double)concept_stat(0))});
    e.obj.push_back({"concept_bind", jnumv((double)concept_stat(1))});
    e.obj.push_back({"concept_vpass", jnumv((double)concept_stat(2))});
    e.obj.push_back({"concept_vfail", jnumv((double)concept_stat(3))});
    e.obj.push_back({"trig", jnumv(g_trig.size())});
    Json& res = _statres;
    res.obj.push_back({"mem", e});
        }
        if (kind == "记忆库") {
            _known = true;
            Json lib = Json(); lib.t = Json::ARR;
            // top-50 by activity: n_win desc, tie by n
            // 只读访问：只读序列化遍历（同 mem save_memory_lib 性质·无结构写），不属于跨 TU 写点
            std::vector<int> _ord(g_adv_lib.size());
            for (int i = 0; i < (int)_ord.size(); i++) _ord[i] = i;
            std::sort(_ord.begin(), _ord.end(), [&](int a, int b) {
                return g_adv_lib[a].n_win > g_adv_lib[b].n_win;

            });
            int _end = std::min(50, (int)_ord.size());
            for (int i = 0; i < _end; i++) {
                Json e = jobj();
                e.obj.push_back({"who", jstrv(g_rev[g_adv_lib[_ord[i]].who])});
                e.obj.push_back({"val", jnumv(g_adv_lib[_ord[i]].val)});
                e.obj.push_back({"gen", jnumv(g_adv_lib[_ord[i]].gen)});
                e.obj.push_back({"mood", jnumv(g_adv_lib[_ord[i]].mood)});
                                e.obj.push_back({"nw", jnumv(g_adv_lib[_ord[i]].n_win)});
                lib.arr.push_back(e);
            }
            Json res = jobj();
            res.obj.push_back({"library", lib});
            r.obj.push_back({"result", res});
        }
        if (_stat) {
            Json& res = _statres;
            Json lv = Json(); lv.t = Json::ARR;
            for (int l = 2; l <= 7; l++) {   // L1 不参与预测（只保留 L0 感知接口）——预测分层从 L2 起
                int n = 0; float esum = 0; int ok = 0, all = 0;
                for (auto& u : g_world) if (u.alive && u.level == l && !u.pred_obsv.empty()) {
                    n++; esum += u.pred_err;
                    auto it = g_pred_hist.find(u.key_id);
                    if (it != g_pred_hist.end()) { ok += it->second.first; all += it->second.second; }
                }
                Json e = jobj();
                e.obj.push_back({"level", jnumv(l)});
                e.obj.push_back({"n", jnumv(n)});
                e.obj.push_back({"avg_err", jnumv(n ? esum / n : 0)});
                e.obj.push_back({"ok", jnumv(ok)});
                e.obj.push_back({"all", jnumv(all)});
                e.obj.push_back({"rate", jnumv(all ? (float)ok / all : 0)});
                lv.arr.push_back(e);
            }
            res.obj.push_back({"by_level", lv});
        }
        if (_stat) r.obj.push_back({"result", _statres});
        else if (!_known) r.obj.push_back({"error", jstrv("unknown query: " + kind)});
        return jdump(r);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_prim_search(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    if (cmd == "prim_search") {
        // 原语检索（搜先于造）：q 关键词（空格分·多词 AND·ASCII 大小写不敏感）扫描在役组件定义——
        // 引擎只做检索曝光（key+定义文本），功能等价的最终判定归操作方
        const Json* _q = req.get("q");
        if (!_q || _q->t != Json::STR || _q->str.empty())
            return reply_err("prim_search", "missing q（关键词·空格分多词 AND）");
        const Json* _n = req.get("n");
        int nmax = (_n && _n->num > 0) ? (int)_n->num : 8;   // 默认 8 = 回执协议边界（单命令载荷上限，非引擎机制数值）
        std::vector<PrimHit> hits;
        int total = 0;
        {
            std::lock_guard<std::mutex> _sk(g_lock);   // 只读也持代锁：prim 表装载期整体换血
            total = prim_search(_q->str, nmax, hits);
        }
        Json r = reply_begin("prim_search");
        r.obj.push_back({"q", jstrv(_q->str)});
        r.obj.push_back({"count", jnumv((double)total)});
        Json _arr = Json(); _arr.t = Json::ARR;
        for (auto& h : hits) {
            Json e = jobj();
            e.obj.push_back({"key", jstrv(h.key)});
            e.obj.push_back({"loc", jstrv(h.loc)});   // 声明位（文件:行号·空 = JSON 兜底无 .duy 源）
            e.obj.push_back({"def", jstrv(h.def)});
            _arr.arr.push_back(std::move(e));
        }
        r.obj.push_back({"matches", std::move(_arr)});
        return jdump(r);
    }
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

static std::string handle_cmd(const Json& req) {
    const Json* c = req.get("cmd");
    std::string cmd = c ? c->str : "";
    static const std::unordered_map<std::string, std::string (*)(const Json&)> DISPATCH = {
        {"reload", handle_reload},
        {"refactor", handle_refactor},
        {"shadow", handle_shadow},
        {"write_prim", handle_write_prim},
        {"priority", handle_priority},
        {"status", handle_status},
        {"trigger", handle_trigger},
        {"step", handle_step},
        {"save", handle_save},
        {"save_macro", handle_save_macro},
        {"load", handle_load},
        {"inject", handle_inject},
        {"resetlib", handle_resetlib},
        {"sig_admit", handle_sig_admit},
        {"sig_release", handle_sig_release},
        {"sig_verify", handle_sig_verify},
        {"sig_mark", handle_sig_mark},
        {"sig_clear", handle_sig_clear},
        {"resetmem", handle_resetmem},
        {"delmem", handle_delmem},
        {"instr", handle_instr},
        {"query", handle_query},
        {"prim_search", handle_prim_search},
    };
    auto it = DISPATCH.find(cmd);
    if (it != DISPATCH.end()) return it->second(req);
    return reply_err(cmd.c_str(), "unknown cmd: " + cmd);
}

// TCP
static void handle_client(SOCKET fd) {
    std::string line;
    char buf[4096];
    int n;
    while ((n = (int)recv(fd, buf, sizeof buf, 0)) > 0) {
        line.append(buf, n);
        if (line.size() > 262144) { line.clear(); continue; }   // 命令累积上限（防内存膨胀）
        size_t pos;
        while ((pos = line.find('\n')) != std::string::npos) {
            std::string reqline = line.substr(0, pos);
            line.erase(0, pos + 1);
            if (reqline.empty()) continue;
            Json req = jparse(reqline);
            std::string resp = handle_cmd(req) + "\n";
            send(fd, resp.data(), (int)resp.size(), 0);
        }
    }
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
}


// 配置文件注入（全参数 conf 化，不手工拼 CLI）
// conf-only 硬约束：除 --conf 外的 CLI 参数一律拒绝启动。
// 手工 CLI 容易漏掉 auto 或窗口显示等关键项，或重复启动抢占 CPU 使性能失真；统一从 engine.conf 注入以杜绝此类问题。
// 参数源收敛单层：brain_saves/engine.conf；无 conf 拒绝启动（不静默回退，避免带着缺失参数运行）。
// conf key = CLI 参数名去掉 "--"；bool true = 存在性参数；bool false 不生成（默认即关）；
// 默认 true 的开关用否定 key 表达
static std::vector<std::string> g_conf_flat;
static std::vector<char*> g_argv_storage;
static void conf_inject_args(int& argc, char**& argv) {
    std::string conf_path;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--conf" && i + 1 < argc) { conf_path = argv[i + 1]; i++; continue; }
        fprintf(stderr, "[conf] CLI 参数 '%s' 已禁用（conf-only）——参数一律写入 engine.conf 后零参数启动\n", argv[i]);
        exit(1);
    }
    if (conf_path.empty()) conf_path = "brain_saves/engine.conf";
    FILE* f = fopen(conf_path.c_str(), "rb");
    if (!f) {
        fprintf(stderr, "[conf] %s 缺失——conf-only 拒绝启动（自举测试请保留 conf、只删库文件）\n", conf_path.c_str());
        exit(1);
    }
    std::string buf;
    char rb[4096]; size_t rn;
    while ((rn = fread(rb, 1, sizeof rb, f)) > 0) buf.append(rb, rn);
    fclose(f);
    {   // 括号配对粗检（jparse 容错不报错——防截断 JSON 被当空配置静默吞掉）
        std::string t = buf;
        while (!t.empty() && isspace((unsigned char)t.front())) t.erase(t.begin());
        while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
        if (t.empty() || t.front() != '{' || t.back() != '}') {
            fprintf(stderr, "[conf] %s 格式损坏（首尾括号不配对）——拒绝启动\n", conf_path.c_str());
            exit(1);
        }
    }
    Json root = jparse(buf);
    if (root.t != Json::OBJ) {
        fprintf(stderr, "[conf] %s 解析失败——拒绝启动（不静默回退）\n", conf_path.c_str());
        exit(1);
    }
    for (auto& kv : root.obj) {
        std::string key = "--" + kv.first;
        const Json& v = kv.second;
        if (v.t == Json::BOOL) {
            if (v.b) g_conf_flat.push_back(key);
        } else if (v.t == Json::NUM) {
            char nb[64]; snprintf(nb, sizeof nb, "%g", v.num);
            g_conf_flat.push_back(key); g_conf_flat.push_back(nb);
        } else if (v.t == Json::STR) {
            g_conf_flat.push_back(key); g_conf_flat.push_back(v.str);
        } else {
            fprintf(stderr, "[conf] key '%s' 类型不支持——拒绝启动\n", kv.first.c_str());
            exit(1);
        }
    }
    g_argv_storage.clear();
    g_argv_storage.push_back(argv[0]);
    for (auto& s : g_conf_flat) g_argv_storage.push_back((char*)s.c_str());   // string 内部堆缓冲：vector realloc 不影响 c_str
    // conf-only：上方已拒绝任何非 --conf 参数——argv 只含 conf 注入项
    argc = (int)g_argv_storage.size();
    argv = g_argv_storage.data();
    fprintf(stderr, "[conf] loaded %s (%d 项)\n", conf_path.c_str(), (int)root.obj.size());
}


int main(int argc, char** argv) {
#ifdef _WIN32
    timeBeginPeriod(1);   // Windows 计时器 1ms 分辨率：Sleep(1) 实际 ~15.6ms -> ~1ms（auto 循环每代让锁白睡 15ms·吞吐 +12%）
#endif

    // thread_n = 默认并行线程数（conf 的 threads 项可覆盖）：EVENT_SIM 每代约 101 次栅栏 + 细粒度任务，同步开销随线程数增加而恶化——
    // 细粒度原子分发下并行收益在 4 线程左右饱和，继续增至 16 线程反而变慢；默认取 4，避免 conf 未给 threads 时落入负优化区间。
    int port = 39901, n = 600, auto_every = 30, cap = 1500, thread_n = 4;
    bool auto_mode = false;
    std::string restore_tag, wal_path = std::string(BRAIN_LOG_DIR) + "/brain_wal.log";
    std::string prio = "high";   // 进程优先级（high/normal/below·默认 high·引擎自我管理）
    conf_inject_args(argc, argv);   // conf 注入（CLI 后出现覆盖）
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return std::string(argv[++i]); };
        if (a == "--port") port = atoi(next().c_str());
        else if (a == "--n") n = atoi(next().c_str());
        else if (a == "--cap") cap = atoi(next().c_str());
        else if (a == "--auto") auto_mode = true;
        else if (a == "--auto-every") auto_every = atoi(next().c_str());
        else if (a == "--restore") restore_tag = next();
        else if (a == "--wal") wal_path = next();
        else if (a == "--wal-max-mb") g_wal_max_bytes = (long long)atoll(next().c_str()) * 1048576LL;   // WAL 上限（MB·0=不限）
        else if (a == "--ckpt-sec") g_ckpt_sec = atoll(next().c_str());   // 自动存档间隔（秒·>0 时启用）
        else if (a == "--threads") thread_n = atoi(next().c_str());   // 并行线程数（conf 的 threads 项经 conf_inject_args 注入到此）
        else if (a == "--priority") prio = next();   // 进程优先级
    }

#ifdef _WIN32
    {
        HANDLE _self = GetCurrentProcess();
        DWORD _pc = HIGH_PRIORITY_CLASS;
        const char* _lbl = "high";
        if (prio == "normal") { _pc = NORMAL_PRIORITY_CLASS; _lbl = "normal"; }
        else if (prio == "below") { _pc = BELOW_NORMAL_PRIORITY_CLASS; _lbl = "below"; }
        else if (prio != "high") fprintf(stderr, "[prio] 未知优先级 %s - 用 high\n", prio.c_str());
        SetPriorityClass(_self, _pc);
        fprintf(stderr, "[prio] self priority -> %s\n", _lbl);
    }
#endif
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    // 崩溃病因抢写：OOM（bad_alloc→new_handler）与未捕获异常（terminate）死亡瞬间留病因于黑匣子
    std::set_new_handler(crash_oom_handler);
    std::set_terminate(crash_term_handler);
    init_thread_pool(thread_n);   // 线程池创建（线程数 = conf threads；thread_n<=1 不建池·退串行）
    g_start = std::chrono::steady_clock::now();
    g_last_ckpt_t = g_start;
    mem_probe_all();   // 记忆载体文件层探测（advlib/crash/stop_reason/wal·ckpt 由 restore 决策 mark）
    {   // 记录 loaders 前 crash.log 前缀（崩溃检查只解析既有区段·病因分类不被本次 LOAD 行污染）
        FILE* cf = fopen((std::string(BRAIN_LOG_DIR) + "/crash.log").c_str(), "rb");
        if (cf) { fseek(cf, 0, SEEK_END); g_crash_prefix = ftell(cf); fclose(cf); }
        else g_crash_prefix = 0;
    }
    load_corpus_isa(std::string(g_save_dir) + "/corpus_isa.txt");   // 语料 isa 索引（概念链裁决器）
    funcs_load();          // 可调用函数（验算库 verified 快照）——须先于规则：规则字段的表达式可以写函数调用
    load_primitives(std::string(g_save_dir) + "/primitives.json");   // 原语签名外置（须先于规则：规则校验依赖原语表；缺文件时使用内置 14 默认表）
    load_runtime_tables();   // 规则 / 攻击目标 / 代码库 / 进食定义（与 reload rules 同一序列）
    load_probe_targets(std::string(g_save_dir) + "/probe_targets.json");   // 端点探测白名单（神经元眼睛·启动加载）
    load_env_allow(std::string(g_save_dir) + "/env_allow.json");   // env_get 键白名单（缺文件 = 未授权任何键）
    load_file_paths(std::string(g_save_dir) + "/file_paths.json");   // 文件读写目录白名单（缺文件 = 未授权任何读写）
    load_proc_allow(std::string(g_save_dir) + "/proc_allow.json");   // proc_run 命令白名单（缺文件 = 未授权任何执行）
    sig_lib_load_and_check();   // 三库装载 + 自检
    sig_ready_load();      // 候选区载入（候选区=原料与判定结果，属持久的一类；标记不落盘，重启后需重打）
    sig_status_report();   // 认知层骨架：状态面（只读共现/三库计数）
    preload_words();   // 常量词预驻留（多线程只读：act 路径只读，EVENT_SIM 内零 intern 新增）
    cache_guard_boot_probe_file_libs();   // 收编/验算库 boot 校验（armed 槽随后由 load_adv_lib caches 段自举·须在其前）
    // 生态本体装载决策——记忆层（配置）已在上面装载·此处只决定生态从哪来
    // strict（默认）：指定快照缺失/损坏 = 大声拒绝（手动显式意图不被掩盖）
    // 快照缺失/损坏 → autosave → genesis 逐级降级（rebuild/手动拉起用）·快照只是可选加速
    auto spawn_fresh_world = [&]() {
        for (int i = 0; i < n; i++) g_world.push_back(make_unit("W0_G0_" + std::to_string(i), 0, 0));   // 名内不用 - （词法安全·同 brain_core 出生名）
    };
    if (!restore_tag.empty()) {
        std::string path = std::string(g_save_dir) + "/ckpt_" + restore_tag + ".bin";
        bool ok = load_checkpoint(path, g_world, g_gen);
        if (ok) {
            mem_mark("ckpt", 1);   // OK
            g_boot_source = "快照" + restore_tag;
        } else {
            // fallback：区分缺失/损坏 → 试 autosave → genesis（记忆层配置自举不受影响）
            FILE* tf = fopen(path.c_str(), "rb");
            mem_mark("ckpt", tf ? 2 : 3);
            if (tf) fclose(tf);
            fprintf(stderr, "[boot] WARN 快照 %s %s - fallback 尝试 autosave（记忆层配置自举仍进行）\n",
                    restore_tag.c_str(), tf ? "损坏" : "缺失");
            std::string ap = std::string(g_save_dir) + "/ckpt_autosave.bin";
            if (load_checkpoint(ap, g_world, g_gen)) {
                fprintf(stderr, "[boot] autosave 载入（gen=%d）\n", g_gen);
                g_boot_source = "autosave";
            } else {
                fprintf(stderr, "[boot] WARN autosave 亦不可用 - 生态新生 genesis\n");
                spawn_fresh_world();
                g_boot_source = "新生 genesis";
            }
        }
        g_target_n = 0;
        for (auto& u : g_world) if (u.alive) g_target_n++;
    } else {
        spawn_fresh_world();
        mem_mark("ckpt", 3);   // 未请求 restore = 新生（快照载体登记缺失态·报告用）
    }
    //   ①【原则】放行权在人：「凡作用到引擎的动作——入库、回注、接口影响——全部经放行」，回注同样必须经放行。
    //   把作用动作挂进启动序列 = **引擎自己作用自己** = 绕过放行 ⇒ 不允许。
    //   因此放行动作只能由「人/人格层 LA 显式触发的命令」发起，**不得做成启动钩子**。
    //   ② 三库存放的是单条目，组装尚未完成 ⇒ 「成品以三个库为准」暂无成品可续；
    //   且只兜成品不兜共现（归纳原料重启归零）。
    //   另：放行后的作用写的是**生产** brain_saves/code_lib.txt；沙箱使用的 code_lib.txt 位于子进程私有 CWD，
    //   属验证岗——同形态不同岗位，二者隔离。
    // sig_apply_admitted 唯一调用方 = sig_release 命令（人下命令=放行·即时作用），符合上述约束；
    //   人格层挂载后放行动作收归 LA（见 brain_mem.cpp sig_release_entry 处注释）。
    // LA 生成与初始化绑定——启动即确保 LA 在场（gen 0 起·幂等）
    ensure_la(g_world, g_gen);
    g_cap = cap;
    g_target_n = n > 0 && g_world.empty() ? n : g_target_n;
    if (g_world.empty()) g_target_n = n;
    fprintf(stderr, "[srv] adv_lib loading\n");
    load_adv_lib(g_world, g_gen);   // 实现位于 brain_mem.cpp（接受 world/gen 参数）
    fprintf(stderr, "[srv] adv_lib done: %d\n", (int)g_adv_lib.size());
    // 机制存活自检：启动断言——机制死了启动就报警·防「生态指标正常」掩护下的静默损坏
    {
        // g_pred_hist 是纯内存表（只由「跑代」或「快照恢复」填充）——
        // 全新开局在启动瞬间必然为空（不是故障）；只在「从快照恢复」时它才该有值（快照本应带该段）。
        bool _from_snap = (g_boot_source == "autosave") || (g_boot_source.rfind("快照", 0) == 0);
        if (!g_pred_hist.empty())
            fprintf(stderr, "[HEALTH] ok: 预测历史 %d 条\n", (int)g_pred_hist.size());
        else if (_from_snap && !g_world.empty())
            fprintf(stderr, "[HEALTH] WARN: g_pred_hist 为空——快照恢复后仍无预测统计（预测机制或快照段可疑）\n");
    }
    g_wal_path = wal_path;   // 记录路径供轮转用
    g_walf = fopen(wal_path.c_str(), "ab");
    fprintf(stderr, "[srv] wal open, auto=%d, max=%.1f MB (0=unlimited), ckpt_sec=%.0f\n", (int)auto_mode, g_wal_max_bytes / STD_SET(BYTES_PER_MB), (double)g_ckpt_sec);
    intern_freeze();   // boot 全部 intern 完成·auto 线程启动前冻结主表（此后新词走锁内 dyn 表）
    if (auto_mode) {
        std::thread([auto_every]() {
            int _batch = 0;
            while (true) {
                {
                    std::lock_guard<std::mutex> lk(g_lock);
                    run_gens(1);   // 每代让锁：避免长 step 持锁过久、命令响应延迟
                }
                if (++_batch >= auto_every) _batch = 0;   // 批计数节拍（conf auto-every）
                std::this_thread::sleep_for(std::chrono::milliseconds(1));   // 给命令线程抢占窗口·命令延迟 ~1 代
            }
        }).detach();
        fprintf(stderr, "[brain_server_cpp] auto mode ON: %d gens/batch\n", auto_every);
    }
#ifdef _WIN32
    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof one);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    if (bind(ls, (sockaddr*)&addr, sizeof addr) != 0) {
        fprintf(stderr, "[brain_server_cpp] bind failed port %d\n", port);
        return 1;
    }
    listen(ls, 16);
#else
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    bind(ls, (sockaddr*)&addr, sizeof addr);
    listen(ls, 16);
#endif
    crash_boot_check();   // 崩溃自检：stop_reason 消费 + 非干净退出判定 + 病因注入 + BOOT 记录
    gc_mark_boot();   // 预驻留边界（其下保活）
    fprintf(stderr, "[brain_server_cpp] port %d units %d gen %d\n", port, (int)g_world.size(), g_gen);
    fflush(stderr);
    for (;;) {
        sockaddr_in cli = {};
#ifdef _WIN32
        int clen = sizeof cli;
        SOCKET cfd = accept(ls, (sockaddr*)&cli, &clen);
        if (cfd == INVALID_SOCKET) continue;
        std::thread(handle_client, cfd).detach();
#else
        socklen_t clen = sizeof cli;
        int cfd = accept(ls, (sockaddr*)&cli, &clen);
        if (cfd < 0) continue;
        std::thread(handle_client, cfd).detach();
#endif
    }
    return 0;
}


