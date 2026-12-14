// brain_mech.cpp - 机制块：one_gen 内高频改动区（有独立语义的功能段 = 机制 → 迁出）
// 判定原则：有独立语义的功能段 = 机制 → 迁出；统计/调度/记忆核心 = 稳定 → 不动
// 机制注册规范：每机制一个函数 · 注册进下方机制登记表 · one_gen 按原位调用
//   新机制 = 新增函数 + 登记表加一行 + one_gen 加一行调用（机制表驱动·不碰 one_gen 逻辑）
// 机制登记表（5 块）：
//   [pre]  mech_inject            注入段（外部注入：记忆/文本/效应）
//   [pre]  mech_coord_sense       空间坐标识别（L3+ 感知 + L5 知识化沉淀）
//   [post] mech_pipe              养分管道（血液模型：世界注入 + 按网络复杂度+耦合分配）
//   [post] mech_forage            采集（概念驱动·词表 drink 效率）
#include "brain_core.h"
#include <windows.h>   // _now_s：GetTickCount64

// 前向声明：世界 IO 域（定义在本文件后部·load_code_lib/world_io_pass 先用到）
static int collect_expr_lines(const std::string& text);
static void feed_eat_file(std::vector<Unit>& world, int gen, StatsMap& stats);
static void feed_eat_url_targets(int gen);
static void probe_refresh_once(int gen);
static void feed_eat_link_memories(std::vector<Unit>& world, int gen);

static inline void pipe_add(Unit&, float v) {
    g_pipe += v;   // 掩码清理：全局池为唯一路径
}

// [pre] 概念清理
size_t mech_mem_del_if(std::vector<Unit>& world, const std::string& prefix, float max_len) {
    // 条件删除记忆（骨架演化通路宿主）：概念名以 prefix 开头且文本字节长 > max_len 的条目删除——
    // erase + rebuild_unit_index 成对纪律内建（P1 旁路禁令·.duy 层不直接摸容器）·adv 库同判删
    size_t n_del = 0;
    auto _bad = [&](uint32_t who) {
        if (who >= g_rev.size()) return false;
        const std::string& _w = g_rev[who];
        return _w.rfind(prefix, 0) == 0 && _w.size() > (size_t)max_len;
    };
    n_del += adv_lib_erase_if([&](const AdvEntry& e) { return _bad(e.who); });
    for (auto& u : world) {
        size_t _n0 = n_del;   // 增量判据：用本单位删除前后的增量判断，避免跨单位累计量导致任一单位删过、其后全员每代全量重建
        auto _er1 = std::remove_if(u.world_mem.begin(), u.world_mem.end(), [&](const Mem& m) { return _bad(m.who); });
        n_del += (size_t)(u.world_mem.end() - _er1);
        u.world_mem.erase(_er1, u.world_mem.end());
        auto _er2 = std::remove_if(u.mem.begin(), u.mem.end(), [&](const Mem& m) { return _bad(m.who); });
        n_del += (size_t)(u.mem.end() - _er2);
        u.mem.erase(_er2, u.mem.end());
        if (n_del > _n0) rebuild_unit_index(u);   // 成对纪律（本单位有删才重建）
    }
    return n_del;
}


// [pre] 注入段（定向注入）
// 外部代码抓取：引擎主动抓取外部文本中的神经元代码
// 进食域（代码即食物：世界代码池· 自收容区归位）
std::vector<std::string> g_code_pool;   // 代码食物池（EXPR 片段· 实验）
std::unordered_set<std::string> g_code_pool_fixed;   // 固定文本来源集（排除判据锚·真源 brain_core.h）

// 外部文本（brain_saves/code_lib.txt·如从论文/文章提取的代码）→ 世界代码池 g_code_pool
// → 单位采集时「吃代码」（水平基因转移：环境 DNA 既当养分又当信息）——引擎用手抓取外部代码
void load_code_lib(const std::string& path) {
    std::string buf;
    if (!read_file_all(path, buf)) { fprintf(stderr, "[codelib] no %s - 外部代码库空\n", path.c_str()); return; }
    int n = collect_expr_lines(buf);

    fprintf(stderr, "[codelib] loaded %d fragments from %s (pool=%d)\n", n, path.c_str(), (int)g_code_pool.size());
}

