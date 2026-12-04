#!/usr/bin/env python3
"""P3 单轮 100k 全量现场证据采集器。

固定 sender/receiver 两节点，按 before → write → after 顺序采板载 JSON、
两端 ps RSS，生成 run manifest，并调用 aggregate_p3p6p9.py 派生真值。
所有时间戳来自板载 stats 字段；本地时间只作为采集窗口辅助记录。
"""
import argparse
import datetime
import hashlib
import json
import re
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

from ftplib import FTP
import telnetlib

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_DIR = ROOT / "docs/08-验证记录/arm32-p3"


def now_ns():
    return time.time_ns()


def open_diag(ip):
    try:
        req = urllib.request.Request(
            f"http://{ip}:8083/api/sys/system/diagnostic",
            data=b'{"enabled":true}', headers={"Content-Type": "application/json"}, method="PUT")
        urllib.request.urlopen(req, timeout=8).read()
    except Exception:
        pass


def login(ip):
    tn = telnetlib.Telnet(ip, 23, timeout=10)
    tn.read_until(b"login:", 10)
    tn.write(b"root\n")
    tn.read_until(b"password:", 10)
    tn.write(b"SE-2025\n")
    time.sleep(0.9)
    tn.read_very_eager()
    return tn


def send(tn, cmd, wait=0.8):
    tn.write((cmd + "\n").encode())
    time.sleep(wait)
    return tn.read_very_eager().decode("utf-8", "replace")


def upload(ip, remote_name, local_path):
    ftp = FTP(ip, timeout=30)
    ftp.login("root", "SE-2025")
    ftp.cwd("/root/indurtdb_s5_arm32")
    with open(local_path, "rb") as f:
        ftp.storbinary("STOR " + remote_name, f)
    ftp.quit()


def download(ip, remote_name, local_path):
    ftp = FTP(ip, timeout=30)
    ftp.login("root", "SE-2025")
    ftp.cwd("/root/indurtdb_s5_arm32")
    with open(local_path, "wb") as f:
        ftp.retrbinary("RETR " + remote_name, f.write)
    ftp.quit()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def field(obj, key):
    ent = obj.get("fields", {}).get(key, {})
    return ent.get("value")


def unquote(value):
    if isinstance(value, str) and len(value) >= 2 and value[0] == '"' and value[-1] == '"':
        return value[1:-1]
    return value


def ps_line(output, proc_name):
    for line in output.splitlines():
        if proc_name in line and "grep" not in line:
            return line.strip()
    return None


def stats_cmd(s5, out_name, node_id, peer_ip, run_id):
    return (f"./{s5} stats 18999 tok-plc-1 plc-line-1 tok-admin-1 admin-console "
            f"tok-peer-1 peer-node-1 {peer_ip} /root/indurtdb_s5_arm32/{out_name} "
            f"{node_id} 18998 {peer_ip} {run_id}")


def write_cmd(s5, out_name, node_id, peer_ip, value, run_id):
    return (f"./{s5} write 18999 tok-plc-1 plc-line-1 tok-admin-1 admin-console "
            f"tok-peer-1 peer-node-1 {peer_ip} /root/indurtdb_s5_arm32/{out_name} "
            f"{node_id} 18998 {peer_ip} 1 {value} {run_id}")


