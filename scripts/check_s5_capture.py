#!/usr/bin/env python3
"""S5 取证 JSON 主机侧核验（v3.12）。

规则（见 docs/08-验证记录/v3.12-S5-capture-schema.md）：
  1. JSON 结构合法：mode/node_id/fields；每项字段含 value/_source/reason。
  2. _source ∈ {on-site, logic-only, unavailable}；unavailable 必须 value=null 且 reason 非空。
  3. P10 三字段 + P11 machine_restart_pull_full 必须为 unavailable（产品语义不足）。
  4. 台账回填仅接受 on-site；本脚本核验 JSON 标注，不声称硬防手改（手改由签名链约束）。

用法: check_s5_capture.py <json...>   |   check_s5_capture.py --self-test
"""
import json
import sys

FORBIDDEN_ON_SITE = {
    "nodes_converged", "terminal_hash", "dict_max_snapshot_match",
    "machine_restart_pull_full", "deny_non_loopback", "join_triggers_full",
    "subs_restored", "epoch_before", "epoch_after",
    "partition_duration_s", "stale_epoch_rejected",
}
P9_FIELDS = ("rbe_gate_hits", "rbe_gate_misses", "snapshot_done_caps_only", "peer_notify_leak")
VALID_SRC = {"on-site", "logic-only", "unavailable"}


def check_capture(obj):
    errs = []
    if not isinstance(obj, dict):
        return ["top-level must be object"]
    # S5b：F4 分两态（f4-before/f4-after，主机侧比对），兼容 S5 的 f4。
    if obj.get("mode") not in ("f2", "f3a", "f4", "f4-before", "f4-after", "p10", "f3b", "stats"):
        errs.append("mode must be f2|f3a|f4|f4-before|f4-after|p10|f3b|stats")
    if not obj.get("node_id"):
        errs.append("node_id missing")
    fields = obj.get("fields")
    if not isinstance(fields, dict) or not fields:
        errs.append("fields must be non-empty object")
        return errs
    for key, ent in fields.items():
        if not isinstance(ent, dict):
            errs.append(f"{key}: entry must be object")
            continue
        src = ent.get("_source")
        if src not in VALID_SRC:
            errs.append(f"{key}: bad _source {src!r}")
            continue
        if src == "unavailable":
            if "value" not in ent or ent["value"] is not None:
                errs.append(f"{key}: unavailable must have value=null")
            if not ent.get("reason"):
                errs.append(f"{key}: unavailable missing reason")
        p10_mode = obj.get("mode") in ("p10", "f3b")
        stats_mode = obj.get("mode") == "stats"
        p10_field = key in ("nodes_converged", "terminal_hash", "dict_max_snapshot_match")
        if key in P9_FIELDS and stats_mode:
            continue
        if key in FORBIDDEN_ON_SITE and src != "unavailable" and not (p10_mode and p10_field):
            errs.append(f"{key}: must be unavailable (product semantics insufficient)")
    # P10/P11：反恒真机检——若解除 unavailable 填入 on-site，必须有 A/B 双源 provenance、
    # n_points>0（禁空表弱证据）、且两源 hex 不得标为同一 source（防同变量双赋）。
    if obj.get("mode") in ("p10", "f3b", "f4-before", "f4-after"):
        p10_keys = ("nodes_converged", "terminal_hash", "dict_max_snapshot_match")
        onsite = [k for k in p10_keys if isinstance(fields.get(k), dict)
                  and fields[k].get("_source") == "on-site"]
        if onsite:
            if obj.get("pointset_source") != "on-site-write":
                errs.append("P10 on-site requires pointset_source=on-site-write")
            for k in ("digest_source_a", "digest_source_b"):
                e = fields.get(k)
                if not isinstance(e, dict) or e.get("_source") != "on-site":
                    errs.append(f"P10 on-site requires {k} on-site (A/B 双源)")
            a = fields.get("digest_source_a", {})
            b = fields.get("digest_source_b", {})
            if isinstance(a, dict) and isinstance(b, dict) and \
               a.get("value") == b.get("value") and a.get("provenance") == b.get("provenance"):
                errs.append("P10 A/B 双源不得同值同 provenance（恒真假绿）")
            for k in ("digest_a_n_points", "digest_b_n_points"):
                e = fields.get(k)
                if not isinstance(e, dict) or not isinstance(e.get("value"), int) or e["value"] <= 0:
                    errs.append(f"P10 on-site requires {k}>0 (禁空表弱证据)")
        pf = fields.get("machine_restart_pull_full")
        if isinstance(pf, dict) and pf.get("_source") == "on-site":
            for k in ("pull_full_source_node_id", "pull_full_epoch", "pull_full_applied_n"):
                e = fields.get(k)
                if not isinstance(e, dict) or e.get("_source") != "on-site":
                    errs.append(f"P11 pull_full on-site requires {k} on-site evidence")
    # S5c：F4 态的 digest 与 digest_n_points 来源必须一致（防双侧 null 假绿/空表无机检）。
    if obj.get("mode") in ("f4-before", "f4-after", "f4"):
        dsrc = fields.get("digest", {}).get("_source") if isinstance(fields.get("digest"), dict) else None
        nsrc = fields.get("digest_n_points", {}).get("_source") if isinstance(fields.get("digest_n_points"), dict) else None
        if dsrc == "on-site" and nsrc != "on-site":
            errs.append("digest on-site requires digest_n_points on-site")
        if dsrc == "unavailable" and nsrc not in (None, "unavailable"):
            errs.append("digest unavailable requires digest_n_points unavailable")
    return errs