void mech_inject(std::vector<Unit>& world, int gen, WorldInfo& wi, const std::map<int, Inject>& injects) {
    auto it_inj = injects.find(gen);
    if (it_inj != injects.end()) {
        const Inject& inj = it_inj->second;
#ifdef BRAIN_DBG
        fprintf(stderr, "[DBG] inject gen=%d has_mem=%d mtype=[%s] mwho=[%s]\n", gen, (int)inj.has_memory, inj.mtype.c_str(), inj.mwho.c_str());
#endif
        if (inj.effect_shortage >= 0) wi.shortage = inj.effect_shortage;
        if (inj.has_memory) {
            for (auto& u : world)
                if (u.alive && (inj.level < 0 || u.level == inj.level))
                    remember(u, inj.mtype, inj.mwho, inj.mval, inj.mdecay, false, 0, 0, "", 0.0f, gen, wi);   // mood=0：无情感词典（中性·词表/记忆库供给后由供给方算）
        }
        if (!inj.text.empty() && inj.type == "text") {
            if (inj.text.rfind("EXPR:", 0) == 0) {
                g_code_pool.push_back(inj.text.substr(5));   // 代码即食物：EXPR 片段入世界代码池
                g_code_pool_fixed.insert(inj.text.substr(5));   // 人工注入 = 固定文本（cooc 排除判据锚）
            }
            // 长文本记忆注入（蒸馏入口）——池化共享：单份文本块 N 单位共享（广播文本常驻 = 单份·非 N 份）
            auto shared_text = std::make_shared<std::string>(inj.text);   // 广播单份
            for (auto& u : world)
                if (u.alive && (inj.level < 0 || u.level == inj.level)) {
                    int cap = cap_of(WM_CAP_BASE, WM_CAP_PER_LEVEL, u.level, u.tier == "advanced");
                    if ((int)u.world_mem.size() < cap) {
                        Mem m; m.type = "text"; m.who = (inj.mwho.empty() ? 0u : resolve_concept(inj.mwho)); m.val = inj.mval; m.gen = gen; m.decay = inj.mdecay; m.text = shared_text;   // 共享同一文本块
                        wmem_add(u, m, gen, m.who != 0 && m.who != INVALID_ID, false);   // who==0（载荷无标签）不进 who 索引
                    }
                }
        }
    }
}

// [pre] world:安全 自维持

// [pre] 空间坐标识别（/c）
void mech_coord_sense(std::vector<Unit>& world, int gen) {
    // 空间坐标识别：
    // L3+ 每代感知自身坐标 → world:坐标 感知记忆（原地覆盖·无结构变化·免 rebuild·O(1)）
    // 底层豁免：L0-L2 不做坐标感知——感知接口层（L1 只观察 L0）·wmem 容量小（L0=8 条）·坐标占槽挤压学习·空间认知非底层职责
    // 感知强度随单元上限动态缩放：密度因子 sqrt(cap/5000)——@5000=1.0 基线·@10万=4.5（单元越多→密度越高→坐标值越精细）
    // L5 仍是识别强化层：recall ×2（recall_id）·知识化沉淀（传播源·词表「坐标」生效）
    float _coord_dens = std::sqrt((float)std::max(1, g_cap) / STD_SET(COORD_DENS_CAP));   // 密度因子（cap 动态）
    static const uint32_t _g_coord_id2 = []() { uint32_t _id = intern_read("world:坐标"); return (_id == INVALID_ID) ? intern("world:坐标") : _id; }();   // 预驻留·线程安全
    for (auto& u : world) {
        if (!u.alive || u.level < 3) continue;   // 底层豁免（L0-L2 不感知·旧残留条目自然衰减淘汰）
        RngOwnerGuard _og(u);   // A0 单位流所有者（感知沉淀随机归 u）
        // 坐标=空间感知：神经元无物理移动·坐标是感知计算值（无需移动力）
        float _cval = (u.x + u.y) / (STD_SET(COORD_NORM_DIV) * WORLD_SIZE) * _coord_dens;   // 空间位置归一化 [0,1)·×密度因子
        sense_overwrite(u, _g_coord_id2, _cval, gen);   // 原地覆盖（免 rebuild·pre +80ms → ~0）
        // 坐标知识化（识别→知识·传播链·仅 L5）：进 adv_lib → consult 扩散 → 全体持有者生效
        // 词表「坐标|def|drink|1.0|mul|1」：持有坐标知识 → 采集效率 ×2（词根匹配·前缀任意·concept_fx 驱动）
    }
}

