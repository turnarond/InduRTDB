#!/usr/bin/env python3
"""判据自检：change card / review evidence / release gate（先红后绿）。"""
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

GOOD_CARD = """# Change Card: demo

- 日期: 2026-10-23
- 负责人: dev
- TDD 深度: tdd:浅（理由：单文件小改，风险低）

## 问题与影响

设备服务缺少版本端点，运维无法确认运行版本。

## 设计决策

在现有 handler 增加 /version，返回常量；不引入新依赖。

## 验收判据

GET /version 返回 1.0.0；/health 行为不变。

## 测试证据

- 命令: `./build/device_service --self-test`
- 结果: PASS（/version -> 1.0.0）
- 永久测试: tests/test_version.cpp

## 文档影响

更新 README 的端点表。

## 评审记录

- reviewer_type: ai-independent
- 验证了什么: 跑了 self-test 与 /health 回归
- 风险点: 版本常量未与构建元数据绑定
- 结论: 通过

## 发布/部署影响

- 无：纯服务端端点，随下次常规发布。
"""

BAD_CARD_MISSING_TEST = GOOD_CARD.replace("## 测试证据", "## 证据")

BAD_CARD_NO_TDD = GOOD_CARD.replace("tdd:浅（理由：单文件小改，风险低）", "浅")

BAD_CARD_PLACEHOLDER = GOOD_CARD.replace(
    "- reviewer_type: ai-independent\n"
    "- 验证了什么: 跑了 self-test 与 /health 回归\n"
    "- 风险点: 版本常量未与构建元数据绑定\n"
    "- 结论: 通过",
    "- reviewer_type: ai-independent（待独立评审）\n"
    "- 验证了什么: 待独立评审\n"
    "- 风险点: 待独立评审\n"
    "- 结论: 待独立评审")

BAD_CARD_CONCLUSION_HIDDEN = GOOD_CARD.replace(
    "- 验证了什么: 跑了 self-test 与 /health 回归",
    "- 验证了什么: 跑了 self-test 与 /health 回归，全部通过").replace(
    "- 结论: 通过", "- 结论: 待定")

BAD_CARD_SELF_REVIEW = GOOD_CARD.replace(
    "- reviewer_type: ai-independent", "- reviewer_type: author")
BAD_CARD_REJECT = GOOD_CARD.replace("- 结论: 通过", "- 结论: 不通过")
BAD_CARD_CONDITIONAL_NO_CONDITION = GOOD_CARD.replace(
    "- 结论: 通过", "- 结论: 有条件通过")
BAD_CARD_REWORK = GOOD_CARD.replace(
    "- 结论: 通过", "- 结论: 返工（修复前不得发布）")
BAD_CARD_EMPTY_COMMAND = GOOD_CARD.replace(
    "- 命令: `./build/device_service --self-test`", "- 命令: 无")
BAD_CARD_EMPTY_RESULT = GOOD_CARD.replace(
    "- 结果: PASS（/version -> 1.0.0）", "- 结果: 无")
BAD_CARD_REVERSE_REVIEWER = GOOD_CARD.replace(
    "- reviewer_type: ai-independent", "- reviewer_type: human | ai-independent")
BAD_CARD_CONCLUSION_PIPE = GOOD_CARD.replace(
    "- 结论: 通过", "- 结论: 通过 | 返工")
BAD_CARD_CONDITION_NONE = GOOD_CARD.replace(
    "- 结论: 通过", "- 结论: 有条件通过（条件：无）")

# 「有条件通过」是独立第三类结论：既不是 approve 也不是 reject。
GOOD_CARD_CONDITIONAL = GOOD_CARD.replace(
    "- 结论: 通过", "- 结论: 有条件通过（硬条件 1–4 全部闭环并经复验前不得发布）")

GOOD_REVIEW = """# Review Evidence: demo

- reviewer_type: ai-independent
- reviewer_context: independent
- date: 2026-10-23

## 验证了什么

运行 38 个主机测试，读 repository/manager/controller 调用链。

## 风险点

- 并发窄窗可能返回 409 无 data。

## 结论与整改

通过；窄窗已文档化，工具按 409 处理。
"""

