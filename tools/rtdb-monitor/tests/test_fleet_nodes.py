#!/usr/bin/env python3
"""远端点位视图与集群口径黑盒测试（假探针，无需 rtdbd / PLC）。

覆盖（v3.12.1 变更卡验收判据 1）：
  1) /api/points?node= 经探针取点位，并按 type 解码 value（double/int32/bool）；
  2) 过滤（q / partition / type / access）与分页语义与本地路径一致；
  3) 未知节点 → 400；探针 ok=false → 502；node 缺省走本地注册表且不触探针；
  4) /api/fleet 透出 cluster{members,point_total,point_total_capped}；
  5) /api/fleet/nodes 只读配置、不探测。

用法：python3 tests/test_fleet_nodes.py
"""
import json
import os
import stat
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent
sys.path.insert(0, str(TOOL))

FAKE_PROBE = '''#!/usr/bin/env python3
import json
import os
import sys

host = sys.argv[1]
mode = sys.argv[3] if len(sys.argv) > 3 else "stats"
log = os.environ.get("FAKE_PROBE_LOG")
if log:
    with open(log, "a", encoding="utf-8") as f:
        f.write("%s %s\\n" % (host, mode))

if host == "192.0.2.13":
    print(json.dumps({"ok": False, "error": "connect failed"}))
elif host == "192.0.2.14":
    if mode == "points":
        print(json.dumps({"ok": True, "count": 1, "capped": True, "pages": 32,
                          "points": [{"id": 1, "name": "Big.Point", "type": 1,
                                      "access": 3, "partition": 0, "value_status": 2,
                                      "quality": 0, "value_bits": 0,
                                      "value_str": "", "ts": 0, "sourceTs": 0}]}))
    else:
        print(json.dumps({"ok": True, "sync": {},
                          "cluster": {"members": None, "point_total": None,
                                      "point_total_capped": True}}))
elif mode == "points":
    print(json.dumps({
        "ok": True, "count": 3, "capped": False, "pages": 1,
        "points": [
            {"id": 10, "name": "AHU_01.Supply_Temp", "type": 2, "access": 1,
             "partition": 0, "value_status": 0, "quality": 0,
             "value_bits": 0x4059000000000000, "value_str": "", "ts": 0, "sourceTs": 0},
            {"id": 11, "name": "AHU_01.Fan_Speed", "type": 1, "access": 3,
             "partition": 1, "value_status": 0, "quality": 0,
             "value_bits": 0xFFFFFFFB, "value_str": "", "ts": 0, "sourceTs": 0},
            {"id": 12, "name": "Pump_01.Run", "type": 0, "access": 3,
             "partition": 0, "value_status": 0, "quality": 0,
             "value_bits": 1, "value_str": "", "ts": 0, "sourceTs": 0},
        ],
    }))
else:
    print(json.dumps({
        "ok": True, "sync": {"current_epoch": 0}, "snapshot": {"frames": 0, "point_count": 0},
        "cluster": {"members": 0, "point_total": 3, "point_total_capped": False},
    }))
'''


def make_env(tmp: Path) -> dict:
    probe = tmp / "fake_probe"
    probe.write_text(FAKE_PROBE, encoding="utf-8")
    probe.chmod(probe.stat().st_mode | stat.S_IEXEC)
    fleet = tmp / "fleet.json"
    fleet.write_text(json.dumps([
        {"id": "PLC-A", "host": "192.0.2.11", "port": 18997},
        {"id": "PLC-B", "host": "192.0.2.12", "port": 18997},
        {"id": "PLC-FAIL", "host": "192.0.2.13", "port": 18997},
        {"id": "PLC-CAPPED", "host": "192.0.2.14", "port": 18997},
    ]), encoding="utf-8")
    log = tmp / "probe.log"
    os.environ["RTDB_FLEET_PROBE"] = str(probe)
    os.environ["RTDB_FLEET_CONFIG"] = str(fleet)
    os.environ["FAKE_PROBE_LOG"] = str(log)
    return {"probe": probe, "fleet": fleet, "log": log}


def probe_calls(log: Path) -> list[str]:
    if not log.exists():
        return []
    return [ln for ln in log.read_text(encoding="utf-8").splitlines() if ln.strip()]


def call_points(node=None, **kw):
    import app  # noqa: PLC0415  （导入依赖上方 sys.path）
    args = dict(token=None, authorization=None, partition=None, offset=None,
                limit=None, q=None, point_type=None, access=None, node=node)
    args.update(kw)
    return app.api_points(**args)


