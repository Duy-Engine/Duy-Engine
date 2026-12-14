// brain_signals.cpp — 认知层
//   认知层 = 本文件（brain_signals.cpp）
//   职责 = 归纳 / 打包装载序列 / 送沙箱验 / 收观测 / 写候选库（**共现对 = 聚簇**·无独立组装环节）
//   L5 是位置不是机制——不加 level == 5 的聚簇分支
// 只读共现（g_cooc）＋三个库，输出状态面（可观测计数）。
#include "brain_core.h"
#include <cstdlib>

// 前向声明：本文件后部实现（聚簇裁决/文本提炼先用到）
static bool concept_chain_verdict(uint32_t X, const std::string& Y_text);
#include <cstdio>
#include <vector>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <winsock2.h>
#include <windows.h>   // 主引擎派生沙箱子进程（CreateProcess）

// 三库计数（库层·定义在 brain_mem.cpp）
int sig_lib_count(int t);
int sig_admit_entry(const std::string& lib, const Json& e, int gen, std::string& err, std::string& id_out, bool defer_save = false);   // 三库唯一写入口（state 恒 pending）
int sig_lib_find_src(const std::string& lib, const std::string& src, std::string& id_out);   // 按 src 反查条目 id（序号 id）
void sig_lib_save();   // 攒批落盘的统一写出点（只写 dirty 库）
int sig_code_ready_count();   // code 候选区计数（定义在候选区段·日志先用故此前置）
static void sig_verify_async(int gen);   // 周期送验（认知层打包送出）
int sig_ready_count(const std::string& lib);   // 候选区计数（按库·同上）
void sig_ready_load();   // 候选区载入（启动时·brain_ready/{code,algo,concept}.json）
void sig_ready_save();   // 候选区落盘（不写 marked）
int sig_marked_count();       // 标记计数（同上）
// 代码线共现（写点定义在 brain_words.cpp）

// 状态面：共现 ＋ 三库计数（启动时打印一次）
void sig_status_report() {
    fprintf(stderr, "[signals] cooc=%d code=%d concept=%d\n",
            (int)g_cooc.size(), sig_lib_count(0), sig_lib_count(1));
}

//  归纳：从共现（只要强度）找候选——只读、不作用到引擎
// 产出：互为最强邻居的「核心对」＋计数（状态面可观测）；候选不入库（入正式库走独立的验证与放行流程）。
// 无门槛参数：用「互为最强」这个结构判定，不新造数值（只用强度做输入）。
static int g_sig_cooc_n = 0;      // 上次归纳看到的共现条目数
static int g_sig_mutual_n = 0;    // 互为最强的核心对数（概念线）
static int g_sig_code_pairs = 0;  // 代码线共现对（键 = 文本对）
static int g_sig_concept_pairs = 0;   // 概念线共现对（键 = 两个 intern id）
// 概念线/代码线成形设施（定义在本文件后段·先用后定义故此前置）
struct SigCodeCand { float w = 0; int last_gen = 0; };
// 两级：
//   g_sig_code_cands = **待验批次**（共现原料·**未经验证**·只供沙箱拉取去验）
//   g_sig_code_ready = **候选区**（**验过**的才进）——由认知层判定写入（verdict_code_ul），不自动入库
// 跨线程保护：g_sig_code_cands（待验）与 g_sig_code_ready / g_sig_concept_ready（候选区）。
// 认知层有异步验证线程，主线程（归纳/周期/命令）与它并发访问同一批容器 ⇒ 必须同一把锁。
static std::mutex g_ready_mu;
// 键统一为 string（cooc_key(a,b)，见 brain_core.h）：code = 两条 EXPR 全文；concept = 两个 intern id 的十进制串。
// 理由：代码线的成员就是文本，直接拿文本当键 ⇒ 不需要 id / 注册表 / 反查；概念线同格式 ⇒ ready_of 抽象不破。
static std::unordered_map<std::string, SigCodeCand> g_sig_code_cands;   // 代码线：互为最强代码对（待验批次）
// 候选区条目：强度 / 入区代数 / **marked = 预定放行标志**（人工或 LA 打，不落盘）
// / **pending = 本轮尚未得证**（加：候选区按闸门整批重建 ⇒ 没被本轮判定重新确认的淘汰；
//   内存态、不落盘。**它只用于淘汰，不用于淘汰 marked 条目**——人已标的候选即使本轮没被重新确认也留下，
//   否则「标记是意识的行为」这条在 60 秒周期下必然被清掉、三步放行断在半路。）
struct SigReady { float w = 0; int gen = 0; bool marked = false; bool pending = true; };
static std::unordered_map<std::string, SigReady> g_sig_code_ready;     // code 候选区（沙箱验过的代码对）
static std::unordered_map<std::string, SigReady> g_sig_concept_ready;  // concept 候选区（类型统一的概念对）
static int g_sig_verdict_n = 0;    // 判定次数（认知层收沙箱观测后自己判·状态面可观测）
static int g_sig_verdict_ok = 0;   // 其中判定通过的次数
// 概念线成形设施（定义在本文件后段·先用后定义故此前置）
static void sig_form_concept_pair(uint32_t a, uint32_t b, int gen, float w);

