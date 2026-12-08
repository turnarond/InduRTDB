#!/usr/bin/env python3
"""多 PLC 集中监控源码契约测试（无需 rtdbd）。"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8")


def main():
    checks = []
    app = read("tools/rtdb-monitor/web/src/App.vue")
    api = read("tools/rtdb-monitor/web/src/api.js")
    agent = read("rtdbd/src/agent/rtdbd_device_agent.c")
    backend = read("tools/rtdb-monitor/app.py")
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

    for name, ok in checks:
        print(("OK " if ok else "FAIL ") + name)
    if not all(ok for _, ok in checks):
        raise SystemExit(1)
    print("FLEET VIEW OK: source contracts passed")


if __name__ == "__main__":
    main()
