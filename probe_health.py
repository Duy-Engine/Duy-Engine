#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""probe_health.py —— 演化机制健康探针（L1-L13 修订项）

外部只读检测器（不修器）：连引擎(39901) + 读 brain_saves/dec_lib.json + 读 logs 尾部（srv_err）
→ 输出机制健康报告（绿/黄/红 + 具体数字）。

- 零引擎改动·引擎零写。唯一写入 = 可选的自趋势缓存（--no-cache 关闭；默认 logs/.probe_health_state.json——logs/ 已 gitignore）
- 引擎在线（39901 有响应）：P1-P5 全探针；引擎停：P1/P2/P3 文件探针 + P4/P5 标「不可用」
- 退出码：0=全绿 1=有黄 2=有红 3=无判定数据（全灰/全不可用）

用法:
    python probe_health.py [--port 39901] [--base 引擎根目录] [--no-cache] [--state PATH]

判定阈值集中常量区（按健康实例实测 + 衰减动力学推导；按实际调）。

实现修订项:
  L1  gen 一律取 status.gen / query 存活 result.gen（total_gens=进程步数·恢复后脱节，不用）
  L2  P4 趋势 = 探针自身缓存文件（logs/.probe_health_state.json·引擎零写·--no-cache 纯只读）
  L3  引擎停: P1/P2/P3 文件退化 + P4/P5「引擎未运行·无痕迹快照」
  L4  P2 改「末轮 cohort 累计 top1 占比」（引擎无 per-render 数据·注明偏置——长命代码占比随库龄上漂·阈值待标定）
  L5/L12  P5 阈值：冻结 0.005 / 饱和 0.50 初值
  L6  引擎运行但演化线未启用（库内近 DECLIB_EVERY 代无收编条目）→ 全灰「机制未启用」不判红
  L7  P3 年轻库守卫：<2 个 last_seen 代（轮次不足）不判「收编机死」红
  L8  收编机死 vs 生态代码灭绝交叉：DEC 近窗 exec>0 才判收编机死；否则注「代码灭绝」
  L9  [dec-lib] 双形态解析（收编轮行 / reinject 行）
  L10 世界代际断裂检测：last_seen > 当前 gen（+ [dec-lib] 收编轮刻度回退）→ 过滤 + 注记
  L11 活条目窗口 2000 代=收编周期×4（常量）；样本 ≤64/轮噪声已在阈值余量中考虑
  L13 探针不 step 引擎（趋势间隔由引擎自然运行形成·间隔 <100 代时只提示不判）

