// brain_core.cpp - 大脑引擎 C++ 核心
// 跨模块符号声明见 brain_core.h
#include "brain_core.h"
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <array>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>   // 诊断：GetCurrentThreadId（TPool overlap/stall 日志与 gdb TID 对线）
#include <cctype>      // parse_expr：标识符字符判定（isalpha/isalnum）
#endif

// 标准参数库（全引擎唯一数值来源）
// 清单在 brain_core.h 的 STD_LIB_LIST（规则 + 名字 + 值）；这里展开成运行态表并暴露取用。
// 名字就用代码里的名字，一个参数一个名字；机制里只写引用 STD_<规则>(名字)，不写数。
static float g_std_val[STD_ID_N] = {
#define STD_LIB_VAL(rule, name, val) val,
    STD_LIB_LIST(STD_LIB_VAL)
#undef STD_LIB_VAL
};
static const char* const g_std_name[STD_ID_N] = {
#define STD_LIB_NAME(rule, name, val) #name,
    STD_LIB_LIST(STD_LIB_NAME)
#undef STD_LIB_NAME
};
float  std_get(int id)  { return (id >= 0 && id < STD_ID_N) ? g_std_val[id] : 0.0f; }
float* std_ref(int id)  { return (id >= 0 && id < STD_ID_N) ? &g_std_val[id] : nullptr; }
// 按名字找 id（命令面低频用；找不到返回 -1）
int std_find(const char* name) {
    for (int i = 0; i < STD_ID_N; i++) if (strcmp(g_std_name[i], name) == 0) return i;
    return -1;
}
// 按名字取参数（命令面 / 规则表达式）：库为唯一来源；世界里未入库的可调值兜底
const float* find_param(const char* name) {
    int id = std_find(name);
    if (id >= 0) return std_ref(id);
    if (strcmp(name, "SENSE_RANGE") == 0) return &SENSE_RANGE;
    if (strcmp(name, "SYNAPSE_DELAY") == 0) return &SYNAPSE_DELAY;
    return nullptr;
}

// 常量
static const int TIME_PER_GEN = 100;
float SPINE_THRESHOLD[7] = {16,32,48,64,80,96,112};
int WG_LO[8] = {8,16,32,64,128,256,512,1024};   // 每层 x2（由 P0 重建）
int WG_HI[8] = {16,32,64,128,256,512,1024,2048};   // 每层 x2（由 P0 重建）
// 生态基因默认值（运行时可调·conf 键 / set 命令；保留三位小数）
float BASE_LIFE = 66.053f;
float ALPHA = 1.0f;
float POW_TOP = 1023.0f;
float SPLIT_TRIGGER = 3.727530515767665f;
float SPINE_SPACING = 15.108f;
int P0 = 8;   // 约束：LA 出生带（1024–2047）与 P0=8 绑定（P0≠8 会让 LA 出生即落 L6 → 每代重生）
int INIT_POW_LO = 7, INIT_POW_HI = 15;
int RESTRUCT_MAX = 9;
int SPLIT_SRC = 0;
int CHILD_MODE = 0;
int CULL_MODE = 0;
int CAP_RATIO[7] = {100,69,50,35,30,15,5};
static void apply_params() {
    for (int i = 0; i < 8; i++) { WG_LO[i] = P0 << i; WG_HI[i] = P0 << (i + 1); }
    for (int j = 0; j < 7; j++) SPINE_THRESHOLD[j] = SPINE_SPACING * (float)(j + 1);
}
int g_cap = 1500;

static const float NUT_CAP_BASE = 1.5f;
static const float NUT_CAP_PER_LEVEL = 0.2f;
static const int REL_CAP_BASE = 16, REL_CAP_PER_LEVEL = 8;
float SENSE_RANGE = 10.0f;
// 神经元单位无移动
float SYNAPSE_DELAY = 1.0f;
int MATURE_AGE = 0;   // 0（出生即可重组）
// 统计计数器升 double：float 在 2^24=16777216 后 +1 被舍入吞掉（shares/conflicts 会双双卡死·resist/accept/痛苦信号全失效）

// 共享观测：观测对象重叠才共享——per-object 指数平滑观测数据
struct SharedObs { float acc = 0.0f; bool seen = false; };
static std::unordered_map<uint32_t, SharedObs> g_shared_obs;
size_t mem_diag_shared_obs_size() { return g_shared_obs.size(); }   // diag

// 结构




thread_local std::mt19937 g_rng;   // 世界流：代级操作的确定性随机（run_gens 每代从 gen 重播种）——变异批/验算/世界 IO 等「不属于任何单位」的操作走它（仅启动期与代级管线零星调用）
bool g_rng_unit_mode = true;      // 单位随机流（固定开启·不可调）
bool g_breed_parallel = true;     // 繁殖并行（固定开启·不可调）
bool g_feed_parallel = true;      // 进食并行（固定开启·不可调）
thread_local Unit* g_rng_owner = nullptr;   // 当前单位流所有者（单位任务边界 RngOwnerGuard）
static float g_gamma_phase = 0.0f;
std::unordered_map<std::string, uint32_t> g_intern;
std::vector<std::string> g_rev{""};   // id 0 哨兵：who==0 是「无标签残段」保留语义（rebuild_unit_index 不进 who 索引）——概念节点永不落到 0
static std::atomic<bool> g_intern_frozen{false};
static std::unordered_map<std::string, uint32_t> g_intern_dyn;
static std::mutex g_intern_dyn_mu;
void intern_freeze() {   // srv/standalone main 在 auto 线程启动前调用（此后主表不可变）
    {
        std::lock_guard<std::mutex> lk(g_intern_dyn_mu);
        g_intern_frozen.store(true, std::memory_order_release);
        g_rev.reserve(g_rev.size() + (1u << 20));   // 防运行期 realloc（worker 无锁读 g_rev[i]）
    }
    fprintf(stderr, "[intern] frozen rev=%zu\n", g_rev.size());
}
uint32_t intern(const std::string& s) {
    if (!g_intern_frozen.load(std::memory_order_acquire)) {   // boot 期：单线程直写主表
        auto it = g_intern.find(s);
        if (it != g_intern.end()) return it->second;
        uint32_t id;
        if (!g_intern_free.empty()) { id = g_intern_free.back(); g_intern_free.pop_back(); g_rev[id] = s; }
        else { id = (uint32_t)g_rev.size(); g_rev.push_back(s); }
        g_intern[s] = id;
        g_intern_new_since_gc++;   // 增长触发（GC 频率自适应演化速度）
        return id;
    }
    // frozen：主表只读查（无锁——主表此后不可变·gc 只回收 boot_n 以上的 dyn 词）
    auto it = g_intern.find(s);
    if (it != g_intern.end()) return it->second;
    std::lock_guard<std::mutex> lk(g_intern_dyn_mu);   // 运行期新词：增量表（锁内双检）
    auto itd = g_intern_dyn.find(s);
    if (itd != g_intern_dyn.end()) return itd->second;
    uint32_t id;
    if (!g_intern_free.empty()) { id = g_intern_free.back(); g_intern_free.pop_back(); g_rev[id] = s; }
    else { id = (uint32_t)g_rev.size(); g_rev.push_back(s); }
    g_intern_dyn[s] = id;
    g_intern_new_since_gc++;
    return id;
}
// intern 读写拆分：
// act 高频路径只读（预驻留词表/adv_lib/常量后全部命中）·新增词只在 post 段（LLM 注入/神经发生）
// intern_read：只查不增·找不到返回 INVALID_ID（哨兵→调用方 fallback 代末批量写）
// frozen 后主表无锁查 + dyn 锁查（热路径零锁——常量/adv 词全在主表）
uint32_t intern_read(const std::string& s) {
    auto it = g_intern.find(s);
    if (it != g_intern.end()) return it->second;
    if (g_intern_frozen.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(g_intern_dyn_mu);
        auto itd = g_intern_dyn.find(s);
        if (itd != g_intern_dyn.end()) return itd->second;
    }
    return INVALID_ID;
}
std::vector<uint32_t> g_intern_free;          // 回收槽（GC 填·intern 优先复用）
uint32_t g_intern_new_since_gc = 0;           // 增长计数
static size_t g_intern_boot_n = 0;            // boot 预驻留边界（其下全部保活）
static bool diag_emit_ok();   // 前向声明（static 定义在 distill_log_ok 后·[gc] 行先用）
void gc_mark_boot() { g_intern_boot_n = g_rev.size(); }
// 单位键回收 GC：演化速度自适应（增长触发·非固定代数）
// 死单位键永不释放 → intern/共享观测/预测史无界膨胀（fresh 世界 600 代 intern 44.8 万·+746/代）。
// 机制：标记活引用 → 清扫死键容器 → intern 槽回收复用（死 id 无引用·复用安全）。
void gc_unit_keys(std::vector<Unit>& world, int gen) {
    const size_t N = g_rev.size();
    if (N <= g_intern_boot_n) { g_intern_new_since_gc = 0; return; }
    size_t t0 = (size_t)clock();
    std::vector<uint8_t> live(N, 0);
    for (size_t i = 0; i < g_intern_boot_n && i < N; i++) live[i] = 1;
    auto mark = [&](uint32_t id) { if (id < N) live[id] = 1; };
    for (auto& u : world) {
        if (!u.alive) continue;
        mark(u.key_id);
        for (auto& m : u.mem) mark(m.who);
        for (auto& m : u.world_mem) mark(m.who);
        for (auto& kv : u.relations) mark(kv.first);
        for (auto& kv : u.pred_inds) mark(kv.first);
        for (auto& kv : u.pred_acc) mark(kv.first);
        for (auto k : u.pred_obsv) mark(k);
    }
    for (auto& e : g_adv_lib) mark(e.who);
    for (auto& kv : g_exec_concepts) mark(kv);
    // 死键容器清扫（共享观测/预测史/共现——键是死 id 即垃圾）
    for (auto it = g_shared_obs.begin(); it != g_shared_obs.end();) {
        if (it->first < N && !live[it->first]) it = g_shared_obs.erase(it); else ++it; }
    for (auto it = g_pred_hist.begin(); it != g_pred_hist.end();) {
        if (it->first < N && !live[it->first]) it = g_pred_hist.erase(it); else ++it; }
    for (auto it = g_cooc.begin(); it != g_cooc.end();) {
        uint32_t a = (uint32_t)(it->first >> 32), b = (uint32_t)it->first;
        if ((a < N && !live[a]) || (b < N && !live[b])) it = g_cooc.erase(it); else ++it; }
    // 单位内死键（观察对象/关系目标已死）
    for (auto& u : world) {
        if (!u.alive) continue;
        for (auto it = u.pred_inds.begin(); it != u.pred_inds.end();)
            if (it->first < N && !live[it->first]) it = u.pred_inds.erase(it); else ++it;
        for (auto it = u.pred_acc.begin(); it != u.pred_acc.end();)
            if (it->first < N && !live[it->first]) it = u.pred_acc.erase(it); else ++it;
        for (auto it = u.relations.begin(); it != u.relations.end();)
            if (it->first < N && !live[it->first]) it = u.relations.erase(it); else ++it;
        for (auto it = u.pred_obsv.begin(); it != u.pred_obsv.end();)
            if (*it < N && !live[*it]) it = u.pred_obsv.erase(it); else ++it;
    }
    // adv_lib 死条目
    size_t na = g_adv_lib.size();
    for (auto it = g_adv_lib.begin(); it != g_adv_lib.end();)
        if (it->who < N && !live[it->who]) it = g_adv_lib.erase(it); else ++it;
    if (g_adv_lib.size() != na) adv_rebuild_idx();
    // intern 槽回收（boot 边界以上·无活引用 → 名字清空进自由表）
    // gc_mark_boot 在 freeze 后调用 → 回收区间全为 dyn 词——锁内删 dyn 表（主表不可变不碰）
    size_t freed = 0;
    {
        std::lock_guard<std::mutex> lk(g_intern_dyn_mu);
        for (size_t i = g_intern_boot_n; i < N; i++) {
            if (!live[i] && !g_rev[i].empty()) {
                if (g_intern_frozen.load(std::memory_order_acquire)) g_intern_dyn.erase(g_rev[i]);
                else g_intern.erase(g_rev[i]);
                g_rev[i].clear();
                g_intern_free.push_back((uint32_t)i);
                freed++;
            }
        }
    }
    g_intern_new_since_gc = 0;
    if (diag_emit_ok())   // gc 行时间节流（60 秒）；避免每代打印（约 1.5 秒一行）
    fprintf(stderr, "[gc] gen=%d rev=%zu freed=%u live=%zu so=%zu ph=%zu adv=%zu free=%zu %.0fms\n",
        gen, N, (unsigned)freed, N - freed, g_shared_obs.size(), g_pred_hist.size(), g_adv_lib.size(), g_intern_free.size(),
        (double)((size_t)clock() - t0) * 1000.0 / CLOCKS_PER_SEC);
}
// 预驻留（启动时调用·srv main）：概念词表存于记忆库——此处只做预分配与基因重建
void preload_words() {
    apply_params();   // 基因 -> 刻度/门槛重建（conf 之后执行）
    g_shared_obs.reserve(100000);   // 预分配防 rehash（全局锁 + 无 rehash = 预测段并发安全）
}

static int pow_to_level(float pw) {
    for (int i = 0; i < 8; i++)
        if (pw >= WG_LO[i] && pw < WG_HI[i]) return i;
    return 7;
}

// 出生取值：基准 + 随机幅度（六性状 + 六权重同形共用）
static inline float birth_v(float base, float range) { return base + frand() * range; }

// Unit 构造
Unit make_unit(const std::string& name, int world, int gen, uint32_t pre_key_id) {
    Unit u;
    u.relations.reserve(16); u.pred_inds.reserve(8); u.wm_cur.reserve(8);
    u.name = name; u.world = world; u.gen = gen;
    u.key = std::to_string(world) + ":" + name;
    u.key_id = (pre_key_id != INVALID_ID) ? pre_key_id : intern(u.key);   // 预 intern 路径（并行繁殖）
    // 单位流播种（splitmix(key_id)·确定派生·同 key_id 同流）+ owner 设置
    //（make_unit 内出生初始化随机全部走该单位流——与调度无关）
    u.rng_state = splitmix64_mix((uint64_t)u.key_id * RNG_GOLDEN);
    RngOwnerGuard _rng_guard(u);
    for (int i = 0; i < 6; i++) u.weights[i] = birth_v(STD_SET(BIRTH_W_BASE), STD_MUL(BIRTH_W_RANGE));
    weights_normalize6(u.weights);
    u.threshold = birth_v(STD_SET(BIRTH_TH_BASE), STD_MUL(BIRTH_TH_RANGE));
    u.gain = birth_v(STD_SET(BIRTH_GAIN_BASE), STD_MUL(BIRTH_GAIN_RANGE));
    u.metab = birth_v(STD_SET(BIRTH_METAB_BASE), STD_MUL(BIRTH_METAB_RANGE));
    u.decay = birth_v(STD_SET(BIRTH_DECAY_BASE), STD_MUL(BIRTH_DECAY_RANGE));
    // 出生均匀低起点——层级由演化爬升决定
    u.pow = (float)firand(INIT_POW_LO, INIT_POW_HI);   // 低起点（L0 带）
    u.level = std::min(pow_to_level(u.pow), 6);   // 出生封顶 L6（LA 不走出生路径）
    u.lifespan = BASE_LIFE;   // 固定寿命
    u.mark = u.pow;   // 分裂标记
    u.next_time = frand() * TIME_PER_GEN;
    u.act_bias = birth_v(STD_SET(BIRTH_ACTB_BASE), STD_MUL(BIRTH_ACTB_RANGE));   // 个体兴奋性（±30% 分化）
    u.last_fire_gen = -99;
    // val_bias 保留字段：出生不赋值，恒 0
    u.plasticity = birth_v(STD_SET(BIRTH_PLAST_BASE), STD_MUL(BIRTH_PLAST_RANGE));
    u.x = frand() * WORLD_SIZE;
    u.y = frand() * WORLD_SIZE;
    concept_corpus_sample(u, gen);   // 语料链抽样遗传（每单位随机 N 条·不同单位不同子集——认知缺口来源）
    return u;
}