// 候选暴露线（**共现对 = 聚簇**，认知层直接打包给沙箱）
// 落点 = **互为最强的那一对的聚簇 key**（聚簇不是实体·不落库·不产生新条目）。
// 送验走 `sbx_pack_entries()`（下方）：装载序列直接塞进 sandbox_eval 请求，**沙箱不回连主引擎**——
// 那条回连会互等死锁（父等子返回、子要连父取数据）。
// 注：共现对即聚簇 ⇒ 不需要判定可接性、也不需要另建接线。
void sig_induct_once(int gen) {
    // 候选区按两种键并存：概念线走 uint64（intern id 拼），代码线走 string（文本对）。
    // 归纳 = **演化强度直进**（强度即适应度）：
    // 强度就是适应度——每次执行 +COOC_DELTA、每代衰减、COOC_DOOR 淘汰已构成演化筛选；
    // 「互为最强」是快照巧合，判不了「合适组合」（那是沙箱可跑+接得上、与人放行的职责）。
    // 送验排序由 sig_code_cands_top 的强度降序承担（强度高先验）。
    int cp = 0, xp = 0;
    {
        std::lock_guard<std::mutex> _ci(g_ready_mu);   // 候选区容器读写一律持锁（锁纪律见"标记"段头注）
        // 概念线：g_cooc（键 = 两个 intern id）——gc_unit_keys 靠它清死键，不能改成文本键。
        for (auto& kv : g_cooc) {
            uint32_t a = (uint32_t)(kv.first >> 32), b = (uint32_t)kv.first;
            xp++;
            sig_form_concept_pair(a, b, gen, kv.second);   // 幂等（已存在只更新强度/代数）
        }
        // 代码线：g_cooc_code（键 = 文本对）——成员就是 EXPR 全文，直接拿文本当键。
        // ready 已有的 key 跳过：验过的对不再进待验（否则同一对反复送验 = 沙箱资源浪费 + verdict 虚涨；
        // ready 里保留的是最新判定结果，直进只补「新对/强度变化未验的对」）。
        for (auto& kv : g_cooc_code) {
            std::string sa, sb;
            if (!cooc_key_split(kv.first, sa, sb)) continue;
            if (g_sig_code_ready.count(kv.first)) continue;
            auto& c = g_sig_code_cands[kv.first];
            c.w = kv.second; c.last_gen = gen;
            cp++;
        }
    }
    g_sig_cooc_n = (int)(g_cooc.size() + g_cooc_code.size());
    g_sig_mutual_n = cp + xp;
    g_sig_code_pairs = cp; g_sig_concept_pairs = xp;
    // 日志节流：对齐引擎既有 diag 惯例（brain_core.cpp、brain_words.cpp 均按 gen % N 节流）
    // —— 观测用途·不进机制数值；库无「每 N 代」参数（只有秒级 INTERVAL_SEC），故留代码常量并注明原因
    // 周期闸门 = STD_CMP(INTERVAL_SEC) 秒（与心跳 / WAL / diag 同一个统一周期参数）。
    // 写法对齐主循环内 now-last 时间判据 ⇒ **不需要新线程**，认知层仍被动。
    // 顺序：归纳之后同一入口（同在 g_lock 内·无竞态）——攒批落盘 → 送验。
    {
        static std::chrono::steady_clock::time_point _last_batch{};
        static bool _batch_init = false;
        auto _now = std::chrono::steady_clock::now();
        if (!_batch_init) { _batch_init = true; _last_batch = _now; }
        else if (std::chrono::duration<double>(_now - _last_batch).count() >= STD_CMP(INTERVAL_SEC)) {
            _last_batch = _now;
            // ---- 候选区整批重建（候选区按**统一周期** STD_CMP(INTERVAL_SEC) 重建）----
            // 语义：候选区 = 本周期验过的东西。上周期没被本轮判定重新确认（pending 仍为 true）的淘汰，
            //   ⇒ 淘汰条件 = 「本轮没得证 **且** 没人标」。人标了的一律留（标记是意识的行为，不能被周期碾掉）。
            // ⚠ 全程持 g_ready_mu：本段是**结构写（erase）**，而异步验证线程会往同一批容器 insert
            //   （sig_verify_async → verdict_code_ul，持同一把锁）⇒ 不持锁就是数据竞争、会崩在迭代中。
            //   顺带把整批落盘也罩进来：否则异步线程可能在我们写文件的同时也写一次（同一文件两次原子写交错）。
            // 适用范围 = **code 线**（有验证环节：沙箱可跑判定得证置 pending=false）。概念线不重建
            //（concept 对没有验证环节恒 pending，周期淘汰会将其全部清空；
            // 概念候选区的清理职责 = 命令 `sig_clear`，可保护 marked）。
            {
                std::lock_guard<std::mutex> _rb(g_ready_mu);   // 结构写（erase）与异步验证线程写 ready 互斥
                int retired = 0, kept_marked = 0;
                for (auto it = g_sig_code_ready.begin(); it != g_sig_code_ready.end();) {
                    if (it->second.pending && !it->second.marked) { it = g_sig_code_ready.erase(it); retired++; }
                    else { if (it->second.marked) kept_marked++; it->second.pending = true; ++it; }   // 留下 ⇒ 回到"待本轮重新确认"
                }
                if (retired || kept_marked)
                    fprintf(stderr, "[signals] 候选区重建：淘汰 %d 条（本轮未得证）· 保留标记 %d 条\n", retired, kept_marked);
                sig_ready_save();   // 候选区攒批落盘（锁内·防异步线程同时写同一文件）
            }
            sig_lib_save();         // 攒批落盘：本周期所有改动写一次（不是每建一条 refs 就全量重写库文件）
            // 送验：**认知层打包送出**——装载序列由 sbx_pack_entries() 拼好塞进请求，
            // 沙箱不再回连主引擎（那条回连会互等死锁：父等子返回、子要连父拿数据）。
            // 周期点只往常驻验证线程投递代号；上一轮未跑完时覆盖式投递，不排队、不派生新沙箱。
            if (!g_sig_code_cands.empty())
                sig_verify_async(gen);   // 纯求值器不跑代，不需要 gens
        }
    }
    if (gen % 100 == 0) fprintf(stderr, "[signals] gen=%d cooc=%d mutual=%d code=%d concept=%d cands=%d ready=%d cready=%d verdict=%d/%d\n",
                                gen, g_sig_cooc_n, g_sig_mutual_n, cp, xp,
                                (int)g_sig_code_cands.size(),
                                sig_code_ready_count(), sig_ready_count("concept"), g_sig_verdict_ok, g_sig_verdict_n);
}

// 概念线：概念对**类型统一** ⇒ 进候选区，**不直接入库**
// 入正式库要等人工/LA 打标记并放行。
static void sig_form_concept_pair(uint32_t a, uint32_t b, int gen, float w) {
    if (a >= g_rev.size() || b >= g_rev.size()) return;   // 防御（intern id 必在反转表内）
    if (g_rev[a].empty() || g_rev[b].empty()) return;
    std::string key = cooc_key(std::to_string(a), std::to_string(b));
    auto& rc = g_sig_concept_ready[key];
    rc.w = w; rc.gen = gen;   // 已存在 ⇒ 只更新强度/代数，不动 marked（幂等）
}

// 概念对候选入区（导出·qa 传播/文本提炼挂钩）：链对 (a,b) 强度累积——候选区是该持久的累计容器
static void concept_pair_ready(uint32_t a, uint32_t b, int gen, float w) {
    std::lock_guard<std::mutex> _ci(g_ready_mu);   // 候选区容器读写一律持锁（qa 在 act 并行段）
    sig_form_concept_pair(a, b, gen, w);
}
// 候选链语料裁决 → 聚簇入库（post 串行段）：命中者条目化+refs 接线并出候选·未命中留候选攢强度（弱信念持久化）
void concept_cluster_pass(int gen) {
    if (g_sig_concept_ready.empty()) return;
    std::vector<std::string> done;
    int admitted = 0;
    {
        std::lock_guard<std::mutex> _ci(g_ready_mu);
        for (auto& kv : g_sig_concept_ready) {
            std::string sa, sb;
            if (!cooc_key_split(kv.first, sa, sb)) { done.push_back(kv.first); continue; }   // 键畸形清
            uint32_t a = (uint32_t)strtoul(sa.c_str(), nullptr, 10);
            uint32_t b = (uint32_t)strtoul(sb.c_str(), nullptr, 10);
            if (a >= g_rev.size() || b >= g_rev.size() || g_rev[a].empty() || g_rev[b].empty()) { done.push_back(kv.first); continue; }
            if (!concept_chain_verdict(a, g_rev[b])) continue;   // 语料未命中 → 留候选攢强度（弱信念持久化）
            if (concept_cluster_admit(a, b, gen)) { done.push_back(kv.first); admitted++; }
        }
        for (auto& k : done) g_sig_concept_ready.erase(k);
    }
    if (admitted > 0) {
        sig_ready_save();
        fprintf(stderr, "[concept] cluster admit %d pairs (candidates=%d)\n", admitted, (int)g_sig_concept_ready.size());
    }
}

