#!/usr/bin/env python3
"""P3/P6/P9 主机侧聚合器（v3.12）。

只从机器生成的原始 stats JSON、写 marker、RSS/ps 快照与 run manifest 派生
B 段字段，不手填。P3 必须证明 before→write→after 属于同一 run：
- 所有输入文件 SHA256 固化；
- capture_run_id 在三份 stats 与 write marker 中一致；
- observed_at_ns 顺序为 before < marker <= receiver/after；
- sender after-before delta 才是单轮帧/字节/点数；
- wall <= 10s、RSS <= 64MB 为硬断言。
"""
import argparse
import datetime
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIELDS = {
    "P3": ("t3_wall_ms", "t3_rss_sender_kb", "t3_rss_receiver_kb", "t3_frames", "t3_bytes"),
    "P6": ("deferred_ops", "callback_reconnect_attempts", "sub_rebuild_ok", "caps_reset_ok"),
    "P9": ("rbe_gate_hits", "rbe_gate_misses", "snapshot_done_caps_only", "peer_notify_leak"),
}
WALL_LIMIT_MS = 10000
RSS_LIMIT_KB = 64 * 1024
RUN_WINDOW_NS = 600 * 1000000000  # 10 分钟：同一轮取证窗口上界


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def load(path):
    obj = json.loads(Path(path).read_text(encoding="utf-8"))
    return obj if isinstance(obj, dict) else {}


def fields_of(obj):
    f = obj.get("fields", {})
    return f if isinstance(f, dict) else {}


def v(fields, key):
    ent = fields.get(key)
    return ent.get("value") if isinstance(ent, dict) else None


def src(fields, key):
    ent = fields.get(key)
    return ent.get("_source") if isinstance(ent, dict) else None


def text(value):
    if isinstance(value, str) and len(value) >= 2 and value[0] == '"' and value[-1] == '"':
        return value[1:-1]
    return value


def truthy(value):
    return value is True or value == 1


def git_sha():
    try:
        return subprocess.check_output(["git", "rev-parse", "--short", "HEAD"],
                                       cwd=str(ROOT), text=True, timeout=3).strip()
    except Exception:
        return "unknown"


def parse_ps_rss(path):
    """按 sender_before / receiver_before / sender_after / receiver_after 顺序解析 RSS。"""
    m = re.findall(r"(\d+)\s*KB", Path(path).read_text(encoding="utf-8", errors="replace"))
    if len(m) != 4:
        return None
    return tuple(int(x) for x in m)


def _hash_map(path, role, hashes, inputs, failures):
    if not path:
        failures.append(f"missing input: {role}")
        return None
    p = Path(path)
    if not p.is_file():
        failures.append(f"input not found: {role}: {p}")
        return None
    digest = sha256_file(p)
    hashes[role] = digest
    inputs.append({"role": role, "path": str(p), "sha256": digest})
    return digest


def _require_on_site(fields, key, role, failures):
    if src(fields, key) != "on-site":
        failures.append(f"{role}: {key} not on-site")


