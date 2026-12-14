# -*- coding: utf-8 -*-
"""perm_optimize —— 排列工坊（外部模具·引擎零改动）

职责：
  1. 读 brain_rules.json 多步规则 → 步依赖图（producer 写 var/out → consumer 读 $name/boost_var）
  2. 拓扑合法排列枚举（≤720）+ 关键路径调度（成本表驱动·解析解）
  3. 实测账本当先验（logs/perm_ledger.json）——收敛且优于恒等 ≥5% 才达到应用门槛
  4. --apply：把达标推荐序写回规则 steps（绝对顺序·数据文件只改目标条目）+ TCP reload primitives + 模具账本
  5. 成本表来源 = logs/op_cost.json（采样器宿主产数据·引擎不引入采样钩子）

设计原则（避免引擎内版本振荡的经验总结）：
  - 一律「装载序绝对下标」记账：写回后的 steps 顺序就是新基准，不存相对排列
  - 严格数据流约束：producer-before-consumer 永不破坏（破坏 = 读到上一代旧值）
"""
import json, re, sys, os, time, socket, argparse, hashlib

DEFAULT_RULES = os.path.join(os.path.dirname(__file__), "..", "brain_saves", "brain_rules.json")
DEFAULT_COST = os.path.join(os.path.dirname(__file__), "..", "logs", "op_cost.json")
DEFAULT_LEDGER = os.path.join(os.path.dirname(__file__), "..", "logs", "perm_ledger.json")
DEFAULT_SIDECAR = os.path.join(os.path.dirname(__file__), "..", "brain_saves", "rules_perm.json")
MOLD_LEDGER = os.path.join(os.path.dirname(__file__), "..", "logs", "perm_mold.json")

# 机制数值说明：模具侧数值全部在此注明类别与理由：
TOPO_CAP = 720        # 编译期结构：排列枚举上限（4! = 24·5! = 120·6! = 720——超过只报数量不枚举）
APPLY_MIN_GAIN = 0.05  # 机制门槛：实测账本收敛且优于恒等 ≥5% 才允许写回
DEFAULT_OP_NS = 500.0  # 基础设施调参：成本表缺失算子的默认单步成本（量级中位·只影响排序不影响正确性）
# 原语 op → VM op 近似映射（成本表按 VM op 计量；近似只影响关键路径排序·不影响拓扑合法性）
OP_COST_MAP = {
    "GEN_MEM": "write_mem", "EXEC_MEM": "mem_exec", "MEASURE": "measure",
    "CLEAR_MEM": "write_mem", "SCALE_MEM": "write_mem", "WRITE_MEM": "write_mem",
    "COND": "cond", "PROBE_SENSE": "probe_sense",
}
# 步的表达式字段（'e' 类·consumer 的 $name 读源）
EXPR_FIELDS = ["val_expr", "prob", "cond", "base", "gain", "scale", "rate", "threshold"]
VAR_RE = re.compile(r"\$([A-Za-z_][\w:]*)")


def load_cost_table(path):
    """logs/op_cost.json → {vm_op: ns_per_exec}"""
    try:
        d = json.load(open(path, encoding="utf-8"))
    except FileNotFoundError:
        print(f"[成本表] 未找到 {path}——全部用默认 {DEFAULT_OP_NS}ns")
        return {}
    return {e["op"]: float(e["ns_per_exec"]) for e in d.get("ops", []) if "op" in e}


def step_cost_ns(st, cost):
    """步成本 ≈ 其 op 的 VM 成本（近似·文档化于 OP_COST_MAP）"""
    vm = OP_COST_MAP.get(st.get("op", ""), st.get("op", "").lower())
    return cost.get(vm, cost.get(st.get("op", ""), DEFAULT_OP_NS))


def step_reads(st):
    """consumer 读集：表达式字段 $name + boost_var"""
    reads = set()
    for f in EXPR_FIELDS:
        v = st.get(f)
        if isinstance(v, str):
            reads.update(VAR_RE.findall(v))
    if st.get("boost_var"):
        reads.add(st["boost_var"])
    return reads


def step_writes(st):
    """producer 写集：var / out 槽"""
    w = set()
    if st.get("var"):
        w.add(st["var"])
    if st.get("out"):
        w.add(st["out"])
    return w


def build_edges(steps):
    """DAG 边：i → j 若 i 的写 ∈ j 的读（严格数据流·i 必须在 j 前）"""
    n = len(steps)
    writes = [step_writes(s) for s in steps]
    edges = [set() for _ in range(n)]
    for j in range(n):
        reads = step_reads(steps[j])
        for i in range(n):
            if i != j and writes[i] & reads:
                edges[i].add(j)
    return edges