// 记忆
// 崩溃认知注入：广播 knowledge 崩溃:<病因> 到存活单位（上限 500·防大生态全量污染）
// 泛化：inject_knowledge_broadcast(概念名)——崩溃:<病因> 与缺失:<槽> 共用
// 家 = 记忆域（core）：写单位记忆 + intern + crash_note 全公共；world/gen 参数化（g_world/g_gen 为 srv TU static·不公共化）
void inject_knowledge_broadcast(std::vector<Unit>& world, int gen, const std::string& concept_name) {
    uint32_t cid = intern_read(concept_name);
    if (cid == INVALID_ID) cid = intern(concept_name);
    int n = 0;
    for (auto& u : world) if (u.alive) {
        auto it = u.wmem_idx.find(cid);
        if (it != u.wmem_idx.end() && !it->second.empty()) continue;
        Mem m; m.type = "knowledge"; m.who = cid; m.val = 1.0f; m.gen = gen; m.decay = STD_MUL(KNOW_DECAY_HI); m.log_decay = std::log(STD_MUL(KNOW_DECAY_HI));
        wmem_add(u, m, gen, true, true);
        if (++n >= 500) break;
    }
    crash_note("INJECT " + concept_name + " units=" + std::to_string(n));
    fprintf(stderr, "[crash] 注入认知 %s → %d 单位\n", concept_name.c_str(), n);
}
void rebuild_unit_index(Unit& u);   // 前向声明
static int llm_word_len(const std::string& s);   // 前向声明
// 长词折价系数（>2 字每多 1 字 ×WORD_VAL_DISCOUNT）：remember 价值折价 与 库内 val 折价 共用——一处实现
static inline float longword_discount(int len) { return (len > 2) ? powf(STD_MUL(WORD_VAL_DISCOUNT), (float)(len - 2)) : 1.0f; }
// 单位容量：L7/LA 走“上限十分之一”，其余按容量族算、高级单位乘倍数
int cap_of(int base, int per, int lv, bool advanced) {
    if (lv == 7) return g_cap / 10;
    return (int)((base + eff_lv(lv) * per) * (advanced ? STD_MUL(ADV_CAP_MULT) : 1));
}
// 容量淘汰：取最小权重者踢掉（索引连带修复）·keep_self=自我记忆排最后不踢——内建于 wmem_add（brain_core.h）
float remember(Unit& u, const std::string& type, const std::string& who, float val, float decay_in, bool has_run, float run_cost, float run_gain, const std::string& run_kind, float mood, int gen, const WorldInfo& wi) {
    uint32_t who_id = intern_read(who);   // 只读查（预驻留覆盖·零新增）
    if (who_id == INVALID_ID) who_id = intern(who);   // 预驻留遗漏 fallback（单线程等价·多线程代末批量）
    float d = (decay_in >= 0.0f) ? decay_in : u.decay;
    if (u.level >= 5) d = std::min(STD_MIN(MEM_DECAY_CAP), d + STD_ADD(MEM_DECAY_HI_GAIN));
    else if (u.level <= 2) d = std::max(STD_MAX(MEM_DECAY_FLOOR), d - STD_ADD(MEM_DECAY_LO_LOSS));
    if (type == "knowledge") {
        // 无效概念记忆消耗惩罚：llm: >2字 垃圾→val 打折+快速衰减→价值修剪/沉淀阈值自然淘汰
        // 记忆按字数增加消耗：概念字数越多维护成本越高·有价值词靠使用强化存活（无前缀一刀切）
        {
            size_t _colon = who.rfind(':');
            int _len = llm_word_len(_colon == std::string::npos ? who : who.substr(_colon + 1));
            if (_len > 2) {
                val *= longword_discount(_len);   // 每多 1 字价值 ×WORD_VAL_DISCOUNT
                d = std::min(d, std::max(STD_MAX(LONGWORD_FORGET_FLOOR), STD_SET(LONGWORD_FORGET_BASE) - STD_ADD(LONGWORD_FORGET_STEP) * (float)(_len - 2)));   // 每多 1 字遗忘加速·下限 0.3
            }
        }
        Mem m; m.type = type; m.who = who_id; m.val = val; m.gen = u.gen; m.decay = d; m.log_decay = std::log(d); m.mood = mood;
        m.has_run = has_run; m.run_cost = run_cost; m.run_gain = run_gain; m.run_kind = run_kind;
        wmem_add(u, m, gen, true, true);
#ifdef BRAIN_DBG
        if (who.rfind("llm:", 0) == 0) fprintf(stderr, "[DBG] remember-knowledge [%s] -> unit=%s level=%d wmem_size=%d\n", who.c_str(), u.name.c_str(), u.level, (int)u.world_mem.size());
#endif
        return m.val;   // 回执：长词折扣后的实际落值（写类算子 write_mem 据此给回执槽）
    }
    float emo = wi.emo;
    val = val * (1.0f + emo * STD_MUL(EMO_MEM_GAIN));
    d = std::min(STD_MIN(MEM_DECAY_CAP), d + emo * STD_ADD(EMO_MEM_DECAY));
    Mem m; m.type = type; m.who = who_id; m.val = val; m.gen = u.gen; m.decay = d; m.log_decay = std::log(d);
    mem_add(u, m, gen);
    u.relations[who_id] = std::max(-STD_MIN(REL_CAP), std::min(STD_MIN(REL_CAP), u.relations[who_id] + val));   // relations 饱和 ±REL_CAP（与 STDP 路径同顶·防单边无限涨）
    int relcap = cap_of(REL_CAP_BASE, REL_CAP_PER_LEVEL, u.level, u.tier == "advanced");
    if ((int)u.relations.size() > relcap) {
        std::vector<std::pair<float, uint32_t>> rl;
        for (auto& kv : u.relations) rl.push_back({kv.second, kv.first});
        std::sort(rl.begin(), rl.end());
        for (int i = 0; i < (int)rl.size() - relcap; i++) u.relations.erase(rl[i].second);
    }
    return m.val;   // 回执：情绪修正／自我归因衰减后的实际落值
}

static float recall_id(Unit& u, uint32_t who_id, const std::string& type_, int gen) {
    // 索引化：O(记忆数) 全扫 → O(命中数)——语义保持（mem: who+type 匹配·wmem: who 匹配或 knowledge 全匹配）
    // L5 坐标权重加强：L5 对坐标知识的提取 ×2——识别后提取更强（「真正知道坐标」）
    // magic static 线程安全（预驻留 world:坐标·EVENT_SIM 并行零新增词约束保持）
    static const uint32_t _g_coord_id = []() { uint32_t _id = intern_read("world:坐标"); return (_id == INVALID_ID) ? intern("world:坐标") : _id; }();
    float s = 0.0f;
    auto itm = u.mem_idx.find(who_id);
    if (itm != u.mem_idx.end())
        for (int _i : itm->second) {
            Mem& m = u.mem[_i];
            if (type_.empty() || m.type == type_) {
                s += m.weight(gen);
                m.hits += 1;
                m.gen = gen;
            }
        }
    if (type_ == "knowledge" || type_.empty()) {
        auto itw = u.wmem_idx.find(who_id);
        if (itw != u.wmem_idx.end())
            for (int _i : itw->second) {
                Mem& m = u.world_mem[_i];
                s += m.weight(gen);
                m.hits += 1;
                m.gen = gen;
            }
        if (type_ == "knowledge")   // 约定：knowledge 查询匹配全部知识记忆
            for (int _i : u.wmem_knowledge) {
                Mem& m = u.world_mem[_i];
                if (m.who == who_id) continue;   // 已计（去重）
                s += m.weight(gen);
                m.hits += 1;
                m.gen = gen;
            }
    }
    if (u.level == 5 && who_id == _g_coord_id) s *= STD_MUL(RECALL_COORD_BOOST);   // L5 坐标提取加权 ×2（识别加强·「真正知道坐标」）
    return s;
}

// 世界信息
static WorldInfo world_info(const std::vector<Unit>& world) {
    WorldInfo wi;
    int alive = 0; float avg_e = 0; int starving = 0; float max_pow = 0;
    for (auto& u : world) {
        if (!u.alive) continue;
        alive++; avg_e += u.energy;
        if (u.energy < STD_CMP(WI_STARVE_ENERGY)) starving++;
        if (u.pow > max_pow) max_pow = u.pow;
    }
    if (!alive) { wi.shortage = 1.0f; wi.max_pow = 0.0f; wi.nutrient = 1.0f; return wi; }
    avg_e /= alive;
    wi.shortage = std::min(1.0f, std::max(0.0f, 1.0f - avg_e / STD_SET(ENERGY_REF)) * STD_MUL(WI_SHORT_ENERGY_W) + ((float)starving / alive) * STD_MUL(WI_SHORT_STARVE_W));
    wi.max_pow = max_pow;
    wi.nutrient = 1.0f;
    return wi;
}

// 协同网络
static void update_ensembles(std::vector<Unit>& world) {
    std::vector<Unit*> alive;
    for (auto& u : world) if (u.alive && u.level != LV_LA) alive.push_back(&u);   // LA 不入协同网络
    for (auto* u : alive) { u->ensemble.clear(); u->taxis = 0; }
    // 配对/taxis 逻辑封装为按「一组单位」处理（当前仅全局路径：全体存活单位）
    auto ens_process = [](std::vector<Unit*>& g) {
        std::sort(g.begin(), g.end(), [](Unit* a, Unit* b) { return a->pow < b->pow; });
        for (size_t i = 0; i < g.size(); i++) {
            if ((int)g[i]->ensemble.size() >= (int)STD_CMP(ENSEMBLE_MAX)) continue;   // 已满跳过（配对机会已尽·行为等价）
            size_t j = i + 1;
            while (j < g.size() && (g[j]->pow - g[i]->pow) / std::max(g[i]->pow, 1e-9f) < STD_CMP(ENSEMBLE_WINDOW)) {
                Unit* u = g[i]; Unit* v = g[j];
                if ((int)u->ensemble.size() < (int)STD_CMP(ENSEMBLE_MAX) && (int)v->ensemble.size() < (int)STD_CMP(ENSEMBLE_MAX)) {
                    u->ensemble.push_back(v->key_id); v->ensemble.push_back(u->key_id);
                }
                if ((int)u->ensemble.size() >= (int)STD_CMP(ENSEMBLE_MAX)) break;   // 满即止（O(N×窗口)→O(N×3)）
                j++;
            }
        }
        for (auto* u : g) {
            Unit* tgt = nullptr;
            for (int k = (int)g.size() - 1; k >= 0; k--) {
                Unit* v = g[k];
                if (v == u || std::find(u->ensemble.begin(), u->ensemble.end(), v->key_id) != u->ensemble.end()) continue;
                tgt = v; break;   // 已按 pow 升序：第一个非自身非协同 = 最大 pow
            }
            if (tgt) u->taxis = tgt->key_id;
        }
    };
    ens_process(alive);   // 仅全局路径：全体存活单位（LA 除外）参与配对
}

// 层调制

// 感知/放电/决策
// 分层空间格（CSR）：世界 GRID_N×GRID_N 格 × 8 层——WORLD_SIZE 编译期有界·单位 x/y 仅出生赋值（静止世界）
// 查询 = span 数组直取；重建 = 计数排序两遍填格（O(N+槽)·零哈希·每代 pre 段执行）
// 层级桶语义：level_call_ok 过滤提前到桶级——L1 只查 L0 桶·L2 只查 L1..caller-1 桶
static constexpr int GRID_N = 10;   // 编译期结构：WORLD_SIZE(100)/SENSE_RANGE(10)——SENSE_RANGE 运行时调整需同步此处
struct GridSpan { int start, end; };   // g_grid_cells 的 [start,end) 段
static std::vector<Unit*> g_grid_cells;   // 入格单位指针连续段（代内有效·每代重建）
static GridSpan g_grid_span[GRID_N][GRID_N][8];   // [gx][gy][lv] → cells 段

// 层级调用级联: L2+ only L1..L(N-1), L1->L0, L0 none
static inline bool level_call_ok(int caller_lv, int target_lv) {
    if (caller_lv >= 2) return target_lv >= 1 && target_lv <= caller_lv - 1;
    if (caller_lv == 1) return target_lv == 0;
    return false;
}

// [cross] 跨格统计计数器（进程级·诊断块打印·决定空间域屏障价值）
static std::atomic<long long> _cr_cross_seen{0}, _cr_total_seen{0}, _cr_cross_cascade{0}, _cr_total_cascade{0};   // 原子计数：并行 perceive/级联段多线程自增，普通 long long 会产生数据竞争

static std::vector<Unit*> perceive(Unit& u, const std::vector<Unit>& /*world*/, int /*gen*/) {
    std::vector<Unit*> seen;
    if (u.level == 0) return seen;   // 分层桶：L0 无感知目标（level_call_ok(0,·) 恒 false·免扫）
    int cx = (int)(u.x / SENSE_RANGE), cy = (int)(u.y / SENSE_RANGE);
    std::pair<float, Unit*> cands[64];
    int cn = 0;
    // 只查可见目标层桶：L1→L0 桶·L2+→L1..caller-1 桶（避免 9 格全扫 × level_call 循环内过滤·扫描量 -86%）
    int lo = (u.level >= 2) ? 1 : 0;
    int hi = (u.level >= 2) ? u.level - 1 : 0;
    for (int lv = lo; lv <= hi; lv++) {
        for (int gx = cx - 1; gx <= cx + 1; gx++) {
            for (int gy = cy - 1; gy <= cy + 1; gy++) {
                if (gx < 0 || gx >= GRID_N || gy < 0 || gy >= GRID_N) continue;
                const GridSpan sp = g_grid_span[gx][gy][lv];
                for (int ci = sp.start; ci < sp.end; ci++) {
                    Unit* v = g_grid_cells[ci];
                    if (v == &u || !v->alive) continue;
                    float dx = v->x - u.x, dy = v->y - u.y;
                    float d2 = dx*dx + dy*dy;
                    if (d2 < SENSE_RANGE * SENSE_RANGE) {
                        float sal = v->energy * STD_MUL(PERCEIVE_SAL_COEF);
                        float rel = std::abs(u.relations.count(v->key_id) ? u.relations.at(v->key_id) : 0.0f) * STD_MUL(PERCEIVE_REL_COEF);
                        if (cn < 64) cands[cn++] = {d2 - sal - rel, v};
                    }
                }
            }
        }
    }
    std::sort(cands, cands + cn);
    for (int i = 0; i < cn && i < (int)STD_MIN(PERCEIVE_LIMIT); i++) {
        seen.push_back(cands[i].second);
        // [cross] 跨格统计：seen 中与 u 不同格的占比（决定空间域屏障价值）
        Unit* v = cands[i].second;
        if ((int)(v->x / SENSE_RANGE) != cx || (int)(v->y / SENSE_RANGE) != cy) _cr_cross_seen++;
        _cr_total_seen++;
    }
    return seen;
}