// [post] 养分管道（血液模型）——由 duy/one_gen.duy 的 MECH_PIPE 组件实现（功能级 .duy 化·pipe_get/pipe_set 算子 + unit_foreach 通用遍历）
// [post] 采集（概念驱动·词表 drink 效率）
// 采集收益（同一公式·两条进食路径共用）：(1 + 持有食物概念权重封顶 1) × drink 系数
static inline float forage_gain(float wf, float drink) { return (1.0f + std::min(1.0f, wf)) * drink; }
// 世界 IO（代级·统一节律）：feed 文件进食 / URL 进食 / 端点探测 / LINK 记忆进食
// ——引擎感知与进食基础设施，脱离单位觅食行为循环；_wf 恒 0（个体「world:获取食物」概念写入源未启用）
//    概率/节流参数沿用单位级语义
void world_io_pass(std::vector<Unit>& world, int gen, StatsMap& stats) {
    if (!g_feed_targets.empty() && frand() < STD_CMP(FORAGE_FEED_P)) {
        feed_eat_file(world, gen, stats);
        stats["feeds"] = stats["feeds"] + 1;
    }
    static int _wio_url_gen = -999;     // URL 进食（每 20 代最多一次）
    if (gen - _wio_url_gen >= 20) { _wio_url_gen = gen; feed_eat_url_targets(gen); }
    static int _wio_probe_gen = -999;   // 端点探测（至少隔 8 代·每代最多一个到期目标·失败冷却）
    if (gen - _wio_probe_gen >= 8) { _wio_probe_gen = gen; probe_refresh_once(gen); }
    static int _wio_link_gen = -999;    // LINK 记忆进食（每 20 代最多一次）
    if (gen - _wio_link_gen >= 20) { _wio_link_gen = gen; feed_eat_link_memories(world, gen); }
}
void mech_forage(std::vector<Unit>& world, int gen, StatsMap& stats) {
    // 采集（概念驱动·养分管道）：持有「world:获取食物」→ 消耗 metab×1.5 → 管道养分 +1（设计意图：让神经元学会更效率地获取养分）
    // 采集效率 = fx.drink（词表驱动·数据层）：坐标词条（drink 1.0 mul）→ ×2 ·养分词条（drink 0.5 mul·认知识别食物类）→ ×1.5——知识权重衰减→效率渐降→生态需持续认识（记忆经济）
    // wmem_knowledge 索引化（O(记忆 52) → O(知识 ~20)·post 串行大头）
    static const uint32_t _g_food_id = []() { uint32_t _id = intern_read("world:获取食物"); return (_id == INVALID_ID) ? intern("world:获取食物") : _id; }();
    // 进食并行：
    // P 段 = run_parallel_tasks 均匀分块（单位粒度任务·A0 单位流 → 随机消费与调度无关·吃代码/变异/采集并行）
    //   ——世界 IO（feed_eat_file/URL+probe/LINK）只判不执行（体内零随机 → 可延迟到 M 段）
    //   ——remember 补食物概念延迟 M 段（预驻留词命中·规避并发 intern 写面）
    // M 段 = 主线程按单位序：g_pipe 单位序归并（float 加法序与串行逐位一致）·世界 IO 按序执行（static 节流首触发者复检）·stats 归并
    // 差异点：世界 IO 真实命中 push 池的代·后位单位吃代码采样空间 < 串行（外部进食代天然非确定）
    if (g_rng_unit_mode && g_feed_parallel) {
        const int _n = (int)world.size();
        std::vector<char> _ki((size_t)_n, 0);   // 需补食物概念
        std::vector<float> _contrib((size_t)_n, 0.0f);   // 每单位养分贡献（吃码 1.0 或采集 _g·至多一个·单位序归并保浮点序）
        std::vector<long long> _tce((size_t)POST_THREADS, 0), _tfo((size_t)POST_THREADS, 0);
        // 粗分块任务：细粒度原子分发开销 ≈ 并行收益 → 每任务 = 连续单位块（~4 块/线程）
        // 块内单位序 = 串行序（等价性保持·1t fallback 块序=全序逐位一致）
        const int _nthr = std::max(1, POST_THREADS);
        const int _chunk = std::max(64, (_n + _nthr * 4 - 1) / (_nthr * 4));
        const int _nblk = (_n + _chunk - 1) / _chunk;
        run_parallel_tasks(_nblk, [&](int _b, int _tid) {
            const int _i0 = _b * _chunk;
            const int _i1 = std::min(_n, _i0 + _chunk);
            for (int _i = _i0; _i < _i1; _i++) {
            Unit& u = world[(size_t)_i];
            if (!u.alive || u.level == LV_LA || u.energy < u.metab * STD_MUL(FORAGE_COST_MULT)) continue;   // LA 不取食
            RngOwnerGuard _og(u);   // A0 单位流所有者（进食/吃代码/变异随机归 u）
            float _wf = 0;
            auto _itw = u.wmem_idx.find(_g_food_id);
            if (_itw != u.wmem_idx.end())
                for (int _m : _itw->second) _wf += u.world_mem[(size_t)_m].weight(gen);
            bool _ate_code = false;
            if (frand() < STD_CMP(FORAGE_EAT_P)) {   // 吃代码判定与池解耦（code_lib 清空后 dmut 片段仍可供给）
                std::string cd;
                // dmut 片段供给（原语表达式进食物）：概率默认 0 时整条短路 = 随机流与串行路径逐位一致
                bool _dmut_hit = STD_CMP(DMUT_RATE_FEED) > 0.0f && frand() < STD_CMP(DMUT_RATE_FEED) && dmut_pick(cd);
                if (!_dmut_hit && !g_code_pool.empty()) {
                    cd = g_code_pool[(size_t)firand(0, (int)g_code_pool.size() - 1)];
                    if (frand() < g_l4_rate_feed) {
                        std::string _out;
                        if (l4_mutate_text("EXPR:" + cd, _out, gen) && _out.size() > 5) cd = _out.substr(5);
                    }
                }
                if (!cd.empty()) {   // 池与片段池皆空 → 无代码可吃（不花能量不挂记忆）
                    energy_spend(u, u.metab * STD_MUL(FORAGE_COST_MULT));
                    // 代码记忆进独立载体 code_mem（单权重·64 上限随机替换·不再挂概念记忆 text）
                    if (!g_exec_concepts.empty()) {
                        CodeMem cm2; cm2.tag = g_exec_concepts[(size_t)firand(0, (int)g_exec_concepts.size() - 1)]; cm2.text = "EXPR:" + cd;
                        if (u.code_mem.size() >= 64) u.code_mem[(size_t)firand(0, 63)] = std::move(cm2);
                        else u.code_mem.push_back(std::move(cm2));
                    }
                    if (_wf <= 0) _ki[(size_t)_i] = 1;   // 补食物概念延迟 M 段（remember 无随机·零并发写面）
                    _contrib[(size_t)_i] += 1.0f;
                    _tce[(size_t)_tid]++;
                    _ate_code = true;
                }
            }
            if (_wf <= 0 || frand() >= STD_CMP(FORAGE_EAT_P)) continue;
            if (_ate_code) continue;
            energy_spend(u, u.metab * STD_MUL(FORAGE_COST_MULT));
            // drink 系数固定为 1.0（不使用 ConceptFx 效应扩展）
            float _g = forage_gain(_wf, 1.0f);
            _contrib[(size_t)_i] += _g;
            _tfo[(size_t)_tid]++;
            }
        });
        // M 段（主线程·单位序）：g_pipe 归并 → 补概念
        for (int _i = 0; _i < _n; _i++) {
            Unit& u = world[(size_t)_i];
            pipe_add(u, _contrib[(size_t)_i]);
        }
        world_io_pass(world, gen, stats);   // 世界 IO（代级·感知/进食基础设施·不依赖个体食物概念）
        long long _ce = 0, _fo = 0;
        for (int _t = 0; _t < POST_THREADS; _t++) { _ce += _tce[(size_t)_t]; _fo += _tfo[(size_t)_t]; }
        if (_ce) stats["code_eats"] = stats["code_eats"] + (double)_ce;
        if (_fo) stats["forages"] = stats["forages"] + (double)_fo;
        return;
    }
    // 串行路径（legacy：逐位不变）
    for (auto& u : world) {
        if (!u.alive || u.level == LV_LA || u.energy < u.metab * STD_MUL(FORAGE_COST_MULT)) continue;   // LA 不取食
        RngOwnerGuard _og(u);   // A0 单位流所有者（进食/吃代码/变异随机归 u·C3 并行前置）
        float _wf = 0;
        auto _itw = u.wmem_idx.find(_g_food_id);
        if (_itw != u.wmem_idx.end())
            for (int _i : _itw->second) _wf += u.world_mem[_i].weight(gen);
        // 整合：吃代码=获取食物——
        // 1) 吃代码不再要求持有「world:获取食物」概念（代码本身就是食物·独立 10% 概率）
        // 2) 吃代码成功 → 习得食物概念（尝到甜头→认识食物·经验习得·文化传播）——无则建立弱概念
        // 3) 吃过代码本轮不再普通采集（一次进食）
        bool _ate_code = false;
        if (frand() < STD_CMP(FORAGE_EAT_P)) {   // 吃代码判定与池解耦（语义同并行段）
            std::string cd;
            bool _dmut_hit = STD_CMP(DMUT_RATE_FEED) > 0.0f && frand() < STD_CMP(DMUT_RATE_FEED) && dmut_pick(cd);
            if (!_dmut_hit && !g_code_pool.empty()) {
                cd = g_code_pool[firand(0, (int)g_code_pool.size() - 1)];
                // L4 生态自变异：进食挂载前按概率变异（多样性引入·变异后仍打安全标签）
                if (frand() < g_l4_rate_feed) {
                    std::string _out;
                    if (l4_mutate_text("EXPR:" + cd, _out, gen) && _out.size() > 5) cd = _out.substr(5);
                }
            }
            if (!cd.empty()) {   // 池与片段池皆空 → 无代码可吃（不花能量不挂记忆）
                energy_spend(u, u.metab * STD_MUL(FORAGE_COST_MULT));
                // 执行=消化：吃代码挂载（入胃）不给能量——EXEC_MEM 执行时发放（消化）；打安全标签（规则表 EXEC_MEM 概念池）
                Mem cm; cm.type = "text"; cm.who = 0; cm.val = STD_SET(FORAGE_MEM_VAL); cm.gen = gen; cm.decay = STD_MUL(FORAGE_MEM_DECAY);
                if (!g_exec_concepts.empty())
                    cm.who = g_exec_concepts[firand(0, (int)g_exec_concepts.size() - 1)];
                cm.text = "EXPR:" + cd;
                wmem_add(u, cm, gen, cm.who != 0, false);   // 同上
                pipe_add(u, 1.0f);   // 代码=养分（管道等效）
                stats["code_eats"] = stats["code_eats"] + 1;
                _ate_code = true;
            }
        }
        if (_wf <= 0 || frand() >= STD_CMP(FORAGE_EAT_P)) continue;
        if (_ate_code) continue;   // 吃过代码本轮不再重复普通采集
        energy_spend(u, u.metab * STD_MUL(FORAGE_COST_MULT));
        // drink 系数固定为 1.0（不使用 ConceptFx 效应扩展）
        float _g = forage_gain(_wf, 1.0f);
        pipe_add(u, _g);   // 注入管道（血液养分含量增加·下一轮分配输送）
        stats["forages"] = stats["forages"] + 1;
    }
    world_io_pass(world, gen, stats);   // 世界 IO（代级·感知/进食基础设施·不依赖个体食物概念）
}