def aggregate(stats_path, rss_sender_kb, rss_receiver_kb, p6p9_only=False,
              sender_stats_path=None, receiver_stats_path=None, rss_file=None,
              p3_only=False, sender_before_path=None, ps_file=None,
              run_file=None, write_marker_path=None):
    failures, checks = [], {}
    hashes, inputs = {}, []

    primary_obj = load(stats_path) if stats_path else {}
    primary = fields_of(primary_obj)
    before_obj = load(sender_before_path) if sender_before_path else {}
    before = fields_of(before_obj)
    sender_obj = load(sender_stats_path or stats_path) if (sender_stats_path or stats_path) else {}
    sender = fields_of(sender_obj)
    receiver_obj = load(receiver_stats_path) if receiver_stats_path else {}
    receiver = fields_of(receiver_obj)
    marker_obj = load(write_marker_path) if write_marker_path else {}
    marker = fields_of(marker_obj)
    run_obj = load(run_file) if run_file else {}
    rss_obj = load(rss_file) if rss_file else {}

    p3_enabled = p3_only or not p6p9_only

    # 所有实际使用的输入都固化哈希，派生字段也引用全量输入哈希。
    _hash_map(stats_path, "primary_stats", hashes, inputs, failures)
    if p3_enabled:
        _hash_map(sender_before_path, "sender_before", hashes, inputs, failures)
        _hash_map(sender_stats_path or stats_path, "sender_after", hashes, inputs, failures)
        _hash_map(receiver_stats_path, "receiver", hashes, inputs, failures)
        _hash_map(rss_file, "rss", hashes, inputs, failures)
        _hash_map(ps_file, "ps_console", hashes, inputs, failures)
        _hash_map(run_file, "run_manifest", hashes, inputs, failures)
        _hash_map(write_marker_path, "write_marker", hashes, inputs, failures)

    # P6/P9 仍从板载 stats POD 直接派生。
    for key in ("deferred_ops", "callback_reconnect_attempts", "sub_rebuild_ok", "caps_reset_ok",
                "rbe_gate_hits", "rbe_gate_misses", "snapshot_done_caps_only", "peer_notify_leak"):
        if p6p9_only and key.startswith("t3_"):
            continue
        if src(primary, key) != "on-site":
            failures.append(f"primary_stats: {key} not on-site")

    if not p3_enabled:
        for key in FIELDS["P6"]:
            val = v(primary, key)
            if not isinstance(val, int) or val < 0:
                failures.append(f"P6: {key} missing")
        if v(primary, "callback_reconnect_attempts") != 0:
            failures.append("P6: callback_reconnect_attempts must stay 0")
        if v(primary, "sub_rebuild_ok") == 0 or v(primary, "caps_reset_ok") == 0:
            failures.append("P6: sub_rebuild_ok/caps_reset_ok not observed")
        if v(primary, "peer_notify_leak") != 0:
            failures.append("P9: peer_notify_leak != 0")
        if not isinstance(v(primary, "rbe_gate_hits"), int) or v(primary, "rbe_gate_hits") <= 0:
            failures.append("P9: rbe_gate_hits not positive")
        if not isinstance(v(primary, "rbe_gate_misses"), int) or v(primary, "rbe_gate_misses") <= 0:
            failures.append("P9: rbe_gate_misses not positive")
        if not isinstance(v(primary, "snapshot_done_caps_only"), int) or \
                v(primary, "snapshot_done_caps_only") <= 0:
            failures.append("P9: snapshot_done_caps_only not positive")

    t3_wall = None
    frames = bytes_ = points = None
    if p3_enabled:
        for key in ("t3_frames", "t3_bytes", "t3_point_count"):
            _require_on_site(before, key, "sender_before", failures)
            _require_on_site(sender, key, "sender_after", failures)
        _require_on_site(receiver, "t3_wall_ms", "receiver", failures)

        run_id = text(v(receiver, "capture_run_id"))
        if not run_id or not isinstance(run_id, str):
            failures.append("P3: capture_run_id missing on receiver")
        for role, obj in (("sender_before", before_obj), ("sender_after", sender_obj),
                          ("receiver", receiver_obj), ("write_marker", marker_obj)):
            rid = text(v(fields_of(obj), "capture_run_id"))
            if run_id and rid != run_id:
                failures.append(f"P3: {role} run_id mismatch ({rid!r} != {run_id!r})")
        if run_obj.get("run_id") != run_id:
            failures.append("P3: run_manifest run_id mismatch")

        manifest = run_obj.get("inputs")
        if not isinstance(manifest, list) or not manifest:
            failures.append("P3: run_manifest inputs missing")
        else:
            by_role = {e.get("role"): e for e in manifest if isinstance(e, dict)}
            for role in ("sender_before", "sender_after", "receiver", "rss", "ps_console", "write_marker"):
                e = by_role.get(role)
                if not e or e.get("sha256") != hashes.get(role):
                    failures.append(f"P3: run_manifest hash mismatch for {role}")

        t_before = v(before, "observed_at_ns")
        t_after = v(sender, "observed_at_ns")
        t_recv = v(receiver, "observed_at_ns")
        t_marker = v(marker, "observed_at_ns")
        for role, val in (("sender_before", t_before), ("sender_after", t_after),
                          ("receiver", t_recv), ("write_marker", t_marker)):
            if not isinstance(val, int) or val <= 0:
                failures.append(f"P3: {role} observed_at_ns missing")
        if all(isinstance(x, int) for x in (t_before, t_after, t_recv, t_marker)):
            if not (t_before < t_marker <= t_after):
                failures.append("P3: marker not between sender before/after")
            if not (t_before < t_recv <= t_after + RUN_WINDOW_NS):
                failures.append("P3: receiver capture outside sender window")
            if t_after - t_before > RUN_WINDOW_NS:
                failures.append("P3: sender before/after window too large")
        checks["run_id"] = run_id
        checks["observed_before"] = t_before
        checks["observed_marker"] = t_marker
        checks["observed_receiver"] = t_recv
        checks["observed_after"] = t_after

        # write marker 必须真实写成功，且节点为 sender。
        if not truthy(v(marker, "match")) or v(marker, "point_id") is None or \
                v(marker, "expected_value") is None:
            failures.append("P3: write marker not coherent")
        if src(marker, "match") != "on-site":
            failures.append("P3: write marker fields not on-site")
        if marker_obj.get("node_id") != before_obj.get("node_id"):
            failures.append("P3: write marker node != sender node")

        # RSS 增量必须由 before/after 四个 ps 点解析，且 rss.json 带同一 run_id。
        ps_rss = parse_ps_rss(ps_file) if ps_file else None
        if ps_rss is None:
            failures.append("P3: ps_console RSS parse failed (need 4 samples)")
            ps_rss = (None, None, None, None)
        ps_s_before, ps_r_before, ps_s_after, ps_r_after = ps_rss
        expected_rss = {
            "sender_before_kb": ps_s_before, "receiver_before_kb": ps_r_before,
            "sender_after_kb": ps_s_after, "receiver_after_kb": ps_r_after,
        }
        if rss_obj.get("run_id") != run_id:
            failures.append("P3: rss manifest run_id mismatch")
        for key, val in expected_rss.items():
            if rss_obj.get(key) != val:
                failures.append(f"P3: rss.json {key} disagrees with ps_console")
        rss_sender_kb = max(0, (ps_s_after or 0) - (ps_s_before or 0))
        rss_receiver_kb = max(0, (ps_r_after or 0) - (ps_r_before or 0))
        if rss_obj.get("sender_delta_kb") != rss_sender_kb or \
                rss_obj.get("receiver_delta_kb") != rss_receiver_kb:
            failures.append("P3: rss.json delta disagrees with ps_console")
        checks["rss_samples"] = expected_rss

        b_frames, b_bytes, b_points = v(before, "t3_frames"), v(before, "t3_bytes"), v(before, "t3_point_count")
        a_frames, a_bytes, a_points = v(sender, "t3_frames"), v(sender, "t3_bytes"), v(sender, "t3_point_count")
        t3_wall = v(receiver, "t3_wall_ms")
        if not all(isinstance(x, int) and x >= 0 for x in (b_frames, b_bytes, b_points,
                                                            a_frames, a_bytes, a_points)):
            failures.append("P3: sender before/after counters not integers")
        else:
            if a_frames < b_frames or a_bytes < b_bytes or a_points < b_points:
                failures.append("P3: sender after counters smaller than before")
            frames, bytes_, points = a_frames - b_frames, a_bytes - b_bytes, a_points - b_points
            checks["sender_delta"] = {"frames": frames, "bytes": bytes_, "points": points}
            if points != 100000:
                failures.append("P3: sender delta point_count != 100000")
            if frames <= 0 or bytes_ <= 0:
                failures.append("P3: sender delta frames/bytes not positive")

        if not isinstance(t3_wall, int) or t3_wall <= 0:
            failures.append("P3: t3_wall_ms not positive")
        elif t3_wall > WALL_LIMIT_MS:
            failures.append(f"P3: t3_wall_ms {t3_wall} > {WALL_LIMIT_MS}")
        for role, kb in (("sender", rss_sender_kb), ("receiver", rss_receiver_kb)):
            if not isinstance(kb, int) or kb <= 0:
                failures.append(f"P3: {role} RSS missing")
            elif kb > RSS_LIMIT_KB:
                failures.append(f"P3: {role} RSS {kb}KB > {RSS_LIMIT_KB}KB")

    ok = not failures
    derived = {}
    values = {
        "t3_wall_ms": t3_wall, "t3_rss_sender_kb": rss_sender_kb,
        "t3_rss_receiver_kb": rss_receiver_kb, "t3_frames": frames, "t3_bytes": bytes_,
        "deferred_ops": v(primary, "deferred_ops"),
        "callback_reconnect_attempts": v(primary, "callback_reconnect_attempts"),
        "sub_rebuild_ok": v(primary, "sub_rebuild_ok"), "caps_reset_ok": v(primary, "caps_reset_ok"),
        "rbe_gate_hits": v(primary, "rbe_gate_hits"), "rbe_gate_misses": v(primary, "rbe_gate_misses"),
        "snapshot_done_caps_only": v(primary, "snapshot_done_caps_only"),
        "peer_notify_leak": v(primary, "peer_notify_leak"),
    }
    for item, keys in FIELDS.items():
        derived[item] = {}
        for key in keys:
            derived[item][key] = {
                "value": values.get(key) if ok else None,
                "_source": "on-site" if ok else "unavailable",
                "reason": "" if ok else "; ".join(failures[:4]),
                "input_sha256s": [hashes[h] for h in sorted(hashes)],
                "computed_by": "aggregate_p3p6p9.py",
            }
    return {"ok": ok, "schema": 2, "status": "measured-candidate" if ok else "pending",
            "generated_at_ns": int(datetime.datetime.now(datetime.timezone.utc).timestamp() * 1e9),
            "generator": {"tool": "aggregate_p3p6p9.py", "version": "2.0",
                          "git_sha": git_sha(), "source_sha256": sha256_file(__file__)},
            "inputs": inputs, "checks": checks, "failures": failures, "fields": derived}