std::vector<AdvEntry> g_adv_lib;   // 记忆库主表（跨 TU 共享）
// 养分管道（血液·跨代存储）：世界注入 + 采集流入 → 存储 → 分配（单位从管道获能·管道本身不持有养分之外的东西）
// 不进快照（重启后生态几代内自愈）·上限 alive×20 防无限膨胀（物理约束）
float g_pipe = 0.0f;
// adv_lib 写分片锁：64 片·按 who hash·条目 ≤1000 竞争可忽略
static std::mutex g_adv_lib_lk[4096];   // 64 → 4096 片（含 per-unit×per-memory 高频 boost 调用·不改语义仅减碰撞）
static inline std::mutex& adv_lib_lock_of(uint32_t who) { return g_adv_lib_lk[who % 4096]; }
// pending 槽 → 段后主线程 flush（安全模型：结构变化只在 post 串行段）——读路径无锁并行；
// 段内仅同 who 字段改（n_win）走分片锁
// adv_lib 索引：who → 下标，查/推 O(1)
// 安全模型：结构变化（push/erase）只发生在 post 串行段与 srv 命令（持 g_lock）——EVENT_SIM 并行段只读 idx + 锁内改值（不动结构）
// erase 后重建（条目 ≤1000·重建 O(N) 便宜·正确性优先）·push 同步插入（found=false 保证 who 必新·无覆盖）
std::unordered_map<uint32_t, int> g_adv_idx;
void adv_rebuild_idx() {   // 删除路径后调用（淘汰/清理/delmem）
    g_adv_idx.clear();
    for (int _i = 0; _i < (int)g_adv_lib.size(); _i++) g_adv_idx[g_adv_lib[_i].who] = _i;
}
static std::mutex g_shared_obs_mu;   // 共享观测全局锁（正确性优先：hashtable 任何写必须与所有读写互斥·rehash 重分配需全局排他）
static constexpr uint32_t UNIT_LK_N = 1u << 20;
static std::mutex g_unit_lk[UNIT_LK_N];   // 单位锁（2^20 片·按 key_id 取模·mutex 不入 Unit 结构保 move/快照兼容）
// 记忆库数据访问 API
// 收口规则：数据之家（本文件·g_adv_lib/g_adv_idx 定义处）家内自管合法；
// 跨 TU 写点全走本区 API——srv（resetlib/resetmem/delmem/load）·words（probe 直写）·mech（cleanup erase）；
// 只读遍历点豁免（见各调用点"只读豁免"注释）；mem save_memory_lib 只读序列化豁免。
// 锁纪律：结构写（push/erase）只发生在 post 串行段与 srv 命令（持 g_lock）——本区 API 均可
// 在主线程/命令上下文调用；分片锁（4096 片·按 who hash）保护字段改与单条结构操作；单线程下无竞争零开销。
// 非递归锁注意：adv_lib_push_locked 假定调用方已持 adv_lib_lock_of(who)（锁内分支用）——禁止持锁后调 adv_lib_push。
static void adv_lib_push_locked(const AdvEntry& ae) {   // 已持锁版（内部：push + idx 同步）
    g_adv_lib.push_back(ae);
    g_adv_idx[ae.who] = (int)g_adv_lib.size() - 1;
}
void adv_lib_push(const AdvEntry& ae) {   // 新增条目（probe/装载·调用方保证 miss 或主线程）· 索引同步
    std::lock_guard<std::mutex> lk(adv_lib_lock_of(ae.who));   // 纯分片锁（安全模型：结构写只在主线程段）
    adv_lib_push_locked(ae);
}
size_t adv_lib_erase_if(const std::function<bool(const AdvEntry&)>& pred) {   // 条件删除（cleanup/delmem·erase 后索引重建内建）
    size_t _before = g_adv_lib.size();
    g_adv_lib.erase(std::remove_if(g_adv_lib.begin(), g_adv_lib.end(), pred), g_adv_lib.end());
    if (g_adv_lib.size() != _before) adv_rebuild_idx();   // 索引化：erase 后重建（成对纪律收进 API）
    return _before - g_adv_lib.size();
}
void adv_lib_clear() {   // 整清（装载/reset 用·idx 连带清——调用方若随后 rebuild 则终态一致）
    g_adv_lib.clear();
    g_adv_idx.clear();
}
// 命令级事务 API
void lib_reset_stats(int gen) {   // resetlib 命令（记忆库计数重置）：n/gen 清零
    for (auto& e : g_adv_lib) { e.n_win = 0.0f; e.gen = gen; }
}
void lib_resetmem(std::vector<Unit>& world) {   // resetmem 命令（full memory wipe）：lib/cooc/pred_hist + 全部单位 knowledge
    adv_lib_clear();
    g_cooc.clear();
    g_cooc_code.clear();
    g_pred_hist.clear();
    for (auto& u : world) {
        u.mem.erase(std::remove_if(u.mem.begin(), u.mem.end(), [](const Mem& m) { return m.type == "knowledge"; }), u.mem.end());
        u.world_mem.erase(std::remove_if(u.world_mem.begin(), u.world_mem.end(), [](const Mem& m) { return m.type == "knowledge"; }), u.world_mem.end());
        rebuild_unit_index(u);   // 索引重建（erase 旁路）
    }
}
size_t lib_delmem(std::vector<Unit>& world, uint32_t who) {   // delmem 命令（单条删除）：adv_lib + 单位记忆引用连带清·返回 adv_lib 删除数
    size_t _n = adv_lib_erase_if([&](const AdvEntry& e) { return e.who == who; });
    if (_n) {   // 连带清单位记忆引用（防记忆沉淀路径把概念捞回 adv_lib）
        for (auto& u : world) {
            u.mem.erase(std::remove_if(u.mem.begin(), u.mem.end(), [&](const Mem& m) { return m.who == who; }), u.mem.end());
            u.world_mem.erase(std::remove_if(u.world_mem.begin(), u.world_mem.end(), [&](const Mem& m) { return m.who == who; }), u.world_mem.end());
            rebuild_unit_index(u);   // 索引重建（erase 旁路）
        }
    }
    return _n;
}
void lib_postload_fix(int gen) {   // 记忆库装载后数据修正（数据语义归数据之家）：
    for (auto& e : g_adv_lib) if (g_rev[e.who] == "adv:你") { e.val = STD_SET(YOU_VAL); e.mood = 0.0f; }
    for (auto& e : g_adv_lib) if (e.gen > gen) e.gen = gen;   // 文化层代数校正：条目 gen 超过当前世界 gen → 重置——防 now-gen 为负导致权重指数爆炸
}
void rebuild_unit_index(Unit& u) {   // 全量重建（load/继承后调用·O(记忆数 log 记忆数)）
    u.mem_idx.clear(); u.wmem_idx.clear(); u.wmem_knowledge.clear();
    // 先收集 → 按 (who, 下标) 排序 → 有序批量铺入。
    // 原因：逐条 operator[] 插入在键乱序时每次 O(k) 位移 ⇒ 全量 O(k²)，大单位在 load/继承时会卡。
    // 同 who 内下标升序（= 追加顺序）·结果与逐条插入逐一等价。
    {
        std::vector<std::pair<uint32_t, int>> _mi; _mi.reserve(u.mem.size());
        for (int i = 0; i < (int)u.mem.size(); i++) _mi.push_back({u.mem[i].who, i});
        std::sort(_mi.begin(), _mi.end());
        for (auto& kv : _mi) u.mem_idx.push_sorted(kv.first, kv.second);
    }
    {
        std::vector<std::pair<uint32_t, int>> _wi; _wi.reserve(u.world_mem.size());
        for (int i = 0; i < (int)u.world_mem.size(); i++) {
            if (u.world_mem[i].who != 0) _wi.push_back({u.world_mem[i].who, i});   // who==0（无标签）不进 who 索引——与写点判据一致（否则重建前后可见性翻转）
            if (u.world_mem[i].type == "knowledge") u.wmem_knowledge.push_back(i);
        }
        std::sort(_wi.begin(), _wi.end());
        for (auto& kv : _wi) u.wmem_idx.push_sorted(kv.first, kv.second);
    }
}
// 感知条目原地覆盖（免 erase+push+rebuild·O(1)）：查 wmem_idx 定位 → 覆盖·首次插入同步索引
// 语义等价（同一 who 的 sense 条目·每代刷新值）·20 万级 advanced 感知 rebuild 全量 O(记忆) 是 pre 大头
void sense_overwrite(Unit& u, uint32_t who_id, float val, int gen) {
    auto itw = u.wmem_idx.find(who_id);
    if (itw != u.wmem_idx.end() && !itw->second.empty()) {
        Mem& m = u.world_mem[itw->second[0]];
        m.val = val; m.gen = gen; m.decay = STD_MUL(SENSE_MEM_DECAY); m.log_decay = std::log(STD_MUL(SENSE_MEM_DECAY));
    } else {
        Mem m; m.type = "sense"; m.who = who_id; m.val = val; m.gen = gen; m.decay = STD_MUL(SENSE_MEM_DECAY); m.log_decay = std::log(STD_MUL(SENSE_MEM_DECAY));
        wmem_add(u, m, gen, true, false);
    }
}

// post 并行辅助：单位索引分块并行——只用于「单位间独立」段（成本/供能/可塑性/移动）·每线程独立 RNG
// fn(i, tid)：跨线程汇总的计数写 tid 槽（thread_local 主线程读不到工作线程值）；浮点和走 per-unit 槽、段后主线程按单位序归并
// 线程数唯一来源 = conf 的 threads 项（只接受 --conf 配置；常用 4）——init_thread_pool(n) 在 n>1 时写入下方两全局
// 下方 16 为编译期后备初值：threads<=1 时不建池、并行段走串行分支（tid 恒 0），不参与行为
int POST_THREADS = 16;   // 进食并行线程数（brain_mech.cpp tls 槽尺寸/线程数用）
static int EVENT_SIM_THREADS = 16;   // EVENT_SIM 桶内并行线程数

// 持久线程池：每时刻/每代复用线程——避免 101 时刻×16 线程创建（~1600 次/代·开销 80ms+）
// 原子索引分发（动态均衡·优于静态分块）·done 计数完成检测·单任务同步 run
// 代际原子栅栏（gen 发布）+ 自旋窗（桶连续时零内核调用）+ cv 睡眠兜底（段边界/长闲时省核）。
// 语义：同代同任务集·done 同步·任务耗尽等新代。
#include <immintrin.h>
class TPool {
public:
    std::vector<std::thread> ws;
    std::mutex m; std::condition_variable cv;
    std::atomic<unsigned> gen{0};        // 任务代（每次 run +1·发布 job_fn/disp）
    // done 为 64 位单调绝对计数（永不清零）+ done_goal = 每 run 绝对目标（发布前 done + total）——
    // 任何窗口内的 done++ 都永久计入·主栅栏/完成者判定统一用 done>=done_goal·清零竞态数学上消失。
    std::atomic<unsigned long long> done{0};
    std::atomic<unsigned long long> done_goal{0};   // 本 run 绝对完成目标（run 发布时 = done+total）
    std::atomic<unsigned long long> disp{0};        // 高 32 = job_total·低 32 = next_i（一次性一致发布）
    std::atomic<int> sleeping{0};         // 睡眠中 worker 数（唤醒优化·竞态无害·谓词兜底）
    std::function<void(int,int)> job_fn;  // 主线程写于 gen 发布前·worker 经代际 acquire 读
    std::atomic<bool> quit{false};
    int nthr = 0;                       // worker 数（分块认领的块宽系数用：K = tot/(nthr*12)）
    std::mutex run_mtx;                 // 并发/重入护栏：run 互斥——重入/并发调用方串行兜底
    std::atomic<unsigned long long> run_owner{0};     // 诊断：当前 run 拥有线程 OS tid（0=空闲·overlap 日志抓第二调用者）
    // 诊断序号直接用 gen（每次 run +1·与 run 一一对应）——不为诊断另加 lock xadd（relaxed fetch_add ~10-20ns/run·性能红线）
    static const int SPIN_PAUSES = 300000; // worker 自旋窗 ~0.5-1ms（基础设施调参）——覆盖 DES 桶处理间隔，桶间保持自旋免沉睡-唤醒内核切换
    static const int SPIN_PAUSES_MAIN = 120000; // 主线程栅栏自旋窗 ~0.2-0.5ms（覆盖桶处理 wall ~0.25ms·免每桶睡眠唤醒 ~0.15ms）
    TPool(int n) : nthr(n) {
        for (int t = 0; t < n; t++)
            ws.emplace_back([this, t]() {
                unsigned g = gen.load(std::memory_order_acquire);
                for (;;) {
                    if (quit.load(std::memory_order_relaxed)) return;
                    // 分块 CAS 认领：单任务认领 = 每任务一次共享行 CAS——多 worker 争用下认领串行化，
                    // 认领流水成为大栅栏关键路径（有效并发坍缩）。分块后原子操作 ÷K·认领退出关键路径；失衡尾 ≤ 1 块。
                    // K = tot/(nthr*12)：每 worker ~12 个再平衡点（动态均衡保留）；tot≤64 维持单任务（小栅栏本就微秒级）。
                    // 块宽系数 12 = 均衡尾/原子开销折中（基础设施调参）。
                    unsigned long long cur = disp.load(std::memory_order_acquire);
                    int i = -1, iend = -1;
                    for (int _c = 0; _c < 4; _c++) {
                        int nxt = (int)(unsigned)(cur & 0xffffffffu);
                        int tot = (int)(unsigned)(cur >> 32);
                        if (nxt >= tot) { i = -1; break; }   // 耗尽（读到的是一致旧态或空转）
                        int take = tot > 64 ? std::max(1, tot / (nthr * 12)) : 1;
                        take = std::min(take, tot - nxt);
                        if (disp.compare_exchange_weak(cur, cur + (unsigned long long)(unsigned)take, std::memory_order_acq_rel)) { i = nxt; iend = nxt + take; break; }
                        // CAS 失败：cur 已刷新——重试（发布/竞争瞬间·≤4 次足够）
                    }
                    if (i >= 0) {
                        for (int _t2 = i; _t2 < iend; _t2++) job_fn(_t2, t);
                        done.fetch_add(iend - i, std::memory_order_release);
                        // 最后一个完成者唤醒可能在 cv 等待的主线程（done>=done_goal 栅栏兜底· 绝对目标）
                        if (done.load(std::memory_order_acquire) >= done_goal.load(std::memory_order_acquire)) {
                            std::lock_guard<std::mutex> lk(m);
                            cv.notify_all();
                        }
                        continue;
                    }
                    // 当代任务耗尽：自旋窗等新代 → 睡眠兜底（谓词锁内检查防 missed wakeup）
                    int spins = 0;
                    while (gen.load(std::memory_order_acquire) == g) {
                        if (quit.load(std::memory_order_relaxed)) return;
                        if (++spins > SPIN_PAUSES) {
                            sleeping.fetch_add(1, std::memory_order_relaxed);
                            {
                                std::unique_lock<std::mutex> lk(m);
                                // 超时重查兜底（与主栅栏同因——winpthreads notify 丢失窗口·worker 睡死
                                // 会让主线程 done 永不达 total·1s 重查 gen 自愈·正常路径 notify 即回零开销）
                                cv.wait_for(lk, std::chrono::seconds(1), [&] {
                                    return gen.load(std::memory_order_acquire) != g || quit.load(std::memory_order_relaxed); });
                            }
                            sleeping.fetch_sub(1, std::memory_order_relaxed);
                            break;
                        }
                        _mm_pause();
                    }
                    if (quit.load(std::memory_order_relaxed)) return;
                    g = gen.load(std::memory_order_acquire);   // 进入新代
                }
            });
    }
    void run(int total, std::function<void(int,int)> fn) {
        if (total <= 0) return;
        // 并发/重入护栏：try_lock 失败 = 池忙（理论上被 g_lock/调用面排除）→ 串行 inline 兜底。
        // 诊断：兜底不静默——overlap 抓现行（谁在池忙时调用 run·tid/gen 对线）；
        // tid 槽下标约定：fn(i,0) 是无线程池 fallback；-1 会越界，禁止。
        if (!run_mtx.try_lock()) {
            fprintf(stderr, "[pool] OVERLAP total=%d caller_tid=%llu owner_tid=%llu gen=%u -> inline serial fallback\n",
                    total, (unsigned long long)GetCurrentThreadId(),
                    run_owner.load(std::memory_order_relaxed), gen.load(std::memory_order_relaxed));
            for (int i = 0; i < total; i++) fn(i, 0);
            return;
        }
        run_owner.store((unsigned long long)GetCurrentThreadId(), std::memory_order_relaxed);
        job_fn = std::move(fn);
        // 单原子一致发布（先定绝对目标防 done 多计死锁·disp 一次 store 消除认领窗口——见成员注释）
        done_goal.store(done.load(std::memory_order_acquire) + (unsigned long long)total, std::memory_order_relaxed);
        disp.store(((unsigned long long)(unsigned)total << 32), std::memory_order_release);   // next=0·total=total 一次发布
        gen.fetch_add(1, std::memory_order_release);   // 发布新代（release 同步 worker acquire 读）
        if (sleeping.load(std::memory_order_acquire) > 0) {
            std::lock_guard<std::mutex> lk(m);
            cv.notify_all();
        }
        // 栅栏：自旋窗（覆盖桶处理 wall·免每桶睡眠唤醒）→ cv 睡眠兜底（worker 完成者 notify· 绝对目标）
        // done 单调 + 绝对目标保证栅栏正确性；wait_for(1s) 超时重查作为残余防御层
        // （任何未预见窗口最多停顿 1s 自愈·≥10s 未愈打 STALL 诊断现场）
        const unsigned long long _goal = done_goal.load(std::memory_order_acquire);   // run 内不变·缓存免每轮原子读
        int spins = 0;
        std::chrono::steady_clock::time_point _tb0{};   // 默认构造不取时钟（热路径零 QPC）
        long long _last_diag = -100000;
        bool _timing = false;   // 慢路径才起表（首次进入 cv 分支）
        for (;;) {
            if (done.load(std::memory_order_acquire) >= _goal) break;
            if (++spins <= SPIN_PAUSES_MAIN) { _mm_pause(); continue; }
            if (!_timing) { _timing = true; _tb0 = std::chrono::steady_clock::now(); }
            {
                std::unique_lock<std::mutex> lk(m);
                cv.wait_for(lk, std::chrono::seconds(1), [&] {
                    return done.load(std::memory_order_acquire) >= _goal || quit.load(std::memory_order_relaxed); });
            }
            long long _el = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - _tb0).count();
            if (_el >= 10000 && _el - _last_diag >= 10000) {   // ≥10s 未愈才打（真死锁现场）
                _last_diag = _el;
                unsigned long long _d = disp.load(std::memory_order_relaxed);
                fprintf(stderr, "[pool] STALL %.2fs gen=%u total=%d done=%llu goal=%llu next_i=%d sleeping=%d owner=%llu\n",
                        _el / 1000.0, gen.load(std::memory_order_relaxed), total,
                        done.load(std::memory_order_relaxed), done_goal.load(std::memory_order_relaxed),
                        (int)(unsigned)_d,   // 低 32 = next_i（诊断）
                        sleeping.load(std::memory_order_relaxed), run_owner.load(std::memory_order_relaxed));
            }
            if (quit.load(std::memory_order_relaxed)) break;
        }
        run_owner.store(0, std::memory_order_relaxed);   // 先清零再解锁（防新 run 置 owner 后被旧 run 误清）
        run_mtx.unlock();
    }
    ~TPool() {
        { std::lock_guard<std::mutex> lk(m); quit = true; }
        cv.notify_all();
        for (auto& w : ws) w.join();
    }
};
// 线程池指针：线程数运行时参数化——main 读 conf threads → init_thread_pool(n)（n<=1 不建池·退串行）
static TPool* g_pool = nullptr;
template <typename F>
static void parallel_for_units(int total, int nthr, F&& fn) {
    if (nthr <= 1 || total <= 1 || !g_pool) { for (int i = 0; i < total; i++) fn(i, 0); return; }
    g_pool->run(total, std::function<void(int,int)>([&fn](int i, int t) { fn(i, t); }));
}
// mech_forage 能用粗分块是因为它每单位工作量均匀。→ POST 段不适用粗分块，保持细粒度分发。
// 线程池初始化（srv/standalone main 调用·线程数来自 conf）：n<=1 = 纯串行（parallel_for_units fallback）
// 进食并行：跨 TU 公开并行入口（brain_mech.cpp mech_forage 用）——线程数 = POST_THREADS·无池/1 线程 = 按序串行 fallback（与 parallel_for_units 同语义）
void run_parallel_tasks(int total, const std::function<void(int, int)>& fn) {
    if (POST_THREADS <= 1 || total <= 1 || !g_pool) { for (int i = 0; i < total; i++) fn(i, 0); return; }
    g_pool->run(total, fn);
}
void init_thread_pool(int n) {
    if (g_pool) { delete g_pool; g_pool = nullptr; }
    if (n > 1) {
        POST_THREADS = n; EVENT_SIM_THREADS = n;
        cooc_pend_tls_reserve(n);   // 共现 tls 槽预分配（单线程期·运行期 worker 侧零扩容）
        g_pool = new TPool(n);
    }
    fprintf(stderr, "[pool] threads=%d\n", n);
}
// concept effect layer: concept -> behavior/process changes
static const char* discharge(Unit& u, const std::string& /*who*/, uint32_t who_id, const WorldInfo& wi) {
    if (u.refractory > 0) { u.refractory -= 1; return "rest"; }
    if (u.energy <= u.metab) return "rest";
    float sig = STD_SET(SIG_BASE) + (u.relations.count(who_id) ? u.relations.at(who_id) : 0.0f)
                + recall_id(u, who_id, "", u.gen) * STD_MUL(RECALL_W)
                + (u.wm_cur.count(who_id) ? u.wm_cur.at(who_id) : 0) * STD_ADD(RECENCY_GAIN);
    sig += (u.self_pred - 0.5f) * STD_ADD(SELF_CONF_GAIN);
    // 预测编码：预测对象将活跃（权重>0.6）→ 响应准备（增强交互信号）
    auto _pit = u.pred_inds.find(who_id);
    if (_pit != u.pred_inds.end() && _pit->second > STD_CMP(PRED_RESP_DOOR)) sig += STD_ADD(PRED_RESP_GAIN);
    if (wi.shortage > STD_CMP(SHORTAGE_DOOR)) sig -= STD_ADD(SHORTAGE_SIG);
    float thr = u.threshold;
    thr *= (1.0f - u.upper_act * STD_MUL(LAYER_MOD_STRENGTH));
    thr *= (1.0f - wi.macro * STD_MUL(MACRO_STRENGTH));   // 宏观调制：lv6 激活→全体阈值下降（顶层唤醒）
    thr *= (1.0f + STD_MUL(GAMMA_AMP) * std::sin(g_gamma_phase));
    if (u.tier == "basic") thr *= (1.0f - wi.mod * STD_MUL(BASE_LAYER_MOD));
    else sig += wi.mod * STD_ADD(MOD_SIG);
    float net = sig * u.gain - thr;
    net += unit_decide_mod(u, u.gen, sig);   // 决策代码下沉：code:decision EXPR 记忆调制放电净信号（并行段纯读）
    // 随机读出：σ 概率软边界·温度 0.5——放电概率 = σ(net/T)
    float p_fire = 1.0f / (1.0f + std::exp(-net / STD_MUL(SIGMOID_SCALE)));
    // 大脑分层 firing 模式：兴奋性分化 × 层内同步节律（层间异频·错相） × 爆发-沉默适应
    static const float LAYER_RHY_T[8] = {64,48,40,32,24,16,12,8};   // 低层慢振荡·高层快振荡
    static const float LAYER_RHY_OFF[8] = {0.0f,1.2f,2.4f,3.6f,4.8f,6.0f,7.2f,8.4f};   // 层间错相
    p_fire = std::max(0.0f, std::min(1.0f, p_fire * u.act_bias * (STD_SET(RHY_BASE) + STD_MUL(RHY_AMP) * std::sin(STD_SET(TWO_PI) * (float)u.gen / LAYER_RHY_T[u.level] + LAYER_RHY_OFF[u.level])) * (u.gen - u.last_fire_gen < 3 ? STD_MUL(REFRACT_SUPPRESS) : 1.0f)));
    if (frand() >= p_fire) return "observe";
    u.activation = 1.0f; u.fired = true; u.refractory = 2;
    u.last_fire_gen = u.gen;   // 爆发记录
    energy_spend(u, u.metab);   // 基础代谢消耗
    if (sig > 1.0f) return "share";
    if (sig < -1.0f) return (u.weights[2] > STD_CMP(ATTACK_W_DOOR) && u.level > (int)STD_CMP(CONFLICT_FREE_LEVEL)) ? "suppress" : "withdraw";   // 底层无冲突：lv<=1 不攻击
    // 按权重轮盘选择动作
    float w[6]; float wsum = 0;
    for (int i = 0; i < 6; i++) { w[i] = u.weights[i]; wsum += w[i]; }
    if (u.level > (int)STD_CMP(CONFLICT_FREE_LEVEL)) { w[2] += wi.shortage * STD_MUL(SHORTAGE_PREF); wsum += wi.shortage * STD_MUL(SHORTAGE_PREF); }
    else { wsum -= w[2]; w[2] = 0.0f; }
    float r = frand() * wsum, cum = 0;
    static const char* NAMES[6] = {"share","exchange","suppress","withdraw","observe","rest"};
    for (int i = 0; i < 6; i++) { cum += w[i]; if (r <= cum) return NAMES[i]; }
    return "rest";
}

