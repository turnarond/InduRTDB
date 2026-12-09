#!/usr/bin/env python3
"""多 PLC 集中监控源码契约测试（无需 rtdbd）。"""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]

# 探针允许调用的只读 URL 白名单（新增任何 URL 必须同步本表，否则契约失败）。
READONLY_PROBE_URLS = sorted([
    "/point/get", "/point/list", "/stats/defer", "/stats/notify",
    "/stats/notify-gate", "/stats/snapshot", "/stats/sync", "/sync/peers/get",
])


def probe_urls(text: str) -> list[str]:
    """提取探针里 call_path(client, "<url>") 的实际调用面。

    局限：只能抓字面量 URL。若未来改成变量间接传 URL，本守卫会失明；
    新增调用请保持 `call_path(client, "/literal", ...)` 形式。
    """
    return sorted(set(re.findall(r'call_path\(client,\s*"([^"]+)"', text)))


def probe_urls_ok(text: str) -> bool:
    return probe_urls(text) == READONLY_PROBE_URLS


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8")


def main():
    checks = []
    app = read("tools/rtdb-monitor/web/src/App.vue")
    api = read("tools/rtdb-monitor/web/src/api.js")
    agent = read("rtdbd/src/agent/rtdbd_device_agent.c")
    backend = read("tools/rtdb-monitor/app.py")
    probe = read("tools/rtdb-monitor/fleet_probe.c")
    fleet_view = read("tools/rtdb-monitor/web/src/components/FleetView.vue")
    point_table = read("tools/rtdb-monitor/web/src/components/PointTable.vue")
    check_all = read("scripts/check_all.sh")
    cmake = read("CMakeLists.txt")

    checks.append(("App registers FleetView", "FleetView" in app and "PLC 总览" in app))
    checks.append(("api exposes getFleet", "getFleet" in api and "/api/fleet" in api))
    checks.append(("backend exposes /api/fleet", '@app.get("/api/fleet")' in backend))
    checks.append(("fleet probe target exists", "rtdb_fleet_probe" in cmake))

    stats_urls = (
        "/indurtdb/v1/stats/snapshot", "/indurtdb/v1/stats/sync",
        "/indurtdb/v1/stats/defer", "/indurtdb/v1/stats/notify-gate",
        "/indurtdb/v1/stats/notify",
    )
    checks.append(("agent exposes stats URLs", all(u in agent for u in stats_urls)))
    checks.append(("agent routes stats as ROUTE_PLC", all(
        u.split("/")[-1] in agent for u in stats_urls)))
    write_urls = ("/indurtdb/v1/point/write", "/indurtdb/v1/sync/peers/set")
    checks.append(("agent rejects write URLs", all(u not in agent for u in write_urls)))

    # v3.12.1：远端点位只读视图 + 集群口径分列
    checks.append(("backend exposes /api/fleet/nodes", '@app.get("/api/fleet/nodes")' in backend))
    checks.append(("backend accepts node query", "node: str | None = Query" in backend))
    checks.append(("probe supports points mode", '"points"' in probe and "/point/list" in probe))
    checks.append(("probe only calls read-only URLs", probe_urls_ok(probe)))
    mutant = probe.replace('call_path(client, "/point/get"',
                           'call_path(client, "/point/write"', 1)
    checks.append(("URL whitelist canary: mutant must fail", not probe_urls_ok(mutant)))
    checks.append(("probe reports cluster section", "cluster" in probe and "point_total" in probe))
    checks.append(("FleetView separates snapshot counter", "快照帧/点" in fleet_view
                   and "点位数" in fleet_view and "成员" in fleet_view))
    checks.append(("points view has node selector", "数据源" in app and "isRemote" in app))
    checks.append(("remote source unsubscribes WS", "socket.setSubs([])" in app))
    checks.append(("remote fetch failure is surfaced", "远端点位拉取失败" in app))
    checks.append(("truncated total rendered as N+", "capped ? '+' : ''" in point_table))
    checks.append(("black-box test wired into gate", "test_fleet_nodes.py" in check_all))

    for name, ok in checks:
        print(("OK " if ok else "FAIL ") + name)
    if not all(ok for _, ok in checks):
        raise SystemExit(1)
    print("FLEET VIEW OK: source contracts passed")


if __name__ == "__main__":
    main()