// 候选区：沙箱判定回写入口（沙箱只递信号，不自己入库）
// 沙箱回「可跑」的聚簇才进候选区（g_sig_code_ready）；不可跑的**留着不删**，仍在待验批次里。
// 幂等：同一 key 重复回传只更新强度/代数，不重复计数。
// 无锁内部版：调用方须持 g_ready_mu（异步验证线程持锁后调它，避免锁重入）
static void verdict_code_ul(const std::string& key, int gen) {
    g_sig_verdict_n++;
    auto it = g_sig_code_cands.find(key);
    float w = (it != g_sig_code_cands.end()) ? it->second.w : 0.0f;
    auto& r = g_sig_code_ready[key];
    r.w = w; r.gen = gen;
    r.pending = false;   // 本轮已得证 ⇒ 闸门重建时免淘汰
    g_sig_verdict_ok++;
    // 判定结果只改内存，落盘交给周期闸门攒批写——认知层的周期操作一律攒批（闸门末写一次），
    // 只有命令面的人工 admit／放行才立即落盘。沙箱每判定一条就全量重写一次候选区 = 一轮几千次写。
}
int sig_code_ready_count() {
    std::lock_guard<std::mutex> _l(g_ready_mu);   // 锁纪律见"标记"段头注
    return (int)g_sig_code_ready.size();
}

// 候选区清理命令（与标记/放行同构的可控式命令）：
// keep_marked=true 保护已打「预定放行」标记的条目（标记是意识的行为，不能被清理误删）。
// 返回清除条数。lib = code | concept | all。
int sig_clear_ready(const std::string& lib, bool keep_marked) {
    std::lock_guard<std::mutex> _l(g_ready_mu);
    int n = 0;
    auto clear_one = [&](std::unordered_map<std::string, SigReady>* m) {
        for (auto it = m->begin(); it != m->end();) {
            if (keep_marked && it->second.marked) { ++it; continue; }
            it = m->erase(it); n++;
        }
    };
    if (lib == "code" || lib == "all") clear_one(&g_sig_code_ready);
    if (lib == "concept" || lib == "all") clear_one(&g_sig_concept_ready);
    return n;
}


// 标记：「预定放行」由**人工 / 人格层 LA** 打，认知层不自动标
// 不落盘（标记与放行是意识的行为，行为本身不能落盘）⇒ 内存态，重启重标。
// 实现 = 候选区条目上的一个**标志位**（不另建集合，单一真源）。
// ⚠ **锁纪律（收口）**：候选区容器（g_sig_code_ready / g_sig_concept_ready）的
//   读 / 写 / 迭代一律在 `g_ready_mu` 下——异步验证线程会往同一批容器 insert（verdict_code_ul 持锁），
//   闸门重建会 erase。无锁迭代 = 数据竞争、崩在迭代中（erase 必须收口）。
//   下列访问器自身短小、不互相调用 ⇒ 各自加锁，不产生嵌套。
// 候选区容器（名字 → 类表下标，单一真源在 brain_core.h 的 BRAIN_READY_CLASS）。
// 「没有容器」= 该线还没按候选区建模型：formula 是变异批（brain_words.cpp 自管文件），
//   三库里 concept 这个称谓、候选区里也用 concept —— 与三库的 formula 称谓不要混（两套口径保持独立）。
static std::unordered_map<std::string, SigReady>* ready_of(const std::string& lib) {
    for (int k = 0; k < 3; k++) if (lib == BRAIN_READY_CLASS[k].name) {
        if (lib == "code") return &g_sig_code_ready;
        if (lib == "concept") return &g_sig_concept_ready;
        return nullptr;   // formula：候选是变异批（brain_words.cpp 自管文件），不经本容器
    }
    return nullptr;   // 名字不在类表里
}
void sig_mark_ready(const std::string& lib, const std::string& key, bool on) {
    auto* m = ready_of(lib); if (!m) return;
    std::lock_guard<std::mutex> _l(g_ready_mu);
    auto it = m->find(key); if (it == m->end()) return;   // 不在候选区 ⇒ 无从标记
    it->second.marked = on;
}
void sig_marked_keys(const std::string& lib, std::vector<std::string>& out) {   // 批量放行取清单（顺序无关）
    out.clear();
    auto* m = ready_of(lib); if (!m) return;
    std::lock_guard<std::mutex> _l(g_ready_mu);
    for (auto& kv : *m) if (kv.second.marked) out.push_back(kv.first);
}
int sig_marked_count(const std::string& lib) {
    auto* m = ready_of(lib); if (!m) return 0;
    std::lock_guard<std::mutex> _l(g_ready_mu);
    int n = 0; for (auto& kv : *m) if (kv.second.marked) n++;
    return n;
}
bool sig_is_marked(const std::string& lib, const std::string& key) {
    auto* m = ready_of(lib); if (!m) return false;
    std::lock_guard<std::mutex> _l(g_ready_mu);
    auto it = m->find(key); return it != m->end() && it->second.marked;
}
int sig_ready_count(const std::string& lib) {
    auto* m = ready_of(lib); if (!m) return 0;
    std::lock_guard<std::mutex> _l(g_ready_mu);
    return (int)m->size();
}
// 候选区持久化（候选区=原料与判定结果，属**该持久**的一类；标记/放行是行为，不落盘）
// 一类一文件，落 brain_ready/（路径真源 = brain_core.h 的 BRAIN_READY_CLASS）；
//   文件格式：{"items":[{"a","b","w","gen"}]}（载入端兼容读取 brain_saves/sig_ready.json 的 "code"/"concept" 两段布局）。
void sig_ready_load() {
    g_sig_code_ready.clear(); g_sig_concept_ready.clear();
    for (int i = 0; i < 3; i++) {
        auto* m = ready_of(BRAIN_READY_CLASS[i].name);
        if (!m) continue;   // formula：无候选区容器（见 ready_of 注）
        std::string raw;
        if (!read_file_all(brain_ready_path(BRAIN_READY_CLASS[i].file), raw)) {
            // 兼容读取：brain_saves/sig_ready.json 的 "code" / "concept" 两段（读入后按一类一文件格式落盘）
            std::string old;
            if (!read_file_all(std::string(BRAIN_SAVE_DIR) + "/sig_ready.json", old)) continue;
            const char* name = BRAIN_READY_CLASS[i].name;
            size_t kp = old.find(std::string("\"") + name + "\"");
            if (kp == std::string::npos) continue;
            size_t lb = old.find('[', kp), rb = old.find(']', lb);
            if (lb == std::string::npos || rb == std::string::npos) continue;
            raw = "{\"items\":" + old.substr(lb, rb - lb + 1) + "}";
        }
        Json root = jparse(raw);
        if (root.t != Json::OBJ) continue;
        const Json* arr = root.get("items");
        if (!arr || arr->t != Json::ARR) continue;
        for (auto& e : arr->arr) {
            if (e.t != Json::OBJ) continue;
            const Json* ja = e.get("a"); const Json* jb = e.get("b");
            const Json* w = e.get("w"); const Json* g = e.get("gen");
            if (!ja || ja->t != Json::STR || !jb || jb->t != Json::STR || !w) continue;
            SigReady r;
            r.w = (float)w->num;
            r.gen = g ? (int)g->num : 0;
            r.marked = false;   // **标记不落盘** ⇒ 重启后重新打标
            r.pending = true;   // 载入即待证：待本轮闸门判定重新确认（未确认且未被标 ⇒ 重建时淘汰）
            (*m)[cooc_key(ja->str, jb->str)] = r;
        }
    }
    fprintf(stderr, "[sig] 候选区载入：code=%d concept=%d\n",
            (int)g_sig_code_ready.size(), (int)g_sig_concept_ready.size());
}
void sig_ready_save() {
    CreateDirectoryA(BRAIN_READY_DIR, nullptr);   // 候选区目录（全新克隆/首次运行时不存在·已存在则失败无害）
    for (int i = 0; i < 3; i++) {
        auto* m = ready_of(BRAIN_READY_CLASS[i].name);
        if (!m) continue;   // formula 候选由 brain_words.cpp 自管（变异批）
        bool is_concept = (std::string(BRAIN_READY_CLASS[i].name) == "concept");
        std::string out = "{\"items\":[";
        bool first = true;
        for (auto& kv : *m) {
            std::string ka, kb2;
            if (!cooc_key_split(kv.first, ka, kb2)) continue;   // 键畸形 ⇒ 跳过（不该发生）
            if (is_concept) {
                // 概念对键 = intern id 串（sig_form_concept_pair 拼的）——落盘反查 g_rev 成概念名供人过目；
                // id 仍在 key 原串里（sig_mark 的 key 取自 query 不受影响）。空名/越界保留数字。
                uint32_t ia = (uint32_t)strtoul(ka.c_str(), nullptr, 10);
                uint32_t ib = (uint32_t)strtoul(kb2.c_str(), nullptr, 10);
                if (ia < g_rev.size() && !g_rev[ia].empty()) ka = g_rev[ia];
                if (ib < g_rev.size() && !g_rev[ib].empty()) kb2 = g_rev[ib];
            }
            if (!first) out += ",";   // 逗号必须在**成功写出之前**才加（否则畸形键会留下一串空逗号）
            first = false;
            char wb[32]; snprintf(wb, sizeof wb, "%.6g", (double)kv.second.w);
            out += "{\"a\":\""; out += json_esc(ka);
            out += "\",\"b\":\""; out += json_esc(kb2);
            out += "\",\"w\":"; out += wb;
            out += ",\"gen\":" + std::to_string(kv.second.gen) + "}";
        }
        out += "]}\n";
        mem_atomic_write_at(brain_ready_path(BRAIN_READY_CLASS[i].file), out);
    }
}
// 候选区清单（供人/LA 过目再放行·扩展口）·按 w 降序
void sig_ready_list(const std::string& lib, std::vector<std::pair<std::string, float>>& out) {
    out.clear();
    auto* m = ready_of(lib); if (!m) return;
    {
        std::lock_guard<std::mutex> _l(g_ready_mu);   // 锁纪律见"标记"段头注
        for (auto& kv : *m) out.push_back({kv.first, kv.second.w});
    }
    std::sort(out.begin(), out.end(), [](const std::pair<std::string, float>& x, const std::pair<std::string, float>& y) { return x.second > y.second; });
}