static void act(Unit& u, Unit* other, std::unordered_map<uint32_t, Unit*>& umap, StatsMap& stats, const WorldInfo& wi) {
    if (!other->alive) return;
    // STDP 更新：发起者→响应者关系 +0.01（因果方向）
    // relations 饱和：|rel|≤5——权重有顶（与 weights clamp 一致）·防「熟悉度崇拜」正反馈（强者恒强挤压新单位养分分配）
    u.relations[other->key_id] = std::min(STD_MIN(REL_CAP), u.relations[other->key_id] + STD_ADD(REL_GAIN));
    const std::string& who = other->key;
    u.wm_cur[other->key_id] = (u.wm_cur.count(other->key_id) ? u.wm_cur.at(other->key_id) : 0) + 1;
    if ((u.level == 6 && other->level >= 1 && other->level <= 5) || u.level >= 7 || other->level == u.level - 1) {
        if (u.obs_phase == 1) { /* 归纳期：只出不进（否则永远淘汰不到 0·双态轮转失效） */ }
        else {
            auto _pit = std::lower_bound(u.pred_obsv.begin(), u.pred_obsv.end(), other->key_id);   // 扁平 set：升序去重插入
            if (_pit == u.pred_obsv.end() || *_pit != other->key_id) u.pred_obsv.insert(_pit, other->key_id);
        }
    }
    if (other->level == LV_LA) return;   // LA 不作为生态交互对象（自身走独立路径 act_la）
    const char* action = discharge(u, who, other->key_id, wi);
    if (strcmp(action, "share") == 0) {
        // 分享：按比例转移能量（有上限）
        float gift = std::min(u.energy * STD_MUL(GIFT_RATIO), STD_MIN(GIFT_CAP));
        u.energy -= gift; other->energy += gift;
        remember(u, "share", who, STD_SET(SHARE_VAL), -1, false, 0, 0, "", 0, u.gen, wi);
        remember(*other, "share", u.key, STD_SET(SHARE_VAL), -1, false, 0, 0, "", 0, u.gen, wi);
        u.act_shares += 1; stats["shares"] += 1;
    } else if (strcmp(action, "exchange") == 0) {
        if (u.energy > 5 && other->energy > 5) {
            float mid = (u.energy + other->energy) / 2.0f;
            u.energy = mid; other->energy = mid;
            remember(u, "exchange", who, STD_SET(EXCHANGE_VAL), -1, false, 0, 0, "", 0, u.gen, wi);
            remember(*other, "exchange", u.key, STD_SET(EXCHANGE_VAL), -1, false, 0, 0, "", 0, u.gen, wi);
            u.act_shares += 1; stats["shares"] += 1;
            {   // 概念问答（认知换装备）：交互成功后按 CONCEPT_Q_RATE 触发——知识随交换流动
                if (frand() < STD_CMP(CONCEPT_Q_RATE) && concept_qa(u, *other, u.gen))
                    { energy_spend(u, u.metab * STD_MUL(INTROSPECT_COST_MULT)); stats["concept_q"] += 1; }
            }
        }
    } else if (strcmp(action, "suppress") == 0) {
        float p_u = u.pow;
        for (auto& k : u.ensemble) {
            auto _e = umap.find(k);
            if (_e != umap.end() && _e->second->alive) p_u += _e->second->pow * STD_MUL(POW_COEF);
        }
        float margin = (p_u - other->pow) * STD_MUL(ATTACK_MARGIN) + firand(1, 20) - 10;
        if (margin > 0) {
            float capture = other->energy * STD_MUL(CAPTURE_RATE);
            other->energy = std::max(1.0f, other->energy - capture);
            int members_n = 1 + (int)u.ensemble.size();
            float tot = u.pow;
            std::vector<Unit*> members; members.push_back(&u);
            for (auto& k : u.ensemble) {
                auto _e = umap.find(k);
                if (_e != umap.end() && _e->second->alive) { members.push_back(_e->second); tot += _e->second->pow; }
            }
            if (tot <= 0) tot = 1.0f;
            float fair = capture / members_n;
            for (auto* m : members) {
                // ensemble 成员非锁集内——写前 try_lock 按需（成功=独占期安全·失败跳过本次分赃——
                // 该成员正被其他 worker 处理·语义微差可接受·零等待零死锁·防 u+seen 锁集外的单位并发写）
                if (m != &u) {
                    std::unique_lock<std::mutex> _ml(g_unit_lk[m->key_id % UNIT_LK_N], std::try_to_lock);
                    if (!_ml.owns_lock()) continue;
                }
                float share = capture * (m->pow / tot);
                m->energy += share;
                if (share > fair * STD_CMP(FAIR_HI)) remember(*m, "reinforce", who, STD_SET(REINFORCE_VAL), -1, false, 0, 0, "", 0, u.gen, wi);
            }
            remember(u, "win", who, STD_SET(WIN_VAL), STD_MUL(WIN_DECAY), false, 0, 0, "", 0, u.gen, wi);
            remember(*other, "pain", u.key, STD_SET(PAIN_OTHER), -1, false, 0, 0, "", 0, u.gen, wi);
            for (int i = 0; i < 6; i++)
                other->weights[i] = std::max(STD_MAX(W_CLAMP_LO), std::min(STD_MIN(W_CLAMP_HI), other->weights[i] * STD_MUL(W_INHERIT) + u.weights[i] * STD_MUL(W_TRANSFER) + (frand() - 0.5f) * STD_MUL(W_NOISE)));
            stats["wins"] += 1;
        } else {
            remember(u, "pain", who, STD_SET(PAIN_SEVERE), -1, false, 0, 0, "", 0, u.gen, wi);
            remember(u, "pain", other->key, STD_SET(PAIN_VAL), -1, false, 0, 0, "", 0, u.gen, wi);
            remember(*other, "win", u.key, STD_SET(WIN_VAL), STD_MUL(WIN_DECAY), false, 0, 0, "", 0, u.gen, wi);
            for (int i = 0; i < 6; i++)
                other->weights[i] = std::max(STD_MAX(W_CLAMP_LO), std::min(STD_MIN(W_CLAMP_HI), other->weights[i] * STD_MUL(CAP_INHERIT) + u.weights[i] * STD_MUL(CAP_TRANSFER) + (frand() - 0.5f) * STD_MUL(W_NOISE)));
            stats["losses"] += 1;
        }
        u.act_conflicts += 1; stats["conflicts"] += 1;
    } else if (strcmp(action, "withdraw") == 0) {
        remember(u, "pain", who, STD_SET(PAIN_LIGHT), STD_MUL(PAIN_LIGHT_DECAY), false, 0, 0, "", 0, u.gen, wi);
        stats["withdraws"] += 1;
    } else {
        // observe 概率化：10% 概率写记忆——见过不留痕·只记有意义的（大脑不记每个路人）·行为统计 observes 保留
        if (frand() < STD_CMP(OBSERVE_P)) remember(u, "observe", who, STD_SET(OBSERVE_VAL), STD_MUL(OBSERVE_DECAY), false, 0, 0, "", 0, u.gen, wi);
        stats["observes"] += 1;
    }
    // 保底移除：能量必须靠取食/分享/交换——养分=生存约束
}

// 突触生长/结构重组
static void synapse_growth(std::vector<Unit>& world, int gen, StatsMap& stats) {
    (void)gen;   // 相位签名统一形参（本相位不按代数分支）
    // 并行：单位独立·frand per-thread·remember 走预驻留+分片锁·计数槽数组合并（tid）
    std::vector<long long> rest_cnt((size_t)POST_THREADS, 0);
    parallel_for_units((int)world.size(), POST_THREADS, [&](int _i, int _tid) {
        Unit& u = world[_i];
        RngOwnerGuard _og(u);   // 单位流所有者（任务边界）
        if (!u.alive) return;
        if (u.level == LV_LA) return;   // LA 不吃养分/spine·不重组（表层意识不是神经单元）
        float act = u.act_shares + u.act_conflicts * STD_MUL(CONFLICT_W);
        // 成长公式不含概念因子（knowledge_sum/fx.growth 均不参与）
        float setpoint = setpoint_of(u.level);
        float nut = std::min((u.level == 7) ? (float)(g_cap / 10) : (NUT_CAP_BASE + eff_lv(u.level) * NUT_CAP_PER_LEVEL), u.energy / setpoint);   // lv7 养分=上限十分之一
        float gain = u.plasticity * (STD_SET(GROW_BASE) + act * STD_MUL(GROW_ACT_COEF)) * nut * STD_MUL(GAIN_SCALE);
        u.spine += gain;
        while (u.restructures < RESTRUCT_MAX && u.age >= MATURE_AGE) {
            float need = (u.restructures == 0) ? SPINE_THRESHOLD[0] : SPINE_THRESHOLD[u.restructures] - SPINE_THRESHOLD[u.restructures - 1];
            if (u.spine < need) break;
            u.spine -= need;
            int dom = 0;
            for (int i = 1; i < 6; i++) if (u.weights[i] > u.weights[dom]) dom = i;
            u.weights[dom] = std::min(STD_MIN(GROW_W_DOM_CAP), u.weights[dom] + STD_ADD(GROW_W_DOM_GAIN));
            for (int i = 0; i < 6; i++) if (i != dom) u.weights[i] = std::max(STD_MAX(GROW_W_FLOOR), u.weights[i] - STD_ADD(GROW_W_DECAY));
            weights_normalize6(u.weights);
            for (auto it = u.relations.begin(); it != u.relations.end();) {
                if (std::abs(it->second) < STD_CMP(GROW_REL_DOOR)) it = u.relations.erase(it);
                else { it->second *= STD_MUL(GROW_REL_BOOST); ++it; }
            }
            u.pow = std::min(POW_TOP, u.pow + ALPHA * (float)WG_LO[std::min(pow_to_level(u.pow), 6)]);   // 定步长加法（一次重组一格）
            u.level = std::min(pow_to_level(u.pow), 6);   // 层随 pow 动态
            u.restructures += 1;
            u.lifespan = BASE_LIFE;   // 固定寿命（不随重组延长）
            if (u.level == 6) u.lifespan = std::max(STD_MAX(GROW_L6_LIFE_FLOOR), u.lifespan);
            rest_cnt[(size_t)_tid]++;
        }
    });
    long long _tot = 0; for (auto v : rest_cnt) _tot += v;
    stats["restructures"] = stats["restructures"] + (double)_tot;   // 每线程计数槽合并（thread_local 主线程读不到）
}

// 高级记忆库

