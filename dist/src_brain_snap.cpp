// brain_snap.cpp - 持久化：快照（BE61）+ WAL
//   ——长文本记忆载体（EXPR/RULE/PRIM/TARGET/JSON/LINK/rule_cache 载荷）跨进程持久——「状态活在生态记忆」的地基
//   ——旧档兼容：BE56-59 仍可读（无 text 段 → text 置空·rule_cache 恢复会拒绝空载体）
//   ——magic/字段数/循环次数三处同步；读侧逐字段校验：截断/越界/坏键下标一律拒绝（返回 false → 调用方降级）
//   ——g_pipe 故意不入快照（重启后生态几代内自愈——物理约束可自愈）
#include "brain_core.h"
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>   // MoveFileExA（快照原子替换）
#endif

// 快照（macro_ckpt 格式兼容）
static const uint16_t CKPT_MAGIC = 0xBE61;   // 当前快照格式 BE61（不含灭绝计数段；BE60=BE59+Mem.text 段）
// 文件格式完整性上限：与 save_checkpoint 的字段顺序/大小锁步，不是引擎机制参数（无 STD 收编形态）。
static constexpr uint32_t CKPT_MAX_UNITS = 2000000;
static constexpr uint32_t CKPT_MAX_KEYS = 200000;
static constexpr uint32_t CKPT_MAX_KEY_BYTES = 4096;
static constexpr uint32_t CKPT_MAX_TEXT_BYTES = 1u << 22;
static constexpr size_t CKPT_UNIT_MIN_BYTES = 141;   // 单单位最小字节：21 float + 标志/计数字段（na=nr=nw=0）
static constexpr size_t CKPT_MEM_MIN_BYTES = 22;     // 单条记忆最小字节：BE56 格式（无 mood/text）

static int type_id(const std::string& t) {
    if (t == "share") return 1;
    if (t == "exchange") return 2;
    if (t == "win") return 3;
    if (t == "resonance") return 4;
    if (t == "loss") return 5;
    if (t == "threat") return 6;
    if (t == "observe") return 7;
    if (t == "reinforce") return 8;
    if (t == "knowledge") return 10;
    if (t == "self") return 11;
    if (t == "pain") return 12;
    if (t == "text") return 13;   // text 类型编号 13：BE60 起启用·字节格式不变·旧档（text 存为 0）语义不变
    return 0;
}
static const char* type_name(int tid) {
    switch (tid) {
        case 1: return "share"; case 2: return "exchange"; case 3: return "win";
        case 4: return "resonance"; case 5: return "loss"; case 6: return "threat";
        case 7: return "observe"; case 8: return "reinforce";
        case 10: return "knowledge"; case 11: return "self"; case 12: return "pain";
        case 13: return "text";   // （同 type_id 13）
        default: return "observe";
    }
}
static void put_u32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (i * 8))); }
static void put_u16(std::vector<uint8_t>& b, uint16_t v) { b.push_back((uint8_t)v); b.push_back((uint8_t)(v >> 8)); }
static void put_f32(std::vector<uint8_t>& b, float f) { uint32_t v; memcpy(&v, &f, 4); put_u32(b, v); }

// 快照读取器：每次读取先验剩余字节；失败置 err 并停止推进——坏档统一拒绝，不越界读。
namespace {
struct CkptReader {
    const uint8_t* base;
    const uint8_t* p;
    const uint8_t* end;
    const char* err = nullptr;
    size_t err_off = 0;

