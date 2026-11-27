#!/usr/bin/env python3
"""B 段数字落库校验器（13 号 §11.2，复评硬条件 2/3）。

校验 ``docs/08-验证记录/v3.12-B段数字落库.json``：7 项（P3/P6–P11）
必须全部 ``status == "measured"``，且每项 ``fields`` 必须包含 13 号 §11.1
冻结的权威字段——缺失字段只有在 ``unavailable_exempt`` 白名单中逐条给出
权威依据（reason + evidence 真实非空文件）时才豁免；带白名单的 item 其
``verified_by`` 必须通过 ``check_review_evidence.check(require_second=True)``
且精确 ``ai-independent``/``independent``（防"白名单 + 自签"假绿）。

``release_gate.py --conditions`` 调用本模块同样的 ``check()``，使 B 段成为
发布门的可证伪机械出口。函数签名与返回结构冻结：
``check(ledger=None, root=None) -> {ok, ledger, items, findings}``，
findings 三键 ``{level, field, message}``（release_gate.py:196-199 依赖）。

用法::
    python3 scripts/check_release_conditions.py
    python3 scripts/check_release_conditions.py --json
    python3 scripts/check_release_conditions.py --self-test
    python3 scripts/check_release_conditions.py --ledger <path> --root <dir>

退出码：0 = 7 项全部 measured、字段/证据齐备；1 = 有未完成项；2 = 用法/读取错误。
"""
import argparse
import json
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_LEDGER = ROOT / "docs" / "08-验证记录" / "v3.12-B段数字落库.json"
EXPECTED_IDS = ("P3", "P6", "P7", "P8", "P9", "P10", "P11")
DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")

# 13 号 §11.1:438-444 冻结的权威字段（契约变更：v3.12-发布门豁免字段机器判据）
EXPECTED_FIELDS = {
    "P3": ("t3_wall_ms", "t3_rss_sender_kb", "t3_rss_receiver_kb", "t3_frames", "t3_bytes"),
    "P6": ("deferred_ops", "callback_reconnect_attempts", "sub_rebuild_ok", "caps_reset_ok"),
    "P7": ("deny_bad_token", "deny_peer_write", "deny_non_loopback", "admin_set_peers_ok"),
    "P8": ("set_peers_idempotent", "reject_self", "reject_invalid", "reject_over_limit",
           "old_table_unchanged", "join_triggers_full"),
    "P9": ("rbe_gate_hits", "rbe_gate_misses", "snapshot_done_caps_only", "peer_notify_leak"),
    "P10": ("nodes_converged", "terminal_hash", "dict_max_snapshot_match"),
    "P11": ("proc_restart_no_fullsync", "machine_restart_pull_full", "digest_match"),
}


def _resolve(raw, root):
    p = Path(raw)
    return p if p.is_absolute() else Path(root) / p


def _evidence_file_ok(raw, root):
    """evidence 须指向真实文件且内容非空（防 /etc/hostname 类空/任意文件绕过）。"""
    if not raw or not isinstance(raw, str):
        return False
    p = _resolve(raw, root)
    if not p.is_file():
        return False
    try:
        text = p.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    return bool(text.strip())


