#!/usr/bin/env python3
# 文件位审计（只读）：列出 brain_saves/ 下全部文件，并全仓检索各自的读写方。
# 用途：加文件 / 清理 / 归档前先看「谁在读它」——避免只查一个面就动手。
# 用法：python tools/files_audit.py [--dir brain_saves]
import os, re, sys, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASE = sys.argv[1] if len(sys.argv) > 1 else "brain_saves"
EXTS = (".cpp", ".h", ".py", ".md", ".json", ".conf")

def src_files():
    out = []
    for dp, dn, fn in os.walk(ROOT):
        if ".git" in dp or "_作废" in dp:
            continue
        for f in fn:
            if f.endswith(EXTS):
                out.append(os.path.join(dp, f))
    return out

def main():
    srcdirs = src_files()
    blobs = {}
    for p in srcdirs:
        try:
            blobs[p] = open(p, encoding="utf-8", errors="ignore").read()
        except Exception:
            pass
    base = os.path.join(ROOT, BASE)
    rows = []
    for dp, dn, fn in os.walk(base):
        for f in sorted(fn):
            full = os.path.join(dp, f)
            rel = os.path.relpath(full, ROOT).replace("\\", "/")
            hits = []
            for p, txt in blobs.items():
                if p.replace("\\", "/").startswith(base.replace("\\", "/")):
                    continue
                for m in re.finditer(re.escape(f), txt):
                    line = txt.count("\n", 0, m.start()) + 1
                    hits.append((os.path.relpath(p, ROOT).replace("\\", "/"), line))
                    break
            size = os.path.getsize(full)
            rows.append((rel, size, hits))
    print("| 文件 | 大小 | 引用方（文件:行） |")
    print("| --- | --- | --- |")
    for rel, size, hits in sorted(rows):
        hs = ", ".join("%s:%d" % h for h in hits[:4]) or "—"
        if len(hits) > 4:
            hs += " …(+%d)" % (len(hits) - 4)
        kb = size / 1024.0
        sz = ("%.0f KB" % kb) if kb >= 1 else ("%d B" % size)
        print("| `%s` | %s | %s |" % (rel, sz, hs))
    print()
    print("合计 %d 个文件" % len(rows))

main()