def topo_orders(n, edges, cap=TOPO_CAP):
    """拓扑合法全序枚举（返回 (orders, truncated)）"""
    orders, truncated = [], False
    used = [False] * n
    indeg = [len(edges[i]) for i in range(n)]  # 此处 edges[i] = i 指向的消费者
    # 反向：需要「无未放生产者」判定 → 直接用已放集合判断
    placed = set()

    def rec(seq):
        nonlocal truncated
        if truncated:
            return
        if len(seq) == n:
            orders.append(list(seq))
            if len(orders) >= cap:
                truncated = True
            return
        for i in range(n):
            if not used[i] and all((p in placed) for p in range(n)
                                   if i in edges[p]):
                used[i] = True
                placed.add(i)
                seq.append(i)
                rec(seq)
                seq.pop()
                placed.discard(i)
                used[i] = False

    rec([])
    return orders, truncated


def critical_path_order(n, edges, costs):
    """关键路径调度：priority = 到汇的最长路（含自身）·ready 集合贪心取最高"""
    # 记忆化：longest(i) = cost[i] + max(longest(j) for j in edges[i], default 0)
    memo = {}

    def longest(i):
        if i in memo:
            return memo[i]
        best = costs[i] + max((longest(j) for j in edges[i]), default=0.0)
        memo[i] = best
        return best

    pri = [longest(i) for i in range(n)]
    order, placed = [], set()
    while len(order) < n:
        ready = [i for i in range(n)
                 if i not in placed and all(p in placed for p in range(n) if i in edges[p])]
        pick = max(ready, key=lambda i: (pri[i], -i))
        order.append(pick)
        placed.add(pick)
    return order, pri


def basis_hash(steps):
    """基准指纹：当前 steps 的 op 序列哈希（账本换基准检测用）"""
    return hashlib.sha1(json.dumps([s.get("op") for s in steps]).encode()).hexdigest()[:10]


def load_ledger_priors(path, rules):
    """实测账本 → {rule_id: {order_abs, gain, converged}}（perm 是测量时基准下的相对排列 → 绝对序合成）"""
    try:
        d = json.load(open(path, encoding="utf-8"))
    except FileNotFoundError:
        return {}
    out = {}
    for r in rules:
        rid = r["id"]
        e = d.get(rid)
        if not e or not e.get("recommended") or len(e["recommended"]) != len(r["steps"]):
            continue
        rec = e["recommended"]
        # 账本存的是「相对当时基准的执行序」——测量时基准 = 恒等（规则未重排过）
        # ⇒ 相对执行序 = 绝对序（exactly the permutation applied to identity layout）
        idm = next((p["ms_per_gen"] for p in e.get("perms", []) if p["perm"] == list(range(len(rec)))), None)
        recm = e.get("ms_per_gen")
        gain = (idm - recm) / idm if (idm and recm) else 0.0
        out[rid] = {"order_abs": rec, "gain": gain, "converged": bool(e.get("converged")),
                    "meets_bar": bool(e.get("converged")) and gain >= APPLY_MIN_GAIN}
    return out


def analyze(rules, cost, priors, excludes):
    rows = []
    for r in rules:
        rid = r["id"]
        steps = r["steps"]
        if len(steps) < 2 or rid in excludes:
            continue
        edges = build_edges(steps)
        costs = [step_cost_ns(s, cost) for s in steps]
        orders, truncated = topo_orders(len(steps), edges)
        cp_order, pri = critical_path_order(len(steps), edges, costs)
        prior = priors.get(rid)
        # 推荐合成：实测账本达标 > 关键路径解析（达标 = 收敛+≥5%·解析序只作候选报告）
        pick, why = None, ""
        if prior and prior["meets_bar"] and tuple(prior["order_abs"]) != tuple(range(len(steps))):
            pick, why = prior["order_abs"], f"实测账本（收敛·增益 {prior['gain']*100:.1f}% ≥ {APPLY_MIN_GAIN*100:.0f}% 门槛）"
        elif cp_order != list(range(len(steps))):
            pick, why = cp_order, "关键路径解析候选（无达标实测·仅报告不写回）"
        rows.append({"id": rid, "n": len(steps), "edges": {i: sorted(e) for i, e in enumerate(edges) if e},
                     "topo_count": len(orders), "topo_truncated": truncated,
                     "cp_order": cp_order, "prior": prior, "pick": pick, "why": why,
                     "apply": bool(pick and prior and prior["meets_bar"])})
    return rows


