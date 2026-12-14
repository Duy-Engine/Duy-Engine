# -*- coding: utf-8 -*-
"""brain_probe.py - 连通性测试探测器
用法: python brain_probe.py <url> [--name 标识] [--port 39901]
  未传 url 时使用中性示例地址 https://example.com/
无 key 探测端点 -> 分类（open/refused/reachable/dead）-> trigger set 到引擎
  200-299 -> probe_open      (门开着)
  401/403 -> probe_refused   (活着·门关着·需认证)
  429/4xx/5xx -> probe_reachable (活着·有限流/故障)
  超时/连接失败/DNS -> probe_dead (盲区/不可达)
"""
import sys, json, socket, urllib.request, urllib.error, time

URL = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith('--') else 'https://example.com/'
NAME = 'probe'
PORT = 39901
argv = sys.argv[1:]
if '--name' in argv: NAME = argv[argv.index('--name') + 1]
if '--port' in argv: PORT = int(argv[argv.index('--port') + 1])

def send(req):
    s = socket.create_connection(('127.0.0.1', PORT), timeout=10)
    f = s.makefile('rb')
    s.sendall((json.dumps(req, ensure_ascii=False) + '\n').encode('utf-8'))
    line = f.readline()
    s.close()
    return line.decode('utf-8').strip()

def classify(code, err):
    if code is None:
        if err and 'timed out' in err.lower(): return 'dead', '超时(无响应)'
        return 'dead', '不可达(%s)' % (err or '连接失败')
    if 200 <= code < 300: return 'open', '开放(%d)' % code
    if code in (401, 403): return 'refused', '拒绝·需认证(%d)' % code
    if code in (429,): return 'reachable', '存活·限流(%d)' % code
    if 400 <= code < 500: return 'reachable', '存活·请求被拒(%d)' % code
    return 'reachable', '存活·服务端异常(%d)' % code

# 无 key 探测（POST 空体·拿认证拒绝即证明端点活着）
code, err = None, None
try:
    req = urllib.request.Request(URL, data=b'{}', method='POST',
        headers={'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=8) as r:
        code = r.status
except urllib.error.HTTPError as e:
    code = e.code
except Exception as e:
    err = str(e)

cls, human = classify(code, err)
trig = 'probe_' + cls

# 先清旧探测状态，再置位
for t in ('probe_open', 'probe_refused', 'probe_reachable', 'probe_dead'):
    if t != trig: send({'cmd': 'trigger', 'op': 'clear', 'name': t})
send({'cmd': 'trigger', 'op': 'set', 'name': trig, 'val': 1})

print('[%s] %s -> %s | trigger %s=1' % (NAME, URL, human, trig))
