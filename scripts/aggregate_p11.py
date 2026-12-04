#!/usr/bin/env python3
"""P11 主机侧派生真值工具（v3.12）。

只从机器证据派生 P11 三字段，不手填、不自动置 B 段 measured：
- 进程重启前后 p10/syncstats；
- 整机重启前后 p10/syncstats；
- rtdbd apply 后生成的 pull evidence；
- f4-before/after 或 p10 双源 digest。

用法::
    python3 scripts/aggregate_p11.py --proc-before A.json --proc-before-stats B.json \
        --proc-after C.json --proc-after-stats D.json \
        --machine-before E.json --machine-after F.json --machine-after-stats G.json \
        --pull H.json --out p11-derived.json
    python3 scripts/aggregate_p11.py --json ...
    python3 scripts/aggregate_p11.py --self-test
"""
import argparse
import datetime
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
P11_FIELDS = ("proc_restart_no_fullsync", "machine_restart_pull_full", "digest_match")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def load(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def val(obj, key):
    f = obj.get("fields", {}).get(key) if isinstance(obj, dict) else None
    if not isinstance(f, dict):
        return None
    v = f.get("value")
    if isinstance(v, str) and len(v) >= 2 and v[0] == '"' and v[-1] == '"':
        return v[1:-1]
    return v


def git_sha():
    try:
        return subprocess.check_output(["git", "rev-parse", "--short", "HEAD"],
                                       cwd=str(ROOT), text=True, timeout=3).strip()
    except Exception:
        return "unknown"


def _digest(obj):
    return val(obj, "digest_source_b")


def _points(obj):
    return val(obj, "pointset_values")


def _npoints(obj):
    return val(obj, "digest_b_n_points")


def aggregate(paths):
    failures = []
    checks = {}
    inputs = []
    for name, p in list(paths.items()):
        if not p:
            if name.startswith("f4_"):
                continue
            failures.append(f"missing evidence: {name}")
            continue
        obj = load(p)
        inputs.append({"role": name, "path": str(p), "sha256": sha256_file(p)})
        paths[name] = obj  # type: ignore[assignment]

    def o(name):
        x = paths.get(name)
        return x if isinstance(x, dict) else {}

    proc_b, proc_a = o("proc_before"), o("proc_after")
    pstats_b, pstats_a = o("proc_before_stats"), o("proc_after_stats")
    m_b, m_a = o("machine_before"), o("machine_after")
    mstats_b, mstats_a = o("machine_before_stats"), o("machine_after_stats")
    pull = o("pull")
    f4_b, f4_a = o("f4_before"), o("f4_after")

    # 通用非空点集与同节点检查
    for tag, obj in (("proc_before", proc_b), ("proc_after", proc_a),
                     ("machine_before", m_b), ("machine_after", m_a)):
        if not isinstance(_npoints(obj), int) or _npoints(obj) <= 0:
            failures.append(f"{tag}: n_points not >0")
        if not isinstance(_points(obj), list) or not _points(obj):
            failures.append(f"{tag}: pointset empty")
    for tag, before, after in (("proc", proc_b, proc_a), ("machine", m_b, m_a)):
        if val(before, "sync_hello_node_id") != val(after, "sync_hello_node_id"):
            failures.append(f"{tag}: node_id changed")

    # proc_restart_no_fullsync：epoch 连续、digest 一致、pull_count 不增加
    epoch_b = val(pstats_b, "sync_current_epoch")
    epoch_a = val(pstats_a, "sync_current_epoch")
    restored_a = val(pstats_a, "sync_epoch_restored")
    pcount_b = val(pstats_b, "sync_pull_full_sent_count")
    pcount_a = val(pstats_a, "sync_pull_full_sent_count")
    checks["proc_epoch_before"] = epoch_b
    checks["proc_epoch_after"] = epoch_a
    checks["proc_pull_count_before"] = pcount_b
    checks["proc_pull_count_after"] = pcount_a
    checks["proc_epoch_restored"] = restored_a
    if restored_a not in (1, True):
        failures.append("proc: sidecar epoch was not restored (segment may be lost)")
    if not isinstance(epoch_b, int) or epoch_b < 1:
        failures.append("proc: before epoch not >0")
    if not isinstance(epoch_a, int) or epoch_a < epoch_b:
        failures.append("proc: epoch regressed or not positive")
    if not all(isinstance(v, int) for v in (pcount_b, pcount_a)):
        failures.append("proc: pull count evidence missing")
    elif pcount_a != pcount_b:
        failures.append("proc: pull count increased after process restart")
    if _digest(proc_b) != _digest(proc_a):
        failures.append("proc: digest changed after process restart")

    # machine_restart_pull_full：before epoch>0，after epoch=0→pull后追平，evidence applied_n>0
    me_b = val(o("machine_before_stats"), "sync_current_epoch")
    me_a = val(mstats_a, "sync_current_epoch")
    restored_m = val(mstats_a, "sync_epoch_restored")
    src = pull.get("source_node_id")
    pepoch = pull.get("epoch")
    applied = pull.get("applied_n")
    checks["machine_epoch_before"] = me_b
    checks["machine_epoch_restored"] = restored_m
    checks["machine_pull_source"] = src
    checks["machine_pull_epoch"] = pepoch
    checks["machine_pull_applied_n"] = applied
    if restored_m in (1, True):
        failures.append("machine: epoch restored from sidecar (segment not proven lost)")
    if not isinstance(me_b, int) or me_b <= 0:
        failures.append("machine: before epoch not >0")
    if not isinstance(me_a, int) or me_a <= 0:
        failures.append("machine: after epoch not recovered")
    if not isinstance(src, str) or not src:
        failures.append("machine: pull evidence source_node_id missing")
    if not isinstance(pepoch, int) or pepoch <= 0:
        failures.append("machine: pull evidence epoch missing")
    if not isinstance(applied, int) or applied <= 0:
        failures.append("machine: pull evidence applied_n not >0")
    target_node = m_a.get("node_id")
    if src and src == target_node:
        failures.append("machine: pull source is self (恒真风险)")
    if _digest(m_b) != _digest(m_a):
        failures.append("machine: digest changed after pull apply")

    # digest_match：f4 两态或 p10 双源，必须 on-site 且非空
    if f4_b and f4_a:
        d_b, d_a = val(f4_b, "digest"), val(f4_a, "digest")
        n_b, n_a = val(f4_b, "digest_n_points"), val(f4_a, "digest_n_points")
        if not isinstance(d_b, str) or not isinstance(d_a, str):
            failures.append("digest_match: f4 digest missing")
        elif d_b != d_a:
            failures.append("digest_match: f4 digest mismatch")
        if not isinstance(n_b, int) or n_b <= 0 or not isinstance(n_a, int) or n_a <= 0:
            failures.append("digest_match: f4 n_points not >0")
    else:
        # 无 f4 时，digest_match 取整机重启前后同节点 p10 源 B 的独立重算结果；
        # 不与进程重启快照交叉（两次取证可能相隔后续真实写入，不能当同一终态）。
        if _digest(m_b) != _digest(m_a):
            failures.append("digest_match: machine p10 digest mismatch")

    fields = {}
    ok = not failures
    for key in P11_FIELDS:
        if ok:
            fields[key] = {"value": True, "_source": "on-site", "reason": "",
                           "derivation_rule": key, "input_sha256s": [i["sha256"] for i in inputs],
                           "computed_by": "aggregate_p11.py"}
        else:
            fields[key] = {"value": None, "_source": "unavailable",
                           "reason": "; ".join(failures[:4]) or "derivation failed",
                           "derivation_rule": key, "input_sha256s": [i["sha256"] for i in inputs],
                           "computed_by": "aggregate_p11.py"}

    return {
        "ok": ok,
        "schema": 1,
        "status": "measured-candidate" if ok else "pending",
        "generated_at_ns": int(datetime.datetime.now(datetime.timezone.utc).timestamp() * 1e9),
        "generator": {"tool": "aggregate_p11.py", "version": "1.0", "git_sha": git_sha()},
        "inputs": inputs,
        "p11_fields": fields,
        "checks": checks,
        "failures": failures,
    }


def self_test():
    cases = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)

        def put(name, obj):
            p = root / name
            p.write_text(json.dumps(obj), encoding="utf-8")
            return str(p)

        def p10(node, epoch, digest, points):
            return {"mode": "p10", "node_id": node, "fields": {
                "sync_hello_node_id": {"value": node, "_source": "on-site", "reason": ""},
                "sync_hello_epoch": {"value": epoch, "_source": "on-site", "reason": ""},
                "digest_source_b": {"value": digest, "_source": "on-site", "reason": ""},
                "digest_b_n_points": {"value": len(points), "_source": "on-site", "reason": ""},
                "pointset_values": {"value": points, "_source": "on-site", "reason": ""},
            }}

        def stats(node, count):
            return {"mode": "syncstats", "node_id": node, "fields": {
                "sync_current_epoch": {"value": 1, "_source": "on-site", "reason": ""},
                "sync_epoch_restored": {"value": 0, "_source": "on-site", "reason": ""},
                "sync_pull_full_sent_count": {"value": count, "_source": "on-site", "reason": ""},
            }}

        good = {
            "proc_before": put("pb.json", p10("node-123", 1, "dig", [1, 0, 0])),
            "proc_before_stats": put("pbs.json", stats("node-123", 0)),
            "proc_after": put("pa.json", p10("node-123", 1, "dig", [1, 0, 0])),
            "proc_after_stats": put("pas.json", {**stats("node-123", 0), "fields": {**stats("node-123", 0)["fields"], "sync_epoch_restored": {"value": 1, "_source": "on-site", "reason": ""}}}),
            "machine_before": put("mb.json", p10("node-123", 1, "dig", [1, 0, 0])),
            "machine_before_stats": put("mbs.json", stats("node-123", 0)),
            "machine_after": put("ma.json", p10("node-123", 1, "dig", [1, 0, 0])),
            "machine_after_stats": put("mas.json", stats("node-123", 1)),
            "pull": put("pull.json", {"source_node_id": "node-128", "epoch": 1, "applied_n": 3}),
            "f4_before": "", "f4_after": "",
        }
        r = aggregate(dict(good))
        cases.append(("good accepted", r["ok"] is True))

        bad = dict(good)
        bad["proc_after_stats"] = put("pas_bad.json", stats("node-123", 1))
        cases.append(("proc pull count increased rejected", aggregate(bad)["ok"] is False))

        bad = dict(good)
        bad["machine_after"] = put("ma_bad.json", p10("node-123", 1, "other", [1, 0, 0]))
        cases.append(("machine digest mismatch rejected", aggregate(bad)["ok"] is False))

        bad = dict(good)
        bad["pull"] = put("pull_bad.json", {"source_node_id": "node-123", "epoch": 1, "applied_n": 3})
        cases.append(("self-pull rejected", aggregate(bad)["ok"] is False))

        bad = dict(good)
        bad["machine_after"] = put("ma_wrong_field.json", {**p10("node-123", 1, "dig", [1, 0, 0]),
            "fields": {**p10("node-123", 1, "dig", [1, 0, 0])["fields"],
                       "sync_hello_node_id": {"value": "node-124", "_source": "on-site", "reason": ""}}})
        bad["pull"] = put("pull_self.json", {"source_node_id": "node-123", "epoch": 1, "applied_n": 3})
        cases.append(("self-pull rejected when peer field differs", aggregate(bad)["ok"] is False))

        bad = dict(good)
        bad["proc_after"] = put("pa_empty.json", p10("node-123", 1, "dig", []))
        cases.append(("empty pointset rejected", aggregate(bad)["ok"] is False))

    for name, ok in cases:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if all(ok for _, ok in cases):
        print(f"OK: 自证通过 {len(cases)} 项")
        return 0
    print("FAIL: 自证未通过", file=sys.stderr)
    return 1


def main():
    ap = argparse.ArgumentParser()
    for name in ("proc_before", "proc_before_stats", "proc_after", "proc_after_stats",
                 "machine_before", "machine_before_stats", "machine_after", "machine_after_stats",
                 "f4_before", "f4_after"):
        ap.add_argument("--" + name.replace("_", "-"))
    ap.add_argument("--pull")
    ap.add_argument("--out")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    paths = {k: getattr(args, k) for k in (
        "proc_before", "proc_before_stats", "proc_after", "proc_after_stats",
        "machine_before", "machine_before_stats", "machine_after", "machine_after_stats",
        "f4_before", "f4_after", "pull")}
    result = aggregate(paths)
    if args.out:
        Path(args.out).write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n",
                                  encoding="utf-8")
    if args.json:
        print(json.dumps({"ok": result["ok"], "failures": result["failures"],
                          "checks": result["checks"]}, ensure_ascii=False, indent=2))
    else:
        print("OK: P11 derived" if result["ok"] else "FAIL: P11 derived")
        for f in result["failures"]:
            print(f"  - {f}")
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