def self_test():
    cases = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)

        def stats_obj(run_id="P3-RUN", observed=1000, frames=1588, bytes_=1000000,
                      points=100000, wall=123, source="on-site"):
            return {"mode": "stats", "node_id": "node-123", "fields": {
                "t3_wall_ms": {"value": wall, "_source": source, "reason": ""},
                "t3_frames": {"value": frames, "_source": source, "reason": ""},
                "t3_bytes": {"value": bytes_, "_source": source, "reason": ""},
                "t3_point_count": {"value": points, "_source": source, "reason": ""},
                "deferred_ops": {"value": 4, "_source": "on-site", "reason": ""},
                "callback_reconnect_attempts": {"value": 0, "_source": "on-site", "reason": ""},
                "sub_rebuild_ok": {"value": 1, "_source": "on-site", "reason": ""},
                "caps_reset_ok": {"value": 1, "_source": "on-site", "reason": ""},
                "rbe_gate_hits": {"value": 3, "_source": "on-site", "reason": ""},
                "rbe_gate_misses": {"value": 2, "_source": "on-site", "reason": ""},
                "snapshot_done_caps_only": {"value": 1, "_source": "on-site", "reason": ""},
                "peer_notify_leak": {"value": 0, "_source": "on-site", "reason": ""},
                "capture_run_id": {"value": f'"{run_id}"', "_source": "on-site", "reason": ""},
                "observed_at_ns": {"value": observed, "_source": "on-site", "reason": ""},
            }}

        def marker_obj(run_id="P3-RUN", observed=200, node="node-123"):
            return {"mode": "pointset-write", "node_id": node, "fields": {
                "match": {"value": 1, "_source": "on-site", "reason": ""},
                "point_id": {"value": 1, "_source": "on-site", "reason": ""},
                "expected_value": {"value": 1234, "_source": "on-site", "reason": ""},
                "capture_run_id": {"value": f'"{run_id}"', "_source": "on-site", "reason": ""},
                "observed_at_ns": {"value": observed, "_source": "on-site", "reason": ""},
            }}

        def support(tag, run_id="P3-RUN", recv_obj=None, marker=None, rss=(1000, 2000),
                    manifest_run="P3-RUN", after_observed=300):
            before = root / f"{tag}-before.json"; before.write_text(json.dumps(stats_obj(run_id, 100, 1000, 64000, 0)), encoding="utf-8")
            after = root / f"{tag}-after.json"; after.write_text(json.dumps(stats_obj(run_id, after_observed, 1588, 1000000, 100000)), encoding="utf-8")
            recv = root / f"{tag}-recv.json"
            recv.write_text(json.dumps(recv_obj or stats_obj(run_id, 350, wall=123)), encoding="utf-8")
            mk = root / f"{tag}-marker.json"; mk.write_text(json.dumps(marker or marker_obj(run_id)), encoding="utf-8")
            ps = root / f"{tag}-ps.txt"
            ps.write_text(
                f"sender_before:\nPS rtdbd <orphan> R 1 1 500KB 0 0 root\n"
                f"receiver_before:\nPS rtdbd <orphan> R 1 1 400KB 0 0 root\n"
                f"sender_after:\nPS rtdbd <orphan> R 1 1 {500 + rss[0]}KB 0 0 root\n"
                f"receiver_after:\nPS rtdbd <orphan> R 1 1 {400 + rss[1]}KB 0 0 root\n",
                encoding="utf-8")
            rj = root / f"{tag}-rss.json"
            rj.write_text(json.dumps({
                "run_id": run_id,
                "sender_before_kb": 500, "receiver_before_kb": 400,
                "sender_after_kb": 500 + rss[0], "receiver_after_kb": 400 + rss[1],
                "sender_delta_kb": rss[0], "receiver_delta_kb": rss[1],
                "generator": "collect_p3_pair.py", "source_ps": str(ps)}), encoding="utf-8")
            run = root / f"{tag}-run.json"
            roles = {"sender_before": before, "sender_after": after, "receiver": recv,
                     "rss": rj, "ps_console": ps, "write_marker": mk}
            run.write_text(json.dumps({"run_id": manifest_run,
                                       "inputs": [{"role": r, "path": str(p), "sha256": sha256_file(p)}
                                                  for r, p in roles.items()]}), encoding="utf-8")
            return dict(before=str(before), after=str(after), recv=str(recv), marker=str(mk),
                        ps=str(ps), rss=str(rj), run=str(run))

        def run_full(s, extra=None):
            kw = dict(sender_before_path=s["before"], receiver_stats_path=s["recv"],
                      rss_file=s["rss"], sender_stats_path=s["after"], p3_only=True,
                      ps_file=s["ps"], run_file=s["run"], write_marker_path=s["marker"])
            if extra:
                kw.update(extra)
            return aggregate(s["after"], None, None, **kw)

        # 基础 P6/P9 派生（无 P3，不需要 run 链）。
        p = root / "stats.json"; p.write_text(json.dumps(stats_obj()), encoding="utf-8")
        cases.append(("p6p9 accepted with stats fields", aggregate(str(p), 1000, 2000, True)["ok"] is True))
        cases.append(("missing rss rejected", aggregate(str(p), 0, 2000)["ok"] is False))
        bad = stats_obj(); bad["fields"]["t3_point_count"]["value"] = 100
        p = root / "bad_points.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("wrong point count rejected", aggregate(str(p), 1000, 2000)["ok"] is False))
        bad = stats_obj(); bad["fields"]["peer_notify_leak"]["value"] = 1
        p = root / "bad_leak.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("notify leak rejected", aggregate(str(p), 1000, 2000)["ok"] is False))
        bad = stats_obj(); bad["fields"]["rbe_gate_hits"]["_source"] = "unavailable"
        p = root / "bad_source.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("bad source rejected", aggregate(str(p), 1000, 2000)["ok"] is False))
        p2 = root / "stats_good2.json"; p2.write_text(json.dumps(stats_obj()), encoding="utf-8")
        cases.append(("p6p9-only accepted without 100k/RSS", aggregate(str(p2), None, None, True)["ok"] is True))
        bad = stats_obj(); bad["fields"]["sub_rebuild_ok"]["value"] = 0
        p = root / "bad_sub.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("sub_rebuild_ok=0 rejected", aggregate(str(p), 1000, 2000, True)["ok"] is False))
        bad = stats_obj(); bad["fields"]["caps_reset_ok"]["value"] = 0
        p = root / "bad_caps.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("caps_reset_ok=0 rejected", aggregate(str(p), 1000, 2000, True)["ok"] is False))
        bad = stats_obj(); bad["fields"]["rbe_gate_misses"]["value"] = 0
        p = root / "bad_miss.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("rbe_gate_misses=0 rejected", aggregate(str(p), 1000, 2000, True)["ok"] is False))
        bad = stats_obj(); bad["fields"]["snapshot_done_caps_only"]["value"] = 0
        p = root / "bad_done.json"; p.write_text(json.dumps(bad), encoding="utf-8")
        cases.append(("caps_done=0 rejected", aggregate(str(p), 1000, 2000, True)["ok"] is False))

        s = support("good")
        cases.append(("p3 full run accepted", run_full(s)["ok"] is True))
        cases.append(("p3 wall>10s rejected", run_full(support("wall", recv_obj=stats_obj("P3-RUN", 350, wall=99999)))["ok"] is False))
        cases.append(("p3 rss>64MB rejected", run_full(support("rss", rss=(999999, 2000)))["ok"] is False))
        cases.append(("p3 receiver source unavailable rejected",
                      run_full(support("rsrc", recv_obj=stats_obj("P3-RUN", 350, source="unavailable")))["ok"] is False))
        cases.append(("p3 run_id mismatch rejected",
                      run_full(support("rid", recv_obj=stats_obj("OTHER", 350)))["ok"] is False))
        cases.append(("p3 manifest run mismatch rejected",
                      run_full(support("rman", manifest_run="OTHER"))["ok"] is False))
        tampered_marker = support("tamper", marker=marker_obj("P3-RUN", 200, "node-999"))["marker"]
        cases.append(("p3 manifest hash tamper rejected",
                      aggregate(s["after"], None, None,
                                sender_before_path=s["before"], receiver_stats_path=s["recv"],
                                rss_file=s["rss"], sender_stats_path=s["after"], p3_only=True,
                                ps_file=s["ps"], run_file=s["run"],
                                write_marker_path=tampered_marker)["ok"] is False))
        bad_before = root / "badbefore.json"
        bb = stats_obj("P3-RUN", 100, 2000, 2000000, 0)
        bad_before.write_text(json.dumps(bb), encoding="utf-8")
        s2 = support("decr")
        cases.append(("p3 after<before rejected",
                      aggregate(s2["after"], None, None,
                                sender_before_path=str(bad_before), receiver_stats_path=s2["recv"],
                                rss_file=s2["rss"], sender_stats_path=s2["after"], p3_only=True,
                                ps_file=s2["ps"], run_file=s2["run"],
                                write_marker_path=s2["marker"])["ok"] is False))
        cases.append(("p3 marker outside window rejected",
                      run_full(support("markout", marker=marker_obj("P3-RUN", 999)))["ok"] is False))
        cases.append(("p3 receiver outside sender window rejected",
                      run_full(support("recvout", recv_obj=stats_obj("P3-RUN", 300 + RUN_WINDOW_NS + 1)))["ok"] is False))
        cases.append(("p3 sender window >10min rejected",
                      run_full(support("bigwin", after_observed=100 + RUN_WINDOW_NS + 1))["ok"] is False))
    for name, ok in cases:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if all(ok for _, ok in cases):
        print(f"OK: 自证通过 {len(cases)} 项"); return 0
    print("FAIL: 自证未通过", file=sys.stderr); return 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stats")
    ap.add_argument("--rss-sender-kb", type=int)
    ap.add_argument("--rss-receiver-kb", type=int)
    ap.add_argument("--p6p9-only", action="store_true")
    ap.add_argument("--p3-only", action="store_true")
    ap.add_argument("--stats-sender")
    ap.add_argument("--stats-sender-before")
    ap.add_argument("--stats-receiver")
    ap.add_argument("--rss-file")
    ap.add_argument("--ps-console")
    ap.add_argument("--run-file")
    ap.add_argument("--write-marker")
    ap.add_argument("--out")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    result = aggregate(args.stats, args.rss_sender_kb, args.rss_receiver_kb, args.p6p9_only,
                       args.stats_sender, args.stats_receiver, args.rss_file, args.p3_only,
                       args.stats_sender_before, args.ps_console, args.run_file, args.write_marker)
    if args.out:
        Path(args.out).write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps({"ok": result["ok"], "failures": result["failures"], "checks": result["checks"]},
                         ensure_ascii=False, indent=2))
    else:
        print("OK" if result["ok"] else "FAIL")
        for f in result["failures"]:
            print("  -", f)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