def collect_ps(ip):
    tn = login(ip)
    tn.write(b"ps -e\n")
    out = ""
    for _ in range(6):
        time.sleep(0.7)
        try:
            out += tn.read_very_eager().decode("utf-8", "replace")
        except Exception:
            break
    tn.close()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run-id", required=True)
    ap.add_argument("--out-dir", default=str(DEFAULT_DIR))
    ap.add_argument("--sender-ip", default="192.168.20.123")
    ap.add_argument("--receiver-ip", default="192.168.20.124")
    ap.add_argument("--s5-bin", default=str(ROOT / "build-sylixos-arm32/s5_forensics"))
    ap.add_argument("--rtdbd-name", default="rtdbd")
    ap.add_argument("--write-value", type=int, default=9753)
    ap.add_argument("--settle-sec", type=int, default=12)
    args = ap.parse_args()

    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    run_id = args.run_id
    s5_remote = "s5_" + re.sub(r"[^A-Za-z0-9_-]", "_", run_id)
    sender_node = "node-" + args.sender_ip.split(".")[-1]
    receiver_node = "node-" + args.receiver_ip.split(".")[-1]
    started = now_ns()

    for ip in (args.sender_ip, args.receiver_ip):
        open_diag(ip)
        upload(ip, s5_remote, args.s5_bin)

    s_ps_before_raw = collect_ps(args.sender_ip)
    r_ps_before_raw = collect_ps(args.receiver_ip)
    s_ps_before_line = ps_line(s_ps_before_raw, args.rtdbd_name)
    r_ps_before_line = ps_line(r_ps_before_raw, args.rtdbd_name)
    if not s_ps_before_line or not r_ps_before_line:
        raise SystemExit("before RSS process line missing")

    def shell(ip):
        tn = login(ip)
        send(tn, "cd /root/indurtdb_s5_arm32", 0.5)
        send(tn, f"chmod 755 {s5_remote}", 0.5)
        send(tn, "LD_LIBRARY_PATH=/lib/vsoa:/lib:/usr/lib:/usr/local/lib:/qt/qt5/lib", 0.5)
        return tn

    def run_command(ip, cmd, wait):
        tn = shell(ip)
        out = send(tn, cmd, wait)
        tn.close()
        return out

    before_out = run_command(args.sender_ip,
                             stats_cmd(s5_remote, "stats-before.json", sender_node,
                                       args.receiver_ip, run_id), 6)
    print("[collect] sender before", "PASS" if "S5_RESULT: PASS" in before_out else "NO_PASS", flush=True)

    write_out = run_command(args.sender_ip,
                            write_cmd(s5_remote, "p3-write.json", sender_node,
                                      args.receiver_ip, args.write_value, run_id), 7)
    print("[collect] sender write", "PASS" if "S5_RESULT: PASS" in write_out else "NO_PASS", flush=True)

    time.sleep(args.settle_sec)

    after_out = run_command(args.sender_ip,
                            stats_cmd(s5_remote, "stats-sender.json", sender_node,
                                      args.receiver_ip, run_id), 6)
    recv_out = run_command(args.receiver_ip,
                           stats_cmd(s5_remote, "stats-receiver.json", receiver_node,
                                     args.sender_ip, run_id), 6)
    print("[collect] sender after", "PASS" if "S5_RESULT: PASS" in after_out else "NO_PASS", flush=True)
    print("[collect] receiver after", "PASS" if "S5_RESULT: PASS" in recv_out else "NO_PASS", flush=True)
    # after RSS 用独立会话读取，避免取证命令余波吞掉输出。
    s_ps_after_line = ps_line(collect_ps(args.sender_ip), args.rtdbd_name)
    r_ps_after_line = ps_line(collect_ps(args.receiver_ip), args.rtdbd_name)
    if not s_ps_after_line or not r_ps_after_line:
        raise SystemExit(f"after RSS process line missing: sender={s_ps_after_line!r} receiver={r_ps_after_line!r}")
    (out / "ps-console.txt").write_text(
        f"{args.sender_ip} sender_before:\nPS {s_ps_before_line}\n"
        f"{args.receiver_ip} receiver_before:\nPS {r_ps_before_line}\n"
        f"{args.sender_ip} sender_after:\nPS {s_ps_after_line}\n"
        f"{args.receiver_ip} receiver_after:\nPS {r_ps_after_line}\n", encoding="utf-8")

    names = {
        "sender_before": "stats-before.json",
        "sender_after": "stats-sender.json",
        "receiver": "stats-receiver.json",
        "write_marker": "p3-write.json",
    }
    paths = {}
    for role, remote in names.items():
        local = out / remote
        download(args.sender_ip if role != "receiver" else args.receiver_ip, remote, local)
        paths[role] = local
        obj = json.loads(local.read_text(encoding="utf-8"))
        if unquote(field(obj, "capture_run_id")) != run_id:
            raise SystemExit(f"{role}: capture_run_id mismatch")

    def rss_kb(line):
        return int(re.search(r"(\d+)\s*KB", line).group(1))

    s_before_kb = rss_kb(s_ps_before_line)
    r_before_kb = rss_kb(r_ps_before_line)
    s_after_kb = rss_kb(s_ps_after_line)
    r_after_kb = rss_kb(r_ps_after_line)
    finished = now_ns()
    (out / "rss.json").write_text(json.dumps({
        "run_id": run_id,
        "sender_before_kb": s_before_kb, "receiver_before_kb": r_before_kb,
        "sender_after_kb": s_after_kb, "receiver_after_kb": r_after_kb,
        "sender_delta_kb": max(0, s_after_kb - s_before_kb),
        "receiver_delta_kb": max(0, r_after_kb - r_before_kb),
        "captured_at_ns": finished, "generator": "scripts/collect_p3_pair.py",
        "source_ps": "ps-console.txt"}, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    role_paths = {
        "sender_before": paths["sender_before"], "sender_after": paths["sender_after"],
        "receiver": paths["receiver"], "write_marker": paths["write_marker"],
        "rss": out / "rss.json", "ps_console": out / "ps-console.txt",
    }
    (out / "run.json").write_text(json.dumps({
        "run_id": run_id, "sender_ip": args.sender_ip, "receiver_ip": args.receiver_ip,
        "sender_node": sender_node, "receiver_node": receiver_node,
        "started_at_ns": started, "finished_at_ns": finished,
        "generator": "scripts/collect_p3_pair.py",
        "inputs": [{"role": role, "path": str(p), "sha256": sha256_file(p)}
                   for role, p in role_paths.items()]}, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8")

    cmd = [sys.executable, str(ROOT / "scripts/aggregate_p3p6p9.py"),
           "--stats", str(paths["sender_after"]),
           "--stats-sender", str(paths["sender_after"]),
           "--stats-sender-before", str(paths["sender_before"]),
           "--stats-receiver", str(paths["receiver"]),
           "--rss-file", str(out / "rss.json"),
           "--ps-console", str(out / "ps-console.txt"),
           "--run-file", str(out / "run.json"),
           "--write-marker", str(paths["write_marker"]),
           "--p3-only", "--out", str(out / "p3-derived.json"), "--json"]
    res = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True)
    print(res.stdout[-3000:])
    if res.stderr:
        print(res.stderr[-1500:], file=sys.stderr)
    return res.returncode


if __name__ == "__main__":
    sys.exit(main())