// 垃圾概念自动遗忘：llm: 前缀且 >2 字 = 垃圾——源头拒绝 + 周期清理
static int llm_word_len(const std::string& s) {
    int n = 0;
    for (size_t i = 0; i < s.size();) { unsigned char b = (unsigned char)s[i]; i += (b < 0x80) ? 1 : (b < 0xE0) ? 2 : (b < 0xF0) ? 3 : 4; n++; }
    return n;
}
std::unordered_map<uint64_t, float> g_cooc;   // (a<<32|b) 共现权重·a<b
// 共现衰减：只增不减 ⇒ 每代衰减收敛为近期共现能量。
// 模板化：概念线(uint64 键) 与 代码线(string 键) 共用同一份逻辑（避免重复实现）。
template <class M> static void cooc_decay(M& m) {
    for (auto it = m.begin(); it != m.end();) {
        it->second *= STD_MUL(COOC_DECAY);
        if (it->second < STD_CMP(COOC_DOOR)) it = m.erase(it);
        else ++it;
    }
}
std::unordered_map<std::string, float> g_cooc_code;   // 代码线共现（键=文本对·见 brain_core.h）
void cooc_code_decay_now() { cooc_decay(g_cooc_code); }   // 代码线共现衰减（vm 算子 cooc_code_decay 执行单一源·static template 的跨文件包装）
// 键 = 长度数字 + ':' + 小者 + 大者（无字面 "len" 前缀）。**不用分隔符**：
//   长度前缀只含数字/冒号/原文，全程 JSON 安全，不存在转义往返问题。
std::string cooc_key(const std::string& a, const std::string& b) {
    const std::string& x = (a < b) ? a : b;
    const std::string& y = (a < b) ? b : a;   // 规范化：小者在前
    return std::to_string(x.size()) + ":" + x + y;
}
bool cooc_key_split(const std::string& k, std::string& a, std::string& b) {
    size_t c = k.find(':');
    if (c == std::string::npos) return false;
    size_t n = (size_t)strtoul(k.c_str(), nullptr, 10);
    if (c + 1 + n > k.size()) return false;
    a = k.substr(c + 1, n); b = k.substr(c + 1 + n);
    return true;
}
// g_cooc 只被串行段写（写点1 串行 ／ 写点2 段后主线程合并 ／ 衰减串行）→ 无锁

// 记忆蒸馏
// 逐层拆解：持有 text 记忆的单位按概念抽象级匹配概念词——命中强化+共现·词从文本拆出·残段传下层
// 抽象级：llm:=高(2·L6-7) · adv:/world:=中(1·L3-5) · unit:=低(0·L1-2)
// distill 日志节流：吃代码后蒸馏日志暴增，stderr 无缓冲逐行 write 会拖慢引擎
// 时间窗限速：每秒最多 200 行（保留调试信息·避免 IO 阻塞）
static std::atomic<int> g_dlog_n{0};
static std::atomic<long long> g_dlog_win{0};
static bool distill_log_ok() {
    long long now = (long long)(clock() * 1000.0 / CLOCKS_PER_SEC);
    long long w = g_dlog_win.load();
    if (now - w > (long long)STD_SET(MS_PER_SEC)) { g_dlog_win.store(now); g_dlog_n.store(0); return true; }
    return g_dlog_n.fetch_add(1) < 200;
}

// 诊断行时间节流：周期输出（[cross]/[chain]/[LA]/[gc]）
// 纯 60 秒时间制（统一周期 INTERVAL_SEC）——同一「分钟窗」内只放行首个调用者
// （各调用点时间相位独立·thread_local）。注意：只用于**周期性诊断行**；
// 事件驱动行（[dec-lib]/[HEALTH]/[probe]/[boot]…）不得套用——那是信号不是噪声。
static bool diag_emit_ok() {   // 本 TU 自持（惯例同 distill_log_ok·不进公共头）
    static thread_local std::chrono::steady_clock::time_point _last{};
    static thread_local bool _init = false;
    auto now = std::chrono::steady_clock::now();
    // 与心跳/WAL/淘汰共用统一周期（INTERVAL_SEC，默认 60 秒）
    if (_init && std::chrono::duration<double>(now - _last).count() < STD_CMP(INTERVAL_SEC)) return false;
    _last = now; _init = true;
    return true;
}

static void layer_modulation(std::vector<Unit>& world) {   // 单遍统计：每层激活占比 → upper_act
    float lvl_act[8] = {0,0,0,0,0,0,0,0};
    int lvl_n[8] = {0,0,0,0,0,0,0,0}, lvl_actc[8] = {0,0,0,0,0,0,0,0};
    for (auto& u : world) {
        if (!u.alive) continue;
        int l = u.level;
        lvl_n[l]++;
        if (u.activation > 0.5f) lvl_actc[l]++;
    }
    for (int l = 0; l < 8; l++) lvl_act[l] = lvl_n[l] ? (float)lvl_actc[l] / lvl_n[l] : 0.0f;
    for (auto& u : world) u.upper_act = (u.level + 1 < 8) ? lvl_act[u.level + 1] : 0.0f;
}

// LA（表层意识）独立动作路径
// 语义：LA = 神经元集合的表层，不是神经单元——不走两两交互，每代单例一次
// 职责：scan（全层聚合）+ emit（表层状态输出）；活性写 activation，接上「上层唤醒」两条通道
static void act_la(Unit& u, std::vector<Unit>& world, const WorldInfo& wi, int gen) {
    int lvl_n[8] = {0,0,0,0,0,0,0,0};
    double pow_sum = 0, e_sum = 0;
    int alive = 0, la_n = 0; float max_pow = 0;
    for (auto& x : world) {
        if (!x.alive) continue;
        alive++;
        int l = (x.level >= 0 && x.level < 8) ? x.level : 0;
        lvl_n[l]++;
        pow_sum += x.pow; e_sum += x.energy;
        if (x.pow > max_pow) max_pow = x.pow;
        if (x.level == LV_LA) la_n++;
    }
    float avg_pow = alive ? (float)(pow_sum / alive) : 0.0f;
    float avg_e   = alive ? (float)(e_sum / alive) : 0.0f;
    // 活性：生态有压力（短缺）→ 表层醒着（供 layer_modulation/macro 唤醒通道）
    u.activation = (wi.shortage > 0.5f) ? 1.0f : 0.0f;
    // 记忆沉淀：每层一条（成员）+ 全局一条（hub）——全局由各层组合而来
    // 结构对齐 hub-and-spoke：spoke = la:L0..L6（层占比），hub = la:all（各层组合出的层级重心）
    if (gen % 25 == 0) {
        float tot_n = (float)(alive > 0 ? alive : 1);
        float combo = 0.0f;
        for (int l = 0; l <= 6; l++) {
            if (!lvl_n[l]) continue;
            float frac = (float)lvl_n[l] / tot_n;
            combo += frac * (float)l;   // hub = 各层按占比组合（层级重心）
            remember(u, "knowledge", "la:L" + std::to_string(l), frac, STD_MUL(LA_MEM_DECAY), false, 0, 0, "", 0, gen, wi);
        }
        remember(u, "knowledge", "la:all", combo, STD_MUL(LA_MEM_DECAY), false, 0, 0, "", 0, gen, wi);
    }
    // emit：表层状态（对接人格层/外部）——时间制（60 秒一行），25 代倍数兜底（短跑仍出图）
    if (diag_emit_ok())
        fprintf(stderr, "[LA] gen=%d alive=%d avg_pow=%.1f max_pow=%.0f avg_e=%.1f shortage=%.2f conf=%.0f L=%d/%d/%d/%d/%d/%d/%d la=%d\n",
                gen, alive, avg_pow, max_pow, avg_e, wi.shortage, wi.conflicts,
                lvl_n[0],lvl_n[1],lvl_n[2],lvl_n[3],lvl_n[4],lvl_n[5],lvl_n[6], la_n);
}


std::unordered_map<uint32_t, std::pair<int,int>> g_pred_hist;
// 模糊化——发布延迟（最终一致）·pending 缓冲（每代入·到点清）
static std::unordered_map<uint32_t, float> g_shared_obs_pending;
static std::unordered_map<uint32_t, std::pair<int,int>> g_pred_hist_pending;



// 一代
void sig_induct_once(int gen);   // 认知层（brain_signals.cpp）：归纳（只读共现）

// [phase] 分段计时（观察仪表·零行为影响·主线程墙钟口径·每 500 代 stderr 汇总）
struct PhaseMeter {
    static constexpr int N = 14;
    double us[N] = {0};
    long long gens = 0;
    std::chrono::steady_clock::time_point t0;
    const char* tag = "one_gen";
    const char* names[N] = {};
    void set(const char* t, const char* const* nm) { tag = t; for (int i = 0; i < N; i++) names[i] = nm[i]; }
    void begin() { t0 = std::chrono::steady_clock::now(); }
    void lap(int i) {
        auto now = std::chrono::steady_clock::now();
        us[i] += std::chrono::duration<double, std::micro>(now - t0).count();
        t0 = now;
    }
    void done() {
        if (++gens < 500) return;
        double tot = 0;
        for (double v : us) tot += v;
        fprintf(stderr, "[phase] %s n=%lld total=%.2fms", tag, gens, tot / 1000.0 / gens);
        for (int i = 0; i < N; i++)
            if (names[i] && us[i] > 0) fprintf(stderr, " %s=%.2f", names[i], us[i] / 1000.0 / gens);
        fprintf(stderr, "\n");
        for (double& v : us) v = 0;
        gens = 0;
    }
};
static PhaseMeter g_phase;
static PhaseMeter g_phase2;   // 二级细分（tag 区分）
static PhaseMeter g_phase3;
static const bool _phase_names_init = []() {
    static const char* nm1[PhaseMeter::N] = {
        "cleanup", "ens+layer+wi", "inj+la+emo", "sense", "coord", "post并",
        "pipe+grid", "DES", "self+dist", "cooc+sig", "尾段", "rules", "forage", nullptr,
    };
    static const char* nm2[PhaseMeter::N] = {
        "adv维护", "stability", "pred结算", "clear", "syn+γ", nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    };
    static const char* nm3[PhaseMeter::N] = {
        "pipe", "grid", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    };
    g_phase.set("one_gen", nm1);
    g_phase2.set("尾段", nm2);
    g_phase3.set("pipe+grid", nm3);
    return true;
}();

static void tail_maintenance(std::vector<Unit>& world, int gen, StatsMap& stats);   // 前向声明（kSegs 段表引用）

static float adv_lib_maintain(std::vector<Unit>& world, int gen);   // 前向声明（kSegs 段表引用）

// one_gen 编排段宿主表（seg_call 算子·编排进 .duy 计算留宿主）
// 段 = one_gen 流水的一段计算核（C++ 保留）·编排顺序/启停由 duy/one_gen.duy 声明（可热重载）
bool seg_call(const std::string& name, std::vector<Unit>& world, int gen) {
    static const std::map<std::string, DuySegFn> kSegs = {
        {"forage", [](std::vector<Unit>& w, int g, StatsMap& st) { mech_forage(w, g, st); }},
        {"ensembles", [](std::vector<Unit>& w, int, StatsMap&) { update_ensembles(w); }},
        {"layer", [](std::vector<Unit>& w, int, StatsMap&) { layer_modulation(w); }},
        {"sense", [](std::vector<Unit>& w, int g, StatsMap&) { mech_coord_sense(w, g); }},
        {"tail", [](std::vector<Unit>& w, int g, StatsMap& st) { tail_maintenance(w, g, st); }},
        {"adv_maint", [](std::vector<Unit>& w, int g, StatsMap&) { adv_lib_maintain(w, g); }},
    };
    auto it = kSegs.find(name);
    if (it == kSegs.end()) return false;   // 未知段名（装载期校验应拦截·运行期防御）
    StatsMap _stats;                       // 段内观测计数（本调用域·丢弃——status 观测后续从宿主补）
    it->second(world, gen, _stats);
    return true;
}

static float adv_lib_maintain(std::vector<Unit>& world, int gen) {   // adv 库维护（纯库操作·零时序依赖）
    int lib_adv_n = 0;
    for (auto& u : world) if (u.alive && (u.tier == "advanced" || u.level >= 5)) lib_adv_n++;
    int lib_cap = std::min((int)STD_MIN(ADV_LIB_MAX), std::max(50, lib_adv_n * (int)STD_MUL(ADV_LIB_PER_ADV)));
    // rolling window: n_win *= 0.9999/gen (~10000-gen time constant)
    for (auto& e : g_adv_lib) {
        e.n_win *= STD_MUL(NWIN_DECAY);
        // 无效应降级：超 STALE_GENS 代未产生效应→val 折半·短期记忆（噪音快速遗忘）
        if (gen - e.gen > (int)STD_CMP(STALE_GENS)) { e.val *= STD_MUL(STALE_HALVE); e.gen = gen; }
        float _dec = STD_MUL(MEM_LEN_FALL);   // 库内字数惩罚：长词无效应快速回落
        std::string _wn = g_rev[e.who];
        size_t _col = _wn.rfind(':');
        int _wlen = llm_word_len(_col == std::string::npos ? _wn : _wn.substr(_col + 1));
        _dec *= longword_discount(_wlen);
        e.val = STD_SET(VAL_MID) + (e.val - STD_SET(VAL_MID)) * _dec;
    }   // val 向 0.5 基线衰减

    // 活跃度淘汰: evict lowest-n (least active), keep insertion order
    if ((int)g_adv_lib.size() > lib_cap) {
        int kill_n = (int)g_adv_lib.size() - lib_cap;
        std::vector<int> idx(g_adv_lib.size());
        for (int i = 0; i < (int)idx.size(); i++) idx[i] = i;
        std::partial_sort(idx.begin(), idx.begin() + kill_n, idx.end(),
            [&](int a, int b) { return g_adv_lib[a].n_win < g_adv_lib[b].n_win; });
        std::vector<int> kill(idx.begin(), idx.begin() + kill_n);
        std::sort(kill.begin(), kill.end(), [](int a, int b) { return a > b; });
        for (int k : kill) g_adv_lib.erase(g_adv_lib.begin() + k);
        adv_rebuild_idx();   // 索引化：erase 后重建（低频·O(N) 便宜）
    }
    float lib_cost = 0; for (auto& e : g_adv_lib) lib_cost += STD_MUL(ADV_LIB_MAINT) * (STD_ADD(ADV_LIB_BASE) + e.n_win / STD_SET(NWIN_SCALE));   // 活跃记忆维护更贵
    return lib_cost;
}