// 代码线待验批次暴露（认知层打包 → 沙箱求值 → 认知层自己判定）
// top N 按强度。**键里就是两条 src**（cooc_key 拼的文本对）⇒ 不需要任何 id→text 反查
void sig_code_cands_top(std::vector<std::pair<std::string, float>>& out, int n) {
    out.clear();
    {
        std::lock_guard<std::mutex> _l(g_ready_mu);   // 待验容器读写共用一把锁（归纳/异步验证都可能改）
        for (auto& kv : g_sig_code_cands) out.push_back({kv.first, kv.second.w});
    }
    std::sort(out.begin(), out.end(), [](const std::pair<std::string, float>& x, const std::pair<std::string, float>& y) { return x.second > y.second; });
    if (n > 0 && (int)out.size() > n) out.resize((size_t)n);   // n<=0 ⇒ 不限条数（调用方不指定就全给）
}

// 主引擎派生沙箱子进程
// 本文件是认知层（主引擎进程内）⇒ 派生与驱动放在这里，由主引擎充当父进程。
// 驱动流程：准备私有目录 → 打包装载序列 → 起 brain_sandbox.exe → 发求值请求 → 收观测 → 终止子进程。

// 沙箱 RPC 超时（过程握手/求值上限·协议/基础设施常量，不是引擎机制参数）
static constexpr DWORD SBX_STATUS_TIMEOUT_MS = 1000;
static constexpr DWORD SBX_EVAL_TIMEOUT_MS = 30000;

