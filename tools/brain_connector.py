#!/usr/bin/env python3
# 独一引擎V6 操作面连接器（MCP stdio·零第三方依赖）
# 职责：引擎启动/停止/命令透传/配置读写/操作知识快照——纯外部操作面，引擎代码零依赖。
# 内建操作指南见 GUIDE（brain_guide 工具返回）。
import json, os, re, socket, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "brain_server_cpp.exe")
PORT = 39901
CONF = os.path.join(ROOT, "brain_saves", "engine.conf")
STOP_REASON = os.path.join(ROOT, "brain_saves", ".stop_reason")
LOG_OUT = os.path.join(ROOT, "logs", "brain_srv_out.log")
LOG_ERR = os.path.join(ROOT, "logs", "brain_srv_err.log")
LOG_SELF = os.path.join(ROOT, "logs", "brain_connector.log")

PROXY_KEYS = ("http_proxy", "https_proxy", "all_proxy", "no_proxy")
PROXY_KEYS += tuple(k.upper() for k in PROXY_KEYS)

GUIDE = """【独一引擎V6 操作知识快照】
■ 进程：39901 主引擎（单例·不可并行开：端口固定+WAL唯一+g_lock）；39902 沙箱（认知层按周期派生，纯求值器）。
■ 启停：brain_start（幂等·清理代理重名环境后直跑 exe）；brain_stop（三合一：写 brain_saves/.stop_reason + 杀进程 + 复验）。
  ⚠ .stop_reason 不是停止命令——引擎无常驻退出路径，运行中从不读它，只作下次启动的病因分类。
■ conf：brain_saves/engine.conf，代码只认 11 键——port/n/cap/auto/auto-every/ckpt-sec/threads/wal/wal-max-mb/priority/restore。
  CLI 参数一律拒绝（除 --conf）；未知键静默忽略；改 conf 必须重启才生效（reload 的唯一例外）。
  auto=true ⇒ 引擎自转，step 只加速；auto=false ⇒ step 是唯一推进入口。
■ 命令（JSON 行协议·23 个·经 brain_cmd 透传）：
  status｜step {n:N}｜save {tag}／load {tag}｜save_macro {tag}｜inject {...}｜trigger {op}｜priority {level}｜instr {op}
  reload {what:<域>}（9 域：corpus/rules/primitives/code/feed/probe/env/file/proc）
  write_prim {key,scope,params,desc,run}｜refactor {file,text,render?,semantic?,cases?}｜shadow {text,args?,n?}｜prim_search {q,n}
  resetlib／resetmem／delmem {who}
  sig_mark {lib,key,on}（打标≠放行·key 取 query sig_ready 的 key 原串）
  sig_admit {lib,marked:true}（批量入库·只 lib=code|concept）｜sig_release {lib,marked:true}（批量放行）
  sig_verify {gens}（gens 收下但不用）｜sig_clear {lib,keep_marked}
  query {kind:...}——只有 7 个 kind：统计／概念／探测／记忆库／sig_ready／sig_cands／assemble_state
■ 放行三步（人的权限·不可自动化）：sig_mark → sig_admit marked → sig_release marked（漏 admit 会报「不在库里」）。
■ 测试纪律：起点 fresh 世界；边跑边查（性能以 status 的 gen/uptime_s 实算为准）；
  测完立即 brain_stop；主引擎直接跑（39901）。
  吞吐取 status 的 gen/uptime_s 差值——不改 conf 迁就测量。
  ⚠ 测吞吐前先确认只有一个引擎进程（残留进程会抢 CPU 导致读数虚高）。
■ 观测口径：status = 总览（gen/units/uptime_s/primitives/rules/wal_*）；query 统计 = 聚合面一次拉全；
  query assemble_state = 共现聚簇；[dmut]/[LA]/[signals] 等诊断行在 logs/brain_srv_err.log。
  诊断行周期：[dmut] 20 代 · [LA]/[chain]/[cross] 60 秒 · [signals]/[l4] 100 代 · [algo] 1000 代。
■ 红线：引擎跑动产物（brain_ready/·brain_saves/ 各库·ckpt_*.bin）不删不还原；代码与数据分开提交；改 conf 逐键不重排。"""


def log(msg):
    try:
        with open(LOG_SELF, "a", encoding="utf-8") as f:
            f.write(time.strftime("[%Y-%m-%d %H:%M:%S] ") + str(msg) + "\n")
    except OSError:
        pass


def port_up(timeout=1.0):
    try:
        s = socket.create_connection(("127.0.0.1", PORT), timeout=timeout)
        s.close()
        return True
    except OSError:
        return False