def check(ledger=None, root=None):
    """返回结构化结果；供 release_gate.py 直接调用（避免重复实现判据）。"""
    root = root or ROOT
    ledger = ledger or DEFAULT_LEDGER
    p = _resolve(ledger, root)
    findings = []
    if not p.is_file():
        return {"ok": False, "ledger": str(p), "items": [], "findings": [
            {"level": "FAIL", "field": "ledger", "message": f"not found: {p}"}]}
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except (ValueError, OSError) as exc:
        return {"ok": False, "ledger": str(p), "items": [], "findings": [
            {"level": "FAIL", "field": "ledger", "message": f"invalid JSON: {exc}"}]}
    if not isinstance(data, dict) or data.get("schema") != 1:
        findings.append({"level": "FAIL", "field": "schema", "message": "schema must be 1"})

    items = data.get("items") if isinstance(data, dict) else None
    if not isinstance(items, list) or not items:
        findings.append({"level": "FAIL", "field": "items", "message": "missing or empty items"})
        items = []

    # 白名单：list of {item, field, reason, evidence}；容器缺失视为空（非破坏性扩展）
    exempt = data.get("unavailable_exempt", []) if isinstance(data, dict) else []
    if not isinstance(exempt, list):
        findings.append({"level": "FAIL", "field": "unavailable_exempt", "message": "must be a list"})
        exempt = []
    exempt_index = {}
    for idx, ent in enumerate(exempt):
        tag = f"unavailable_exempt[{idx}]"
        if not isinstance(ent, dict):
            findings.append({"level": "FAIL", "field": tag, "message": "not an object"})
            continue
        iid = ent.get("item")
        fld = ent.get("field")
        if iid not in EXPECTED_IDS or fld not in EXPECTED_FIELDS.get(iid, ()):
            findings.append({"level": "FAIL", "field": tag,
                             "message": f"item/field not in authoritative 13号§11.1: {iid}/{fld}"})
            continue
        if not str(ent.get("reason") or "").strip():
            findings.append({"level": "FAIL", "field": tag, "message": "missing reason"})
        if not _evidence_file_ok(ent.get("evidence"), root):
            findings.append({"level": "FAIL", "field": tag,
                             "message": "evidence missing/empty/non-existent"})
        key = (iid, fld)
        if key in exempt_index:
            findings.append({"level": "FAIL", "field": tag, "message": "duplicate exemption"})
        exempt_index[key] = ent

    seen = set()
    for idx, item in enumerate(items):
        if not isinstance(item, dict):
            findings.append({"level": "FAIL", "field": f"items[{idx}]", "message": "not an object"})
            continue
        iid = item.get("id", f"#{idx}")
        seen.add(iid)
        if item.get("status") != "measured":
            findings.append({"level": "FAIL", "field": f"items[{iid}].status",
                             "message": f"{iid} status={item.get('status')!r}, expected 'measured'"})
            continue
        fields = item.get("fields")
        fields_ok = isinstance(fields, dict) and bool(fields)
        if not fields_ok:
            findings.append({"level": "FAIL", "field": f"items[{iid}].fields",
                             "message": "measured item must have non-empty dict fields"})
        used_exempt = []
        if fields_ok and iid in EXPECTED_FIELDS:
            missing = [f for f in EXPECTED_FIELDS[iid] if f not in fields]
            for fld in missing:
                key = (iid, fld)
                if key in exempt_index:
                    used_exempt.append(fld)
                else:
                    findings.append({"level": "FAIL", "field": f"items[{iid}].fields.{fld}",
                                     "message": f"missing authoritative field {fld} (no exemption)"})
            # 所有该 item 的白名单条目：字段已填 = 豁免失效（防"双保险"变假绿）
            for (eiid, fld), ent in exempt_index.items():
                if eiid != iid:
                    continue
                if fld in fields:
                    findings.append({"level": "FAIL", "field": f"unavailable_exempt.{iid}.{fld}",
                                     "message": "exempt field is actually filled (remove exemption)"})
                else:
                    used_exempt.append(fld)
        for key in ("evidence", "verified_by"):
            raw = item.get(key)
            if not _evidence_file_ok(raw, root):
                findings.append({"level": "FAIL", "field": f"items[{iid}].{key}",
                                 "message": f"missing/empty/non-existent: {raw}"})
        if used_exempt:
            vb = item.get("verified_by")
            try:
                from check_review_evidence import check as check_review
                vf = check_review(str(_resolve(vb, root)), require_second=True)
                meta = _resolve(vb, root).read_text(encoding="utf-8", errors="replace")
                rtype = re.search(r"reviewer_type:\s*(\S+)", meta)
                rctx = re.search(r"reviewer_context:\s*(\S+)", meta)
                if vf:
                    findings.append({"level": "FAIL", "field": f"items[{iid}].verified_by",
                                     "message": f"exempt item requires independent second signature: {vf}"})
                elif not rtype or rtype.group(1) != "ai-independent" or \
                        not rctx or rctx.group(1) != "independent":
                    findings.append({"level": "FAIL", "field": f"items[{iid}].verified_by",
                                     "message": "exempt item requires exact ai-independent/independent"})
            except (ImportError, OSError, ValueError) as exc:
                findings.append({"level": "FAIL", "field": f"items[{iid}].verified_by",
                                 "message": f"second-signature check unavailable: {exc}"})
        if not DATE_RE.match(str(item.get("verified_at") or "")):
            findings.append({"level": "FAIL", "field": f"items[{iid}].verified_at",
                             "message": "must be YYYY-MM-DD"})
        if not item.get("ctest_case"):
            findings.append({"level": "FAIL", "field": f"items[{iid}].ctest_case",
                             "message": "missing ctest case name"})

    missing = [i for i in EXPECTED_IDS if i not in seen]
    if missing:
        findings.append({"level": "FAIL", "field": "items", "message": f"missing B-segment items: {missing}"})
    return {"ok": not findings, "ledger": str(p), "items": sorted(seen), "findings": findings}