static bool sbx_rpc(int port, const std::string& req, std::string& resp, DWORD timeout_ms = SBX_EVAL_TIMEOUT_MS) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return false;
    DWORD tv = timeout_ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof tv);
    sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(s, (sockaddr*)&a, sizeof a) != 0) { closesocket(s); return false; }
    std::string out = req; out += "\n";
    size_t off = 0;
    while (off < out.size()) {
        int n = send(s, out.c_str() + off, (int)(out.size() - off), 0);
        if (n <= 0) { closesocket(s); return false; }
        off += (size_t)n;
    }
    resp.clear();
    char buf[8192];
    // 完成条件 = 完整行（\n）·超时由 SO_RCVTIMEO 兜底（recv 返回 <=0 即退出）。
    // 载荷随待验批次线性增长（5 万积压簇 ≈ 10MB），不设固定收包上限以免截断造成假性「无应答」；
    // 对端是自家沙箱且有超时，不另设迭代上限。
    for (;;) {
        int n = recv(s, buf, (int)sizeof(buf) - 1, 0);
        if (n <= 0) break;
        buf[n] = 0; resp += buf;
        if (resp.find('\n') != std::string::npos) break;
    }
    closesocket(s);
    size_t p = resp.find('\n');
    if (p == std::string::npos) return false;   // 超时/对端提前关闭：没有完整行 = 失败
    resp.resize(p);
    return !resp.empty();
}
// **认知层打包送出**（1）：把聚簇（= 共现对）的两条 src 打成装载序列，
// 直接塞进 sandbox_eval 请求 ⇒ 沙箱不再回连主引擎（那条回连是"父等子、子连父"死锁的根）。
// 转义用共用的 `json_esc`（brain_mem.cpp·声明在 brain_core.h）。
//   漏掉 \r 等控制字符会直接破坏请求 JSON；共用这份转义连 \r 与 \u00XX 一起管住（不重复实现转义）。
static std::string sbx_pack_entries() {
    std::vector<std::pair<std::string, float>> tops;
    sig_code_cands_top(tops, 0);   // 0 = 不限（纯求值器不分批）
    // 连接算子每簇同一份 ⇒ 拼一次复用；名单来自算子表（不在此处另立）。
    std::vector<std::string> ops;
    vm_asm_ops(ops);
    std::string ops_js = "[";
    for (size_t i = 0; i < ops.size(); i++) {
        if (i) ops_js += ",";
        ops_js += "\""; ops_js += json_esc(ops[i]); ops_js += "\"";
    }
    ops_js += "]";
    std::string es = "[";
    bool first = true;
    int n = 0;
    for (const auto& t : tops) {
        std::string sa, sb;
        if (!cooc_key_split(t.first, sa, sb)) continue;   // 键畸形 ⇒ 跳过
        // 一个聚簇 = 一个 entry：两条段 + 连接算子。角色不由这里声明——沙箱按自己的观测填。
        // key = 长度前缀（只含数字/冒号/原文）⇒ 跨进程往返不会被二次转义，判定可按聚簇汇总。
        if (!first) es += ",";
        first = false;
        es += "{\"key\":\""; es += t.first; es += "\",\"ops\":"; es += ops_js;
        es += ",\"parts\":[\""; es += json_esc(sa); es += "\",\""; es += json_esc(sb); es += "\"]}";
        n++;
    }
    es += "]";
    fprintf(stderr, "[signals] 认知层打包装载序列：聚簇 %d 个（每簇 2 段·连接算子 %d 个）\n", n, (int)ops.size());
    return es;
}
// 沙箱跑一次（**纯求值器**）：装载 → 逐条求值 → 回观测结果 JSON
static int sbx_eval_run(bool load, std::string& eval_json, std::string& err) {
    // 固定环境目录 sandbox/sandbox_brain（随仓库走）：端口从固化的 engine.conf 读
    const char* dir = "sandbox/sandbox_brain";
    int port = 0;
    {
        FILE* cf = fopen("sandbox/sandbox_brain/brain_saves/engine.conf", "rb");
        if (!cf) { err = "读沙箱配置失败（缺 sandbox/sandbox_brain/brain_saves/engine.conf）"; return -1; }
        char cb[512]; size_t cn = fread(cb, 1, sizeof cb - 1, cf); cb[cn] = 0; fclose(cf);
        const char* pp = strstr(cb, "\"port\"");
        if (pp) port = atoi(pp + 7);
    }
    if (!port) { err = "沙箱配置里没读到 port"; return -1; }
    // 不设 MAIN_PORT：装载序列由认知层打包送出（sbx_pack_entries），沙箱不回连主引擎。
    // 沙箱子进程挂进 Job Object：主进程无论怎么终止（强杀 / 崩溃 / 进程树被回收），
    // 系统都会收掉作业内的子进程，不留孤儿占着 39902（僵尸沙箱还会响应 status，
    // 会让下次启动轮询误判"沙箱已就绪"，把装载序列灌给上一次的僵尸实例）。
    static HANDLE g_sbx_job = NULL;
    if (!g_sbx_job) {
        g_sbx_job = CreateJobObjectA(NULL, NULL);
        if (g_sbx_job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
            memset(&jeli, 0, sizeof jeli);
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(g_sbx_job, JobObjectExtendedLimitInformation, &jeli, sizeof jeli);
        }
    }
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); memset(&pi, 0, sizeof pi); si.cb = sizeof si;
    char cmd[128] = "brain_sandbox.exe";
    // CREATE_NO_WINDOW：主引擎经连接器 DETACHED 启动时无控制台可继承，flags=0 会让 console 沙箱
    // 每次判定都新建一个黑窗（60s 攒批周期 = 60s 一弹）。无窗口不影响 rpc 与沙箱自身日志文件。
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, dir, &si, &pi)) { err = "CreateProcess 失败"; return -1; }
    if (g_sbx_job) AssignProcessToJobObject(g_sbx_job, pi.hProcess);
    // 等子进程把 socket 起来：**派生后它不是立刻在监听**，不轮询则第一次连必然失败。
    // 60 次 × 300ms = 最多 18s（实测通常 1 次就中）。
    // 裸数说明：这两个数属"进程启动握手"，不是引擎机制参数，且**沙箱是独立进程、不编本体参数库**
    // ⇒ 留作代码常量并注明原因，不进 STD_LIB_LIST。
    bool up = false;
    for (int i = 0; i < 60 && !up; i++) {
        std::string r;
        if (sbx_rpc(port, "{\"cmd\":\"status\"}", r, SBX_STATUS_TIMEOUT_MS)) up = true; else Sleep(300);
    }
    if (!up) {
        TerminateProcess(pi.hProcess, 1); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        err = "沙箱未应答"; return -1;
    }
    // ⇒ 沙箱不再回连主引擎（那条回连是互等死锁的根）。
    std::string entries = load ? sbx_pack_entries() : std::string("[]");
    // 默认环境 = **认知层知道的几个固定变量**，取值用本引擎当前参数值。
    // 不遍历参数表：`g_std_name` 是 brain_core.cpp 内的 static（外部拿不到名单）⇒ 只传这几个。
    static const char* SBX_VARS[] = {"ENERGY_REF", "WI_STARVE_ENERGY", "EXEC_RUN_GAIN_MULT",
                                     "FORAGE_COST_MULT", "SPON_METAB"};
    std::string vars = "{";
    bool vf = true;
    for (const char* nm : SBX_VARS) {
        const float* v = find_param(nm);        // 当前引擎值；查不到就不传（等价于未知符号取 0）
        if (!v) continue;
        char vb[96];
        snprintf(vb, sizeof vb, "%s\"%s\":%.6g", vf ? "" : ",", nm, (double)*v);
        vars += vb; vf = false;
    }
    vars += "}";
    std::string er;
    // 可调用函数（验算库 verified 快照）——沙箱是独立进程，读不到引擎的验算库 ⇒ 随请求带过去
    const std::vector<FuncDef>& fns = funcs_all();
    std::string funcs_js = "[";
    for (size_t i = 0; i < fns.size(); i++) {
        if (i) funcs_js += ",";
        funcs_js += "{\"name\":\""; funcs_js += json_esc(fns[i].name);
        funcs_js += "\",\"render\":\""; funcs_js += json_esc(fns[i].render); funcs_js += "\"}";
    }
    funcs_js += "]";
    std::string eval_req = "{\"cmd\":\"sandbox_eval\",\"vars\":";
    eval_req += vars; eval_req += ",\"funcs\":"; eval_req += funcs_js;
    eval_req += ",\"entries\":"; eval_req += entries; eval_req += "}";
    if (!sbx_rpc(port, eval_req, er) || er.empty()) {
        err = "沙箱求值无应答";
        TerminateProcess(pi.hProcess, 0); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        return -1;
    }
    eval_json = er;
    // 沙箱是纯求值器：**没有代、没有世界、没有落盘** ⇒ 跑完直接终止，不留任何运行残留。
    TerminateProcess(pi.hProcess, 0); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return 0;
}