// ── 世界 IO 域：外部进食（file/url/link）·端点探测·攻击目标目录 ──
// 吃掉对方服务器内容：引擎直接联网进食（feed 专用薄壳·2MB 上限=feed 既有语义）
static std::string http_get(const std::string& url, int timeout_ms = 15000) {
    std::string out;
    http_req_full(url, "GET", "", timeout_ms, 2 * 1024 * 1024, out);
    return out;
}
// 外部进食定义（feed_targets.json）：吃掉目标文件
// 单位进食时按定义吃掉目标文件：读取内容（EXPR 行）入世界代码池 + consume=true 时删除文件
// 安全边界：路径仅限相对路径（_tmp/ 与 brain_saves/ 子目录），拒绝绝对路径与 .. 穿越
std::vector<FeedTarget> g_feed_targets;
std::vector<std::string> g_text_inbox;   // sink=text 进食收件箱（原文·post 段 text_distill_pass 消费）

static bool feed_path_safe(const std::string& p) {
    if (p.empty()) return false;
    if (p[0] == '/' || p[0] == '\\') return false;
    if (p.find(':') != std::string::npos) return false;
    if (p.find("..") != std::string::npos) return false;
    return true;
}

void load_feed_targets(const std::string& path) {
    g_feed_targets.clear();
    std::string buf;
    if (!read_file_all(path, buf)) { fprintf(stderr, "[feed] no %s - 外部进食定义空\n", path.c_str()); return; }
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { fprintf(stderr, "[feed] parse fail\n"); return; }
    const Json* fs = j.get("feeds");
    if (!fs || fs->t != Json::ARR) { fprintf(stderr, "[feed] no feeds[]\n"); return; }
    for (auto& fj : fs->arr) {
        if (fj.t != Json::OBJ) continue;
        FeedTarget ft;
        const Json* v;
        if ((v = fj.get("id")) && v->t == Json::STR) ft.id = v->str;
        if ((v = fj.get("type")) && v->t == Json::STR) ft.type = v->str;
        if ((v = fj.get("desc")) && v->t == Json::STR) ft.desc = v->str;
        if ((v = fj.get("consume")) && v->t == Json::NUM) ft.consume = (v->num != 0);
        if ((v = fj.get("paths")) && v->t == Json::ARR)
            for (auto& cv : v->arr) if (cv.t == Json::STR && feed_path_safe(cv.str)) ft.paths.push_back(cv.str);
        if ((v = fj.get("urls")) && v->t == Json::ARR)
            for (auto& cv : v->arr) if (cv.t == Json::STR) ft.urls.push_back(cv.str);
        if ((v = fj.get("marker")) && v->t == Json::STR) ft.marker = v->str;
        if ((v = fj.get("sink")) && v->t == Json::STR && (v->str == "code" || v->str == "text")) ft.sink = v->str;
        if (!ft.id.empty() && !ft.type.empty() && (!ft.paths.empty() || !ft.urls.empty())) g_feed_targets.push_back(ft);
    }
    fprintf(stderr, "[feed] loaded %d targets\n", (int)g_feed_targets.size());
}