    CkptReader(const uint8_t* b, size_t n) : base(b), p(b), end(b + n) {}
    bool ok() const { return err == nullptr; }
    size_t off() const { return (size_t)(p - base); }
    size_t left() const { return (size_t)(end - p); }
    bool fail(const char* why) {
        if (!err) { err = why; err_off = off(); }
        return false;
    }
    bool need(size_t n, const char* what) {
        if (!ok()) return false;
        if (left() < n) return fail(what);
        return true;
    }
    uint8_t u8(const char* what) {
        if (!need(1, what)) return 0;
        return *p++;
    }
    uint16_t u16(const char* what) {
        if (!need(2, what)) return 0;
        uint16_t v = (uint16_t)(p[0] | (p[1] << 8));
        p += 2;
        return v;
    }
    uint32_t u32(const char* what) {
        if (!need(4, what)) return 0;
        uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        p += 4;
        return v;
    }
    float f32(const char* what) {
        uint32_t v = u32(what);
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
    const uint8_t* bytes(size_t n, const char* what) {
        if (!need(n, what)) return nullptr;
        const uint8_t* q = p;
        p += n;
        return q;
    }
};
}   // namespace

static bool ckpt_reject(const CkptReader& r, const std::string& path) {
    fprintf(stderr, "[snap] %s: %s @%zu（剩余 %zu 字节）- reject\n",
            path.c_str(), r.err ? r.err : "corrupt", r.err_off, r.left());
    return false;
}

// 原子写：tmp 写完校验 → 一次替换目标；失败保留原档（快照不再出现半截文件）。
static bool ckpt_write_atomic(const std::string& path, const std::vector<uint8_t>& data) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "[snap] open fail: %s\n", tmp.c_str());
        return false;
    }
    size_t wr = fwrite(data.data(), 1, data.size(), f);
    bool written = (wr == data.size());
    if (fclose(f) != 0) written = false;
    if (!written) {
        fprintf(stderr, "[snap] write fail: %s（%zu/%zu 字节）\n", tmp.c_str(), wr, data.size());
        std::remove(tmp.c_str());
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fprintf(stderr, "[snap] replace fail: %s（err=%lu）\n", path.c_str(), (unsigned long)GetLastError());
        std::remove(tmp.c_str());
        return false;
    }
#else
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        fprintf(stderr, "[snap] replace fail: %s\n", path.c_str());
        std::remove(tmp.c_str());
        return false;
    }
#endif
    return true;
}

