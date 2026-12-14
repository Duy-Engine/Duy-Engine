"""算子面审计（只读）：统计算子全集、在役原语引用分布、零引用算子。

用途 = 加新算子前的准入判据、以及清理堆积时的度量——「垃圾代码堆积」要看得见数字。
只读：不写任何文件。真源 = brain_words.cpp 的 g_vm_ops + brain_saves/primitives.json。
"""
import collections
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load_ops():
    src = open(os.path.join(ROOT, "brain_words.cpp"), encoding="utf-8").read()
    m = re.search(r"g_vm_ops = \{(.*?)\};", src, re.S)
    if not m:
        sys.exit("未找到 g_vm_ops（真源变更）")
    return re.findall(r'\{"([a-z_]+)"', m.group(1))


def load_prims():
    p = os.path.join(ROOT, "brain_saves", "primitives.json")
    return json.load(open(p, encoding="utf-8"))["primitives"]


def count_ops(prims):
    cnt = collections.Counter()

    def walk(steps):
        for s in steps or []:
            cnt[s.get("op")] += 1
            walk(s.get("body"))

    for v in prims.values():
        walk(v.get("steps"))
    return cnt


def main():
    ops = load_ops()
    prims = load_prims()
    cnt = count_ops(prims)
    zero = [o for o in ops if cnt.get(o, 0) == 0]
    used = [o for o in ops if cnt.get(o, 0) > 0]
    outside = sorted(set(cnt) - set(ops))  # 引用了不在 g_vm_ops 里的 op = 装载必拒

    print("算子全集 %d · 被在役原语引用 %d · 零引用 %d" % (len(ops), len(used), len(zero)))
    if zero:
        print("\n零引用算子（清理候选·删前须确认四类读取方）:")
        for o in zero:
            print("  -", o)
    if outside:
        print("\n⚠ 引用了非 g_vm_ops 的 op（装载必拒）:", outside)
    print("\n引用次数 top:")
    for o, c in cnt.most_common(10):
        print("  %-16s %d" % (o, c))
    print("\n在役原语 %d 条" % len(prims))


if __name__ == "__main__":
    main()