// 逐行收集 EXPR: 片段（行首·取整行剩余）入世界代码池·返回条数（行内扫描版 = collect_expr_inline）
static int collect_expr_lines(const std::string& buf) {
    int n = 0;
    size_t pos = 0;
    while (pos < buf.size()) {
        size_t e = buf.find('\n', pos);
        if (e == std::string::npos) e = buf.size();
        std::string line = buf.substr(pos, e - pos);
        while (!line.empty() && (line[0] == ' ' || line[0] == '\t' || line[0] == '\r')) line.erase(0, 1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.pop_back();
        if (!line.empty() && line[0] != '#' && line.rfind("EXPR:", 0) == 0) {
            g_code_pool.push_back(line.substr(5));
            g_code_pool_fixed.insert(line.substr(5));   // code_lib/feed 文件 = 外部固定文本（cooc 排除判据锚）
            n++;
        }
        if (e == buf.size()) break;
        pos = e + 1;
    }
    return n;
}

// 外部进食执行：吃第一个存在的目标文件（sink=code 内容入代码池 / sink=text 原文进文本提炼收件箱·consume 时删除）
static void feed_eat_file(std::vector<Unit>& /*world*/, int gen, StatsMap& /*stats*/) {
    for (auto& ft : g_feed_targets) {
        if (ft.type != "file") continue;
        for (auto& fp : ft.paths) {
            std::string buf;
            if (!read_file_all(fp, buf)) continue;
            if (!ft.marker.empty() && buf.find(ft.marker) == std::string::npos) {
                fprintf(stderr, "[feed] skip %s (no marker '%s') gen=%d\n", fp.c_str(), ft.marker.c_str(), gen);
                continue;
            }
            if (ft.sink == "text") {
                g_text_inbox.push_back(std::move(buf));
                if (ft.consume) remove(fp.c_str());
                fprintf(stderr, "[feed] ate %s -> text inbox (consume=%d) gen=%d\n", fp.c_str(), (int)ft.consume, gen);
                return;
            }
            int n = collect_expr_lines(buf);
            if (ft.consume) remove(fp.c_str());
            fprintf(stderr, "[feed] ate %s -> %d fragments into pool (consume=%d) gen=%d\n", fp.c_str(), n, (int)ft.consume, gen);
            return;
        }
    }
}

static std::vector<AttackTarget> g_attack_targets;

const AttackTarget* attack_target_find(const std::string& id) {
    for (auto& t : g_attack_targets) if (t.id == id) return &t;
    return nullptr;
}

// 行内扫描 EXPR: 片段（遇 换行 / '<' / 空格 / 制表 / '&' 断句·限长 256）入世界代码池·返回条数
static int collect_expr_inline(const std::string& body) {
    int n = 0;
    size_t pos = 0;
    while ((pos = body.find("EXPR:", pos)) != std::string::npos) {
        size_t start = pos + 5;
        size_t end = start;
        while (end < body.size() && body[end] != '\n' && body[end] != '\r'
            && body[end] != '<' && body[end] != ' ' && body[end] != '\t' && body[end] != '&')
            end++;
        std::string frag = body.substr(start, end - start);
        if (!frag.empty() && frag.size() <= 256) {
            g_code_pool.push_back(frag);
            g_code_pool_fixed.insert(frag);   // URL/LINK 外部进食 = 固定文本（cooc 排除判据锚）
            n++;
        }
        pos = end;
    }
    return n;
}

// 端点探测：神经元眼睛 —— 白名单目标·无 key 只读·管理面=probe_targets.json
struct ProbeTarget { std::string name, url, method, body; int interval_s; };
struct ProbeState { std::string name, cls; int code; long long last_s, next_s; };
static std::vector<ProbeTarget> g_probe_targets;
static std::vector<ProbeState> g_probe_states;
static int g_probe_fail_cd = 0;   // 全体失败冷却（代·目标不可达时抑制重试）
constexpr int PROBE_FAIL_CD_GENS = 100;
static long long _now_s() { return (long long)(GetTickCount64() / 1000); }

int load_probe_targets(const std::string& path) {   // 白名单加载（仅 http(s)·name<=32）
    g_probe_targets.clear(); g_probe_states.clear();
    std::string buf, why;
    if (!read_file_capped(path, buf, 65536, &why)) {
        if (why == "no") fprintf(stderr, "[probe] no %s - 端点探测空（白名单未配置）\n", path.c_str());
        else fprintf(stderr, "[probe] %s %s\n", path.c_str(), why.c_str());
        return 0;
    }
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { fprintf(stderr, "[probe] parse fail\n"); return 0; }
    const Json* ts = j.get("targets");
    if (!ts || ts->t != Json::ARR) { fprintf(stderr, "[probe] no targets[]\n"); return 0; }
    for (auto& tj : ts->arr) {
        if (tj.t != Json::OBJ) continue;
        const Json* nm = tj.get("name"); const Json* ur = tj.get("url");
        if (!nm || nm->t != Json::STR || nm->str.empty() || !ur || ur->t != Json::STR) continue;
        if (ur->str.rfind("http://", 0) != 0 && ur->str.rfind("https://", 0) != 0) {
            fprintf(stderr, "[probe] 拒绝非 http(s) 目标: %s\n", ur->str.c_str()); continue;
        }
        ProbeTarget t; t.name = nm->str; t.url = ur->str; t.method = "POST"; t.body = "{}";
        const Json* v;
        if ((v = tj.get("method")) && v->t == Json::STR && v->str == "GET") { t.method = "GET"; t.body.clear(); }
        if ((v = tj.get("body")) && v->t == Json::STR) t.body = v->str;
        if ((v = tj.get("interval_s")) && v->t == Json::NUM && v->num >= 1) t.interval_s = (int)v->num; else t.interval_s = 300;  // 实验放宽:>=1s
        if (t.name.size() > 32) t.name.resize(32);
        g_probe_targets.push_back(t);
        ProbeState st; st.name = t.name; st.cls = "unknown"; st.code = 0; st.last_s = 0; st.next_s = 0;
        g_probe_states.push_back(st);
    }
    fprintf(stderr, "[probe] loaded %d targets\n", (int)g_probe_targets.size());
    return (int)g_probe_targets.size();
}

static void probe_refresh_once(int gen) {   // 代级节流：每代最多探测一个到期目标（防超时拖垮整代·失败冷却）
    if (g_probe_targets.empty()) return;
    if (g_probe_fail_cd > 0) { g_probe_fail_cd--; return; }
    long long now = _now_s();
    for (size_t i = 0; i < g_probe_targets.size(); i++) {
        if (now < g_probe_states[i].next_s) continue;
        ProbeTarget& t = g_probe_targets[i];
        ProbeState& st = g_probe_states[i];
        std::string _pbody;
        int code = http_req_full(t.url, t.method, t.body, (int)STD_SET(HTTP_TIMEOUT_MS), (int)STD_SET(HTTP_BODY_MAX), _pbody);
        std::string cls;
        if (code < 0) cls = "dead";
        else if (code >= 200 && code < 300) cls = "open";
        else if (code == 401 || code == 403) cls = "refused";
        else cls = "reachable";
        long long gap = (long long)t.interval_s;
        if (code < 0) { gap = (long long)t.interval_s * 3L; g_probe_fail_cd = PROBE_FAIL_CD_GENS; }
        st.code = code; st.cls = cls; st.last_s = now; st.next_s = now + gap;
        fprintf(stderr, "[probe] %s -> %s (%d) gen=%d next+%llds\n", t.name.c_str(), cls.c_str(), code, gen, gap);
        // 探测事实直写记忆库 + $trig 行为通道：
        // 单位记忆副本受 长名惩罚 + 容量驱逐双重绞杀（出生即死）——事实本体落跨进程载体 adv_lib，
        // 并暴露 $trig:<cls>_<name>（ASCII·如 refused_anthropic）供规则引用——眼睛的反馈才持久存在
        {
            std::string cur_key;
            if (cls == "refused") cur_key = "refused";
            else if (cls == "open") cur_key = "open";
            else if (cls == "dead") cur_key = "dead";
            else if (cls == "reachable") cur_key = "reach";
            const char* zh = nullptr;
            if (cls == "refused") zh = "\xe6\x8b\x92\xe7\xbb\x9d";       // 拒绝
            else if (cls == "open") zh = "\xe5\xbc\x80\xe6\x94\xbe";     // 开放
            else if (cls == "dead") zh = "\xe7\x9b\xb2\xe5\x8c\xba";     // 盲区
            else if (cls == "reachable") zh = "\xe8\xbf\x9e\xe9\x80\x9a"; // 连通
            for (const char* k : { "refused", "open", "dead", "reach" })
                g_trig[std::string(k) + "_" + t.name] = (cur_key == k) ? 1.0f : 0.0f;
            if (zh && !cur_key.empty()) {
                (void)gen;
            }
        }
        break;
    }
}

// 探测状态 → 概念记忆（50 代节流·稳态零写）。返回本轮实际写进记忆的感知强度合计（回执口径：节流跳过的不计）
float probe_sense_apply(Unit& u, int gen, const WorldInfo& wi, float decay) {
    // probe 感知 knowledge 记忆写入未启用：恒 0 回执
    (void)u; (void)gen; (void)wi; (void)decay;
    return 0.0f;
}
// 实测 ~150ms/请求 → ~300ms/代（耗时随启用的 feed_targets 数量增长）
// 防御语义：服务器不可达是常态环境 → 冷却期内跳过（恢复后自动重试）·不改变成功路径行为
// 冷却跨度 = STD_SET(FEED_FAIL_CD_GENS)（代）
static int g_feed_fail_cd = 0;   // 失败冷却（代·URL/LINK 进食共用）



static void feed_eat_url_targets(int gen) {
    if (g_feed_fail_cd > 0) { g_feed_fail_cd--; return; }
    for (auto& ft : g_feed_targets) {
        if (ft.type != "url") continue;
        for (auto& u : ft.urls) {
            std::string body = http_get(u);
            if (body.empty()) {
                fprintf(stderr, "[feed] url fail (empty): %s - 进食冷却 %d 代\n", u.c_str(), (int)STD_SET(FEED_FAIL_CD_GENS));
                g_feed_fail_cd = (int)STD_SET(FEED_FAIL_CD_GENS);
                return;
            }
            if (!ft.marker.empty() && body.find(ft.marker) == std::string::npos) {
                fprintf(stderr, "[feed] skip url %s (no marker '%s') gen=%d\n", u.c_str(), ft.marker.c_str(), gen);
                continue;
            }
            if (ft.sink == "text") {
                g_text_inbox.push_back(std::move(body));
                fprintf(stderr, "[feed] ate url %s -> text inbox (gen=%d)\n", u.c_str(), gen);
                return;
            }
            int n = collect_expr_inline(body);

            fprintf(stderr, "[feed] ate url %s -> %d fragments (gen=%d pool=%d)\n", u.c_str(), n, gen, (int)g_code_pool.size());
            return;
        }
    }
}

// 可解析记忆：单位 text 记忆三种结构化前缀
// TARGET:<id>  目标记忆：ATTACK_EXT 未指定 target 时记忆驱动定位（攻击目标目录 attack_targets.json）
// JSON:{...}   参数记忆：PARSE_MEM 原语解析为 $ 变量（结构化参数）
// LINK:<url>   链接记忆：内生食物源——引擎按记忆吃链接内容（标记校验·只吃被标记为食物的数据）
static const char* k_feed_marker_default = "BRAIN-ENGINE-SEED-0x9F3A";   // 默认指纹（与 feed_targets.json 一致）

// 单位 TARGET 记忆定位：返回第一条 TARGET:<id> 的 id（空=无）
std::string mem_find_target(const Unit& u) {
    for (auto& m : u.world_mem) {
        if (m.type != "text" || m.text.rfind("TARGET:", 0) != 0) continue;
        std::string id = m.text.substr(7);
        while (!id.empty() && (id.back() == ' ' || id.back() == '\t' || id.back() == '\r')) id.pop_back();
        if (!id.empty()) return id;
    }
    return "";
}

// LINK 记忆进食：遍历全体单位记忆（LINK:<url>[#<marker>]）——引擎自己记住的食物来源
// 标记校验与 feed_eat_url_targets 一致：内容含标记（默认引擎指纹）才吃·无标记 skip
static void feed_eat_link_memories(std::vector<Unit>& world, int gen) {
    if (g_feed_fail_cd > 0) { g_feed_fail_cd--; return; }   // 共享进食失败冷却
    for (auto& u : world) {
        if (!u.alive) continue;
        for (auto& m : u.world_mem) {
            if (m.type != "text" || m.text.rfind("LINK:", 0) != 0) continue;
            std::string rest = m.text.substr(5);
            while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\t' || rest.back() == '\r')) rest.pop_back();
            if (rest.empty()) continue;
            std::string url = rest, marker = k_feed_marker_default;
            size_t hash = rest.find('#');
            if (hash != std::string::npos) { url = rest.substr(0, hash); marker = rest.substr(hash + 1); }
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) continue;   // 仅 http/https
            std::string body = http_get(url);
            if (body.empty()) {
                fprintf(stderr, "[feed] link fail (empty): %s - 进食冷却 %d 代 gen=%d\n", url.c_str(), (int)STD_SET(FEED_FAIL_CD_GENS), gen);
                g_feed_fail_cd = (int)STD_SET(FEED_FAIL_CD_GENS);
                return;
            }
            if (body.find(marker) == std::string::npos) {
                fprintf(stderr, "[feed] skip link %s (no marker) gen=%d\n", url.c_str(), gen);
                continue;
            }
            int n = collect_expr_inline(body);

            fprintf(stderr, "[feed] ate link %s -> %d fragments (gen=%d pool=%d)\n", url.c_str(), n, gen, (int)g_code_pool.size());
            return;   // 每代最多吃一条 LINK 记忆
        }
    }
}