// 判定（沙箱 = 纯求值器）
// 现形态：沙箱只回答**能不能跑 + 跑出来是什么**；「无害 / 有效」不由沙箱判定（归认知层 / 人·LA）。
// 判据（每个聚簇 key）= 沙箱回的 `asm_runnable`：各段都能求值（含判别力：常量式豁免·含变量则结果须随输入变）
// ∧ 连接序列结构合法。判别力放在沙箱侧，因为它要靠求值采样才知道这条式子是不是死的。
static std::atomic<bool> g_sbx_verify_busy{false};   // 单飞：同一时刻只允许一个沙箱验证（端口固定 39902）
int sig_sandbox_verify(bool load, std::unordered_map<std::string, int>& exec_n, std::string& err) {
    exec_n.clear();
    if (g_sbx_verify_busy.exchange(true, std::memory_order_acq_rel)) {
        err = "验证已在运行";
        return -1;
    }
    struct BusyReset { ~BusyReset() { g_sbx_verify_busy.store(false, std::memory_order_release); } } _br;
    std::string js;
    if (sbx_eval_run(load, js, err) != 0) return -1;
    Json root = jparse(js);
    const Json* res = root.get("result");              // 兼容 result 包裹
    const Json* es = res ? res->get("entries") : nullptr;
    if (!es) es = root.get("entries");
    if (!es || es->t != Json::ARR) { err = "沙箱回执缺 entries"; return -1; }
    long long nwf = 0;
    for (const auto& e : es->arr) {
        const Json* kk = e.get("key");
        if (!kk || kk->t != Json::STR) continue;
        const Json* rn = e.get("asm_runnable");
        bool ok = rn && rn->t == Json::NUM && rn->num != 0;
        const Json* wf = e.get("asm_wellformed");
        if (wf && wf->t == Json::NUM && wf->num != 0) nwf++;   // 观测：接得上（有供方也有受方）
        int cur = exec_n.count(kk->str) ? exec_n[kk->str] : 1;
        exec_n[kk->str] = (cur && ok) ? 1 : 0;
    }
    long long nok = 0;
    for (const auto& kv : exec_n) if (kv.second > 0) nok++;
    fprintf(stderr, "[signals] 沙箱判定：可跑 %lld / %d 个聚簇（其中接得上 %lld 个）\n",
            nok, (int)exec_n.size(), nwf);
    return 0;
}

// 周期送验：「认知层**按批次**把聚簇放进沙箱」，挂在统一周期 STD_CMP(INTERVAL_SEC) 上。
// 验证要派生子进程并同步等回执 ⇒ 必须异步，否则阻塞主循环、世界停摆。
// 常驻专用线程：周期点只投递代号，不派生新线程；线程内串行执行，端口 39902 天然不冲突。
// 单飞标志 g_sbx_verify_busy 仍保留——命令面 sig_verify 也会同步调 sig_sandbox_verify，
// 二者靠它互斥（不是靠线程模型）。

// **验证逐条、传回成批**（两件事独立，不能绑死）：
//   验证 = 每个聚簇**各跑一次**配对（装载序列 = 该聚簇自己的两条）⇒ 每条有自己的判定
//   传回 = 这一批全验完后，把**通过的那些**一次性写进候选区（不通过的留着不删）
static std::mutex g_verify_mu;
static std::condition_variable g_verify_cv;
static int g_verify_gen = 0;         // 待处理的代号（周期点覆盖式投递·只保留最新一轮）
static bool g_verify_pending = false;
static bool g_verify_worker_up = false;

static void sig_verify_worker() {
    for (;;) {
        int gen;
        {
            std::unique_lock<std::mutex> lk(g_verify_mu);
            g_verify_cv.wait(lk, [] { return g_verify_pending; });
            gen = g_verify_gen;
            g_verify_pending = false;
        }
        std::string err;
        std::unordered_map<std::string, int> en;   // 聚簇 key → 可跑（1）/ 不可跑（0）
        if (sig_sandbox_verify(true, en, err) != 0) {
            fprintf(stderr, "[signals] 验证失败：%s\n", err.c_str());
            continue;
        }
        {
            std::lock_guard<std::mutex> _lk(g_ready_mu);
            for (const auto& kv : en) {   // 通过的进候选区；没通过的不入库
                if (kv.second > 0) verdict_code_ul(kv.first, gen);   // 键即聚簇 key（沙箱原样回传）
            }
            // **验完就出待验**（有效无效都出）：否则只增不减、无效时重复验同一批
            for (const auto& kv : en) g_sig_code_cands.erase(kv.first);
        }
    }
}

static void sig_verify_async(int gen) {
    {
        std::lock_guard<std::mutex> lk(g_verify_mu);
        if (!g_verify_worker_up) {
            g_verify_worker_up = true;
            std::thread(sig_verify_worker).detach();   // 常驻·进程生命周期内唯一一条验证线程
        }
        g_verify_gen = gen;
        g_verify_pending = true;   // 覆盖式投递：上一轮未跑完时不排队、不重复派生
    }
    g_verify_cv.notify_one();
}

// ── 概念线：语料裁决 / 文本提炼 / 概念问答 / 感知量注册表 ──
// 语料 = 人类知识的客观锚：引擎自产链过语料裁决，命中才固化（防伪知识扩散）。
// 概念问答（认知换装备）：asker 向 answerer 问「X是什么」——答方最强正边作答
// 演化：答方边强化（复述巩固·封顶 1）· 问方写入新边（初值起步·增量链衰减用进废退）或同答巩固/异答并存（权重竞争·感知验证裁决）
// 概念线全生命周期统计（观测面·post 串行段单线程写·srv 统计面读）
static unsigned long long g_concept_stat[4] = {0, 0, 0, 0};   // qa / bind / verify_pass / verify_fail
long long concept_stat(int which) { return (which >= 0 && which < 4) ? (long long)g_concept_stat[which] : 0; }