def main() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="fleet-nodes-"))
    env = make_env(tmp)
    import app  # noqa: PLC0415

    # 1) 远端列表 + 类型解码
    got = call_points(node="PLC-A", offset=0, limit=50)
    pts = got["points"]
    assert got["total"] == 3 and len(pts) == 3, got
    by_id = {p["id"]: p for p in pts}
    assert by_id[10]["typeName"] == "double" and by_id[10]["value"] == 100.0, by_id[10]
    assert by_id[11]["typeName"] == "int32" and by_id[11]["value"] == -5, by_id[11]
    assert by_id[12]["typeName"] == "bool" and by_id[12]["value"] is True, by_id[12]
    assert by_id[10]["name"] == "AHU_01.Supply_Temp" and by_id[10]["partition"] == 0
    assert probe_calls(env["log"]) == ["192.0.2.11 points"], probe_calls(env["log"])

    # 2) 过滤与分页
    assert [p["id"] for p in call_points(node="PLC-A", q="speed")["points"]] == [11]
    # partition 单独使用时不进分页模式，返回与本地路径一致的旧数组形状。
    assert [p["id"] for p in call_points(node="PLC-A", partition=1)] == [11]
    assert [p["id"] for p in call_points(node="PLC-A", access=1)["points"]] == [10]
    assert [p["id"] for p in call_points(node="PLC-A", point_type="bool")["points"]] == [12]
    page = call_points(node="PLC-A", offset=1, limit=1)
    assert page["total"] == 3 and [p["id"] for p in page["points"]] == [11], page

    # 3) 未知节点 400 / 探针失败 502 / 本地路径不触探针
    bad = call_points(node="PLC-X")
    assert getattr(bad, "status_code", None) == 400, bad
    assert b"unknown node" in bad.body, bad.body
    fail = call_points(node="PLC-FAIL")
    assert getattr(fail, "status_code", None) == 502, fail
    assert b"connect failed" in fail.body, fail.body

    # 截断标记：total 不是精确值时必须带 capped=True，且失败点不带 value。
    capped = call_points(node="PLC-CAPPED", offset=0, limit=50)
    assert capped["total"] == 1 and capped["capped"] is True, capped
    assert "value" not in capped["points"][0], capped["points"][0]

    # 探针二进制缺失必须是 502（不是 500）。
    saved_probe = os.environ["RTDB_FLEET_PROBE"]
    os.environ["RTDB_FLEET_PROBE"] = str(tmp / "missing-probe")
    missing = call_points(node="PLC-A")
    assert getattr(missing, "status_code", None) == 502, missing
    assert b"fleet probe missing" in missing.body, missing.body
    os.environ["RTDB_FLEET_PROBE"] = saved_probe

    env["log"].unlink(missing_ok=True)
    with app.registry_lock:
        app.registry[:] = [{"id": 1, "name": "Local.Point", "type": 1,
                            "typeName": "int32", "access": 3, "partition": 0}]
    local = call_points(offset=0, limit=50)
    assert [p["id"] for p in local["points"]] == [1], local
    assert probe_calls(env["log"]) == [], "本地路径不应调用探针"

    # 4) /api/fleet 透出 cluster
    fleet = app.api_fleet(token=None, authorization=None)
    node_a = next(n for n in fleet["nodes"] if n["id"] == "PLC-A")
    assert node_a["online"] is True
    assert node_a["stats"]["cluster"] == {
        "members": 0, "point_total": 3, "point_total_capped": False}, node_a
    node_fail = next(n for n in fleet["nodes"] if n["id"] == "PLC-FAIL")
    assert node_fail["online"] is False and "connect failed" in node_fail["error"]
    node_capped = next(n for n in fleet["nodes"] if n["id"] == "PLC-CAPPED")
    assert node_capped["stats"]["cluster"] == {
        "members": None, "point_total": None, "point_total_capped": True}, node_capped

    # 5) /api/fleet/nodes 不探测
    env["log"].unlink(missing_ok=True)
    catalog = app.api_fleet_nodes(token=None, authorization=None)
    assert [n["id"] for n in catalog["nodes"]] == ["PLC-A", "PLC-B", "PLC-FAIL", "PLC-CAPPED"]
    assert catalog["nodes"][0] == {"id": "PLC-A", "host": "192.0.2.11", "port": 18997}
    assert probe_calls(env["log"]) == [], "/api/fleet/nodes 不应探测"

    print("FLEET NODES OK: remote points decode/filter/page/capped + 400/502 + "
          "local path + cluster + catalog")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