def check_files(paths):
    total = 0
    for p in paths:
        try:
            with open(p, "r", encoding="utf-8") as f:
                obj = json.load(f)
        except (OSError, ValueError) as e:
            print(f"FAIL {p}: {e}")
            total += 1
            continue
        errs = check_capture(obj)
        if errs:
            print(f"FAIL {p}:")
            for e in errs:
                print(f"  - {e}")
            total += 1
        else:
            print(f"OK   {p} (mode={obj['mode']}, fields={len(obj['fields'])})")
    return total


def self_test():
    good = {
        "mode": "f2", "node_id": "192.168.30.220",
        "fields": {
            "epoch": {"value": 42, "_source": "on-site", "reason": ""},
            "terminal_hash": {"value": None, "_source": "unavailable",
                              "reason": "产品语义不足（S3不落shm）"},
        },
    }
    bad_unavailable_mapped = {
        "mode": "f2", "node_id": "x",
        "fields": {"terminal_hash": {"value": "fake", "_source": "on-site", "reason": ""}},
    }
    bad_logic_only_mapped = {
        "mode": "f2", "node_id": "x",
        "fields": {"nodes_converged": {"value": 6, "_source": "logic-only", "reason": "logic"}},
    }
    bad_null_no_reason = {
        "mode": "f3a", "node_id": "x",
        "fields": {"stale_epoch_rejected": {"value": None,
                                            "_source": "unavailable", "reason": ""}},
    }
    bad_non_loopback = {
        "mode": "f2", "node_id": "x",
        "fields": {"deny_non_loopback": {"value": 1, "_source": "on-site", "reason": ""}},
    }
    bad_f3a = {
        "mode": "f3a", "node_id": "x",
        "fields": {"partition_duration_s": {"value": 6, "_source": "on-site", "reason": ""}},
    }
    bad_f4_digest_no_n = {
        "mode": "f4-before", "node_id": "x",
        "fields": {"digest": {"value": "\"fnv1a64-v1:aa:bb:3\"",
                              "_source": "on-site", "reason": ""}},
    }
    bad_p10_double_assign = {
        "mode": "p10", "node_id": "x", "pointset_source": "on-site-write",
        "fields": {
            "terminal_hash": {"value": "fnv1a64-v1:aa:bb:3", "_source": "on-site"},
            "dict_max_snapshot_match": {"value": "fnv1a64-v1:aa:bb:3", "_source": "on-site"},
            "digest_source_a": {"value": "fnv1a64-v1:aa:bb:3", "_source": "on-site",
                                "provenance": "/sync/hello"},
            "digest_source_b": {"value": "fnv1a64-v1:aa:bb:3", "_source": "on-site",
                                "provenance": "/sync/hello"},
            "digest_a_n_points": {"value": 3, "_source": "on-site"},
            "digest_b_n_points": {"value": 3, "_source": "on-site"},
        },
    }
    bad_p10_empty = {
        "mode": "p10", "node_id": "x", "pointset_source": "on-site-write",
        "fields": {
            "nodes_converged": {"value": 6, "_source": "on-site"},
            "digest_source_a": {"value": "x", "_source": "on-site", "provenance": "a"},
            "digest_source_b": {"value": "y", "_source": "on-site", "provenance": "b"},
            "digest_a_n_points": {"value": 0, "_source": "on-site"},
            "digest_b_n_points": {"value": 0, "_source": "on-site"},
        },
    }
    checks = [
        ("good sample", check_capture(good), True),
        ("unavailable mapped on-site", check_capture(bad_unavailable_mapped), False),
        ("logic-only mapped to P10", check_capture(bad_logic_only_mapped), False),
        ("null without reason", check_capture(bad_null_no_reason), False),
        ("deny_non_loopback mapped on-site", check_capture(bad_non_loopback), False),
        ("F3a duration mapped on-site", check_capture(bad_f3a), False),
        ("F4 digest on-site without n_points", check_capture(bad_f4_digest_no_n), False),
        ("P10 A/B same value same provenance rejected", check_capture(bad_p10_double_assign), False),
        ("P10 empty-set n_points=0 rejected", check_capture(bad_p10_empty), False),
    ]
    ok = True
    for name, errs, want_pass in checks:
        got_pass = not errs
        status = "OK" if got_pass == want_pass else "FAIL"
        if status == "FAIL":
            ok = False
        print(f"[{status}] {name}: {'pass' if got_pass else 'reject'} "
              f"(expected {'pass' if want_pass else 'reject'})")
        if errs:
            for e in errs:
                print(f"       - {e}")
    return 0 if ok else 1


def main():
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        return self_test()
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    return 1 if check_files(sys.argv[1:]) else 0


if __name__ == "__main__":
    sys.exit(main())