// 语料 isa 索引（外部文本语料=概念链裁决器）：X_id → [(Y_id, w)…]
// 语料 = 人类知识的客观锚——引擎自产链（问答学到/变异/绑定配对）过语料裁决，命中才固化（防伪知识扩散）
// 语料概念装载时 intern 入表 → 并入问答概念池（认知缺口的来源：语料链抽样遗传·全网不同子集）
static std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, float>>> g_corpus_isa;
static std::vector<uint32_t> g_corpus_concepts;   // 语料概念 id 列表（问答池扩充用）
void load_corpus_isa(const std::string& path) {
    g_corpus_isa.clear(); g_corpus_concepts.clear();
    std::string buf;
    if (!read_file_all(path, buf)) { fprintf(stderr, "[corpus] no corpus_isa.txt - 无语料裁决（概念链免检入库）\n"); return; }
    size_t pos = 0; int n = 0;
    std::string line;
    std::unordered_set<uint32_t> seen_concepts;
    while (pos < buf.size()) {
        size_t eol = buf.find('\n', pos);
        if (eol == std::string::npos) eol = buf.size();
        line = buf.substr(pos, eol - pos); pos = eol + 1;
        while (!line.empty() && (line[0] == ' ' || line[0] == '\t' || line[0] == '\r')) line.erase(0, 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t p1 = line.find('|'); if (p1 == std::string::npos) continue;
        size_t p2 = line.find('|', p1 + 1); if (p2 == std::string::npos) continue;
        std::string a = line.substr(0, p1), b = line.substr(p1 + 1, p2 - p1 - 1);
        float w = (float)atof(line.substr(p2 + 1).c_str());
        if (a.empty() || b.empty()) continue;
        uint32_t aid = intern("def:" + a), bid = intern("def:" + b);
        g_corpus_isa[aid].push_back({bid, w});
        if (seen_concepts.insert(aid).second) g_corpus_concepts.push_back(aid);
        if (seen_concepts.insert(bid).second) g_corpus_concepts.push_back(bid);
        n++;
    }
    fprintf(stderr, "[corpus] loaded %d isa chains (%d concepts)\n", n, (int)g_corpus_isa.size());
}
// 语料裁决：链 X→Y 是否有人类知识依据（语料命中即真——ConceptNet weight 已聚合多源证据；
// 权重信息保留在索引中供排序/分级扩展·当前不作门槛）
// 文本喂食提炼：feed sink=text 原文 → 中文 is-a 模板匹配 → 候选链分流（语料命中=满权确认·未命中=弱信念）
// 无分词器——X/Y 段按标点/空白定界·词长 1-6 中文·代词过滤；宽模板「是」噪声由弱信念+用进废退兜底
// 裁决索引 g_corpus_isa 不收文本链（防自证）；文本链经 g_text_links 进遗传/教学（源头溯源放行）
static std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, float>>> g_text_links;   // X → [(Y, w)]

static const char* k_cn_pronouns[] = {"我们","你们","他们","她们","它们","这个","那个","这些","那些","什么","怎么","为什么","因为","所以","但是","然后","因此","其实","大家","自己","别人","这里","那里","我","你","他","她","它","这","那","谁","哪"};
static bool cn_word_ok(const std::string& w) {
    // 词长 1-6 个中文字符（UTF-8 3 字节序列·整除防半字）
    if (w.empty() || w.size() % 3 != 0) return false;
    size_t chars = w.size() / 3;
    for (size_t i = 0; i < w.size(); i += 3) {
        unsigned char c = (unsigned char)w[i];
        if (c < 0xE0 || c >= 0xF0) return false;   // 非 UTF-8 中文（数字/英文/符号/续字节）不作概念词
    }
    if (chars > 6) return false;
    for (auto* p : k_cn_pronouns) if (w == p) return false;
    return true;
}
// 段提取：从 pos 往 dir 方向扫到定界符（中文标点/空白/ASCII）·剥首尾「的」·返回词（空=提取失败）
static std::string cn_seg(const std::string& s, size_t pos, int dir) {
    static const char* k_delims[] = {"，","。","！","？","；","：","、","（","）","「","」","《","》","\"","\"","（","）",",",".","!","?",";"," ","\t","\r","\n"};
    auto is_delim = [&](size_t i) -> bool {
        if (i >= s.size()) return true;
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) return !isalnum((int)c) && c != '_';   // ASCII：字母数字非定界·标点/空白定界
        for (auto* d : k_delims) if (s.compare(i, strlen(d), d) == 0) return true;
        return false;
    };
    size_t from, to;
    if (dir < 0) {   // 左段 (0, pos)
        to = pos;
        size_t i = pos;
        while (i > 0) { size_t j = i - 1; while (j > 0 && (s[j] & 0xC0) == 0x80) j--; if (is_delim(j)) break; i = j; }
        from = i;
    } else {         // 右段 (pos, end)
        from = pos;
        size_t i = pos;
        while (i < s.size() && !is_delim(i)) { i++; while (i < s.size() && (s[i] & 0xC0) == 0x80) i++; }
        to = i;
    }
    if (to <= from) return "";
    std::string w = s.substr(from, to - from);
    if (dir < 0 && w.size() >= 3 && w.compare(w.size() - 3, 3, "的") == 0) w.erase(w.size() - 3);   // 「红的」→「红」
    if (dir > 0 && w.size() >= 3 && w.compare(0, 3, "一种") == 0) w.erase(0, 3);   // 「一种水果」→「水果」
    return cn_word_ok(w) ? w : "";
}
void text_distill_pass(int gen) {
    if (g_text_inbox.empty()) return;
    int conf = 0, weak = 0;
    for (auto& body : g_text_inbox) {
        // 分句（。！？；\n·UTF-8 感知——find_first_of 逐字节匹配会把多字节标点的中间字节与中文字节
        // 碰撞误切（「一」尾字节 0x80 = 「。」中字节 0x80））·每句按模板强→宽顺序取第一个命中
        size_t pos = 0;
        while (pos < body.size()) {
            size_t e = pos;
            while (e < body.size()) {
                unsigned char c = (unsigned char)body[e];
                if (c == '\n' || c == '\r') break;
                if (c >= 0xE0) {
                    if (body.compare(e, 3, "。") == 0 || body.compare(e, 3, "！") == 0
                        || body.compare(e, 3, "？") == 0 || body.compare(e, 3, "；") == 0) break;
                    e += 3;   // 中文 3 字节步进
                } else e++;
            }
            std::string sent = body.substr(pos, e - pos);
            pos = e + ((e < body.size() && (unsigned char)body[e] >= 0xE0) ? 3 : 1);   // 多字节标点跳 3 字节
            if (sent.empty()) continue;
            static const char* k_pats[][2] = {
                {"是一种", "+"}, {"属于", "+"}, {"不是", "-"}, {"包括", "R"}, {"包含", "R"}, {"是", "+"},
            };
            for (auto& pat : k_pats) {
                size_t p = sent.find(pat[0]);
                if (p == std::string::npos) continue;
                bool neg = (pat[1][0] == '-');
                bool rev = (pat[1][0] == 'R');
                std::string l = cn_seg(sent, p, -1), r = cn_seg(sent, p + strlen(pat[0]), +1);
                if (l.empty() || r.empty() || l == r) break;
                std::string X = rev ? r : l, Y = rev ? l : r;   // 反向模板：Y包括X → X|Y
                std::string ytext = (neg ? "!" : "") + std::string("def:") + Y;
                uint32_t Xid = intern_read("def:" + X);
                if (Xid == INVALID_ID) Xid = intern("def:" + X);
                uint32_t Yid = intern_read("def:" + Y);
                if (Yid == INVALID_ID) Yid = intern("def:" + Y);
                bool dup = false;
                for (auto& yy : g_text_links[Xid]) if (yy.first == Yid) { dup = true; break; }
                if (dup) break;
                float w = (concept_chain_verdict(Xid, ytext)) ? 1.0f : STD_SET(CONCEPT_TEXT_WEAK_VAL);
                (w >= 1.0f) ? conf++ : weak++;
                g_text_links[Xid].push_back({Yid, w});
                if (!neg) concept_pair_ready(Xid, Yid, gen, w);   // 链对候选入库（持久化·负边不入——候选对无极性）
                fprintf(stderr, "[text] %s|%s w=%.2f\n", X.c_str(), Y.c_str(), w);
                {   // 新概念并入问答/抽样概念池（去重线性查·量级千内可接受）
                    bool xin = false, yin = false;
                    for (auto cid : g_corpus_concepts) { if (cid == Xid) xin = true; if (cid == Yid) yin = true; }
                    if (!xin) g_corpus_concepts.push_back(Xid);
                    if (!yin) g_corpus_concepts.push_back(Yid);
                }
                break;
            }
        }
    }
    g_text_inbox.clear();
    static int _tx_log_gen = -1;
    if (_tx_log_gen != gen) { _tx_log_gen = gen; fprintf(stderr, "[text] distilled conf=%d weak=%d links=%d\n", conf, weak, (int)g_text_links.size()); }
}
// 文本链存在性（qa 传播源头溯源放行：语料命中 OR 文本命中——引擎自产链不在任一池·仍被拦截）
bool concept_text_link_exists(uint32_t X, const std::string& Y_text) {
    uint32_t Yid = intern_read(Y_text);
    if (Yid == INVALID_ID) return false;
    auto it = g_text_links.find(X);
    if (it == g_text_links.end()) return false;
    for (auto& yy : it->second) if (yy.first == Yid) return true;
    return false;
}
static bool concept_chain_verdict(uint32_t X, const std::string& Y_text) {
    uint32_t Y = intern_read(Y_text);
    if (Y == INVALID_ID) return false;
    auto it = g_corpus_isa.find(X);
    if (it == g_corpus_isa.end()) return false;
    for (auto& yy : it->second) if (yy.first == Y) return true;
    return false;
}
// 语料链抽样遗传（认知缺口制造）：每单位随机持有 N 条语料链——不同单位不同子集 → 问答补缺有意义
void concept_corpus_sample(Unit& u, int gen) {
    int n = (int)STD_COUNT(CONCEPT_INHERIT_N);
    if (n <= 0 || g_corpus_concepts.empty()) return;
    for (int k = 0; k < n; k++) {
        // 抽样源二选一池：语料链（ConceptNet）/ 文本链（feed 喂食提炼·各半概率·文本池空则全走语料）
        uint32_t X = 0, Y = 0; float w = 0;
        if (!g_text_links.empty() && firand(0, 1) == 1) {
            auto it = g_text_links.begin();
            std::advance(it, (int)firand(0, (int)g_text_links.size() - 1));
            if (it->second.empty()) continue;
            X = it->first;
            auto& ev = it->second[(size_t)firand(0, (int)it->second.size() - 1)];
            Y = ev.first; w = ev.second;   // 文本链自带权重（确认 1.0 / 弱信念 0.3）
        } else {
            X = g_corpus_concepts[(size_t)firand(0, (int)g_corpus_concepts.size() - 1)];
            auto it = g_corpus_isa.find(X);
            if (it == g_corpus_isa.end() || it->second.empty()) continue;
            auto& edge = it->second[(size_t)firand(0, (int)it->second.size() - 1)];
            Y = edge.first; w = STD_SET(CONCEPT_ANS_VAL);
        }
        // 去重：已有同 who 同 text 的链跳过（重复抽到同链概率低·线性查可接受）
        bool dup = false;
        auto itw = u.wmem_idx.find(X);
        if (itw != u.wmem_idx.end())
            for (int _i : itw->second) {
                Mem& m = u.world_mem[_i];
                if (m.type == "knowledge" && m.text == g_rev[Y]) { dup = true; break; }
            }
        if (dup) continue;
        Mem m;
        m.type = "knowledge"; m.who = X; m.text = g_rev[Y];
        m.val = w; m.gen = gen;
        m.decay = STD_MUL(CONCEPT_LINK_DECAY); m.log_decay = std::log(STD_MUL(CONCEPT_LINK_DECAY));   // 语料链弱衰减（用进废退）
        wmem_add(u, m, gen, true, true);
    }
}