static void tail_maintenance(std::vector<Unit>& world, int gen, StatsMap& stats) {   // 尾段（adv 库维护/self 模型/内省/wm 维护/预测结算）
    // 段自足：id→存活单位索引（段内自建·O(N)·按 id 查存活）
    std::unordered_map<uint32_t, Unit*> umap;
    for (auto& u : world) if (u.alive) umap[u.key_id] = &u;   // 键 = key_id（与分层格块构建同源）
    g_phase2.begin();
    float lib_cost = 0; for (auto& e : g_adv_lib) lib_cost += STD_MUL(ADV_LIB_MAINT) * (STD_ADD(ADV_LIB_BASE) + e.n_win / STD_SET(NWIN_SCALE));   // 仅重算维护成本（维护动作由 pre 点 ADV_MAINT 单次执行——不可同时在此维护，否则衰减/扣能翻倍）
    if (lib_cost > 0) {
        int advs = 0;
        for (auto& u : world) if (u.alive && (u.tier == "advanced" || u.level >= 5)) advs++;
        if (advs) {
            float share = lib_cost / advs;
            for (auto& u : world) if (u.alive && (u.tier == "advanced" || u.level >= 5))
                energy_spend(u, share);
        }
    }
    g_phase2.lap(0);
    // 稳态可塑性：滑动平均激活率→慢速阈值调节·目标 0.4·步长 0.002
    // 可塑性批量更新（SOA）：gather（AOS→连续缓冲）→ 连续无分支循环（-O3 -march=native 自动向量化）→ scatter。
    // 形状 = 全单位 × 纯数学 × 无分支 × 无随机——SIMD 甜点。主线程执行·无栅栏。
    // 死单位字段同步更新：复活唯一路径 make_unit 全量重置 ⇒ 无语义差异。
    {
        const size_t _n = world.size();
        static std::vector<float> _avg, _sh, _thr; static std::vector<uint8_t> _fr;   // 复用缓冲（代间容量稳定）
        _avg.resize(_n); _sh.resize(_n); _thr.resize(_n); _fr.resize(_n);
        for (size_t i = 0; i < _n; i++) {
            _avg[i] = world[i].act_avg; _sh[i] = world[i].act_short;
            _thr[i] = world[i].threshold; _fr[i] = world[i].fired ? 1 : 0;
        }
        const float _ad = STD_MUL(ACT_AVG_DECAY), _ag = STD_MUL(ACT_AVG_GAIN);
        const float _sd = STD_MUL(ACT_SHORT_DECAY), _sg = STD_MUL(ACT_SHORT_GAIN);
        const float _lr = STD_MUL(TH_PLAST_LR), _tgt = STD_SET(TH_TARGET), _fl = STD_MAX(TH_FLOOR);
        for (size_t i = 0; i < _n; i++) {   // 自动向量化目标（连续 SOA·无分支·无随机）
            const float f = (float)_fr[i];
            _avg[i] = _avg[i] * _ad + f * _ag;
            _sh[i] = _sh[i] * _sd + f * _sg;
            float t = _thr[i] + _lr * (_avg[i] - _tgt);
            _thr[i] = std::max(_fl, std::min(1.0f, t));
        }
        for (size_t i = 0; i < _n; i++) {
            world[i].act_avg = _avg[i]; world[i].act_short = _sh[i]; world[i].threshold = _thr[i];
        }
    }
    g_phase2.lap(1);
    // 内部预测结算（真预测）——预测-结算跨代分离：结算用上代末权重 vs 本代实际·学习在结算后·重复检查无作弊
    // 预测结算并行：
// 写本地 pred_acc（无锁·单位自己的 map）→ 代末串行合并 g_shared_obs（全局锁·低频）——消除锁热路径
    {
        std::vector<long long> ph_ok_cnt((size_t)POST_THREADS, 0), ph_all_cnt((size_t)POST_THREADS, 0);
        std::vector<double> perr_per_unit(world.size(), 0.0);   // 确定性收口：同 se_sum_per_unit（单位序归并·位级对齐串行）
        std::vector<std::unordered_map<uint32_t, std::pair<int,int>>> ph_tls((size_t)POST_THREADS);
        parallel_for_units((int)world.size(), POST_THREADS, [&](int _i, int _tid) {
            Unit& u = world[_i];
            RngOwnerGuard _og(u);   // 单位流所有者（任务边界）
            if (!u.alive || u.level <= 0 || u.pred_obsv.empty()) return;
            std::vector<Unit*> surv;
            for (auto& k : u.pred_obsv) {
                auto it = umap.find(k);
                if (it != umap.end() && it->second->alive) surv.push_back(it->second);
            }
            if (surv.empty()) return;   // 空检查（无存活观察对象直接跳过）
            if (u.level >= 2) {   // L1 不预测（预测混沌无意义·只保留 L0 感知接口·记忆提炼走蒸馏）
                int l6_ok = 0, l6_all = 0;
                float _e2sum = 0.0f;
                float lr = STD_ADD(PRED_LR) * (u.focus ? STD_MUL(FOCUS_BONUS) : 1.0f);
                int _budget = (int)STD_SET(OBS_BUDGET_BASE) << u.level;
                // 预算剩余→重复校验已检查对象：优先熟悉对象·加强校验·探索废弃（新面孔拉低命中率）
                std::vector<Unit*> obs_list = surv;
                int _total = std::max((int)obs_list.size(), _budget);
                // 阶段 1 结算：权重冻结（上代末值）vs 本代实际——真预测误差·重复检查无作弊
                for (int _k = 0; _k < _total; _k++) {
                    Unit* v = obs_list[_k % (int)obs_list.size()];
                    if ((int)obs_list.size() > _budget && frand() >= (float)_budget / (float)obs_list.size()) continue;   // 观察面>预算：随机采样
                    auto _it = u.pred_inds.find(v->key_id);
                    if (_it == u.pred_inds.end()) {   // 新对象权重初始化用共享观测估计（非裸 0.5）
                        float _init = STD_SET(PRED_INIT_ACC);
                        {   // 全局锁读（低频·仅新对象）
                            std::lock_guard<std::mutex> lk(g_shared_obs_mu);
                            auto _so2 = g_shared_obs.find(v->key_id);
                            if (_so2 != g_shared_obs.end() && _so2->second.seen) _init = _so2->second.acc;   // 继承重叠者观测经验
                        }
                        _it = u.pred_inds.emplace(v->key_id, _init).first;
                    }
                    float e2 = v->act_short - _it->second;
                    _e2sum += std::abs(e2);
                    if (std::abs(e2) <= STD_MUL(PRED_ERR_COST) * STD_MUL(PRED_TOL_RATIO)) { u.energy += STD_MUL(PRED_ERR_COST) * STD_MUL(PRED_BONUS_RATIO); l6_ok++; }
                    else energy_spend(u, std::abs(e2) * STD_MUL(PRED_ERR_COST));
                    if (std::abs(e2) > STD_CMP(PRED_ATTN_TOL)) {
                        u.focus = true;
                        u.wm_cur[v->key_id] = (u.wm_cur.count(v->key_id) ? u.wm_cur.at(v->key_id) : 0) + 1;
                    }
                    l6_all++;
                    ph_tls[(size_t)_tid][u.key_id].second++;
                    if (std::abs(e2) <= STD_MUL(PRED_ERR_COST) * STD_MUL(PRED_TOL_RATIO)) ph_tls[(size_t)_tid][u.key_id].first++;
                }
// 学习：本地观测平滑（无锁）——代末合并 g_shared_obs
                for (int _k = 0; _k < _total; _k++) {
                    Unit* v = obs_list[_k % (int)obs_list.size()];
                    if ((int)obs_list.size() > _budget && frand() >= (float)_budget / (float)obs_list.size()) continue;   // 观察面>预算：随机采样
                    auto _it = u.pred_inds.find(v->key_id);
                    if (_it == u.pred_inds.end()) continue;
                    auto _la_it = u.pred_acc.find(v->key_id);   // 本地平滑（首次 vs 指数·无锁）
                    float _la;
                    if (_la_it == u.pred_acc.end()) { _la = v->act_short; u.pred_acc[v->key_id] = _la; }
                    else { _la = _la_it->second * STD_MUL(SHARED_OBS_DECAY) + v->act_short * (1.0f - STD_MUL(SHARED_OBS_DECAY)); _la_it->second = _la; }
                    float& _iw = _it->second;
                    _iw = std::max(0.0f, std::min(1.0f, step_toward(_iw, _la, lr)));
                }
                if (l6_all) u.pred_err = _e2sum / (float)l6_all;
                ph_ok_cnt[(size_t)_tid] += l6_ok; ph_all_cnt[(size_t)_tid] += l6_all;
                perr_per_unit[(size_t)_i] += _e2sum;   // pred_err_sum：per-unit 槽累加
                // 预测续命（纯正向）：命中率>0.5 才延寿、≤0.5 不动——无惩罚分支、无任何上限；
                // 系数 2.0：命中率 1.0 → +1/代 正好抵消年龄流逝（全中不衰老）·0.75 → +0.5/代 半衰——准的活得久，不准的自然寿终
                float l6_rate = l6_all ? (float)l6_ok / l6_all : STD_SET(L6_LIFE_MID);
                if (u.level == 6 && l6_rate > STD_SET(L6_LIFE_MID)) u.lifespan += (l6_rate - STD_SET(L6_LIFE_MID)) * STD_MUL(L6_LIFE_GAIN);

            }
        });
        // 预测统计模糊化——发布延迟（最终一致·默认 0=每代·位级不变）
        // 每代：本地值入 pending；到点：pending → 全局（g_shared_obs 全局锁只在到点代加）
        for (auto& u : world) {
            for (auto& kv : u.pred_acc) g_shared_obs_pending[kv.first] = kv.second;
            u.pred_acc.clear();
        }
        for (auto& m : ph_tls) for (auto& kv : m) {
            g_pred_hist_pending[kv.first].first += kv.second.first;
            g_pred_hist_pending[kv.first].second += kv.second.second;
        }
        {   // 预测统计每代直接发布（全局锁只在合并时持有）
            {
                std::lock_guard<std::mutex> lk(g_shared_obs_mu);
                for (auto& kv : g_shared_obs_pending) { g_shared_obs[kv.first].acc = kv.second; g_shared_obs[kv.first].seen = true; }
            }
            g_shared_obs_pending.clear();
            for (auto& kv : g_pred_hist_pending) {
                g_pred_hist[kv.first].first += kv.second.first;
                g_pred_hist[kv.first].second += kv.second.second;
            }
            g_pred_hist_pending.clear();
        }
        long long _pok = 0, _pall = 0; double _perr = 0;
        for (int t = 0; t < POST_THREADS; t++) { _pok += ph_ok_cnt[(size_t)t]; _pall += ph_all_cnt[(size_t)t]; }   // 整数计数·加法可交换
        for (size_t _ui = 0; _ui < world.size(); _ui++) _perr += perr_per_unit[_ui];   // 单位序归并（位级对齐串行）
        stats["pred_checks"] = stats["pred_checks"] + (double)_pall;
        stats["pred_ok"] = stats["pred_ok"] + (double)_pok;
        stats["pred_err_sum"] = stats["pred_err_sum"] + _perr;
    }
    g_phase2.lap(2);
    for (auto& u : world) {
        if (!u.alive) continue;
        u.fired = false;
        // 观测面维护由 .duy 组件 OBS_BREATHE 承担（预测学习 ⇄ 归纳双态轮转·obs_predict / obs_consolidate）——
        //   阈值 / 速率 / 按层策略一律在 .duy 侧决定（可热重载·可演化），此处不持有生态策略。
        u.wm_cur.clear();
        u.focus = false;
    }
    // 位置 = 出生固定内部坐标（神经元单位无移动·大脑不需要移动速度）
    g_phase2.lap(3);
    synapse_growth(world, gen, stats);
    // 巩固走选择性重放：随机抽一条保活 = 抽奖抗遗忘·与价值驱动遗忘矛盾
    // 对抗遗忘只剩提取强化（recall_id hits++/gen 重置）——价值语义纯净
    g_gamma_phase += STD_ADD(GAMMA_STEP);   // γ 相位推进（约 10 代/周期）
    g_phase2.lap(4);
    g_phase2.done();
}