`external_triggers.log` 无机制读取方；L6/L10 由 dec_lib.json 的 last_seen_gen 与 [dec-lib] 收编轮行判定。
"""
import json
import os
import re
import socket
import sys
import time
from pathlib import Path

# ---------------- 常量区（阈值集中·便于改） ----------------
PORT = 39901
SOCK_TIMEOUT = 5.0            # 连接/单次读超时（秒）
def _read_orchestrator_period(task, default):
    """周期真源 = brain_saves/orchestrator.json（任务编排器声明表）·读不到回退 default"""
    import json, os
    try:
        p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "brain_saves", "orchestrator.json")
        with io.open(p, encoding="utf-8", errors="replace") as f:
            for t in json.load(f).get("tasks", []):
                if t.get("name") == task:
                    return int(t.get("every", default))
    except Exception:
        pass
    return default

DECLIB_EVERY = _read_orchestrator_period("dec_lib_collect", 500)   # 引擎收编周期（任务编排器声明表真源·不再读源码常量）
LIVE_WINDOW = 2000            # 活条目窗口 = 收编周期×4（>2000 代未现 = 僵尸）
P1_YELLOW_TOP1 = 0.30         # P1 top1 占比黄线
P1_RED_TOP1 = 0.50            # P1 top1 占比红线（执行坍缩到单一代码）
P1_RED_LIVE_LT = 5            # P1 活条目少于 5 → 红（多样性枯竭）
P2_YELLOW_MODAL = 0.30        # P2 modal 占比黄线（cohort 累计口径）
P2_RED_MODAL = 0.50           # P2 modal 占比红线
P3_YELLOW_ZOMBIE = 0.60       # P3 僵尸率黄线（生态停止流动·代码不进不出）
P4_WARMUP_GENS = 100          # P4 冷启动期（gen<N 且 n=0 不判红）
P4_W_DEAD_FRAC = 0.001        # P4 w≈0 判定：w < n×此值（≈全部痕迹衰减 ~30 代）
P5_MEAN_FROZEN = 0.005        # P5 痕迹冻结黄线（均值低于此 → 痕迹整体陈旧/写回减弱）
P5_MEAN_SAT = 0.50            # P5 痕迹饱和黄线（高于此 → 写回风暴/decay 失效疑似）
TREND_MIN_GAP = 100           # P4 趋势最小代距（验收 3：间隔 >100 代显示趋势）
LOG_TAIL_BYTES = 1 << 20      # 日志尾部读取上限（1MB·日志随引擎重启轮转·只尾读）
SCALE_SLACK = DECLIB_EVERY * 3 // 2   # 刻度回退注记阈值（750 代）

RE_DECLIB_ROUND = re.compile(r'^\[dec-lib\] gen=(\d+) new=(\d+) total=(\d+) sampled=(\d+)\s*$')
RE_DECLIB_REINJ = re.compile(r'^\[dec-lib\] reinject=(\d+) pool=(\d+)\s*$')

# ---------------- 基础读取 ----------------

def log_tail_lines(path, max_bytes=LOG_TAIL_BYTES):
    """读文件尾部（只尾读·不假设历史完整——日志随引擎重启轮转）"""
    try:
        with open(path, 'rb') as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - max_bytes))
            data = f.read()
        return data.decode('utf-8', errors='replace').splitlines()
    except OSError:
        return []


def parse_declib_rows(lines):
    """解析 [dec-lib] 双形态行（L9）→ (rounds:[{gen,new,total,sampled}], reinjects:[{n,pool}])"""
    rounds, reinjects = [], []
    for ln in lines:
        m = RE_DECLIB_ROUND.match(ln)
        if m:
            rounds.append({'gen': int(m.group(1)), 'new': int(m.group(2)),
                           'total': int(m.group(3)), 'sampled': int(m.group(4))})
            continue
        m = RE_DECLIB_REINJ.match(ln)
        if m:
            reinjects.append({'n': int(m.group(1)), 'pool': int(m.group(2))})
    return rounds, reinjects


def load_dec_lib(path):
    """brain_saves/dec_lib.json → [{render,first_gen,last_seen_gen,exec_count}]；读不到返回 None"""
    try:
        with open(path, 'r', encoding='utf-8') as f:
            d = json.load(f)
        es = d.get('entries', []) if isinstance(d, dict) else []
        out = []
        for e in es:
            if not isinstance(e, dict) or 'render' not in e:
                continue
            out.append({
                'render': str(e.get('render', '')),
                'first_gen': int(e.get('first_gen', 0) or 0),
                'last_seen_gen': int(e.get('last_seen_gen', 0) or 0),
                'exec_count': int(e.get('exec_count', 0) or 0),
            })
        return out
    except (OSError, ValueError):
        return None


# ---------------- 引擎交互（brain_client.py 同款 socket·JSON 行·只读） ----------------

def engine_query(reqs, port=PORT, timeout=SOCK_TIMEOUT):
    """一次连接发多个只读请求 → 响应列表；连接失败返回 None"""
    try:
        s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
    except OSError:
        return None
    try:
        f = s.makefile('rb')
        s.settimeout(timeout)
        resps = []
        for req in reqs:
            s.sendall((json.dumps(req, ensure_ascii=False) + '\n').encode('utf-8'))
            line = f.readline()
            if not line:
                return None
            resps.append(json.loads(line.decode('utf-8')))
        return resps
    except (OSError, ValueError):
        return None
    finally:
        try:
            s.close()
        except OSError:
            pass


def fetch_engine_state(port=PORT):
    """→ dict(online, gen, units, alive, exp_n, exp_w) 或 online=False"""
    resps = engine_query([
        {'cmd': 'status'},
        {'cmd': 'query', 'kind': '存活'},
        {'cmd': 'query', 'kind': '概念', 'who': 'code:exp'},   # who 精确过滤
    ], port=port)
    if resps is None:
        return {'online': False}
    st, alive_q, exp_q = resps
    gen = st.get('gen')
    units = st.get('units')
    alive = None
    if isinstance(alive_q.get('result'), dict):
        r = alive_q['result']
        gen = gen if gen is not None else r.get('gen')
        units = units if units is not None else r.get('total')
        alive = r.get('alive')
    n = w = 0
    er = exp_q.get('result', {}) if isinstance(exp_q, dict) else {}
    for c in er.get('concepts', []) or []:
        if c.get('who') == 'code:exp':
            n = int(c.get('n', 0) or 0)
            w = float(c.get('w', 0.0) or 0.0)
    return {'online': True, 'gen': gen, 'units': units, 'alive': alive,
            'exp_n': n, 'exp_w': w}


# ---------------- 判定实现（每探针返回 (行文本, 判定, 灰态)） ----------------
# 判定: '绿'|'黄'|'红'；灰态 True = 不计入绿黄红统计（无数据/不可用/机制未启用/冷启动）

def verdict_of(v):
    return '红' if v == 2 else ('黄' if v == 1 else '绿')


def probe_p1(entries, gen_now):
    """P1 代码多样性参与率（坍缩检测·AMX participation ratio 类比）
    top1 = max(ec)/Σ(ec)；活条目 = ec>0 且 last_seen 距今 <2000。"""
    judged = [e for e in entries if e['last_seen_gen'] <= gen_now]   # L10 过滤超前（旧世界遗留）
    if not judged:
        return '[P1 参与率] 无数据（库内无 <= 当前 gen 的条目·世界代际断裂）', None, True
    n = len(judged)
    total_ec = sum(e['exec_count'] for e in judged)
    top = max(e['exec_count'] for e in judged)
    top1 = (top / total_ec) if total_ec > 0 else 0.0
    live = sum(1 for e in judged
               if e['exec_count'] > 0 and gen_now - e['last_seen_gen'] < LIVE_WINDOW)
    v = 0
    why = ''
    if top1 > P1_RED_TOP1:
        v, why = 2, '（top1>%.2f 执行坍缩到单一代码）' % P1_RED_TOP1
    elif live < P1_RED_LIVE_LT and (len(judged) >= P1_RED_LIVE_LT or len(set(
            e['last_seen_gen'] for e in judged)) >= 2):
        v, why = 2, '（活条目<%d 多样性枯竭）' % P1_RED_LIVE_LT
    elif live < P1_RED_LIVE_LT:
        v, why = 1, '（活条目<%d·库规模不足·观察——总条目本身不足，非枯竭）' % P1_RED_LIVE_LT
    elif top1 > P1_YELLOW_TOP1:
        v, why = 1, '（top1>%.2f 参与率集中）' % P1_YELLOW_TOP1
    txt = '[P1 参与率] entries=%d live=%d top1=%.2f 判定=%s%s' % (n, live, top1, verdict_of(v), why)
    return txt, verdict_of(v), False


def probe_p2(entries, gen_now, rnote):
    """P2 执行置换检验（L4 修订：cohort 累计占比近似——引擎无 per-render 数据·无真置换）
    口径：末轮 cohort = last_seen == 最近收编轮（≤当前 gen）；modal = top1 ec / cohort Σec。
    局限：ec 为跨轮累计 → 长命代码占比随库龄上漂·阈值待按实际标定。"""
    judged = [e for e in entries if e['last_seen_gen'] <= gen_now]
    if not judged:
        return '[P2 置换] 无数据（同上·库条目均超前当前 gen）', None, True
    round_gen = max(e['last_seen_gen'] for e in judged)
    cohort = [e for e in judged if e['last_seen_gen'] == round_gen]
    csum = sum(e['exec_count'] for e in cohort)
    if csum <= 0:
        return '[P2 置换] 无数据（cohort 累计执行 0）', None, True
    modal = max(e['exec_count'] for e in cohort) / csum
    v = 0
    why = ''
    if modal > P2_RED_MODAL:
        v, why = 2, '（modal>%.2f 单一代码主导·选择失效）' % P2_RED_MODAL
    elif modal > P2_YELLOW_MODAL:
        v, why = 1, '（modal>%.2f 集中）' % P2_YELLOW_MODAL
    note = rnote or '（cohort 累计占比近似·引擎内无真置换·长命代码占比上漂待标定）'
    txt = '[P2 置换] modal=%.2f cohort=%d 轮=%d 判定=%s%s %s' % (
        modal, len(cohort), round_gen, verdict_of(v), why, note)
    return txt, verdict_of(v), False


def probe_p3(entries, gen_now, online, dec_recent):
    """P3 收编新鲜度：僵尸率（last_seen 距今>2000·黄>0.6）；收编机死（L7 年轻库守卫 + L8 DEC 交叉·仅在线判）"""
    judged = [e for e in entries if e['last_seen_gen'] <= gen_now]
    if not judged:
        return '[P3 新鲜度] 无数据（同上）', None, True
    n = len(judged)
    zombie = sum(1 for e in judged if gen_now - e['last_seen_gen'] >= LIVE_WINDOW)
    rate = zombie / n
    v = 0
    why = ''
    if rate > P3_YELLOW_ZOMBIE:
        v, why = 1, '（僵尸率>%.2f 生态停止流动·代码不进不出）' % P3_YELLOW_ZOMBIE
    if online:
        maxls = max(e['last_seen_gen'] for e in judged)
        distinct = len(set(e['last_seen_gen'] for e in judged))
        age = gen_now - maxls
        if distinct >= 2 and age > DECLIB_EVERY * 1.5:     # 有历史轮且错过 ≥1.5 周期
            if dec_recent:
                v, why = 2, '（收编机死：库 last_seen 冻结 >%d 代而代码仍在执行）' % int(age)
            elif v == 0:
                v, why = 1, '（库 last_seen 冻结 >%d 代·代码近窗无执行——疑似生态代码灭绝）' % int(age)
    elif zombie == 0:
        why = '（引擎未运行·收编活性不可判·僵尸率仅库内相对）'
    txt = '[P3 新鲜度] zombie=%d/%d=%.2f 判定=%s%s' % (zombie, n, rate, verdict_of(v), why)
    return txt, verdict_of(v), False


def probe_p4(engine, cache_path):
    """P4 学习环活性（query 概念 who=code:exp·n/w）·趋势来自探针自身缓存（L2）"""
    if not engine['online']:
        return '[P4 学习环] 不可用（引擎未运行·无痕迹快照）', None, True, None
    if engine['gen'] is None:
        return '[P4 学习环] 不可用（status.gen 缺失）', None, True, None
    n, w = engine['exp_n'], engine['exp_w']
    gen = engine['gen']
    if gen < P4_WARMUP_GENS and n == 0:
        return ('[P4 学习环] n=0 判定=灰（冷启动期 gen<%d·未到写回窗口）' % P4_WARMUP_GENS,
                None, True, None)
    v = 0
    why = ''
    if n == 0:
        v, why = 2, '（n=0 学习环死·写回没发生——规则未生效时宏观照常）'
    elif w < 0:
        v, why = 2, '（w<0 负痕迹污染·clamp 失效）'
    elif w < n * P4_W_DEAD_FRAC:
        v, why = 2, '（w≈0 写回停滞·痕迹已全部衰减）'
    trend = ''
    if cache_path:
        if cache_path.exists():
            try:
                prev = json.loads(cache_path.read_text(encoding='utf-8'))
                dg = gen - int(prev.get('gen', gen))
                if dg >= TREND_MIN_GAP:
                    dn = n - int(prev.get('n', n))
                    dw = w - float(prev.get('w', w))
                    trend = '（Δ%d代: n%+d w%+.1f）' % (dg, dn, dw)
                elif dg > 0:
                    trend = '（距上次 %d 代·<100 无趋势）' % dg
            except (OSError, ValueError, KeyError):
                pass
        if not trend:
            trend = '（首次运行·无基线）'
    txt = '[P4 学习环] n=%d w=%+.1f 判定=%s%s%s' % (n, w, verdict_of(v), why, trend)
    return txt, verdict_of(v), False, (gen, n, w)


def probe_p5(engine):
    """P5 痕迹质量（均值 w/n·L5/L12 重标定：分母含衰减陈旧条目→结构性偏低·阈值初值）"""
    if not engine['online']:
        return '[P5 痕迹质量] 不可用（引擎未运行·无痕迹快照）', None, True
    n, w = engine['exp_n'], engine['exp_w']
    if n == 0:
        return '[P5 痕迹质量] 无痕迹（n=0·见 P4）', None, True
    mean = w / n
    v = 0
    why = ''
    if mean < P5_MEAN_FROZEN:
        v, why = 1, '（均值<%.3f 痕迹冻结·无动态）' % P5_MEAN_FROZEN
    elif mean > P5_MEAN_SAT:
        v, why = 1, '（均值>%.2f 痕迹饱和·写回风暴/decay 失效疑似）' % P5_MEAN_SAT
    txt = '[P5 痕迹质量] 均值=%.4f 判定=%s%s' % (mean, verdict_of(v), why)
    return txt, verdict_of(v), False


# ---------------- 主流程 ----------------

def main():
    argv = sys.argv[1:]
    port = PORT
    base = os.path.dirname(os.path.abspath(__file__))
    allow_cache = True
    state_path = None
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '--port' and i + 1 < len(argv):
            port = int(argv[i + 1]); i += 2
        elif a == '--base' and i + 1 < len(argv):
            base = argv[i + 1]; i += 2
        elif a == '--no-cache':
            allow_cache = False; i += 1
        elif a == '--state' and i + 1 < len(argv):
            state_path = argv[i + 1]; i += 2
        elif a in ('-h', '--help'):
            print(__doc__)
            return 0
        else:
            print('未知参数: %s（--help 看用法）' % a, file=sys.stderr)
            return 3
    if state_path is None:
        state_path = os.path.join(base, 'logs', '.probe_health_state.json')   # logs/ gitignore·不脏 git 状态
    cache_path = Path(os.path.abspath(state_path)) if allow_cache else None

    def rp(*parts):
        return os.path.join(base, *parts)

    dec_lib_path = rp('brain_saves', 'dec_lib.json')
    err_log_path = rp('logs', 'brain_srv_err.log')

    engine = fetch_engine_state(port=port)
    online = engine['online']

    entries = load_dec_lib(dec_lib_path)

    # ---- 日志解析（只尾读） ----
    # 演化线是否在跑：由 dec_lib.json 的 last_seen_gen 判定；
    #   库内存在「近 DECLIB_EVERY 代内被见过」的条目 = 收编机在跑 = 演化线启用。
    err_lines = log_tail_lines(err_log_path)
    declib_rounds, _ = parse_declib_rows(err_lines)
    last_round_row = declib_rounds[-1] if declib_rounds else None

    # ---- 演化线启用判定（在线）----
    mechanism_on = None          # None=离线/不可判
    dec_recent = False           # 库内近 DECLIB_EVERY 代内是否有执行（在线才有意义）
    if online and engine['gen'] is not None:
        g = engine['gen']
        young = g < DECLIB_EVERY      # 冷启动窗：不足一个收编周期时不判"未启用"
        if entries:
            le = [e['last_seen_gen'] for e in entries if e['last_seen_gen'] <= g]
            if le:
                dec_recent = max(le) >= g - DECLIB_EVERY
                mechanism_on = dec_recent or young
            else:
                mechanism_on = young
        else:
            mechanism_on = young          # 刚开始无库属正常；之后仍无 = 未启用

    # ---- 引擎头行 ----
    if online:
        g = engine['gen']
        uu = str(engine['units']) if engine['units'] is not None else '-'
        aa = str(engine['alive']) if engine['alive'] is not None else '-'
        head = '[引擎] gen=%s units=%s alive=%s 状态=运行中' % (g, uu, aa)
        if mechanism_on is False:
            head += '·演化线未启用（库内近 %d 代无收编·--code-decision 缺省关）' % DECLIB_EVERY
    else:
        head = '[引擎] 状态=未运行（文件探针模式）'

    # ---- gen 确定（L1：在线=status.gen；离线=库内最大 last_seen）+ 断裂注记（L10） ----
    gen_now = engine.get('gen') if online else None
    notes = []
    if gen_now is None:
        if entries:
            gen_now = max(e['last_seen_gen'] for e in entries)
            head += ' gen=%d←dec_lib 最大 last_seen' % gen_now
        else:
            gen_now = 0
    if entries:
        stale = [e for e in entries if e['last_seen_gen'] > gen_now]
        if stale:
            who = '当前世界 gen=%s' % gen_now if online else '文件模式 gen=%d（库内最大）' % gen_now
            notes.append('[注] 代际断裂: %d 条 last_seen 超前 %s（上世界遗留·跨世界不清库）——已过滤不参与判定' % (
                len(stale), who))
    if not online and entries:
        # 文件模式的刻度回退注记由 [dec-lib] 收编轮行判定（下方 elif 分支）。
        if last_round_row is not None and last_round_row['gen'] < gen_now - SCALE_SLACK:
            notes.append('[注] 世界刻度回退: 日志最近收编轮 gen=%d 远小于库内刻度 %d（同上）' % (
                last_round_row['gen'], gen_now))
    elif last_round_row is not None and online:
        notes.append('[注] 最近收编轮 gen=%d（new=%d sampled=%d）' % (
            last_round_row['gen'], last_round_row['new'], last_round_row['sampled']))

    # ---- 各探针 ----
    rows = []
    mech_off = online and mechanism_on is False
    if entries is None:
        rows.append(('[P1 参与率] 无数据（找不到 dec_lib.json）', None, True))
        rows.append(('[P2 置换] 无数据（同上）', None, True))
        rows.append(('[P3 新鲜度] 无数据（同上）', None, True))
    elif mech_off:
        rows.append(('[P1 参与率] 灰（演化线未启用·无当前世界收编数据）', None, True))
        rows.append(('[P2 置换] 灰（演化线未启用·无当前世界收编数据）', None, True))
        rows.append(('[P3 新鲜度] 灰（演化线未启用·无当前世界收编数据）', None, True))
    else:
        rnote = ''
        if entries and last_round_row is not None:
            le = [e['last_seen_gen'] for e in entries if e['last_seen_gen'] <= gen_now]
            if le and max(le) != last_round_row['gen']:
                rnote = '（注: 日志最近收编轮 gen=%d ≠ 库内末轮 %d·刻度混杂·判定参考性弱）' % (
                    last_round_row['gen'], max(le))
        rows.append(probe_p1(entries, gen_now))
        rows.append(probe_p2(entries, gen_now, rnote))
        rows.append(probe_p3(entries, gen_now, online, dec_recent))

    p4_txt, p4_v, p4_gray, p4_state = probe_p4(engine, cache_path)
    if mech_off:
        p4_txt, p4_v, p4_gray, p4_state = (
            '[P4 学习环] 灰（演化线未启用·无痕迹数据）', None, True, None)
    rows.append((p4_txt, p4_v, p4_gray))
    p5_txt, p5_v, p5_gray = probe_p5(engine)
    if mech_off:
        p5_txt, p5_v, p5_gray = ('[P5 痕迹质量] 灰（演化线未启用·无痕迹数据）', None, True)
    rows.append((p5_txt, p5_v, p5_gray))

    # ---- 输出 ----
    print(head)
    counts = {'绿': 0, '黄': 0, '红': 0}
    gray_n = 0
    for txt, v, gray in rows:
        print(txt)
        if gray or v is None:
            gray_n += 1
        else:
            counts[v] += 1
    for note in notes:
        print(note)
    judged = sum(counts.values())
    if judged == 0:
        summary = '无判定数据'
        advice = '引擎未运行且无库/演化线未启用——需 --code-decision 开启的长跑实例'
        exit_code = 3
    else:
        summary = '%d绿 %d黄 %d红' % (counts['绿'], counts['黄'], counts['红'])
        if counts['红'] > 0:
            advice = '见上红项（检测器不修器·修走演化设计线）'
            exit_code = 2
        elif counts['黄'] > 0:
            advice = '观察黄项·暂不操作'
            exit_code = 1
        else:
            advice = '无操作'
            exit_code = 0
        if gray_n:
            advice += '（%d 项灰/不可用）' % gray_n
    print('=== 汇总: %s === 建议: %s' % (summary, advice))

    # ---- 趋势缓存（L2：探针自身缓存·引擎零写；--no-cache 纯只读） ----
    if p4_state is not None and cache_path is not None:
        try:
            cache_path.parent.mkdir(parents=True, exist_ok=True)
            cache_path.write_text(json.dumps(
                {'gen': p4_state[0], 'n': p4_state[1], 'w': p4_state[2],
                 'at': time.strftime('%Y-%m-%d %H:%M:%S')}), encoding='utf-8')
        except OSError as e:
            print('[注] 趋势缓存写入失败（不影响判定）: %s' % e, file=sys.stderr)
    return exit_code


if __name__ == '__main__':
    sys.exit(main())