struct ConceptNorm { float lo, hi; };
static std::unordered_map<std::string, ConceptNorm> g_concept_norm;


// 概念知识交换（exchange 交互成功后触发）：知识从「知道」流向「不知道」
// 答方枚举自己持有的链（链权过门槛——衰减过门槛的链不再传播·遗忘不扩散）·挑一条问方没有的教给问方（过溯源裁决后学到）
// 串行段调用（CONCEPT_Q_RATE 概率触发）·返回成功传播对数（0/1）
int concept_qa(Unit& asker, Unit& answerer, int gen) {
    // ① 答方持有的语料链候选（knowledge·非负边·链权过门槛才候选——衰减过门槛的链不再传播·遗忘不扩散）
    std::vector<std::pair<uint32_t, std::string>> cands;
    for (int _i : answerer.wmem_knowledge) {
        const Mem& m = answerer.world_mem[_i];
        if (m.who == 0 || m.text.empty() || m.text[0] == '!') continue;
        if (m.val < STD_CMP(CONCEPT_ANS_DOOR)) continue;
        cands.push_back({m.who, m.text});
    }
    if (cands.empty()) return 0;
    // ② 挑一条问方没有的（认知缺口·最多试 8 次）
    std::pair<uint32_t, std::string>* pick = nullptr;
    for (int t = 0; t < 8 && !pick; t++) {
        auto& c = cands[(size_t)firand(0, (int)cands.size() - 1)];
        bool has = false;
        auto ita = asker.wmem_idx.find(c.first);
        if (ita != asker.wmem_idx.end())
            for (int _i : ita->second) {
                const Mem& m = asker.world_mem[_i];
                if (m.type == "knowledge" && m.text == c.second) { has = true; break; }
            }
        if (!has) pick = &c;
    }
    if (!pick) return 0;   // 问方全知答方所知（认知无差·无事发生）
    // ③ 源头溯源放行（语料命中 OR 文本命中——引擎自产链不在任一池·仍被拦截）
    if (!concept_chain_verdict(pick->first, pick->second) && !concept_text_link_exists(pick->first, pick->second)) {
        static int _rj_log_gen = -1;
        if (_rj_log_gen != gen) { _rj_log_gen = gen; fprintf(stderr, "[concept] qa reject gen=%d %s->%s 无语料依据\n", gen, g_rev[pick->first].c_str(), pick->second.c_str()); }
        return 0;
    }
    // ④ 传播：答方复述巩固（原地强化）· 问方学到（新边·初值起步·弱衰减）
    for (int _i : answerer.wmem_idx.find(pick->first)->second) {
        Mem& m = answerer.world_mem[_i];
        if (m.type == "knowledge" && m.text == pick->second) { m.val = std::min(1.0f, m.val + STD_ADD(CONCEPT_ANS_BOOST)); break; }
    }
    Mem m;
    m.type = "knowledge"; m.who = pick->first; m.text = pick->second;
    m.val = STD_SET(CONCEPT_ANS_VAL); m.gen = gen;
    m.decay = STD_MUL(CONCEPT_LINK_DECAY); m.log_decay = std::log(STD_MUL(CONCEPT_LINK_DECAY));
    wmem_add(asker, m, gen, true, true);
    // 链对候选入库（持久化·答案端负边不入——候选对无极性）：qa 传播成功 = 一次共现事件
    if (pick->second[0] != '!') {
        uint32_t Yid = intern_read(pick->second);
        if (Yid != INVALID_ID) concept_pair_ready(pick->first, Yid, gen, m.val);
    }
    g_concept_stat[0]++;   // qa 累计（传播成功·汇总面读）
    return 1;
}