void one_gen(std::vector<Unit>& world, int gen, StatsMap& stats, const std::map<int, Inject>& injects) {
    g_phase.begin();
    // [pre] 概念清理
    rules_apply_pre(world, gen);   // pre_rules 执行点（CLEANUP/ENSEMBLES/LAYER/SENSE 前段组件·duy/one_gen.duy 编排）
    WorldInfo wi = world_info(world);   // wi 依赖 ensembles/layer（.duy 编序在 pre 点内）
    g_phase.lap(0);
// macro 时序：lv6 激活率（上一代 activation）→ 当代阈值调制（顶层唤醒）
    // 单遍统计（O(N)）：lv6 激活 + advanced 统计 + alive/avg_energy（只读·顺序无关）
    {
        int l6_n = 0, l6_act = 0, adv_act = 0, adv_n = 0, alive_n = 0; float avg_e = 0;
        for (auto& u : world) {
            if (!u.alive) continue;
            alive_n++; avg_e += u.energy;
            if (u.level >= 6) { l6_n++; if (u.activation > 0.5f) l6_act++; }   // lv7 纳入宏观调制源
            if (u.tier == "advanced") { adv_n++; if (u.activation > 0.5f) adv_act++; }
        }
        wi.macro = l6_n ? (float)l6_act / l6_n : 0.0f;
        wi.mod = adv_n ? std::min(1.0f, (float)adv_act / adv_n) : 0.0f;
        wi.avg_energy = alive_n ? avg_e / alive_n : 0.0f;
    }
    // [pre] 注入段（定向注入）
    mech_inject(world, gen, wi, injects);
    g_phase.lap(1);
    // 全局调制（adv/alive 统计已并入上方单遍·此处只算派生量）
    wi.conflicts = static_cast<float>(stats["conflicts"]);   // 显式窄化：计数 <2^24 内 float 精确（超限需升 double）
    wi.shares = static_cast<float>(stats["shares"]);
    // LA 独立动作路径（表层意识·每代单例·此时 wi 已齐）
    for (auto& u : world) if (u.alive && u.level == LV_LA) act_la(u, world, wi, gen);
    wi.emo = std::min(1.0f, wi.shortage * STD_MUL(EMO_SHORT_W) + std::max(0.0f, 1.0f - wi.avg_energy / STD_SET(ENERGY_REF)) * STD_MUL(EMO_ENERGY_W));
    stats["emo"] = wi.emo;
    g_phase.lap(2);
    // 高级神经元状态感知（原地覆盖·免 rebuild）
    {
        static const uint32_t _g_status_id = []() { uint32_t _id = intern_read("world:status"); return (_id == INVALID_ID) ? intern("world:status") : _id; }();
        for (auto& u : world) {
            if (!u.alive || u.tier != "advanced") continue;
            sense_overwrite(u, _g_status_id, wi.shortage, gen);
        }
    }
    // lv6 整体感知：读取整体层级状态（宏观视野· 原地覆盖）
    {
        static const uint32_t _g_overall_id = []() { uint32_t _id = intern_read("world:整体"); return (_id == INVALID_ID) ? intern("world:整体") : _id; }();
        for (auto& u : world) {
            if (!u.alive || u.level != 6) continue;
            sense_overwrite(u, _g_overall_id, wi.macro, gen);
        }
    }
    // lv7 调用全层：唯一王者视野——全层概要感知（平均层级归一化· 原地覆盖）
    {
        static const uint32_t _g_alllayer_id = []() { uint32_t _id = intern_read("world:全层"); return (_id == INVALID_ID) ? intern("world:全层") : _id; }();
        float lsum = 0; int ln = 0;
        for (auto& v : world) if (v.alive) { lsum += v.level; ln++; }
        for (auto& u : world) {
            if (!u.alive || u.level != 7) continue;
            sense_overwrite(u, _g_alllayer_id, ln ? lsum / ln / STD_SET(ALL_LAYERS) : 0.0f, gen);
        }
    }
    // [pre] 空间坐标识别由 duy/one_gen.duy SENSE 组件承担（prim_phase pre_rules·seg_call 宿主）
    // ⚠ 此处不得再直接调用：pre 段组件已执行一次，双跑会多耗一轮 RngOwnerGuard 单位流
    //   并使记忆 hits 翻倍——抽取子块时必须同步移除原位调用（ADV_MAINT 同型约束）
    g_phase.lap(3);
    // Mem 的 has_run/run_cost/run_gain/run_kind 字段与序列化保留（快照兼容）·重新设计待办
    for (auto& u : world) { u.act_shares = 0; u.act_conflicts = 0; }
    g_phase.lap(4);
    // post 并行：成本四连 + 快乐供能——单位独立·无 frand·零漂移段
    // 知识维护/记忆代谢/痛苦维护/快乐供能（单位间顺序无关）
    parallel_for_units((int)world.size(), POST_THREADS, [&](int _i, int) {
        Unit& u = world[_i];
        RngOwnerGuard _og(u);   // 单位流所有者（任务边界）
        if (!u.alive) return;
        float mc = (float)(u.mem.size() + u.world_mem.size()) * STD_MUL(MEM_MAINT_RATE);   // 记忆代谢成本
        energy_spend(u, mc);
        float pc = 0.0f;   // 痛苦维护成本（well 也扣）
        for (auto& m : u.mem) if (m.val < 0) pc += -m.weight(gen);
        if (pc > STD_CMP(PAIN_DOOR)) energy_spend(u, pc * STD_MUL(PAIN_COST));
    });
    g_phase.lap(5);
    g_phase3.begin();
    // [post] 养分管道（血液模型）由 duy/one_gen.duy MECH_PIPE 组件实现（功能级 .duy 化·rules_apply per_gen 执行）
    // g_phase3.lap(0) 不使用（MECH_PIPE 由 .duy 侧执行）
    std::unordered_map<uint32_t, Unit*> umap;
    {   // 分层格重建：计数排序两遍填格（一遍计数 → 前缀和 → 二遍填 cells）——O(N+槽) 零哈希
        int cnt[GRID_N][GRID_N][8] = {};
        for (auto& u : world) {
            if (!u.alive) continue;
            int gx = (int)(u.x / SENSE_RANGE), gy = (int)(u.y / SENSE_RANGE);
            if (gx < 0 || gx >= GRID_N || gy < 0 || gy >= GRID_N || u.level < 0 || u.level > 7) continue;
            cnt[gx][gy][u.level]++;
            umap[u.key_id] = &u;
        }
        GridSpan span[GRID_N][GRID_N][8];
        int run = 0;
        for (int gx = 0; gx < GRID_N; gx++)
            for (int gy = 0; gy < GRID_N; gy++)
                for (int lv = 0; lv < 8; lv++) {
                    span[gx][gy][lv] = {run, run + cnt[gx][gy][lv]};
                    run += cnt[gx][gy][lv];
                }
        g_grid_cells.resize(run);
        int fill[GRID_N][GRID_N][8] = {};
        for (auto& u : world) {
            if (!u.alive) continue;
            int gx = (int)(u.x / SENSE_RANGE), gy = (int)(u.y / SENSE_RANGE);
            if (gx < 0 || gx >= GRID_N || gy < 0 || gy >= GRID_N || u.level < 0 || u.level > 7) continue;
            g_grid_cells[span[gx][gy][u.level].start + fill[gx][gy][u.level]++] = &u;
        }
        for (int gx = 0; gx < GRID_N; gx++)
            for (int gy = 0; gy < GRID_N; gy++)
                for (int lv = 0; lv < 8; lv++) g_grid_span[gx][gy][lv] = span[gx][gy][lv];
    }
    // EVENT_SIM 循环（时间桶化·priority_queue → 101 时间桶·O(1) 调度）
    // 设计：槽=(int)t·桶内按 (t,seq) 排序等价于优先队列语义（单线程下零行为漂移）·级联+1/自发+2 恒落未来槽
    // 齿轮模型：桶=齿·屏障=棘轮（槽间单向·t>=100 不处理·代末 fmod 折回）
    g_phase3.lap(1);
    g_phase3.done();
    g_phase.lap(6);
    // 链式原则：因果即顺序——级联事件的前驱天然可知·pred 编码因果链·软屏障/链分组基于此
    struct Ev { float t; int seq; Unit* u; int pred; };   // pred=-1 无前驱（初始/自发/随机级联）
    std::array<std::vector<Ev>, TIME_PER_GEN + 1> buckets;   // 槽 0..100
    int seq = 0;
    std::vector<Unit*> others_all;
    for (auto& u : world) if (u.alive) others_all.push_back(&u);
    auto bucket_push = [&](float t, Unit* u, int pred = -1) {
        int slot = (int)t;
        if (slot > TIME_PER_GEN) slot = TIME_PER_GEN;
        if (slot < 0) slot = 0;
        buckets[slot].push_back({t, seq++, u, pred});
    };
    // 链式步 1 统计（诊断）：级联分布——跨时刻/同桶（决定软屏障收益）·诊断块打印（累计值）
    static long long _ch_cascade = 0, _ch_same_slot = 0, _ch_cross = 0;
    auto _chain_report = [&](int gen_now) {
        if (_ch_cascade > 0)
            fprintf(stderr, "[chain] gen=%d cascade=%lld same_slot=%.1f%% cross=%.1f%%\n",
                gen_now, _ch_cascade, 100.0 * _ch_same_slot / _ch_cascade, 100.0 * _ch_cross / _ch_cascade);
    };
    for (auto& u : world) if (u.alive && u.level != LV_LA) bucket_push(u.next_time, &u);   // LA 不进交互事件桶（走独立路径）
    // tls_stats/pend 代级持久 + 桶尾 clear：每桶复用容器，避免逐桶分配——
    std::vector<std::vector<Ev>> pend((size_t)EVENT_SIM_THREADS);
    std::vector<StatsMap> tls_stats((size_t)EVENT_SIM_THREADS);
    for (int slot = 0; slot <= TIME_PER_GEN; slot++) {
        auto& b = buckets[slot];
        if (b.empty()) continue;
        std::sort(b.begin(), b.end(), [](const Ev& x, const Ev& y) { return x.t < y.t || (x.t == y.t && x.seq < y.seq); });
        // 桶内事件并行：
        // perceive 无锁（分层格只读·位置无并发写·v->energy 读旧值无害）·锁集合 u+seen 按 key 升序（防死锁）·去重检查在锁内
        // 级联/自发入线程局部 pend·桶边界主线程刷入（vector 并发 push 不安全）·seq 在刷入时分配（bucket_push）
        // 统计口径验收：同刻多前驱的重复事件（next_time 竞争）可能多处理一次·行为统计口径内一致
        parallel_for_units((int)b.size(), EVENT_SIM_THREADS, [&](int _i, int _tid) {
            cooc_note_tid(_tid);   // worker 槽登记（cooc_code_note 的 per-线程缓冲路由）
            Ev ev = b[_i];
            float t = ev.t; Unit* u = ev.u;
            if (t >= TIME_PER_GEN) return;   // 越代事件不处理（代末 fmod 折回）
            RngOwnerGuard _og(*u);   // 单位流所有者（桶内任务·级联/自发/act 随机归 u）
            // 两阶段锁：阶段 1 锁 u 片 → perceive（u.relations 竞争安全）→ 释放
// 全局片序锁（u+op·去重·防死锁）→ 重查（u 可能被他人改）→ act 链 → 级联/自发入 pend
            std::vector<Unit*> seen;
            {
                std::unique_lock<std::mutex> lk0(g_unit_lk[u->key_id % UNIT_LK_N]);
                if (!u->alive || u->next_time != t) return;
                seen = perceive(*u, world, gen);
            }
            if (!others_all.empty() && frand() < STD_CMP(DISC_CROSS_P)) {
                for (int _try = 0; _try < 8; _try++) {   // 级联：随机调用也限层级
                    Unit* _op = others_all[firand(0, (int)others_all.size() - 1)];
                    bool _lok = level_call_ok(u->level, _op->level);
                    if (_lok) {
                        seen.push_back(_op);
                        // [cross] 随机级联跨格统计（随机挑·跨格概率高·域方案的关键数据）
                        _cr_total_cascade++;
                        if ((int)(_op->x / SENSE_RANGE) != (int)(u->x / SENSE_RANGE) || (int)(_op->y / SENSE_RANGE) != (int)(u->y / SENSE_RANGE)) _cr_cross_cascade++;
                        break;
                    }
                }
            }
// 全局锁序（u + seen 的**片号**·升序·去重——key_id 增长超片数后 key 序≠片序·必须按片排序防死锁）
            // ensemble 写走 suppress 分支 try_lock 按需（见 act）——锁集为 u+seen
            std::vector<uint32_t> slices;
            slices.reserve(seen.size() + 1);
            slices.push_back(u->key_id % UNIT_LK_N);
            for (Unit* op : seen) slices.push_back(op->key_id % UNIT_LK_N);
            std::sort(slices.begin(), slices.end());
            slices.erase(std::unique(slices.begin(), slices.end()), slices.end());
            std::vector<std::unique_lock<std::mutex>> lks;
            lks.reserve(slices.size());
            for (uint32_t s : slices) lks.emplace_back(g_unit_lk[s]);   // 按片升序拿·无死锁
            if (!u->alive || u->next_time != t) return;   // 重查（阶段 1→2 之间 u 可能被他人处理）
            for (Unit* op : seen) {
                act(*u, op, umap, tls_stats[_tid], wi);
                if (!u->alive) break;
                if (op->alive && op->next_time > t + SYNAPSE_DELAY) {
                    op->next_time = t + SYNAPSE_DELAY;   // 锁内置位（片锁已持·原子语义）
                    // 链式步 1：级联记录 pred = 当前事件 seq（因果链指针·零行为改变）
                    // 统计：同桶（(int)op->next_time == (int)t）罕见·跨时刻为主
                    _ch_cascade++;
                    if ((int)op->next_time == (int)t) _ch_same_slot++; else _ch_cross++;
                    pend[_tid].push_back({op->next_time, 0, op, ev.seq});   // seq 刷入时分配·pred=ev.seq
                }
            }
            if (u->alive && frand() < STD_CMP(SPONTANEOUS_RATE)) {
                float base = STD_SET(SPON_BASE) - u->metab * STD_MUL(SPON_METAB);
                float iv = std::max(STD_MAX(SPON_MIN), base * (STD_MUL(SPON_JITTER_BASE) + frand() * STD_MUL(SPON_JITTER_RANGE)));
                u->next_time = t + iv;
                pend[_tid].push_back({u->next_time, 0, u, -1});   // 自发无前驱
            }
        });
        // 桶边界刷入（主线程·seq 分配）
        for (auto& pv : pend) for (auto& pe : pv) bucket_push(pe.t, pe.u);
        // tls stats 合并（one_gen 的 stats 引用）
        for (auto& m : tls_stats) for (auto& kv : m) stats[kv.first] += kv.second;
        for (auto& pv : pend) pv.clear();   // 持久 pend 桶尾清（刷入/合并后·下桶复用）
        for (auto& m : tls_stats) m.clear();   // 持久 tls_stats 桶尾清（合并后·下桶复用）
    }
    if (diag_emit_ok()) {   // 诊断行时间节流（60 秒）
        _chain_report(gen);   // 链式步 1 统计
        long long _seen_n = _cr_total_seen.load(), _casc_n = _cr_total_cascade.load();   // 原子先 load 再入 printf（atomic 不可值拷）
        if (_seen_n > 0 || _casc_n > 0)
            fprintf(stderr, "[cross] seen_cross=%.1f%% cascade_cross=%.1f%% (seen=%lld cascade=%lld)\n",
                _seen_n ? 100.0 * _cr_cross_seen.load() / _seen_n : 0.0,
                _casc_n ? 100.0 * _cr_cross_cascade.load() / _casc_n : 0.0,
                _seen_n, _casc_n);   // 空间域屏障决策数据
    }
    for (auto& u : world) if (u.alive) u.next_time = std::fmod(u.next_time, (float)TIME_PER_GEN);
    // 并行：自我模型 + 匮乏代价 + 内省（单位独立·frand per-thread·remember 预驻留+分片锁）
    // 计数用每线程槽数组合并（thread_local 主线程读不到）——整数计数（se_n/self_refs）留 tid 槽（加法可交换·与线程数无关）；
    // 浮点和（se_sum）走 per-unit 槽 + 主线程按单位下标序归并（线程数无关·位级对齐 threads=1 串行）
    std::vector<long long> self_refs_cnt((size_t)POST_THREADS, 0);
    g_phase.lap(7);
    // 同 mech_forage 的 `_contrib` 模式：段内写 per-unit 槽·段后主线程按单位下标序归并（与串行逐位一致）
    std::vector<double> se_sum_per_unit(world.size(), 0.0);
    std::vector<int> se_n_cnt((size_t)POST_THREADS, 0);
    parallel_for_units((int)world.size(), POST_THREADS, [&](int _i, int _tid) {
        Unit& u = world[_i];
        RngOwnerGuard _og(u);   // 单位流所有者（任务边界）
        if (!u.alive || u.level == LV_LA) return;   // LA 不走生态自我模型/内省（壳的自我状态由 act_la 发布·防 activation 被回写污染 wi.macro）
        if (u.level >= 5 || u.tier == "advanced") {   // 自我模型（lv5+/advanced）
            float sp = setpoint_of(u.level);
            float res = std::min(1.0f, u.energy / sp);
            float err = res - u.self_pred;
            float slr = STD_ADD(SELF_LR);   // 自我模型学习率
            u.self_pred = std::max(0.0f, std::min(1.0f, step_toward(u.self_pred, res, slr)));
            u.self_err += std::abs(err);
            se_sum_per_unit[(size_t)_i] += std::abs(err); se_n_cnt[(size_t)_tid]++;
        }
        if (u.energy < u.metab) {   // 匮乏代价
            u.spine *= STD_MUL(STARVE_SPINE_DECAY);
            if (frand() < STD_CMP(STARVE_FORGET_P) && !u.world_mem.empty()) {
                auto& _m = u.world_mem[firand(0, (int)u.world_mem.size() - 1)];
                _m.scale_val(STD_MUL(STARVE_MEM_FADE));   // 饥荒记忆淡忘（线性缩放 ⇒ 权重缓存同步等比）
            }
        }
        if (u.level >= 5 || u.tier == "advanced") {   // 内省
            // 内省：能量充足时按概率触发
            if (u.energy > u.metab * STD_MUL(INTROSPECT_ENERGY_MULT) && frand() < STD_CMP(INTROSPECT_RATE)) {
                u.activation = 1.0f; u.fired = true;
                recall_id(u, u.key_id, "", gen);
                energy_spend(u, u.metab * STD_MUL(INTROSPECT_COST_MULT));
                self_refs_cnt[(size_t)_tid]++;
            }
        }
    });
    double _se_sum = 0; int _se_n = 0; long long _sr = 0;
    for (size_t _ui = 0; _ui < world.size(); _ui++) _se_sum += se_sum_per_unit[_ui];   // 单位序归并（未参与单位留 0.0·加零不改变值）
    for (int t = 0; t < POST_THREADS; t++) { _se_n += se_n_cnt[(size_t)t]; _sr += self_refs_cnt[(size_t)t]; }   // 整数计数·加法可交换
    stats["self_err_mean"] = _se_n ? _se_sum / _se_n : 0.0f;
    stats["self_refs"] = stats["self_refs"] + (double)_sr;
    // 自我概念「我」走内省事件沉淀（与其他概念同级·不设无条件 rate）
    // 记忆蒸馏触发：持有 text 记忆的单位逐层拆解·残段传低一级
    for (auto& u : world) {
        if (!u.alive || u.energy < u.metab * STD_MUL(INTROSPECT_ENERGY_MULT)) continue;
        for (auto& m : u.world_mem) {
            if (m.type != "text" || m.text.empty()) continue;
            if (m.text.compare(0, 5, "EXPR:") == 0 || m.text.compare(0, 5, "PRIM:") == 0 || m.text.compare(0, 5, "RULE:") == 0) continue;
            // 豁免蒸馏：EXPR 由 EXEC_MEM 执行通道消化·PRIM:/RULE: 为引擎自写设计载荷（WRITE_PRIM/WRITE_RULE 消费）——清空即自写断粮
            if (u.level > 1) {
                // 残段传低一级单位（同 world 随机）
                std::vector<Unit*> lo;
                for (auto& v : world) if (v.alive && v.level == u.level - 1) lo.push_back(&v);
                if (!lo.empty()) {
                    Unit* t = lo[firand(0, (int)lo.size() - 1)];
                    int cap = cap_of(WM_CAP_BASE, WM_CAP_PER_LEVEL, t->level, t->tier == "advanced");
                    if ((int)t->world_mem.size() < cap) {
                        Mem m2; m2.type = "text"; m2.who = 0; m2.val = m.val; m2.gen = gen; m2.decay = STD_MUL(TEXT_DECAY); m2.text = m.text;
                        wmem_add(*t, m2, gen, false, false);   // who=0（无标签残段）不进索引·与判据一致
                    }
                }
                if (distill_log_ok()) fprintf(stderr, "[distill] %s L%d -> L%d remain[%d]\n", u.name.c_str(), u.level, u.level - 1, (int)m.text.size());
                m.text = MemText();   // 断链（共享句柄不就地清空——残段已传低级单位·其余持有者不受影响）
            } else if (!m.text.empty() && u.level <= 1) {
                m.decay = STD_MUL(RESIDUE_DECAY);   // L1 残渣快速遗忘（细节丢弃·语义已提炼）
            }
        }
    }
    // 基础神经元提炼记忆入库：个体知识按对象聚合→集体库——归因/共现收集不在此段（残段传递保留·记忆代谢）
    {
        std::vector<double> d_cnt((size_t)POST_THREADS, 0.0);
        parallel_for_units((int)world.size(), POST_THREADS, [&](int _i, int _tid) {
            Unit& u = world[_i];
            RngOwnerGuard _og(u);   // 单位流所有者（任务边界）
            if (!u.alive || u.tier == "advanced" || u.level >= 5) return;
            if (frand() >= STD_CMP(DISTILL_RATE)) return;
            d_cnt[(size_t)_tid] += 1;
        });
        for (int t = 0; t < POST_THREADS; t++) stats["distills"] = stats["distills"] + d_cnt[(size_t)t];
    }
    {   // 共享池每代合并发布
    // 共现衰减：cooc 只增不减——每代衰减收敛为近期共现能量
    g_phase.lap(8);
    cooc_decay(g_cooc);          // 概念共现表（当前无写入方·衰减空转·表恒空）
    cooc_decay(g_cooc_code);     // 代码线（同一衰减口径·一份逻辑两张表）
    }   // 维护块结束
    sig_induct_once(gen);   // 认知层归纳（只读共现·不作用到引擎）
    g_phase.lap(9);
    tail_maintenance(world, gen, stats);   // 尾段（⚠ 必须在当前 phase 位置直接调用：输入横跨中间段产出（cooc 衰减/la activation），提前到 one_gen 开头会产生时序滞后偏差·导致生态规模骤降（units 4900→601））

    // 生存威胁（规则表驱动·brain_rules.json）
    g_phase.lap(10);
    rules_apply(world, gen, wi);
    g_phase.lap(11);
    // [post] 采集由 duy/one_gen.duy FORAGE 组件执行（seg_call 宿主·per_gen 规则 one_gen_forage
    // 在 rules_apply 尾部 per_gen 执行点运行——编排进 .duy 计算留宿主）
    g_phase.lap(12);
    g_phase.done();
    double pe_sum = stats["pred_err_sum"], pe_n = std::max(1.0, stats["pred_checks"]);
    stats["pred_err_mean"] = pe_sum / pe_n;
    float pw_sum = 0; int pw_n = 0;
    for (auto& u : world) if (u.alive && u.level > 0) { pw_sum += u.pred_w; pw_n++; }
    stats["pred_w_mean"] = pw_n ? pw_sum / pw_n : 0.0f;
}

