#!/usr/bin/env python3
"""SylixOS main 大栈帧回归守卫。

背景：M580CN ARM32 上 `s5_forensics` / `rtdbd` 的 main 栈帧分别约 47KB / 55KB 时，
进程执行即无输出并重置 telnet；改为静态存储后栈帧降到约 13KB / 4.5KB，6 台板上
部署与 p10 取证均通过。本守卫把该根因固化为可证伪判据。

判据：
- `s5_forensics.c` main 内不得声明 `rpc_reply_t` 非 static 局部对象；
- `rtdbd.c` main 内不得声明 `irt_policy_t` / `irt_audit_t` / `rtdbd_conf_t`
  非 static 局部对象；
- 坏样本：把上述任一声明改回非 static，脚本必须 FAIL。

用法::
    python3 scripts/check_stack_frames.py
    python3 scripts/check_stack_frames.py --json
    python3 scripts/check_stack_frames.py --self-test
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TARGETS = {
    "tests/sylixos/s5_forensics.c": [
        re.compile(r"^\s*rpc_reply_t\s+[A-Za-z_]\w*\s*;", re.M),
        re.compile(r"^\s*s5_capture_t\s+[A-Za-z_]\w*\s*;", re.M),
        re.compile(r"^\s*char\s+[A-Za-z_]\w*\s*\[\s*(?:[1-9][0-9]{3,}|[1-9][0-9]{3})\s*\]\s*;", re.M),
    ],
    "rtdbd/src/rtdbd.c": [
        re.compile(r"^\s*irt_policy_t\s+[A-Za-z_]\w*\s*;", re.M),
        re.compile(r"^\s*irt_audit_t\s+[A-Za-z_]\w*\s*;", re.M),
        re.compile(r"^\s*rtdbd_conf_t\s+[A-Za-z_]\w*\s*;", re.M),
    ],
}


def check(root=ROOT):
    findings = []
    for rel, patterns in TARGETS.items():
        p = root / rel
        if not p.is_file():
            findings.append({"level": "FAIL", "field": rel, "message": "source file missing"})
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        for pat in patterns:
            for m in pat.finditer(text):
                line = text.count("\n", 0, m.start()) + 1
                findings.append({
                    "level": "FAIL",
                    "field": f"{rel}:{line}",
                    "message": "large local object must be static on SylixOS: " + m.group(0).strip(),
                })
    return {"ok": not findings, "findings": findings}


def self_test():
    import tempfile
    cases = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        for rel in TARGETS:
            p = root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("int main(void) { return 0; }\n", encoding="utf-8")
        cases.append(("clean sources accepted", check(root)["ok"] is True))
        bad = root / "tests/sylixos/s5_forensics.c"
        bad2 = root / "rtdbd/src/rtdbd.c"
        bad.write_text("int main(void) {\n    rpc_reply_t r;\n    s5_capture_t cap;\n    char js[4096];\n    return 0;\n}\n", encoding="utf-8")
        bad2.write_text("int main(void) { return 0; }\n", encoding="utf-8")
        cases.append(("bad s5 large locals rejected", check(root)["ok"] is False))
        bad.write_text("int main(void) { return 0; }\n", encoding="utf-8")
        bad2.write_text("int main(void) {\n    irt_audit_t audit;\n    return 0;\n}\n", encoding="utf-8")
        cases.append(("bad rtdbd local rejected", check(root)["ok"] is False))
    for name, ok in cases:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if all(ok for _, ok in cases):
        print("OK: 自证通过 3 项")
        return 0
    print("FAIL: 自证未通过（判据被改坏？）", file=sys.stderr)
    return 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    result = check()
    if args.json:
        print(json.dumps(result, ensure_ascii=False, indent=2))
    else:
        for f in result["findings"]:
            print(f"[{f['level']}] {f['field']}: {f['message']}")
        print("OK: stack-frame guards passed" if result["ok"] else "FAIL: stack-frame guards failed")
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