void load_attack_targets(const std::string& path) {
    g_attack_targets.clear();
    std::string buf;
    if (!read_file_all(path, buf)) { fprintf(stderr, "[targets] no attack_targets.json - 目录空（ATTACK_EXT 回退默认 ext_threat）\n"); return; }
    Json j = jparse(buf);
    if (j.t != Json::OBJ) { fprintf(stderr, "[targets] parse fail\n"); return; }
    const Json* ts = j.get("targets");
    if (!ts || ts->t != Json::ARR) { fprintf(stderr, "[targets] no targets[]\n"); return; }
    for (auto& tj : ts->arr) {
        if (tj.t != Json::OBJ) continue;
        AttackTarget t;
        const Json* v;
        if ((v = tj.get("id")) && v->t == Json::STR) t.id = v->str;
        if ((v = tj.get("type")) && v->t == Json::STR) t.type = v->str;
        if ((v = tj.get("desc")) && v->t == Json::STR) t.desc = v->str;
        if ((v = tj.get("concepts")) && v->t == Json::ARR)
            for (auto& cv : v->arr) if (cv.t == Json::STR) t.concepts.push_back(cv.str);
        if ((v = tj.get("ratio")) && v->t == Json::NUM) t.ratio = (float)v->num;
        if ((v = tj.get("coef")) && v->t == Json::NUM) t.coef = (float)v->num;
        if ((v = tj.get("cap")) && v->t == Json::NUM) t.cap = (float)v->num;
        if (!t.id.empty() && !t.type.empty()) g_attack_targets.push_back(t);
    }
    fprintf(stderr, "[targets] loaded %d targets\n", (int)g_attack_targets.size());
}