// LA 保底（生成与初始化绑定）
// 语义：无存活 lv7 时强制产生一个（唯一永续·顶端代理人）——启动初始化与每代繁殖段同源调用
// 幂等：已有存活 LA 则不动·返回是否新生
bool ensure_la(std::vector<Unit>& world, int gen) {
    for (auto& u : world) if (u.alive && u.level == 7) return false;
    Unit u7 = make_unit("G" + std::to_string(gen) + "_L7", 0, gen);   // 名内不用 - （求值词法把 -数切成减法·$unit_name 会恒等于 -数）
    u7.pow = (float)firand(1024, 2047);   // L7 带
    u7.level = pow_to_level(u7.pow);
    world.push_back(std::move(u7));
    fprintf(stderr, "[l7] LA ensured at gen %d\n", gen);
    return true;
}

// 神经发生
// 分裂标记初始化（未设时置为当前 pow）——并行规划 / 串行两条路径共用
static inline void ensure_split_mark(Unit* up) { if (up->mark <= 0.0f) up->mark = up->pow; }
std::vector<Unit> neurogenesis(std::vector<Unit>& world, int /*target_n*/, int gen, int cap) {
    apply_params();   // 每代重建（支持运行时 set 改基因）
    for (auto& u : world) {
        if (u.alive) {
            u.age += 1;
            if (u.level != 7 && u.age >= u.lifespan) { u.alive = false; }
        }
    }
    // 存活压力走饿死/养分管道（非修剪机制）
    std::vector<Unit*> pool;
    for (auto& u : world) if (u.alive && u.level != LV_LA) pool.push_back(&u);   // LA 不进繁殖池
    if (pool.empty()) return world;
    // 繁殖配额制：**动态名额 = 该层容量配额 − 当前存活数**，出生前先算、出生数不得越过
    //   ⇒ 超限几乎不发生 ⇒ 末端裁剪退化为兜底。
    //   死亡压力仍来自自然寿命（age >= lifespan）与饿死 / 养分管道（非修剪机制·见下注释）。
    // 分层名额（与末端裁剪同公式：capk = cap * CAP_RATIO[k] / ratio_sum）
    int _ratio_sum = 0; for (int k = 0; k < 7; k++) _ratio_sum += CAP_RATIO[k];
    int _lvcnt[7] = {0,0,0,0,0,0,0}, _headk[7];
    for (auto& u : world) if (u.alive && u.level != LV_LA) { int k = u.level; if (k < 0) k = 0; if (k > 6) k = 6; _lvcnt[k]++; }
    for (int k = 0; k < 7; k++) {
        _headk[k] = cap * CAP_RATIO[k] / _ratio_sum - _lvcnt[k];   // 该层剩余名额
        if (_headk[k] < 0) _headk[k] = 0;
    }
    // 子代落层：与 _make_child 的 level 判定同源（CHILD_MODE=1 遗传减半 pow；否则 L0 起步）
    auto _child_level = [&](Unit* up) -> int {
        if (CHILD_MODE == 1) { int lv = std::min(pow_to_level(up->pow / STD_MUL(REPRO_POW_HALF)), 6); return lv < 0 ? 0 : (lv > 6 ? 6 : lv); }
        return 0;
    };
    std::vector<Unit> children;
    children.reserve(pool.size());
    // 子代构造核心（串行/并行共用·随机经 owner 路由归 parent 流·并行任务独占 parent）
    auto _make_child = [&](Unit* up, int kid_seq, uint32_t kid_pre_id) -> Unit {
        Unit c = make_unit("G" + std::to_string(gen) + "_" + std::to_string(kid_seq), up->world, gen, kid_pre_id);   // 名内不用 - （同上·词法安全）
        // 子代从 L0 起步（生发层式）——不继承分裂者的 pow/层
        if (CHILD_MODE == 1) { c.pow = up->pow / STD_MUL(REPRO_POW_HALF); c.level = std::min(pow_to_level(c.pow), 6); }
        else { c.pow = (float)firand(INIT_POW_LO, INIT_POW_HI); c.level = 0; }
        c.mark = c.pow;
        for (int i = 0; i < 6; i++) c.weights[i] = std::max(STD_MAX(W_CLAMP_LO), std::min(STD_MIN(W_CLAMP_HI), up->weights[i] + (frand() - 0.5f) * STD_MUL(REPRO_W_NOISE)));
        c.threshold = up->threshold + (frand() - 0.5f) * STD_MUL(REPRO_NOISE_10);
        c.gain = up->gain + (frand() - 0.5f) * STD_MUL(REPRO_NOISE_10);
        c.metab = up->metab + (frand() - 0.5f) * STD_MUL(REPRO_METAB_NOISE);
        c.tier = up->tier;
        if (frand() < STD_CMP(TIER_FLIP_P)) c.tier = (c.tier == "advanced") ? "basic" : "advanced";
        // val_bias 不遗传、不翻转：子代保持 0
        float inh = std::min(1.0f, c.level / STD_SET(INHERIT_FULL_LEVEL));
        const std::vector<Mem>* src = &up->mem;
        std::vector<Mem> sel, rest;
        for (auto& m : *src) {
            if (m.type == "self" && (c.level >= 5 || c.tier == "advanced")) sel.push_back(m);
            else if (m.type != "self") rest.push_back(m);
        }
        if (c.level != 6 && (int)rest.size() > (int)STD_CMP(INHERIT_MEM_MAX)) rest.erase(rest.begin(), rest.end() - (int)STD_CMP(INHERIT_MEM_MAX));
        c.mem.clear();
        c.mem.reserve(sel.size() + rest.size() + 1);
        for (auto& m : sel) { Mem mm; mm.type = "self"; mm.who = c.key_id; mm.val = 1.0f; mm.gen = gen; mm.decay = m.decay; mm.log_decay = std::log(m.decay); c.mem.push_back(mm); }
        for (auto& m : rest) { Mem mm; mm.type = m.type; mm.who = m.who; mm.val = m.val * inh; mm.gen = gen; mm.decay = m.decay; mm.log_decay = std::log(m.decay); c.mem.push_back(mm); }
        if (sel.empty() && (c.level >= 5 || c.tier == "advanced")) {
            Mem mm; mm.type = "self"; mm.who = c.key_id; mm.val = 1.0f; mm.gen = gen; mm.decay = 1.0f; mm.log_decay = 0.0f;
            c.mem.insert(c.mem.begin(), mm);
        }
        c.plasticity = std::max(STD_MAX(PLAST_FLOOR), std::min(STD_MIN(PLAST_CAP), up->plasticity + (frand() - 0.5f) * STD_MUL(REPRO_PLAST_NOISE)));
        c.world_mem.clear();
        const std::vector<Mem>& wsrc = up->world_mem;
        c.world_mem.reserve(wsrc.size());
        for (auto& m : wsrc) {
            Mem mm; mm.type = m.type;
            mm.who = (m.type == "self") ? c.key_id : m.who;
            mm.val = (m.type == "self") ? m.val : m.val * inh;
            mm.gen = gen; mm.decay = m.decay; mm.log_decay = std::log(m.decay);
            mm.has_run = m.has_run; mm.run_cost = m.run_cost; mm.run_gain = m.run_gain; mm.run_kind = m.run_kind;
            mm.text = m.text;   // 长文本记忆随继承复制（text 载体）
            // L4 生态自变异：繁殖继承代码记忆时
            // 按概率结构化变异（子≠父·代际变异通道·树级语法合法·失败零副作用）。
            if (mm.type == "text" && mm.text.rfind("EXPR:", 0) == 0 && frand() < g_l4_rate_breed) {
                std::string _out;
                if (l4_mutate_text(mm.text, _out, gen)) mm.text = _out;   // 变异产物继承 who/decay（安全标签/可死性不变）
            }
            c.world_mem.push_back(mm);
        }
        for (auto& m : c.mem) c.relations[m.who] = c.relations[m.who] + m.val;
        rebuild_unit_index(c);   // 索引重建（继承后）
        return c;
    };
    if (g_rng_unit_mode && g_breed_parallel) {
        // 主线程：规划（q/n_child·parent 流 frac 先于构造消费·与串行同 parent 流内序一致）+ 子代名预 intern（槽位序 = 串行 intern 序）
        struct _Plan { Unit* up; int n_child; int slot; };
        std::vector<_Plan> _plans;
        _plans.reserve(pool.size());
        int _slot = 0;
        for (auto* up : pool) {
            RngOwnerGuard _og(*up);
            if (SPLIT_SRC == 1 && up->level != 0) { _plans.push_back({up, 0, -1}); continue; }
            ensure_split_mark(up);
            if (!(up->pow >= up->mark * SPLIT_TRIGGER)) { _plans.push_back({up, 0, -1}); continue; }
            up->mark = up->pow;
            int _ck = _child_level(up);
            int n_child = 0;
            if (_headk[_ck] > 0) { n_child = 1; _headk[_ck]--; }   // 该层名额耗尽 ⇒ 本 parent 不生（RNG 序列不变）
            _plans.push_back({up, n_child, _slot});
            _slot += n_child;
        }
        children.resize((size_t)_slot);
        std::vector<uint32_t> _kid_ids((size_t)_slot);
        // 预 intern 子代 key（与 make_unit 的 key 完全同形 = world:name——否则 key_id 指向错误词·self 记忆 who 错乱·快照/生态分叉）
        for (size_t _pi2 = 0; _pi2 < _plans.size(); _pi2++) {
            _Plan& _pl2 = _plans[_pi2];
            for (int ci = 0; ci < _pl2.n_child; ci++) {
                int gs = _pl2.slot + ci;
                _kid_ids[(size_t)gs] = intern(std::to_string(_pl2.up->world) + ":G" + std::to_string(gen) + "_" + std::to_string(gs));   // 同形用 _ （词法安全·与 make_unit 一致）
            }
        }
        std::vector<int> _pt;
        for (size_t _pi = 0; _pi < _plans.size(); _pi++) if (_plans[_pi].n_child > 0) _pt.push_back((int)_pi);
        // （并行）：任务 = 一个 parent 全部子代（parent 流独占·children 槽位互不重叠·零锁写）
        parallel_for_units((int)_pt.size(), EVENT_SIM_THREADS, [&](int _ti, int) {
            _Plan& _pl = _plans[_pt[(size_t)_ti]];
            Unit* up = _pl.up;
            RngOwnerGuard _og(*up);
            for (int ci = 0; ci < _pl.n_child; ci++) {
                int gs = _pl.slot + ci;
                children[(size_t)gs] = _make_child(up, gs, _kid_ids[(size_t)gs]);
            }
        });
    } else {
        // 串行路径（逐位等价基准）
        for (auto* up : pool) {   // 细胞周期式分裂（pow 攒够 TRIGGER 倍就分一个）
            RngOwnerGuard _og(*up);
            if (SPLIT_SRC == 1 && up->level != 0) continue;
            ensure_split_mark(up);
            if (!(up->pow >= up->mark * SPLIT_TRIGGER)) continue;
            up->mark = up->pow;
            int _ck = _child_level(up);
            if (_headk[_ck] <= 0) continue;   // 该层名额耗尽 ⇒ 后续 parent 不生（形态与并行分支一致）
            _headk[_ck]--;
            children.push_back(_make_child(up, (int)children.size(), INVALID_ID));
        }
    }

    std::vector<Unit> pop;
    pop.reserve(world.size() + children.size() + 1);
    for (auto& u : world) pop.push_back(std::move(u));
    for (auto& c : children) pop.push_back(std::move(c));
    // L6 无保底/下限——只能由演化自然产生




    // L7 唯一保底：L7 按规则锁死 1（唯一永续·顶端代理人）——无存活 lv7 时强制产生一个
    // 生成逻辑在 ensure_la（启动初始化同源调用·gen 0 起在场）
    ensure_la(pop, gen);

    // 按层上限比例裁剪（裁「重组最少」的，其次最老）；L7/LA 豁免
    // 兜底性质的裁剪：出生侧已按「动态名额 = 配额 − 存活」限制（见上方 neurogenesis），正常态 over ≤ 0
    //   不会触发；仅在 LA 强制生成 / 异常越界等导致超限时才裁，且只裁 over 个。
    if (cap > 0) {
        int ratio_sum = 0; for (int k = 0; k < 7; k++) ratio_sum += CAP_RATIO[k];
        std::vector<std::vector<Unit*>> lv(7);
        for (auto& u : pop) if (u.alive && u.level != LV_LA) { int k = u.level; if (k < 0) k = 0; if (k > 6) k = 6; lv[k].push_back(&u); }
        for (int k = 0; k < 7; k++) {
            int capk = cap * CAP_RATIO[k] / ratio_sum;
            int over = (int)lv[k].size() - capk;
            if (over > 0) {
                if (CULL_MODE == 1) std::sort(lv[k].begin(), lv[k].end(), [](Unit* a, Unit* b) { return a->age > b->age; });
                else std::sort(lv[k].begin(), lv[k].end(), [](Unit* a, Unit* b) {
                    if (a->restructures != b->restructures) return a->restructures < b->restructures;
                    return a->age > b->age;
                });
                for (int i = 0; i < over; i++) lv[k][i]->alive = false;
            }
        }
    }
    // dead 单位每代清理（防 wells 豁免堆积）
    pop.erase(std::remove_if(pop.begin(), pop.end(), [](const Unit& u) { return !u.alive; }), pop.end());
    return pop;
}

// ── 表达式词法（中缀 → RPN）──
// Tok.num 用 double——常量在 parse 期不截断；float 求值窄化 = IEEE 正确舍入（位级不变）。
// 可调用函数 = 验算库里已 verified 的公式（启动快照）：启动装载一次、运行中不变
// ⇒ 解析缓存（expr_toks_cached）不必失效，主循环也不会边跑边改函数表。
// （函数表 g_expr_funcs/func_find/funcs_clear/add/all 在 expr_core.h——求值语义唯一真源）
// parse_expr 词法亦在 expr_core.h（inline 单源·含 RPN 操作数平衡校验）

// 表达式文本 → Tok 解析缓存（共用助手·thread_local 零锁）：同文本解析结果唯一·命中跳过解析
// 返回节点指针（unordered_map 节点式·rehash 后仍有效）；解析失败返回 nullptr（失败不缓存）
// 不变式：调用方持有的指针在下次 _etc.clear()（超容量）后失效——求值路径不会重入使用方，故安全
const std::vector<Tok>* expr_toks_cached(const std::string& text) {
    static thread_local std::unordered_map<std::string, std::vector<Tok>> _etc;
    if ((int)_etc.size() > (int)STD_CMP(EXPR_CACHE_MAX)) _etc.clear();   // 容量上限：代码变异持续产生新文本·防无界增长
    auto it = _etc.find(text);
    if (it != _etc.end()) return &it->second;
    std::vector<Tok> toks;
    if (!parse_expr(text.substr(5), toks)) return nullptr;
    return &_etc.emplace(text, std::move(toks)).first->second;
}

// 可调用函数表登记/清空/遍历在 expr_core.h（inline 单源）——此处只留词法解析步
void funcs_parse() {
    for (auto& g : g_expr_funcs) parse_expr(g.render, g.toks);
}



// ── 文件读取（白名单小文件与数据大文件共用）──
// 读整个文件到字符串（读失败 = false·空文件 = 空串）——外部代码库抓取 / 进食文件共用
// cap > 0 = 大小上限（白名单配置文件用）；cap = 0 = 不限（数据文件用）
// 返回 true = 读到（空文件 out 为空）；why = "no" / "too-large" / "short-read"（调用方按需记日志）
bool read_file_capped(const std::string& path, std::string& out, size_t cap, std::string* why_out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { if (why_out) *why_out = "no"; return false; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz > 0 && cap != 0 && (size_t)sz > cap) { fclose(f); if (why_out) *why_out = "too-large"; return false; }
    out.assign((size_t)(sz > 0 ? sz : 0), '\0');
    if (sz > 0) {
        size_t rd = fread(&out[0], 1, (size_t)sz, f);
        fclose(f);
        if (rd != (size_t)sz) { if (why_out) *why_out = "short-read"; return false; }
    } else fclose(f);
    return true;
}
bool read_file_all(const std::string& path, std::string& out) {
    std::string why;
    return read_file_capped(path, out, 0, &why);
}

// ── 原子写（tmp + rename·落盘中断不留截断档）──
bool atomic_write_path(const std::string& path, const std::string& content) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) { fprintf(stderr, "[mem] %s tmp open failed\n", path.c_str()); return false; }
    fwrite(content.data(), 1, content.size(), f);
    fclose(f);
    remove(path.c_str());
    if (rename(tmp.c_str(), path.c_str()) != 0) { fprintf(stderr, "[mem] %s rename failed\n", path.c_str()); return false; }
    return true;
}