def apply_orders(rules_path, plan, ledger_path):
    """写回（绝对顺序）+ 模具账本。返回改动规则 id 清单"""
    d = json.load(open(rules_path, encoding="utf-8"))
    changed = []
    for row in plan:
        if not row["apply"]:
            continue
        r = next(x for x in d["rules"] if x["id"] == row["id"])
        assert len(r["steps"]) == row["n"]
        old_ops = [s.get("op") for s in r["steps"]]
        r["steps"] = [r["steps"][i] for i in row["pick"]]
        changed.append({"id": row["id"], "from": old_ops,
                        "to": [s.get("op") for s in r["steps"]],
                        "order_abs": row["pick"], "basis": basis_hash(r["steps"])})
    if changed:
        json.dump(d, open(rules_path, "w", encoding="utf-8"), ensure_ascii=False, indent=2)
        led = []
        if os.path.exists(ledger_path):
            led = json.load(open(ledger_path, encoding="utf-8"))
        led.append({"ts": time.strftime("%Y-%m-%d %H:%M:%S"), "applied": changed})
        os.makedirs(os.path.dirname(ledger_path), exist_ok=True)
        json.dump(led, open(ledger_path, "w", encoding="utf-8"), ensure_ascii=False, indent=2)
    return changed


def reload_engine(port=39901, host="127.0.0.1", timeout=10):
    s = socket.create_connection((host, port), timeout=timeout)
    s.sendall(b'{"cmd":"reload","what":"primitives"}\n')
    resp = json.loads(s.makefile().readline())
    s.close()
    return resp


def self_test():
    """合成用例：依赖检测 / 拓扑枚举 / 关键路径 / 门槛逻辑"""
    ok = True

    def chk(name, cond):
        nonlocal ok
        print(("  ✓ " if cond else "  ✗ ") + name)
        ok = ok and cond

    # 1) 线性链：唯一合法序
    chain = [{"op": "MEASURE", "var": "a"}, {"op": "GEN_MEM", "val_expr": "$a"}]
    e = build_edges(chain)
    chk("线性链依赖边 0→1", e == [{1}, set()])
    o, tr = topo_orders(2, e)
    chk("线性链唯一合法序", o == [[0, 1]] and not tr)

    # 2) 独立步：n! 全枚举
    ind = [{"op": "GEN_MEM", "concept": "开放", "prob": "$trig:a > 0.5"},
           {"op": "GEN_MEM", "concept": "拒绝", "prob": "$trig:b > 0.5"},
           {"op": "GEN_MEM", "concept": "连通", "prob": "$trig:c > 0.5"}]
    o, _ = topo_orders(3, build_edges(ind))
    chk("独立步 3! = 6 全枚举", len(o) == 6)

    # 3) boost_var 读边
    bv = [{"op": "EXEC_MEM", "var": "x"}, {"op": "GEN_MEM", "boost_var": "x"}]
    chk("boost_var 读边", build_edges(bv) == [{1}, set()])

    # 4) 关键路径：贵步靠前（GEN_MEM 1200 > MEASURE 758·consumer 依赖 1→2）
    cost = {"measure": 758.0, "mem_exec": 129.0, "write_mem": 1200.0}
    r3 = [{"op": "MEASURE", "var": "exp"}, {"op": "EXEC_MEM", "var": "cd"}, {"op": "GEN_MEM", "val_expr": "$cd"}]
    o, _ = topo_orders(3, build_edges(r3))
    cp, pri = critical_path_order(3, build_edges(r3), [step_cost_ns(s, cost) for s in r3])
    chk("关键路径序 [1,2,0]（与实测收敛一致）", cp == [1, 2, 0])
    chk("关键路径序拓扑合法", cp in o)

    # 5) 枚举上限截断
    big = [{"op": "GEN_MEM", "concept": f"c{i}"} for i in range(7)]  # 7! = 5040 > 720
    o, tr = topo_orders(7, build_edges(big))
    chk("枚举上限截断（720）", tr and len(o) == TOPO_CAP)

    # 6) 门槛：未收敛 / 增益不足 → 不应用
    pr = {"r": {"order_abs": [1, 0], "gain": 0.023, "converged": False, "meets_bar": False}}
    rules = [{"id": "r", "steps": [{"op": "GEN_MEM", "concept": "a"}, {"op": "GEN_MEM", "concept": "b"}]}]
    rows = analyze(rules, {}, pr, set())
    chk("未收敛账本不应用", not rows[0]["apply"])
    pr2 = {"r": {"order_abs": [1, 0], "gain": 0.08, "converged": True, "meets_bar": True}}
    rows = analyze(rules, {}, pr2, set())
    chk("收敛+≥5% 达标应用", rows[0]["apply"] and rows[0]["pick"] == [1, 0])
    print("自测", "全部通过 ✓" if ok else "存在失败 ✗")
    return ok