bool save_checkpoint(const std::string& path, const std::vector<Unit>& world, int gen) {
    std::unordered_map<std::string, int> key_ids;
    std::vector<std::string> keys;
    auto kid = [&](const std::string& k) -> int {
        auto it = key_ids.find(k);
        if (it != key_ids.end()) return it->second;
        int id = (int)keys.size(); key_ids[k] = id; keys.push_back(k); return id;
    };
    for (auto& u : world) {
        kid(u.name); kid(std::to_string(u.world));
        for (auto& k : u.ensemble) kid(g_rev[k]);
        for (auto& kv : u.relations) kid(g_rev[kv.first]);
        for (auto& m : u.mem) kid(g_rev[m.who]);
        for (auto& m : u.world_mem) kid(g_rev[m.who]);
    }
    std::vector<uint8_t> buf;
    put_u16(buf, CKPT_MAGIC); put_u32(buf, (uint32_t)gen); put_u32(buf, (uint32_t)world.size()); put_u32(buf, (uint32_t)keys.size());
    for (auto& k : keys) { put_u32(buf, (uint32_t)k.size()); buf.insert(buf.end(), k.begin(), k.end()); }
    for (auto& u : world) {
        float f[21] = {u.energy, u.pow, u.threshold, u.gain, u.metab, u.decay, u.activation, u.next_time, u.lifespan,
                       u.spine, (float)u.level, u.plasticity, (float)u.restructures, u.x, u.y, u.pred_w, u.pred_err, u.self_pred, u.self_err, u.act_avg, u.val_bias};   // 21 float（+val_bias 效价偏好）
        for (int i = 0; i < 21; i++) put_f32(buf, f[i]);
        buf.push_back(u.alive ? 1 : 0);
        buf.push_back(u.tier == "advanced" ? 1 : 0);
        buf.push_back((uint8_t)u.refractory);
        buf.push_back((uint8_t)u.age);
        buf.push_back((uint8_t)u.act_shares);   // Python 格式：act_trades 为 B（1 字节截断）
        put_u32(buf, (uint32_t)u.act_conflicts);
        put_u32(buf, (uint32_t)kid(u.name));
        put_u32(buf, (uint32_t)kid(std::to_string(u.world)));
        put_u32(buf, (uint32_t)u.gen);
        for (int i = 0; i < 6; i++) put_f32(buf, u.weights[i]);
        put_u32(buf, (uint32_t)u.ensemble.size());
        for (auto& k : u.ensemble) put_u32(buf, (uint32_t)kid(g_rev[k]));
        put_u32(buf, (uint32_t)u.relations.size());
        put_u32(buf, (uint32_t)u.world_mem.size());
    }
    for (auto& u : world)
        for (auto& kv : u.relations) { put_u32(buf, (uint32_t)kid(g_rev[kv.first])); put_f32(buf, kv.second); }
    auto pack_mem = [&](const std::vector<Mem>& mems) {
        put_u32(buf, (uint32_t)mems.size());
        for (auto& m : mems) {
            int tid = type_id(m.type);
            buf.push_back((uint8_t)tid);
            put_u32(buf, (uint32_t)kid(g_rev[m.who]));
            put_f32(buf, m.val); put_u32(buf, (uint32_t)m.gen); put_f32(buf, m.decay);
            buf.push_back((m.has_run && tid == 10) ? 1 : 0);
            put_u32(buf, (uint32_t)m.hits); put_f32(buf, m.mood);
            if (m.has_run && tid == 10) { put_f32(buf, m.run_cost); put_f32(buf, m.run_gain); }
            put_u32(buf, (uint32_t)m.text.size());   // BE60：Mem.text（长文本记忆载体·EXPR/RULE/PRIM/rule_cache 载荷跨进程持久）
            buf.insert(buf.end(), m.text.begin(), m.text.end());
        }
    };
    for (auto& u : world) pack_mem(u.mem);
    for (auto& u : world) pack_mem(u.world_mem);
    // g_pred_hist 持久化：预测统计跨重启连续（长期趋势口径）
    put_u32(buf, 0x50524F47u);   // 'PROG' 段标记
    put_u32(buf, (uint32_t)g_pred_hist.size());
    for (auto& kv : g_pred_hist) { put_u32(buf, kv.first); put_u32(buf, (uint32_t)kv.second.first); put_u32(buf, (uint32_t)kv.second.second); }
    return ckpt_write_atomic(path, buf);
}