def self_test():
    import datetime
    cases = []

    def independent_sig(root, name):
        """format-compliant ai-independent evidence fixture."""
        f = root / name
        f.write_text(
            "# 评审证据：自测独立复验\n\n"
            "- reviewer_type: ai-independent\n"
            "- reviewer_context: independent\n"
            f"- date: {datetime.date.today().isoformat()}\n\n"
            "## 验证了什么\n\n独立上下文复验白名单依据与字段全集，构造坏样本逐条实跑。\n\n"
            "## 风险点\n\n- 白名单字段被实际填入后未撤销豁免。\n\n"
            "## 结论与整改\n\n- 结论: 通过\n\n机器判据与设计决策一致，无阻断项。\n",
            encoding="utf-8")
        return f

    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        ev = root / "evidence.md"
        ev.write_text("measured evidence\n", encoding="utf-8")
        sig = independent_sig(root, "independent.md")
        led = root / "ledger.json"
        full = {i: {k: (0 if k in ("callback_reconnect_attempts", "peer_notify_leak") else 1)
                    for k in EXPECTED_FIELDS[i]} for i in EXPECTED_IDS}
        exempt = [
            {"item": "P7", "field": "deny_non_loopback", "reason": "server 仅绑 loopback", "evidence": str(ev)},
            {"item": "P8", "field": "join_triggers_full", "reason": "无真实 WAL 出口", "evidence": str(ev)},
        ]

        def write(items, status="measured", ex=None):
            ledger = {"schema": 1, "status": status, "items": items}
            if ex is not None:
                ledger["unavailable_exempt"] = ex
            led.write_text(json.dumps(ledger, ensure_ascii=False), encoding="utf-8")

        def mk(items_full=full, sig_path=None):
            return [{"id": i, "status": "measured", "ctest_case": f"C_{i}",
                     "fields": dict(items_full[i]),
                     "evidence": str(ev), "verified_by": str(sig_path or ev),
                     "verified_at": datetime.date.today().isoformat()} for i in EXPECTED_IDS]

        base = mk(sig_path=sig)
        base[2]["fields"].pop("deny_non_loopback", None)  # P7 index 2
        base[3]["fields"].pop("join_triggers_full", None)  # P8 index 3
        write(base, ex=exempt)
        cases.append(("good: 字段全集+合规白名单+独立签 → PASS", check(led, root)["ok"] is True))

        write(mk(sig_path=sig))
        cases.append(("专项基础: 权威全集无白名单 → PASS", check(led, root)["ok"] is True))

        write([{"id": i, "status": "pending", "ctest_case": f"C_{i}", "fields": {},
                "evidence": "", "verified_by": "", "verified_at": ""} for i in EXPECTED_IDS])
        cases.append(("全 pending 台账应 FAIL", check(led, root)["ok"] is False))

        def bad_case(name, mutate, ex=exempt):
            items = mk(sig_path=sig)
            items[2]["fields"].pop("deny_non_loopback", None)
            items[3]["fields"].pop("join_triggers_full", None)
            mutate(items)
            write(items, ex=ex)
            cases.append((name, check(led, root)["ok"] is False))

        bad_case("B1 白名单缺 reason → FAIL",
                 lambda it: None, ex=[dict(exempt[0], reason=""), exempt[1]])
        bad_case("B2 白名单 evidence 指向不存在文件 → FAIL",
                 lambda it: None, ex=[dict(exempt[0], evidence="/no/such/file"), exempt[1]])
        bad_case("B3 白名单字段不在 13 号清单 → FAIL",
                 lambda it: None, ex=[dict(exempt[0], field="not_in_13"), exempt[1]])
        bad_case("B4 P7 缺字段且无白名单仍 measured → FAIL", lambda it: None, ex=[exempt[1]])
        bad_case("B5a item 不在 EXPECTED_IDS → FAIL", lambda it: None,
                 ex=[dict(exempt[0], item="P99"), exempt[1]])
        bad_case("B5b 重复豁免条目 → FAIL", lambda it: None, ex=[exempt[0], exempt[0], exempt[1]])
        bad_case("B5c-P7 豁免字段已填仍白名单 → FAIL",
                 lambda it: it[2]["fields"].__setitem__("deny_non_loopback", 1))
        bad_case("B5c-P8 豁免字段已填仍白名单 → FAIL",
                 lambda it: it[3]["fields"].__setitem__("join_triggers_full", 1))
        bad_case("B6 带白名单 item 的 verified_by 是自签 → FAIL",
                 lambda it: it[2].__setitem__("verified_by", str(ev)))
        bad_case("B7 fields 非 dict → FAIL 且不崩溃",
                 lambda it: it[2].__setitem__("fields", ["bad"]))

        bad = mk(sig_path=sig)
        bad[3]["fields"] = {}
        write(bad)
        cases.append(("旧坏样本: fields 为空应 FAIL", check(led, root)["ok"] is False))
        bad = mk(sig_path=sig)
        bad[3]["verified_by"] = "/definitely/not/a/file"
        write(bad)
        cases.append(("旧坏样本: verified_by 不存在应 FAIL", check(led, root)["ok"] is False))
        write(mk(sig_path=sig)[:-1])
        cases.append(("旧坏样本: 缺一项应 FAIL", check(led, root)["ok"] is False))

    for name, ok in cases:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if all(ok for _, ok in cases):
        print(f"OK: 自证通过 {len(cases)} 项")
        return 0
    print("FAIL: 自证未通过（判据被改坏？）", file=sys.stderr)
    return 1


def main():
    ap = argparse.ArgumentParser(description="B-segment numbers ledger guard")
    ap.add_argument("--ledger", default=str(DEFAULT_LEDGER))
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    res = check(args.ledger, args.root)
    if args.json:
        print(json.dumps(res, ensure_ascii=False, indent=2))
    else:
        print(f"B段数字落库校验: {'OK' if res['ok'] else 'FAIL'}")
        for f in res["findings"]:
            print(f"  [{f['level']}] {f['field']}: {f['message']}")
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
