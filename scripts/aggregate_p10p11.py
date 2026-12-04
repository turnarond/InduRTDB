#!/usr/bin/env python3
"""P10 主机侧派生真值工具（v3.12）。

只从机器生成的原始证据派生 P10 三字段，不手填、不自动置 B 段 measured：
- 6 份板载 p10 JSON（mode=p10）；
- 机器生成的 pointset-write marker（node_id/phase/point/value/status/provenance）。

派生规则见 docs/02-需求文档/changes/v3.12-P10主机侧派生真值.md。

用法::
    python3 scripts/aggregate_p10p11.py --p10 FILE --p10 FILE ... \
        --marker FILE --out p10-derived.json
    python3 scripts/aggregate_p10p11.py --json ...
    python3 scripts/aggregate_p10p11.py --self-test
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
P10_FIELDS = ("nodes_converged", "terminal_hash", "dict_max_snapshot_match")
EXPECTED_A_PROV = "/sync/hello"
EXPECTED_B_PROV = "/point/list+get"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def field(obj, key):
    f = obj.get("fields", {}) if isinstance(obj, dict) else {}
    ent = f.get(key)
    return ent if isinstance(ent, dict) else None


def fval(obj, key):
    ent = field(obj, key)
    v = ent.get("value") if ent else None
    if isinstance(v, str) and len(v) >= 2 and v[0] == '"' and v[-1] == '"':
        return v[1:-1]
    return v


def fbool(obj, key):
    v = fval(obj, key)
    return v is True or v == 1


def fsrc(obj, key):
    ent = field(obj, key)
    return ent.get("_source") if ent else None


def git_sha():
    try:
        return subprocess.check_output(["git", "rev-parse", "--short", "HEAD"],
                                       cwd=str(ROOT), text=True, timeout=3).strip()
    except Exception:
        return "unknown"


def check_capture(obj):
    sys.path.insert(0, str(ROOT / "scripts"))
    from check_s5_capture import check_capture as cc
    return cc(obj)


def _add(failures, msg):
    failures.append(msg)


def aggregate(p10_paths, marker_paths):
    failures = []
    checks = {}
    inputs = []
    nodes = []
    captures = []
    if len(p10_paths) != 6:
        _add(failures, f"need exactly 6 p10 inputs, got {len(p10_paths)}")
        return _result([], [], [], failures, checks, None, None)
    if len(marker_paths) < 1:
        _add(failures, "need at least one write marker")

    seen_nodes = set()
    for p in p10_paths:
        path = Path(p)
        try:
            obj = json.loads(path.read_text(encoding="utf-8"))
        except Exception as e:
            _add(failures, f"{path}: invalid JSON: {e}")
            continue
        errs = check_capture(obj)
        if errs:
            _add(failures, f"{path}: " + "; ".join(errs))
            continue
        if obj.get("mode") != "p10":
            _add(failures, f"{path}: mode must be p10")
        nid = obj.get("node_id")
        if not nid or nid in seen_nodes:
            _add(failures, f"{path}: duplicate/empty node_id {nid!r}")
        seen_nodes.add(nid)
        inputs.append({"path": str(path), "sha256": sha256_file(path),
                       "mode": obj.get("mode"), "node_id": nid,
                       "observed_at_ns": fval(obj, "observed_at_ns")})
        captures.append((path, obj, nid))

    checks["node_count"] = len(seen_nodes)
    if len(seen_nodes) != 6:
        _add(failures, f"unique node count {len(seen_nodes)} != 6")

    markers = []
    for p in marker_paths:
        path = Path(p)
        try:
            obj = json.loads(path.read_text(encoding="utf-8"))
        except Exception as e:
            _add(failures, f"marker {path}: invalid JSON: {e}")
            continue
        mnode = obj.get("node_id")
        if obj.get("mode") != "pointset-write" or mnode not in seen_nodes:
            _add(failures, f"marker {path}: bad mode/node_id")
            continue
        if not fbool(obj, "match"):
            _add(failures, f"marker {path}: write/readback mismatch")
        if fval(obj, "phase") != "after_partition_before_recovery":
            _add(failures, f"marker {path}: bad phase")
        if fval(obj, "write_rpc_status") != 128 or fval(obj, "readback_rpc_status") != 128:
            _add(failures, f"marker {path}: RPC status not 0x80")
        if fval(obj, "expected_value") != fval(obj, "readback_rpc_value"):
            _add(failures, f"marker {path}: expected_value != readback")
        markers.append((path, obj))
    checks["marker_count"] = len(markers)
    if not markers:
        _add(failures, "no valid write marker")

    marker_ids = {fval(m, "marker_id") for _, m in markers}
    if len(marker_ids) != len(markers):
        _add(failures, "duplicate marker_id")
    partition_ids = {fval(m, "partition_id") for _, m in markers}
    if len(partition_ids) != 1:
        _add(failures, "markers have different partition_id")

    # A 观测按 sync_hello_node_id 索引；B 观测按顶层 node_id 索引。
    a_by_node = {}
    for path, obj, nid in captures:
        a_id = fval(obj, "sync_hello_node_id")
        if isinstance(a_id, str) and a_id:
            a_by_node.setdefault(a_id, []).append((path, obj))
    checks["a_node_count"] = len(a_by_node)

    all_b = []
    winner = None
    for path, obj, nid in captures:
        a_list = a_by_node.get(nid, [])
        if len(a_list) != 1:
            _add(failures, f"{nid}: source A observations count {len(a_list)} != 1")
            continue
        apath, aobj = a_list[0]
        a_id = fval(aobj, "sync_hello_node_id")
        if a_id != nid:
            _add(failures, f"{nid}: source A node_id {a_id!r} != target {nid!r}")
        for key in ("digest_source_a", "digest_source_b"):
            src_obj = aobj if key == "digest_source_a" else obj
            if fsrc(src_obj, key) != "on-site" or not isinstance(fval(src_obj, key), str):
                _add(failures, f"{nid}: {key} not on-site string")
        for key in ("digest_a_n_points", "digest_b_n_points", "observed_at_ns"):
            src_obj = aobj if key in ("digest_a_n_points", "observed_at_ns") else obj
            v = fval(src_obj, key)
            if not isinstance(v, int) or v <= 0:
                _add(failures, f"{nid}: {key} missing or <=0")
        ap = fval(aobj, "digest_a_provenance")
        bp = fval(obj, "digest_b_provenance")
        if not isinstance(ap, str) or EXPECTED_A_PROV not in ap:
            _add(failures, f"{nid}: bad source A provenance")
        if not isinstance(bp, str) or EXPECTED_B_PROV not in bp:
            _add(failures, f"{nid}: bad source B provenance")
        if ap == bp:
            _add(failures, f"{nid}: A/B provenance identical")
        da, db = fval(aobj, "digest_source_a"), fval(obj, "digest_source_b")
        if da != db:
            _add(failures, f"{nid}: A/B digest mismatch")
        epoch = fval(aobj, "sync_hello_epoch")
        if not isinstance(epoch, int) or epoch < 0:
            _add(failures, f"{nid}: bad sync_hello_epoch")
        ids = fval(obj, "pointset_ids")
        vals = fval(obj, "pointset_values")
        if not isinstance(ids, list) or not isinstance(vals, list) or len(ids) != len(vals) or not ids:
            _add(failures, f"{nid}: pointset_ids/values missing or mismatched")
        marker_ok = False
        for mp, mo in markers:
            if mo.get("node_id") not in seen_nodes:
                continue
            pid = fval(mo, "point_id")
            val = fval(mo, "expected_value")
            if pid in ids and val in vals:
                marker_ok = True
        if not marker_ok:
            _add(failures, f"{nid}: marker point not in target B pointset")
        node = {
            "node_id": nid,
            "source_a": {"role": "sync_peer", "url": EXPECTED_A_PROV, "node_id": a_id,
                         "epoch": epoch, "digest": da, "n_points": fval(aobj, "digest_a_n_points"),
                         "provenance": ap, "_source": fsrc(aobj, "digest_source_a"),
                         "input": str(apath)},
            "source_b": {"role": "plc", "url": EXPECTED_B_PROV, "digest": db,
                         "n_points": fval(obj, "digest_b_n_points"),
                         "provenance": bp, "_source": fsrc(obj, "digest_source_b"),
                         "pointset_ids": ids, "pointset_values": vals, "input": str(path)},
            "marker_in_b_digest": marker_ok,
            "a_b_equal": da == db,
        }
        nodes.append(node)
        all_b.append(db)
        key = (epoch, nid)
        if winner is None or key > winner[0]:
            winner = (key, node)

    if winner:
        checks["winner_epoch"] = winner[0][0]
        checks["winner_node_id"] = winner[0][1]
        wdigest = winner[1]["source_b"]["digest"]
        checks["winner_source_b_digest"] = wdigest
    else:
        wdigest = None
    checks["all_b_equal"] = len(set(all_b)) == 1 if all_b else False
    if not checks["all_b_equal"]:
        _add(failures, "B digests not all equal")
    if wdigest and all_b and any(d != wdigest for d in all_b):
        _add(failures, "node B digest != winner B digest")

    p10_fields = {}
    ok = not failures
    for key in P10_FIELDS:
        if ok:
            if key == "nodes_converged":
                value = True
            elif key == "terminal_hash":
                value = wdigest
            else:
                value = True
            p10_fields[key] = {"value": value, "_source": "on-site", "reason": "",
                               "derivation_rule": key, "input_sha256s": [i["sha256"] for i in inputs],
                               "computed_by": "aggregate_p10p11.py"}
        else:
            p10_fields[key] = {"value": None, "_source": "unavailable",
                               "reason": "; ".join(failures[:4]) or "derivation failed",
                               "derivation_rule": key, "input_sha256s": [i["sha256"] for i in inputs],
                               "computed_by": "aggregate_p10p11.py"}
    return _result(inputs, markers, nodes, failures, checks, winner, p10_fields)


def _result(inputs, markers, nodes, failures, checks, winner, p10_fields):
    return {
        "ok": not failures,
        "schema": 1,
        "status": "measured-candidate" if not failures and p10_fields else "pending",
        "generated_at_ns": int(datetime.datetime.now(datetime.timezone.utc).timestamp() * 1e9),
        "generator": {"tool": "aggregate_p10p11.py", "version": "1.0", "git_sha": git_sha()},
        "inputs": inputs,
        "markers": [{"path": str(p), "sha256": sha256_file(p), "node_id": m.get("node_id")}
                    for p, m in markers],
        "nodes": nodes,
        "selection": {
            "key": "(epoch desc, node_id lex desc)",
            "winner_epoch": winner[0][0] if winner else None,
            "winner_node_id": winner[0][1] if winner else None,
            "winner_source_b_digest": winner[1]["source_b"]["digest"] if winner else None,
        },
        "p10_fields": p10_fields or {},
        "checks": checks,
        "failures": failures,
    }


def self_test():
    cases = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)

        def mknode(n, epoch=1, dig="fnv1a64-v1:aa:bb:3", a_prov=None, b_prov=None,
                   ids=None, vals=None, marker_point=True):
            obj = {
                "mode": "p10", "node_id": f"node-{n}",
                "observed_at_ns": None,
                "fields": {
                    "observed_at_ns": {"value": 1700000000000000000 + n, "_source": "on-site", "reason": ""},
                    "sync_hello_node_id": {"value": f"node-{n}", "_source": "on-site", "reason": ""},
                    "sync_hello_epoch": {"value": epoch, "_source": "on-site", "reason": ""},
                    "digest_source_a": {"value": dig, "_source": "on-site", "reason": ""},
                    "digest_source_b": {"value": dig, "_source": "on-site", "reason": ""},
                    "digest_a_n_points": {"value": 3, "_source": "on-site", "reason": ""},
                    "digest_b_n_points": {"value": 3, "_source": "on-site", "reason": ""},
                    "digest_a_provenance": {"value": a_prov or '"/sync/hello@sync_peer@10.0.0.2:18998"', "_source": "on-site", "reason": ""},
                    "digest_b_provenance": {"value": b_prov or '"/point/list+get@plc@127.0.0.1:18999"', "_source": "on-site", "reason": ""},
                    "pointset_ids": {"value": ids or [1, 2, 3], "_source": "on-site", "reason": ""},
                    "pointset_values": {"value": vals or [100, 200, 300], "_source": "on-site", "reason": ""},
                }
            }
            p = root / f"p10-{n}.json"
            p.write_text(json.dumps(obj), encoding="utf-8")
            return p

        def mkmarker(n=1, pid=1, val=100, match=True, phase="after_partition_before_recovery"):
            obj = {"mode": "pointset-write", "node_id": f"node-{n}", "fields": {
                "marker_id": {"value": f'"m-{n}"', "_source": "on-site", "reason": ""},
                "partition_id": {"value": '"P10-ARM32"', "_source": "on-site", "reason": ""},
                "phase": {"value": f'"{phase}"', "_source": "on-site", "reason": ""},
                "point_id": {"value": pid, "_source": "on-site", "reason": ""},
                "expected_value": {"value": val, "_source": "on-site", "reason": ""},
                "write_rpc_status": {"value": 128, "_source": "on-site", "reason": ""},
                "readback_rpc_status": {"value": 128, "_source": "on-site", "reason": ""},
                "readback_rpc_value": {"value": val, "_source": "on-site", "reason": ""},
                "match": {"value": match, "_source": "on-site", "reason": ""},
            }}
            p = root / f"marker-{n}.json"
            p.write_text(json.dumps(obj), encoding="utf-8")
            return p

        p10s = [mknode(n) for n in range(1, 7)]
        marker = mkmarker()
        r = aggregate(p10s, [marker])
        cases.append(("good 6 nodes accepted", r["ok"] is True))

        r = aggregate(p10s[:5], [marker])
        cases.append(("5 nodes rejected", r["ok"] is False))

        bad = mknode(2, a_prov='"/point/list+get@sync_peer@10.0.0.2:18998"')
        r = aggregate(p10s[:1] + [bad] + p10s[2:], [marker])
        cases.append(("same A/B provenance rejected", r["ok"] is False))

        bad = mknode(3, dig="fnv1a64-v1:bad:bad:3")
        r = aggregate(p10s[:2] + [bad] + p10s[3:], [marker])
        cases.append(("B mismatch rejected", r["ok"] is False))

        bad = mknode(4, ids=[9], vals=[9])
        r = aggregate(p10s[:3] + [bad] + p10s[4:], [marker])
        cases.append(("marker not in B pointset rejected", r["ok"] is False))

        badm = mkmarker(match=False)
        r = aggregate(p10s, [badm])
        cases.append(("marker mismatch rejected", r["ok"] is False))

        # epoch priority: node-1 wins with higher epoch, even though node-6 has lexicographically larger id.
        mkmarker()  # restore good marker after previous bad-marker case overwrote the path
        e = [mknode(n, epoch=(2 if n == 1 else 1)) for n in range(1, 7)]
        r = aggregate(e, [marker])
        cases.append(("epoch priority winner", r["ok"] and r["selection"]["winner_node_id"] == "node-1"))

    for name, ok in cases:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if all(ok for _, ok in cases):
        print(f"OK: 自证通过 {len(cases)} 项")
        return 0
    print("FAIL: 自证未通过", file=sys.stderr)
    return 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--p10", action="append", default=[])
    ap.add_argument("--marker", action="append", default=[])
    ap.add_argument("--out")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    result = aggregate(args.p10, args.marker)
    if args.out:
        Path(args.out).write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n",
                                  encoding="utf-8")
    if args.json:
        print(json.dumps({"ok": result["ok"], "failures": result["failures"],
                          "checks": result["checks"], "generated_at_ns": result["generated_at_ns"]},
                         ensure_ascii=False, indent=2))
    else:
        print("OK: P10 derived" if result["ok"] else "FAIL: P10 derived")
        for f in result["failures"]:
            print(f"  - {f}")
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