bool load_checkpoint(const std::string& path, std::vector<Unit>& world, int& gen) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz < 24) { fclose(f); fprintf(stderr, "[snap] too small (%ld bytes) - reject\n", sz); return false; }
    std::vector<uint8_t> buf((size_t)sz);
    size_t got = fread(buf.data(), 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        fprintf(stderr, "[snap] short read (%zu/%ld bytes) - reject\n", got, sz);
        return false;
    }

    CkptReader r(buf.data(), buf.size());
    uint16_t magic = r.u16("magic");
    if (!r.ok()) return ckpt_reject(r, path);
    if (magic < 0xBE56 || magic > 0xBE61) {
        fprintf(stderr, "[snap] bad magic %04x - reject\n", magic);
        return false;
    }
    const bool has_mood = true;   // BE56 起全部带 mood
    const bool has_actavg = magic >= 0xBE57;
    const bool has_valbias = magic >= 0xBE58;
    const bool has_text = magic >= 0xBE60;

    uint32_t gen_u = r.u32("gen");
    uint32_t N_u = r.u32("unit count");
    uint32_t nkeys_u = r.u32("key count");
    if (!r.ok()) return ckpt_reject(r, path);
    if (gen_u > 0x7FFFFFFFu) { r.fail("gen out of range"); return ckpt_reject(r, path); }
    if (N_u == 0 || N_u > CKPT_MAX_UNITS) { r.fail("bad unit count"); return ckpt_reject(r, path); }
    if (nkeys_u > CKPT_MAX_KEYS) { r.fail("bad key count"); return ckpt_reject(r, path); }
    const int file_gen = (int)gen_u;
    if ((uint64_t)nkeys_u * 4 > r.left()) { r.fail("key table truncated"); return ckpt_reject(r, path); }

    std::vector<std::string> keys;
    keys.reserve(nkeys_u);
    for (uint32_t i = 0; i < nkeys_u; ++i) {
        uint32_t kl = r.u32("key length");
        if (!r.ok()) return ckpt_reject(r, path);
        if (kl > CKPT_MAX_KEY_BYTES) { r.fail("key too long"); return ckpt_reject(r, path); }
        const uint8_t* q = r.bytes(kl, "key bytes");
        if (!q) return ckpt_reject(r, path);
        keys.emplace_back((const char*)q, (size_t)kl);
    }
    // 单单位最小字节随版本浮动：BE56 无 act_avg/val_bias，BE57 无 val_bias，BE58+ 齐全。
    const size_t unit_min = CKPT_UNIT_MIN_BYTES - (has_actavg ? 0 : 4) - (has_valbias ? 0 : 4);
    if (r.left() / unit_min < (size_t)N_u) { r.fail("unit section truncated"); return ckpt_reject(r, path); }

    struct RawUnit {
        float e, po, th, ga, me, de, ac, nt, ls, xu, rn, gr, rs, ux, uy, pw, pe, sp2, se2;
        float aa, vb;
        int al, ad, rf, ag, at, af;
        std::string name, world_s;
        int gen_u;
        float weights[6];
        std::vector<std::string> allies;
        uint32_t nr, nw;
    };
    std::vector<RawUnit> raws((size_t)N_u);
    for (uint32_t i = 0; i < N_u; ++i) {
        RawUnit& x = raws[i];
        x.e = r.f32("energy"); x.po = r.f32("pow"); x.th = r.f32("threshold"); x.ga = r.f32("gain"); x.me = r.f32("metab");
        x.de = r.f32("decay"); x.ac = r.f32("activation"); x.nt = r.f32("next_time"); x.ls = r.f32("lifespan"); x.xu = r.f32("spine");
        x.rn = r.f32("level"); x.gr = r.f32("plasticity"); x.rs = r.f32("restructures"); x.ux = r.f32("x"); x.uy = r.f32("y");
        if (!(x.rn >= 0.0f && x.rn <= 7.0f)) { r.fail("level out of range"); return ckpt_reject(r, path); }   // level 是分层数组下标
        x.pw = r.f32("pred_w"); x.pe = r.f32("pred_err"); x.sp2 = r.f32("self_pred"); x.se2 = r.f32("self_err");
        if (has_actavg) x.aa = r.f32("act_avg"); else x.aa = STD_SET(SNAP_ACT_AVG_DEFAULT);
        if (has_valbias) x.vb = r.f32("val_bias"); else x.vb = 0.0f;   // 旧档默认中性效价
        x.al = r.u8("alive"); x.ad = r.u8("advanced"); x.rf = r.u8("refractory"); x.ag = r.u8("age");
        x.at = r.u8("act_shares");
        x.af = (int)r.u32("act_conflicts");
        uint32_t nid = r.u32("name id");
        if (!r.ok()) return ckpt_reject(r, path);
        if (nid >= keys.size()) { r.fail("name key index"); return ckpt_reject(r, path); }
        x.name = keys[nid];
        uint32_t wid = r.u32("world id");
        if (!r.ok()) return ckpt_reject(r, path);
        if (wid >= keys.size()) { r.fail("world key index"); return ckpt_reject(r, path); }
        x.world_s = keys[wid];
        uint32_t ug = r.u32("unit gen");
        if (!r.ok()) return ckpt_reject(r, path);
        if (ug > 0x7FFFFFFFu) { r.fail("unit gen out of range"); return ckpt_reject(r, path); }
        x.gen_u = (int)ug;
        for (int j = 0; j < 6; j++) x.weights[j] = r.f32("weight");
        uint32_t na = r.u32("allies count");
        if (!r.ok()) return ckpt_reject(r, path);
        if ((uint64_t)na * 4 > r.left()) { r.fail("allies truncated"); return ckpt_reject(r, path); }
        x.allies.reserve(na);
        for (uint32_t j = 0; j < na; ++j) {
            uint32_t k = r.u32("ally key");
            if (!r.ok()) return ckpt_reject(r, path);
            if (k >= keys.size()) { r.fail("ally key index"); return ckpt_reject(r, path); }
            x.allies.push_back(keys[k]);
        }
        x.nr = r.u32("relations count");
        x.nw = r.u32("world_mem count");
        if (!r.ok()) return ckpt_reject(r, path);
    }

    std::vector<std::vector<std::pair<std::string, float>>> rels((size_t)N_u);
    for (uint32_t i = 0; i < N_u; ++i) {
        if ((uint64_t)raws[i].nr * 8 > r.left()) { r.fail("relations truncated"); return ckpt_reject(r, path); }
        for (uint32_t j = 0; j < raws[i].nr; ++j) {
            uint32_t k = r.u32("relation key");
            if (!r.ok()) return ckpt_reject(r, path);
            if (k >= keys.size()) { r.fail("relation key index"); return ckpt_reject(r, path); }
            float v = r.f32("relation value");
            if (!r.ok()) return ckpt_reject(r, path);
            rels[i].push_back({keys[k], v});
        }
    }

    std::vector<std::vector<Mem>> mems((size_t)N_u), wms((size_t)N_u);
    auto unpack_mem = [&](std::vector<Mem>& out, uint32_t count) -> bool {
        if ((uint64_t)count * CKPT_MEM_MIN_BYTES > r.left()) { r.fail("mem section truncated"); return false; }
        for (uint32_t j = 0; j < count; ++j) {
            int tid = (int)r.u8("mem type");
            uint32_t who_id = r.u32("mem who");
            if (!r.ok()) return false;
            if (who_id >= keys.size()) { r.fail("mem key index"); return false; }
            Mem m;
            m.type = type_name(tid);
            m.who = intern(keys[who_id]);
            m.val = r.f32("mem val");
            m.gen = (int)r.u32("mem gen");
            m.decay = r.f32("mem decay");
            m.log_decay = std::log(m.decay);
            int rflag = r.u8("mem run flag");
            m.hits = (int)r.u32("mem hits");
            if (has_mood) m.mood = r.f32("mem mood");
            if (rflag && tid == 10) {
                m.has_run = true;
                m.run_cost = r.f32("run cost");
                m.run_gain = r.f32("run gain");
                m.run_kind = "gain";
            }
            if (has_text) {
                uint32_t tlen = r.u32("text length");
                if (!r.ok()) return false;
                if (tlen > CKPT_MAX_TEXT_BYTES) { r.fail("text too long"); return false; }
                const uint8_t* q = r.bytes(tlen, "text bytes");
                if (!q) return false;
                if (tlen) m.text = std::string((const char*)q, (size_t)tlen);
            }
            if (!r.ok()) return false;
            out.push_back(std::move(m));
        }
        return true;
    };
    for (uint32_t i = 0; i < N_u; ++i) {
        uint32_t cnt = r.u32("mem count");
        if (!r.ok()) return ckpt_reject(r, path);
        if (!unpack_mem(mems[i], cnt)) return ckpt_reject(r, path);
    }
    for (uint32_t i = 0; i < N_u; ++i) {
        uint32_t cnt = r.u32("world_mem count");
        if (!r.ok()) return ckpt_reject(r, path);
        if (!unpack_mem(wms[i], cnt)) return ckpt_reject(r, path);
    }

    // g_pred_hist 恢复（带段标记·老档无此段则跳过）：先落临时表，成功后整体替换——失败不改运行态。
    std::unordered_map<uint32_t, std::pair<int, int>> pred_hist;
    if (r.left() >= 8) {
        uint32_t seg = r.u32("prog tag");
        if (seg == 0x50524F47u) {
            uint32_t phn = r.u32("prog count");
            if (!r.ok()) return ckpt_reject(r, path);
            if ((uint64_t)phn * 12 > r.left()) { r.fail("prog section truncated"); return ckpt_reject(r, path); }
            for (uint32_t _pi = 0; _pi < phn; ++_pi) {
                uint32_t _pk = r.u32("prog key");
                int _pok = (int)r.u32("prog ok");
                int _pal = (int)r.u32("prog all");
                pred_hist[_pk] = {_pok, _pal};
            }
        }
    }
    if (!r.ok()) return ckpt_reject(r, path);
    if (r.left() > 0) fprintf(stderr, "[snap] trailing %zu bytes ignored\n", r.left());

    world.clear();
    for (uint32_t i = 0; i < N_u; ++i) {
        RawUnit& x = raws[i];
        Unit u;
        u.name = x.name; u.world = atoi(x.world_s.c_str()); u.gen = x.gen_u;
        u.alive = (x.al != 0);
        u.activation = x.ac; u.refractory = x.rf;
        u.threshold = x.th; u.gain = x.ga; u.metab = x.me; u.energy = x.e; u.decay = x.de;
        for (int j = 0; j < 6; j++) u.weights[j] = x.weights[j];
        u.relations.clear();
        for (auto& kv : rels[i]) u.relations[intern(kv.first)] = kv.second;
        u.pow = x.po; u.key = x.world_s + ":" + u.name;
        u.key_id = intern(u.key);
        u.lifespan = x.ls; u.age = x.ag; u.next_time = x.nt;
        u.act_shares = x.at; u.act_conflicts = x.af;
        u.tier = (x.ad != 0) ? "advanced" : "basic";
        u.spine = x.xu; u.level = (int)x.rn; u.plasticity = x.gr; u.restructures = (int)x.rs;
        u.act_avg = x.aa;   // 稳态可塑性（旧档默认 0.4）
        u.val_bias = x.vb;   // 效价偏好（旧档默认 0）
        u.x = x.ux; u.y = x.uy;
        u.pred_w = x.pw; u.pred_err = x.pe;
        u.self_pred = x.sp2; u.self_err = x.se2;
        u.mem = std::move(mems[i]); u.world_mem = std::move(wms[i]);
        u.ensemble.clear();
        for (auto& _a : x.allies) u.ensemble.push_back(intern(_a));
        u.rng_state = splitmix64_mix((uint64_t)u.key_id * RNG_GOLDEN);   // 快照不含 rng_state·恢复按 key_id 重播种（同快照双跑一致）
        rebuild_unit_index(u);   // 索引重建（load 后）
        world.push_back(std::move(u));
    }
    g_pred_hist = std::move(pred_hist);
    gen = file_gen;
    return true;
}

// WAL
void append_wal(FILE* f, int gen, const StatsMap& stats) {
    if (!f) return;
    fprintf(f, "{\"gen\": %d, \"events\": [", gen);
    bool first = true;
    for (auto& kv : stats) {
        if (!first) fprintf(f, ", ");
        first = false;
        float v = static_cast<float>(kv.second);   // 统计快照按 float 落盘（显式窄化·设计内）
        if (v == (float)(int)v) fprintf(f, "{\"t\": \"%s\", \"n\": %d}", kv.first.c_str(), (int)v);
        else fprintf(f, "{\"t\": \"%s\", \"n\": %.10g}", kv.first.c_str(), v);
    }
    fprintf(f, "]}\n");
    fflush(f);
}
