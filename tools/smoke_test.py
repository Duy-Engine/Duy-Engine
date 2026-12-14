#!/usr/bin/env python3
"""冒烟测试：临时目录启动引擎 → status/step/save/load → 退出 0 = 通过。

不碰生产 brain_saves/ 与 logs/；结束即删临时目录。用法：python tools/smoke_test.py
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "brain_server_cpp.exe")
PORT = 40284


def rpc(port, obj, timeout=30.0):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    try:
        s.sendall((json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                raise RuntimeError("engine closed connection")
            buf += chunk
        return json.loads(buf.split(b"\n", 1)[0].decode("utf-8", "replace"))
    finally:
        s.close()


def wait_up(port, proc, timeout=12.0):
    end = time.time() + timeout
    while time.time() < end:
        if proc.poll() is not None:
            return False
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.3)
            s.close()
            return True
        except OSError:
            time.sleep(0.2)
    return False


def main():
    if not os.path.exists(EXE):
        print("FAIL: 缺少 brain_server_cpp.exe（先跑 rebuild.ps1）")
        return 1

    run = tempfile.mkdtemp(prefix="brain_smoke_")
    out = err = None
    proc = None
    try:
        os.makedirs(os.path.join(run, "logs"))
        shutil.copy2(EXE, os.path.join(run, "brain_server_cpp.exe"))
        shutil.copytree(os.path.join(ROOT, "brain_saves"), os.path.join(run, "brain_saves"))
        conf = {
            "port": PORT, "n": 20, "cap": 20, "threads": 1,
            "auto": False, "auto-every": 30, "ckpt-sec": 3600,
            "wal": "logs/brain_wal.log", "wal-max-mb": 10, "priority": "normal",
        }
        with open(os.path.join(run, "brain_saves", "engine.conf"), "w", encoding="utf-8") as f:
            json.dump(conf, f, ensure_ascii=False, indent=1)

        out = open(os.path.join(run, "out.log"), "wb")
        err = open(os.path.join(run, "err.log"), "wb")
        proc = subprocess.Popen(
            [os.path.join(run, "brain_server_cpp.exe")], cwd=run,
            stdout=out, stderr=err, stdin=subprocess.DEVNULL,
        )
        if not wait_up(PORT, proc):
            print("FAIL: 引擎未就绪；stderr 尾部：")
            err.flush()
            with open(os.path.join(run, "err.log"), encoding="utf-8", errors="replace") as f:
                print("\n".join(f.read().splitlines()[-10:]))
            return 1

        st = rpc(PORT, {"cmd": "status"})
        assert st.get("ok") == 1, st
        assert rpc(PORT, {"cmd": "step", "n": 10}).get("ok") == 1
        assert rpc(PORT, {"cmd": "save", "tag": "smoke"}).get("ok") == 1
        assert rpc(PORT, {"cmd": "load", "tag": "smoke"}).get("ok") == 1
        st2 = rpc(PORT, {"cmd": "status"})
        assert st2.get("ok") == 1, st2
        print("SMOKE OK: gen=%s units=%s" % (st2.get("gen"), st2.get("units")))
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        for f in (out, err):
            if f is not None:
                f.close()
        shutil.rmtree(run, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