def export_duy(rules, outdir, excludes):
    """规则 → .duy 产物（渲染器复用 verify_extract.duy_dump·含转义与 while body）"""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from verify_extract import duy_dump
    os.makedirs(outdir, exist_ok=True)
    n = 0
    for r in rules:
        if len(r["steps"]) < 2 or r["id"] in excludes:
            continue
        txt = "# rule " + r["id"] + "\n# permute none\n" + duy_dump(r["steps"])
        with open(os.path.join(outdir, r["id"] + ".duy"), "w", encoding="utf-8", newline="\n") as f:
            f.write(txt)
        n += 1
    return n


def regen_super_rules():
    """写回后重建固化产物（super_rules.c 从当前规则再生成——已验证逐字节幂等）。
    exe 重建与引擎重启是手工步骤：停净 → rebuild.ps1 → 起引擎。"""
    import subprocess
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = os.path.join(root, "dist", "super_rules.c")
    r = subprocess.run([sys.executable, os.path.join(root, "tools", "super_codegen.py"), "-o", out],
                       capture_output=True, text=True)
    tail = (r.stdout or r.stderr).strip().splitlines()
    print("[regen] " + (tail[-1] if tail else "（无输出）"))
    print("[regen] 下一步：停净引擎 → rebuild.ps1 → 起引擎（固化产物重建）")


def main():
    ap = argparse.ArgumentParser(description="排列工坊（外部模具）")
    ap.add_argument("--rules", default=DEFAULT_RULES)
    ap.add_argument("--cost", default=DEFAULT_COST)
    ap.add_argument("--ledger", default=DEFAULT_LEDGER)
    ap.add_argument("--sidecar", default=DEFAULT_SIDECAR)
    ap.add_argument("--exclude", nargs="*", default=[], help="不参与排列的规则 id")
    ap.add_argument("--apply", action="store_true", help="达标推荐写回（默认只报告）")
    ap.add_argument("--reload", action="store_true", help="写回后 TCP reload primitives（39901）")
    ap.add_argument("--duy", action="store_true", help="多步规则 → brain_saves/evolved/<id>.duy 产物导出")
    ap.add_argument("--build", action="store_true", help="写回后再生成 dist/super_rules.c（固化产物重建钩子）")
    ap.add_argument("--test", action="store_true", help="自测")
    a = ap.parse_args()

    if a.test:
        sys.exit(0 if self_test() else 1)

    rules = json.load(open(a.rules, encoding="utf-8"))["rules"]
    cost = load_cost_table(a.cost)
    priors = load_ledger_priors(a.ledger, rules)
    excludes = set(a.exclude)
    if os.path.exists(a.sidecar):
        sc = json.load(open(a.sidecar, encoding="utf-8"))
        excludes |= {k for k, v in sc.items() if v == "none"}
    rows = analyze(rules, cost, priors, excludes)

    print(f"{'规则':<18}{'步数':<4}{'依赖边':<14}{'拓扑序数':<8}{'关键路径序':<14}{'实测先验':<26}处置")
    for r in rows:
        edge_s = ",".join(f"{i}→{','.join(map(str, js))}" for i, js in r["edges"].items()) or "无"
        prior_s = (f"[{','.join(map(str, r['prior']['order_abs']))}] 增益{r['prior']['gain']*100:.1f}%"
                   f"{'·收敛' if r['prior']['converged'] else '·未收敛'}") if r["prior"] else "无数据"
        disp = f"[{','.join(map(str, r['pick']))}]" if r["pick"] else "恒等（无更优序）"
        action = "✎ 写回" if r["apply"] else ("报告" if r["pick"] else "—")
        print(f"{r['id']:<18}{r['n']:<4}{edge_s:<14}{r['topo_count']:<8}{disp:<14}{prior_s:<26}{action}"
              + (f"  · {r['why']}" if r["pick"] else ""))

    if a.apply:
        changed = apply_orders(a.rules, rows, MOLD_LEDGER)
        if changed:
            for c in changed:
                print(f"[写回] {c['id']}：绝对顺序 → {c['order_abs']}（基准 {c['basis']}）")
            if a.reload:
                rep = reload_engine()
                print(f"[reload] rules={rep.get('rules')} primitives={rep.get('primitives')}")
            if a.build:
                regen_super_rules()
        else:
            print("[写回] 无达标条目——引擎数据未动")

    if a.duy:
        outdir = os.path.join(os.path.dirname(os.path.abspath(a.rules)), "evolved")
        n = export_duy(rules, outdir, excludes)
        print(f"[duy] 导出 {n} 条 → {outdir}")


if __name__ == "__main__":
    main()