BAD_REVIEW_SELF = GOOD_REVIEW.replace("ai-independent", "author").replace("independent", "same-context")

BAD_REVIEW_NO_RISK = GOOD_REVIEW.replace("- 并发窄窗可能返回 409 无 data。", "无")

BAD_REVIEW_PENDING = GOOD_REVIEW.replace(
    "运行 38 个主机测试，读 repository/manager/controller 调用链。", "待补")

BAD_REVIEW_REWORK = GOOD_REVIEW.replace(
    "通过；窄窗已文档化，工具按 409 处理。", "返工：修复前不得发布。")

GOOD_REVIEW_CONDITIONAL = GOOD_REVIEW.replace(
    "通过；窄窗已文档化，工具按 409 处理。",
    "有条件通过（硬条件 1–4 闭环前不得发布）：须补命令取证与 B 段机械出口。")


_SELFTEST_CTEST_STUB = None  # release_gate.py 现场 ctest -N 的 self-test 注入（见 ledger）


def run(script, args, env=None):
    import os
    full_env = dict(os.environ)
    if env:
        full_env.update(env)
    if script == "release_gate.py" and _SELFTEST_CTEST_STUB is not None:
        # T4d：强制注入当前 ledger 配套快照；setdefault 会被外部残留 env 覆盖。
        full_env["RTDBD_SELFTEST_CTEST_OUT"] = str(_SELFTEST_CTEST_STUB)
    return subprocess.run([sys.executable, str(HERE / script), *args],
                          capture_output=True, text=True, env=full_env)


def make_ctest_snapshot(names, build_dirs=()):
    """生成真 ctest -N 格式快照（doc19 §5.5 结构化校验用）。"""
    lines = ["Test project /tmp/fake-build"]
    for i, name in enumerate(sorted(set(names)), 1):
        lines.append(f"  Test  #{i}: {name}")
    lines.append(f"Total Tests: {len(set(names))}")
    if build_dirs:
        lines.append("# IR_BUILD_DIRS: " + " ".join(build_dirs))
    return "\n".join(lines) + "\n"


def check(cond, label):
    print(("  PASS: " if cond else "  FAIL: ") + label)
    return 0 if cond else 1


def result_ok(r):
    try:
        return json.loads(r.stdout).get("ok")
    except Exception:
        return None