def engine_rpc(payload, timeout=30.0):
    """JSON 行协议单次收发：连接→发送→收到完整一行 JSON 返回。"""
    s = socket.create_connection(("127.0.0.1", PORT), timeout=timeout)
    s.settimeout(timeout)
    try:
        s.sendall((json.dumps(payload, ensure_ascii=False) + "\n").encode("utf-8"))
        buf = b""
        end = time.time() + timeout
        while time.time() < end:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
            if b"\n" in buf:
                line = buf.split(b"\n", 1)[0]
                return json.loads(line.decode("utf-8", "replace"))
        return {"ok": 0, "error": "timeout or no complete line"}
    finally:
        s.close()


def clean_env():
    """复制当前环境并移除全部代理变体——根治 HTTP_PROXY/http_proxy 大小写重名。"""
    env = dict(os.environ)
    for k in list(env.keys()):
        if k.lower() in (p.lower() for p in PROXY_KEYS):
            del env[k]
    return env


def tool_brain_start(args):
    if port_up(0.8):
        return {"already_running": True, "status": engine_rpc({"cmd": "status"}, 10)}
    if not os.path.exists(EXE):
        return {"started": False, "error": "exe missing: " + EXE}
    os.makedirs(os.path.dirname(LOG_OUT), exist_ok=True)
    out = open(LOG_OUT, "w", encoding="utf-8", errors="replace")
    err = open(LOG_ERR, "w", encoding="utf-8", errors="replace")
    flags = 0x00000008 | 0x00000200 | 0x01000000   # DETACHED_PROCESS | NEW_GROUP | BREAKAWAY_FROM_JOB
    try:
        subprocess.Popen([EXE], cwd=ROOT, stdout=out, stderr=err,
                         stdin=subprocess.DEVNULL, env=clean_env(),
                         creationflags=flags, close_fds=True)
    except OSError:
        flags = 0x00000008 | 0x00000200
        subprocess.Popen([EXE], cwd=ROOT, stdout=out, stderr=err,
                         stdin=subprocess.DEVNULL, env=clean_env(),
                         creationflags=flags, close_fds=True)
    out.close(); err.close()
    for _ in range(24):        # 最多 12 秒等端口就绪
        time.sleep(0.5)
        if port_up(0.8):
            return {"started": True, "status": engine_rpc({"cmd": "status"}, 10)}
    return {"started": False, "error": "port not up in 12s", "log": LOG_ERR}


def tool_brain_stop(args):
    reason = str(args.get("reason", "connector"))
    with open(STOP_REASON, "w", encoding="utf-8") as f:
        f.write(reason)
    for name in ("brain_server_cpp.exe", "brain_sandbox.exe"):
        subprocess.run(["taskkill", "/F", "/IM", name], capture_output=True)
    time.sleep(2)
    # tasklist 输出为系统locale(GBK)——bytes 收再解码，避免 text=True 的 UTF-8 模式解码崩
    procs = subprocess.run(["tasklist", "/FI", "IMAGENAME eq brain_server_cpp.exe"],
                           capture_output=True).stdout.decode("gbk", "replace")
    procs2 = subprocess.run(["tasklist", "/FI", "IMAGENAME eq brain_sandbox.exe"],
                            capture_output=True).stdout.decode("gbk", "replace")
    gone = ("brain_server_cpp.exe" not in procs) and ("brain_sandbox.exe" not in procs2)
    down = not port_up(1.0)
    ok = gone and down
    return {"stopped": ok, "processes_gone": gone, "port_down": down,
            "reason": reason, "note": None if ok else "两关未全过——人工复验 tasklist/netstat"}


def tool_brain_cmd(args):
    cmd = args["cmd"]
    payload = {"cmd": cmd}
    payload.update(args.get("params") or {})
    timeout = float(args.get("timeout", 30))
    if not port_up(1.0):
        return {"error": "engine not running (39901 down)", "hint": "brain_start"}
    return engine_rpc(payload, timeout)


def tool_brain_conf(args):
    action = args.get("action", "get")
    if action == "get":
        with open(CONF, "r", encoding="utf-8", errors="replace") as f:
            return {"conf": f.read(), "note": "启动时读取——改后须 brain_stop + brain_start 才生效"}
    if action == "set":
        key, value = args.get("key"), args.get("value")
        if not key or value is None:
            return {"error": "set 需要 key 和 value"}
        with open(CONF, "rb") as f:
            raw = f.read()
        text = raw.decode("utf-8", "replace")     # conf 是 UTF-8 JSON（含 _note 注释键）
        try:
            val = json.loads(value)               # 数字/true/false/JSON 串智能转型
        except (ValueError, TypeError):
            val = str(value)
        pat = re.compile(r'("' + re.escape(key) + r'"\s*:\s*)([^,\r\n}]+)')
        m = pat.search(text)
        if not m:
            try:
                keys = list(json.loads(text).keys())
            except ValueError:
                keys = []
            return {"error": f"键不存在: {key}", "existing": keys}
        old_val = m.group(2)
        if old_val.strip() == json.dumps(val, ensure_ascii=False):
            return {"changed": False, "note": "值未变"}
        text2 = pat.sub(lambda mm: mm.group(1) + json.dumps(val, ensure_ascii=False), text, count=1)
        with open(CONF, "wb") as f:
            f.write(text2.encode("utf-8"))
        return {"changed": True, "key": key, "old": old_val.strip(), "new": json.dumps(val, ensure_ascii=False),
                "note": "已写盘·重启引擎后生效"}
    return {"error": "action 仅支持 get/set"}