def main():
    failed = 0
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        card = d / "change.md"
        card.write_text(GOOD_CARD, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode == 0 and json.loads(r.stdout)["ok"], "good change card accepted")
        card.write_text(BAD_CARD_MISSING_TEST, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0 and not json.loads(r.stdout)["ok"], "missing test evidence rejected")
        card.write_text(BAD_CARD_NO_TDD, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "missing tdd depth rejected")
        card.write_text(BAD_CARD_PLACEHOLDER, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "placeholder review record rejected")
        card.write_text(BAD_CARD_CONCLUSION_HIDDEN, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "conclusion outside 结论 line rejected")
        card.write_text(BAD_CARD_SELF_REVIEW, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "author self-review rejected")
        card.write_text(BAD_CARD_REJECT, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "rejection verdict rejected")
        card.write_text(BAD_CARD_CONDITIONAL_NO_CONDITION, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "conditional pass without conditions rejected")
        card.write_text(BAD_CARD_EMPTY_COMMAND, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "empty test command rejected")
        card.write_text(BAD_CARD_EMPTY_RESULT, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "empty test result rejected")
        card.write_text(BAD_CARD_REVERSE_REVIEWER, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "reviewer option list rejected")
        card.write_text(BAD_CARD_CONCLUSION_PIPE, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "conclusion option list rejected")
        card.write_text(BAD_CARD_CONDITION_NONE, encoding="utf-8")
        r = run("check_change_card.py", [str(card), "--json"])
        failed += check(r.returncode != 0, "conditional pass with 条件:无 rejected")
        tpl = HERE.parent / "references" / "templates" / "change-card.md"
        if tpl.is_file():
            card.write_text(tpl.read_text(encoding="utf-8"), encoding="utf-8")
            r = run("check_change_card.py", [str(card), "--json"])
            failed += check(r.returncode != 0, "unfilled change-card template rejected")
            rtpl = HERE.parent / "references" / "templates" / "review-evidence.md"
            rtemplate = d / "review-template.md"
            rtemplate.write_text(rtpl.read_text(encoding="utf-8"), encoding="utf-8")
            r = run("check_review_evidence.py", [str(rtemplate), "--json", "--require-second"])
            failed += check(r.returncode != 0, "unfilled review-evidence template rejected")
        else:
            print("  SKIP: templates not copied into this project")

        review = d / "review.md"
        review.write_text(GOOD_REVIEW, encoding="utf-8")
        r = run("check_review_evidence.py", [str(review), "--json", "--require-second"])
        failed += check(r.returncode == 0 and json.loads(r.stdout)["ok"], "independent review accepted")
        review.write_text(BAD_REVIEW_SELF, encoding="utf-8")
        r = run("check_review_evidence.py", [str(review), "--json", "--require-second"])
        failed += check(r.returncode != 0, "author self-review rejected as second signature")
        review.write_text(BAD_REVIEW_NO_RISK, encoding="utf-8")
        r = run("check_review_evidence.py", [str(review), "--json", "--require-second"])
        failed += check(r.returncode != 0, "review without risk rejected")
        review.write_text(BAD_REVIEW_PENDING, encoding="utf-8")
        r = run("check_review_evidence.py", [str(review), "--json", "--require-second"])
        failed += check(r.returncode != 0, "pending review verification rejected")

        artifact = d / "service"
        artifact.write_bytes(b"binary with /api/sys/firmware/upgrade/current marker")
        r = run("release_gate.py", [str(artifact), "--marker", "/api/sys/firmware/upgrade/current", "--json"])
        failed += check(r.returncode == 0 and json.loads(r.stdout)["ok"], "artifact with marker accepted")
        artifact.write_bytes(b"old binary")
        r = run("release_gate.py", [str(artifact), "--marker", "/api/sys/firmware/upgrade/current", "--json"])
        failed += check(r.returncode != 0 and not json.loads(r.stdout)["ok"], "stale artifact rejected")

        artifact.write_bytes(b"OLD BUILD: no version endpoint")
        r = run("release_gate.py", [str(artifact), "--marker", "version endpoint", "--json"])
        failed += check(r.returncode == 0, "weak marker alone is a known false positive")
        r = run("release_gate.py", [str(artifact), "--marker", "version endpoint",
                                   "--absent-marker", "OLD BUILD", "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "old-build marker rejected by absent-marker")
        artifact.write_bytes(b"NEW BUILD: GET /version")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--absent-marker", "OLD BUILD", "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "new artifact accepted with absent-marker")

        card.write_text(GOOD_CARD, encoding="utf-8")
        review.write_text(GOOD_REVIEW, encoding="utf-8")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card),
                                   "--review-evidence", str(review), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "release with good card and review accepted")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release with card but no review rejected")
        card.write_text(BAD_CARD_PLACEHOLDER, encoding="utf-8")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release blocked by placeholder change card")
        card.write_text(GOOD_CARD, encoding="utf-8")
        review.write_text(BAD_REVIEW_SELF, encoding="utf-8")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--review-evidence", str(review), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release blocked by author-only review")
        r = run("release_gate.py", [str(artifact), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release without marker/md5 rejected")
        r = run("release_gate.py", [str(artifact), "--marker", "", "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "empty marker rejected")
        card.write_text(GOOD_CARD, encoding="utf-8")
        review.write_text(BAD_REVIEW_REWORK, encoding="utf-8")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card),
                                   "--review-evidence", str(review), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release blocked by rework verdict")
        card.write_text(BAD_CARD_REWORK, encoding="utf-8")
        review.write_text(GOOD_REVIEW, encoding="utf-8")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release blocked by card-only rework verdict")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card),
                                   "--review-evidence", str(review), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "release blocked by card/review verdict mismatch")
        card.write_text(GOOD_CARD, encoding="utf-8")
        review.write_text(GOOD_REVIEW, encoding="utf-8")
        artifact.write_bytes(b"NEW BUILD: GET /version")
        md5_upper = __import__("hashlib").md5(artifact.read_bytes()).hexdigest().upper()
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--md5", md5_upper, "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "uppercase md5 accepted")

        # 「有条件通过」必须是独立第三类，不得等价无条件 approve（复评硬条件 3）
        sys.path.insert(0, str(HERE))
        from release_gate import verdict_class as _verdict_class
        failed += check(_verdict_class("有条件通过（硬条件未闭环）") == "conditional",
                        "conditional verdict classified separately from approve")
        card.write_text(GOOD_CARD_CONDITIONAL, encoding="utf-8")
        review.write_text(GOOD_REVIEW_CONDITIONAL, encoding="utf-8")
        r = run("release_gate.py", [str(artifact), "--marker", "GET /version",
                                   "--change-card", str(card),
                                   "--review-evidence", str(review), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "conditional verdict without closed conditions rejected")

        # 条件闭环台账：硬条件未全闭环 / B 段数字未落库 / IR 未注册 / 全量门禁有 SKIP 均须 FAIL
        ev = d / "hc-evidence.md"
        ev.write_text("hard condition evidence\n", encoding="utf-8")
        numbers = d / "b-numbers.json"
        ir_snap = d / "ctest-snapshot.txt"
        ir_snap.write_text(make_ctest_snapshot(["IR1", "IR7"], [str(d / "fake-build")]),
                           encoding="utf-8")
        ctest_stub = d / "ctest-stub.txt"
        ctest_stub.write_text(ir_snap.read_text(), encoding="utf-8")
        gate_log = d / "check-all.log"
        gate_log.write_text("[OK] canary（0s）\nALL GREEN\n", encoding="utf-8")

        verified_ev = d / "independent-review.md"
        verified_ev.write_text("""# Review Evidence: independent re-review

- reviewer_type: ai-independent
- reviewer_context: independent
- date: 2026-11-07

## 验证了什么

运行发布门自检与条件闭环台账复核，逐条核验硬条件证据。

## 风险点

- 硬条件未闭环时发布门可能误放行。

## 结论与整改

- 结论: 通过（硬条件已闭环）：按台账复验方式继续。
""", encoding="utf-8")

        # 全 measured 合法台账：权威字段全集 + P7/P8 合规白名单 + 独立签（v3.12-发布门豁免字段机器判据）
        from check_release_conditions import EXPECTED_FIELDS
        exempt = [
            {"item": "P7", "field": "deny_non_loopback", "reason": "server 仅绑 loopback",
             "evidence": str(ev)},
            {"item": "P8", "field": "join_triggers_full", "reason": "无真实 WAL 出口",
             "evidence": str(ev)},
        ]
        num_items = []
        for i in ("P3", "P6", "P7", "P8", "P9", "P10", "P11"):
            f = {k: (0 if k in ("callback_reconnect_attempts", "peer_notify_leak") else 1)
                 for k in EXPECTED_FIELDS[i]}
            for k in ("deny_non_loopback", "join_triggers_full"):
                f.pop(k, None)
            # T4d：B 段 ctest_case 必须是 live ctest 真名；复用 IR1/IR7 等快照已注册名。
            num_items.append({"id": i, "status": "measured", "ctest_case": "IR1",
                              "fields": f, "evidence": str(ev),
                              "verified_by": str(verified_ev), "verified_at": "2026-11-07"})
        numbers.write_text(json.dumps({"schema": 1, "status": "measured",
                                       "items": num_items, "unavailable_exempt": exempt}),
                           encoding="utf-8")

        def ledger(hc_closed, b_numbers, irs, gate_text, verified=True,
                   required=None):
            global _SELFTEST_CTEST_STUB
            # T4d：B 段 ctest_case 必须在 live 快照中；按本用例 required 动态选真名。
            if b_numbers and required:
                obj = json.loads(numbers.read_text(encoding="utf-8"))
                for it in obj["items"]:
                    it["ctest_case"] = required[0]
                numbers.write_text(json.dumps(obj), encoding="utf-8")
            gate_log.write_text(gate_text, encoding="utf-8")
            # irs 可为纯名字换行（旧夹具）或真 ctest -N 格式；统一写真格式快照。
            import re as _re
            if not any(_re.match(r"^\s*Test\s+#\d+:", ln) for ln in irs.splitlines()):
                names = [ln.strip() for ln in irs.splitlines() if ln.strip()]
                snap_text = make_ctest_snapshot(names, [str(d / "fake-build")])
            else:
                snap_text = irs
            ir_snap.write_text(snap_text, encoding="utf-8")
            # self-test stub = IR 快照名 ∪ B 段台账 ctest_case 名（T4d 要求
            # measured 项 ctest 名必须真注册）。坏样本靠 required 精确检查/
            # 结构校验与 ctest 名缺失被拒（doc19 §5.5 + T4d）。
            import re as _re2
            ir_names = [m.group(1) for ln in snap_text.splitlines()
                        for m in [_re2.match(r"^\s*Test\s+#\d+:\s+(\S+)\s*$", ln)] if m]
            if not ir_names:
                # 旧夹具为纯名字换行（q2 正向用例），同样要进 stub。
                ir_names = [ln.strip() for ln in snap_text.splitlines() if ln.strip()]
            ctest_stub.write_text(
                "Test project /tmp/fake-build\n" +
                "".join(f"  Test #{n+1}: {name}\n" for n, name in enumerate(ir_names)) +
                f"Total Tests: {len(ir_names)}\n", encoding="utf-8")
            _SELFTEST_CTEST_STUB = str(ctest_stub)
            hc = {"id": "H1", "closed": hc_closed, "evidence": str(ev)}
            if verified:
                hc["verified_by"] = str(verified_ev)
                hc["verified_at"] = "2026-11-07"
            obj = {
                "hard_conditions": [hc],
                "b_segment": {
                    "numbers_ledger": str(numbers) if b_numbers else "",
                    "ir_snapshot": str(ir_snap),
                    "required_irs": required if required is not None else ["IR1", "IR7"],
                    "full_gate_log": str(gate_log),
                },
            }
            path = d / "conditions.json"
            path.write_text(json.dumps(obj), encoding="utf-8")
            return str(path)

        base = [str(artifact), "--marker", "GET /version",
                "--change-card", str(card), "--review-evidence", str(review), "--json"]
        r = run("release_gate.py", base + ["--conditions", ledger(True, True, ir_snap.read_text(), "[OK] canary（0s）\nALL GREEN\n")])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "conditional with fully closed conditions accepted")
        r = run("release_gate.py", base + ["--conditions", ledger(False, True, ir_snap.read_text(), "ALL GREEN\n")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "conditional with open hard condition rejected")
        # closed=true 但无独立复验证据 = 自审自批，必须被拒（§11 承诺）
        r = run("release_gate.py", base + ["--conditions",
                ledger(True, True, ir_snap.read_text(), "ALL GREEN\n", verified=False)])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "self-closed condition without independent re-review rejected")

        def ledger_with(vb, vat):
            obj = {"hard_conditions": [{"id": "H1", "closed": True, "evidence": str(ev),
                                        "verified_by": vb, "verified_at": vat}],
                   "b_segment": {"numbers_ledger": str(numbers), "ir_snapshot": str(ir_snap),
                                 "required_irs": ["IR1", "IR7"], "full_gate_log": str(gate_log)}}
            path = d / "bad-conditions.json"
            path.write_text(json.dumps(obj), encoding="utf-8")
            return str(path)

        # 存在但不是独立复验证据的文件（含 /etc/hostname 类）必须被拒（第三签 H-1）
        r = run("release_gate.py", base + ["--conditions", ledger_with("/etc/hostname", "2026-11-07")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "non-review file as independent evidence rejected")
        fake_review = d / "fake-review.md"
        fake_review.write_text("# 随手写的说明\n\n没有评审三要素。\n", encoding="utf-8")
        r = run("release_gate.py", base + ["--conditions", ledger_with(str(fake_review), "2026-11-07")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "existing but non-review evidence rejected")
        # 日历上不存在的日期必须被拒
        r = run("release_gate.py", base + ["--conditions", ledger_with(str(verified_ev), "9999-99-99")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "impossible verified_at rejected")
        r = run("release_gate.py", base + ["--conditions", ledger_with("/no/such/review.md", "2026-11-07")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "missing independent-review evidence rejected")
        # 第四签 H-2 纵深：reviewer_type=human 的伪证据即使其余格式合规也必须被拒
        # （require_second 仅强制 reviewer_context=independent，不拒绝 human，会留自审自批口子）
        human_review = d / "human-review.md"
        human_review.write_text("""# Review Evidence

- reviewer_type: human
- reviewer_context: independent
- date: 2026-11-07

## 验证了什么

冒充独立复验。

## 风险点

- 风险点占位。

## 结论与整改

- 结论: 通过（冒充独立）：就这么着。
""", encoding="utf-8")
        r = run("release_gate.py", base + ["--conditions", ledger_with(str(human_review), "2026-11-07")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "human-type evidence not accepted as independent re-review")
        r = run("release_gate.py", base + ["--conditions", ledger(True, False, ir_snap.read_text(), "ALL GREEN\n")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "conditional without B-segment numbers rejected")
        # 台账文件存在但仍是 pending：不得因「文件存在」就放行
        saved = numbers.read_text(encoding="utf-8")
        numbers.write_text(json.dumps({"schema": 1, "status": "pending", "items": [
            {"id": i, "status": "pending", "ctest_case": f"IR_{i}", "fields": {},
             "evidence": "", "verified_by": "", "verified_at": ""}
            for i in ("P3", "P6", "P7", "P8", "P9", "P10", "P11")]}), encoding="utf-8")
        r = run("release_gate.py", base + ["--conditions", ledger(True, True, ir_snap.read_text(), "ALL GREEN\n")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "conditional with pending B-segment ledger rejected")
        numbers.write_text(saved, encoding="utf-8")
        r = run("release_gate.py", base + ["--conditions", ledger(True, True, "Test #1: test_c_shm\n", "ALL GREEN\n")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "conditional with missing IR tests rejected")

        # q2（2026-11-20 k-A 批准提前实施）：required_irs 扩到 13 名（7 IR + 6 个
        # 13号§11.1 冻结的 Gate/T 名）。坏样本须证明「恰好缺一个 Gate 名即 FAIL」，
        # 而非现有 :438 的「全缺」；正向样本证明 13 名齐时不因缺名 FAIL。
        q2_required = [
            "IR1_FullSnapshot", "IR2_AuthDeny", "IR3_DeferredQueue",
            "IR4_PeersRuntime", "IR5_NotifyDirection", "IR6_RestartSemantics",
            "IR7_PartitionConverge", "Gate_T1_SyncOverhead", "Gate_T2_LocalP99",
            "Gate_T3_WallClock", "Gate_T3_RSS", "IR4_NetworkPartition",
            "IR5_StaleEpoch",
        ]
        # 13 名互不为子串：快照逐行列出除 Gate_T2_LocalP99 外的 12 名。
        q2_snap_missing_one = "\n".join(n for n in q2_required
                                         if n != "Gate_T2_LocalP99") + "\n"
        r = run("release_gate.py", base + ["--conditions",
                ledger(True, True, q2_snap_missing_one, "ALL GREEN\n",
                       required=q2_required)])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "q2: exactly one Gate name missing rejected")
        # 正向：13 名齐（其余条件全合规）⇒ ok=True，证明不因缺名误判。
        q2_snap_all = "\n".join(q2_required) + "\n"
        r = run("release_gate.py", base + ["--conditions",
                ledger(True, True, q2_snap_all, "ALL GREEN\n",
                       required=q2_required)])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "q2: all 13 required names accepted")
        # doc19 §5.5 H-2：三坏样本必须 FAIL，堵「手改快照/子串名/只跑 OFF」假绿。
        hand_tampered = ("Test project /tmp/fake-build\n  Test  #1: IR1_FullSnapshot\n"
                         "Total Tests: 13\n")  # 1 条 Test 行但 Total=13 → 结构 FAIL
        r = run("release_gate.py", base + ["--conditions",
                ledger(True, True, hand_tampered, "ALL GREEN\n", required=q2_required)])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "doc19 §5.5: hand-tampered snapshot (Total mismatch) rejected")
        substring_name = ("Test project /tmp/fake-build\n"
                          "  Test  #1: xxxGate_T2_LocalP99yyy\nTotal Tests: 1\n")
        r = run("release_gate.py", base + ["--conditions",
                ledger(True, True, substring_name, "ALL GREEN\n", required=q2_required)])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "doc19 §5.5: substring test name not accepted as exact match")
        off_only = make_ctest_snapshot([n for n in q2_required
                                        if n != "IR5_NotifyDirection"], ["/tmp/fake-build"])
        r = run("release_gate.py", base + ["--conditions",
                ledger(True, True, off_only, "ALL GREEN\n", required=q2_required)])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "doc19 §5.5: OFF-only snapshot (missing ON-only IR5) rejected")

        r = run("release_gate.py", base + ["--conditions", ledger(True, True, ir_snap.read_text(), "[SKIP] canary\nALL GREEN\n")])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "conditional with quick gate log rejected")

        # D8 计划新增 API 台账：方案已决定加公开 API，门禁须显式登记而非静默按旧数校验
        r = run("check_api_count.py", ["--json"])
        failed += check(r.returncode == 0 and "planned_v2_apis" in r.stdout
                        and '"target_v2": 56' in r.stdout and '"target_total": 118' in r.stdout,
                        "api count declares D8 planned API and target baseline")
        r = run("check_api_count.py", ["--self-test"])
        failed += check(r.returncode == 0, "api count planned-ledger self-test passes")

        # B 段数字落库校验器：pending 坏样本须 FAIL，全 measured 且字段非空的真实台账须 PASS。
        # 坏样本用临时文件构造，不能依赖仓库台账恰好处于 pending（否则取证完成后自测会假红）。
        pending_ledger = d / "pending-b-ledger.json"
        pending_ledger.write_text(json.dumps({"schema": 1, "status": "pending", "items": [
            {"id": i, "status": "pending", "ctest_case": f"IR_{i}", "fields": {},
             "evidence": "", "verified_by": "", "verified_at": ""}
            for i in ("P3", "P6", "P7", "P8", "P9", "P10", "P11")]}), encoding="utf-8")
        r = run("check_release_conditions.py", ["--ledger", str(pending_ledger), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "pending B-segment numbers ledger rejected")
        r = run("check_release_conditions.py", ["--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "complete real B-segment ledger passes by default")
        r = run("check_release_conditions.py", ["--self-test"])
        failed += check(r.returncode == 0, "B-segment checker self-test passes")

        # ---- VSOA SDK 探测门禁（M1.3a）：缺任一项必须报错，不得静默降级 ----
        def make_sdk(root, headers=True, libs=True, version="1.9.1"):
            inc = root / "include" / "libvsoa"
            inc.mkdir(parents=True, exist_ok=True)
            if headers:
                (inc / "vsoa_server.h").write_text("/* fake */\n", encoding="utf-8")
                (inc / "vsoa_client.h").write_text("/* fake */\n", encoding="utf-8")
                (inc / "vsoa_version.h").write_text(
                    f'#define VSOA_LIB_VERSION    "{version}"\n', encoding="utf-8")
            libdir = root / "lib" / "linux" / "x86_64"
            libdir.mkdir(parents=True, exist_ok=True)
            if libs:
                # v3.12 G2：check_vsoa_sdk.py REQUIRED_LIBS 扩为 4 个（+parser/json），
                # 白样本同步补齐，否则"complete layout"会因缺库误判 FAIL。
                for n in ("libvsoa-server.so", "libvsoa-client.so",
                          "libvsoa-parser.so", "libvsoa-json.so"):
                    (libdir / n).write_bytes(b"\x7fELF fake\n")

        sdk = d / "sdk-ok"
        make_sdk(sdk)
        r = run("check_vsoa_sdk.py", ["--root", str(sdk), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "complete VSOA SDK layout accepted")

        sdk_no_hdr = d / "sdk-no-hdr"
        make_sdk(sdk_no_hdr, headers=False)
        r = run("check_vsoa_sdk.py", ["--root", str(sdk_no_hdr), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "VSOA SDK missing headers rejected")

        sdk_no_lib = d / "sdk-no-lib"
        make_sdk(sdk_no_lib, libs=False)
        r = run("check_vsoa_sdk.py", ["--root", str(sdk_no_lib), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "VSOA SDK missing libraries rejected")

        sdk_bad_ver = d / "sdk-bad-ver"
        make_sdk(sdk_bad_ver, version="1.8.0")
        r = run("check_vsoa_sdk.py", ["--root", str(sdk_bad_ver), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "VSOA SDK version mismatch rejected")

        r = run("check_vsoa_sdk.py", ["--root", str(d / "no-such-sdk"), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "missing VSOA SDK root rejected")

        design = d / "design.md"
        design.write_text("design plan\n", encoding="utf-8")
        baseline = d / "design-baseline.json"
        r = run("freeze_baseline.py", ["--baseline", str(baseline), str(design), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "baseline freeze accepted")
        r = run("freeze_baseline.py", ["--baseline", str(baseline), str(design), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "baseline freeze refuses overwrite")
        src = d / "src"
        src.mkdir()
        (src / "main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
        r = run("check_baseline_order.py", ["--baseline", str(baseline),
                                           "--source", str(src), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "baseline before implementation accepted")
        tests_dir = d / "tests"
        tests_dir.mkdir()
        (tests_dir / "test_main.cpp").write_text("// test\n", encoding="utf-8")
        r = run("check_baseline_order.py", ["--baseline", str(baseline),
                                           "--source", str(src), str(tests_dir), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "multiple --source values accepted")

        portable = d / "portable"
        portable.mkdir()
        (portable / "design.md").write_text("portable design\n", encoding="utf-8")
        pbase = portable / "baseline.json"
        r = run("freeze_baseline.py", ["--baseline", str(pbase),
                                      str(portable / "design.md"), "--json"])
        failed += check(r.returncode == 0, "portable baseline frozen")
        (portable / "src").mkdir()
        (portable / "src" / "main.cpp").write_text("portable code\n", encoding="utf-8")
        moved = d / "moved"
        shutil.copytree(portable, moved)
        r = run("check_baseline_order.py", ["--baseline", str(moved / "baseline.json"),
                                           "--source", str(moved / "src"), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "baseline paths remain valid after moving the project")

        only = d / "only"
        only.mkdir()
        (only / "design.md").write_text("only design\n", encoding="utf-8")
        obase = only / "baseline.json"
        r = run("freeze_baseline.py", ["--baseline", str(obase),
                                      str(only / "design.md"), "--json"])
        failed += check(r.returncode == 0, "only-design baseline frozen")
        r = run("check_baseline_order.py", ["--baseline", str(obase),
                                           "--source", str(only), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "baseline itself does not count as implementation")
        badbase = d / "bad-baseline.json"
        badbase.write_text("[]\n", encoding="utf-8")
        r = run("check_baseline_order.py", ["--baseline", str(badbase),
                                           "--source", str(src), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "non-object baseline rejected")

        late = d / "late"
        late.mkdir()
        late_src = late / "src"
        late_src.mkdir()
        (late_src / "main.cpp").write_text("late\n", encoding="utf-8")
        late_design = late / "design.md"
        late_design.write_text("late design\n", encoding="utf-8")
        late_baseline = late / "baseline.json"
        r = run("freeze_baseline.py", ["--baseline", str(late_baseline),
                                      str(late_design), "--json"])
        failed += check(r.returncode == 0, "late baseline frozen for negative case")
        r = run("check_baseline_order.py", ["--baseline", str(late_baseline),
                                           "--source", str(late_src), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "freeze after implementation rejected")

        design.write_text("design plan v2\n", encoding="utf-8")
        r = run("check_baseline_order.py", ["--baseline", str(baseline),
                                           "--source", str(src), "--json"])
        failed += check(r.returncode == 0 and result_ok(r) is True,
                        "design revision after freeze is a warning, not a failure")

        design.unlink()
        r = run("check_baseline_order.py", ["--baseline", str(baseline),
                                           "--source", str(src), "--json"])
        failed += check(r.returncode != 0 and result_ok(r) is False,
                        "deleted baseline artifact rejected")

    print(f"test_checkers: {'ALL PASS' if failed == 0 else str(failed) + ' FAILED'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