def tool_brain_guide(args):
    return {"guide": GUIDE}


TOOLS = [
    {"name": "brain_start",
     "description": "启动独一引擎V6 主引擎（幂等：39901 已在跑则直接返回 status）。自动清理代理环境变量重名（HTTP_PROXY/http_proxy），引擎进程脱离连接器独立运行。启动后端口就绪才返回。",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "brain_stop",
     "description": "停止引擎三合一：写 brain_saves/.stop_reason 病因标记 → 杀 brain_server_cpp/brain_sandbox → 复验「无进程+39901 连不上」。两关全过才算停干净。.stop_reason 不是停止命令（引擎运行中从不读它）。",
     "inputSchema": {"type": "object", "properties": {"reason": {"type": "string", "description": "病因标记内容，默认 connector"}}}},
    {"name": "brain_cmd",
     "description": "引擎命令透传（JSON 行协议·19 个命令）。cmd=命令名，params=参数对象。常用：status / step(params {n:100}) / query(params {kind:\"统计\"|\"概念\"|\"探测\"|\"记忆库\"|\"sig_ready\"|\"sig_cands\"|\"assemble_state\"}) / sig_mark / sig_admit / sig_release / reload(params {what:\"rules\"|\"primitives\"|...}) / save / load。step 大代数耗时请按实际吞吐估算，配合 timeout 使用。",
     "inputSchema": {"type": "object",
                     "properties": {"cmd": {"type": "string"},
                                    "params": {"type": "object", "description": "命令参数，并入 {\"cmd\":...} 同级"},
                                    "timeout": {"type": "number", "description": "秒，默认 30；step 大代数请调大"}},
                     "required": ["cmd"]}},
    {"name": "brain_conf",
     "description": "engine.conf（UTF-8 JSON·含 _note 注释键）读取(action=get)与逐键修改(action=set {key,value})。conf 是启动时读的——改后必须重启引擎才生效；只替换目标键值字节，不重排文件。值智能转型：\"true\"→true、\"30\"→30。",
     "inputSchema": {"type": "object",
                     "properties": {"action": {"type": "string", "enum": ["get", "set"]},
                                    "key": {"type": "string"}, "value": {"type": "string"}},
                     "required": ["action"]}},
    {"name": "brain_guide",
     "description": "返回引擎操作知识快照（端口/启停/测试纪律/命令表/放行三步/红线）。",
     "inputSchema": {"type": "object", "properties": {}}},
]

IMPL = {"brain_start": tool_brain_start, "brain_stop": tool_brain_stop,
        "brain_cmd": tool_brain_cmd, "brain_conf": tool_brain_conf,
        "brain_guide": tool_brain_guide}


def handle(req):
    method = req.get("method", "")
    rid = req.get("id")
    if method == "initialize":
        return {"jsonrpc": "2.0", "id": rid, "result": {
            "protocolVersion": "2024-11-05",
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "brain-connector", "version": "1.0.0"}}}
    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": rid, "result": {"tools": TOOLS}}
    if method == "tools/call":
        name = req["params"]["name"]
        args = req["params"].get("arguments") or {}
        try:
            r = IMPL[name](args)
        except Exception as e:      # 工具内部异常转结构化错误，不断连接
            log(f"{name} 异常: {e!r}")
            return {"jsonrpc": "2.0", "id": rid, "result": {
                "content": [{"type": "text", "text": f"error: {e!r}"}], "isError": True}}
        return {"jsonrpc": "2.0", "id": rid, "result": {
            "content": [{"type": "text", "text": json.dumps(r, ensure_ascii=False, indent=1)}]}}
    if method == "ping":
        return {"jsonrpc": "2.0", "id": rid, "result": {}}
    if rid is not None:
        return {"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": method}}
    return None      # notification（initialized 等）不响应


def main():
    log("connector up (stdio)")
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except ValueError:
            continue
        resp = handle(req)
        if resp is not None:
            sys.stdout.write(json.dumps(resp, ensure_ascii=False) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
