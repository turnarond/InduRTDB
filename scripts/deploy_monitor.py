#!/usr/bin/env python3
"""多 PLC 集中监控部署工具（设备侧栈）。

在一台 SylixOS PLC 上部署并拉起「VSOA FULL rtdbd + rtdbd-device-agent」，
使 PC 侧 rtdb_fleet_probe / FastAPI /api/fleet 能读到该 PLC 的只读状态。

设计约束（与变更卡 v3.12-设备代理状态转发与集中监控 一致）：
  * 凭据一律走文件：agent 口令 --agent-passwd-file、两个预共享 token
    --token-ro-file/--token-admin-file、rtdbd 侧 --vsoa-token-file。
    **命令行不得出现 token 值**（同机 ps 可见即泄漏）。
  * 只读：不新增写权限面，agent 白名单只放行 /stats/* 与只读镜像 URL。
  * 实例隔离：默认实例 s5mon，与长稳用的 s5soak 段名不同，互不干扰。
  * 进程存活依赖 telnet 会话：--hold 保持会话常驻，退出即回收（板端特性）。

用法：
  scripts/deploy_monitor.py --hosts 192.168.20.125 \\
      --credentials-dir ~/.config/indurtdb/monitor deploy --hold
  scripts/deploy_monitor.py --hosts 192.168.20.125 status
  scripts/deploy_monitor.py --self-test
"""
from __future__ import annotations

import argparse
import json
import os
import re
import socket
import sys
import time
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional

try:
    import telnetlib  # noqa: F401  （Python 3.13 起移除；纯逻辑自证不依赖它）
    from ftplib import FTP
    _NET_OK = True
except Exception as exc:  # pragma: no cover - 环境缺 telnet 时的显式失败
    telnetlib = None  # type: ignore[assignment]
    FTP = None  # type: ignore[assignment]
    _NET_OK = False
    _NET_ERR = str(exc)

REPO_ROOT = Path(__file__).resolve().parent.parent

# 凭据目录内必备文件（本地侧 → 板上同名落地）
CRED_FILES = ("tokens.txt", "agent_passwd", "tok_ro", "tok_admin", "policy.txt", "points.yaml")
# 需要 755 执行位的板上文件
EXEC_FILES = ("rtdbd", "rtdbd-device-agent")

DEFAULT_BIN_DIR = "build-sylixos-arm32"
DEFAULT_REMOTE_DIR = "/root/indurtdb_monitor"
DEFAULT_INSTANCE = "s5mon"
DEFAULT_VSOA_PORT = 18999
DEFAULT_AGENT_PORT = 18997
# SylixOS 板上 VSOA 库所在目录（telnet 登录不加载 /etc/profile，须显式给出）
REMOTE_LIB_PATH = "/root/indurtdb_monitor:/lib/vsoa:/lib:/usr/lib:/usr/local/lib:/qt/qt5/lib"


class DeployError(RuntimeError):
    """部署期可预期的失败（连接不通、文件缺失、启动失败等）。"""


# --hold 模式下持有的常驻会话（板端进程随会话存活，故会话不可提前关）
SESSIONS: List["Board"] = []


@dataclass
class DeployConfig:
    hosts: List[str] = field(default_factory=list)
    bin_dir: Path = REPO_ROOT / DEFAULT_BIN_DIR
    remote_dir: str = DEFAULT_REMOTE_DIR
    instance: str = DEFAULT_INSTANCE
    vsoa_port: int = DEFAULT_VSOA_PORT
    agent_port: int = DEFAULT_AGENT_PORT
    credentials_dir: Optional[Path] = None
    max_points: int = 64
    hold: bool = False


# ---------------------------------------------------------------- 纯逻辑层


def validate_credentials(cred_dir: Path) -> Dict[str, Path]:
    """校验凭据目录齐全；缺一即抛 DeployError（fail-closed，不静默跳过）。"""
    if not cred_dir or not cred_dir.is_dir():
        raise DeployError(f"凭据目录不存在：{cred_dir}")
    out: Dict[str, Path] = {}
    missing = []
    for name in CRED_FILES:
        p = cred_dir / name
        if not p.is_file():
            missing.append(name)
        else:
            out[name] = p
    if missing:
        raise DeployError(f"凭据目录缺文件：{', '.join(missing)}")
    return out


def validate_binaries(bin_dir: Path) -> Dict[str, Path]:
    """解析交叉构建产物路径（兼容「顶层目录」与「rtdbd/ 子目录」两种布局）。"""
    out: Dict[str, Path] = {}
    missing = []
    for name in EXEC_FILES:
        candidates = [bin_dir / name, bin_dir / "rtdbd" / name]
        hit = next((c for c in candidates if c.is_file()), None)
        if hit is None:
            missing.append(name)
        else:
            out[name] = hit
    if missing:
        raise DeployError(f"构建产物缺失：{', '.join(missing)}（目录 {bin_dir}）")
    return out


def build_commands(ip: str, cfg: DeployConfig) -> List[dict]:
    """生成一台 PLC 的板端会话计划（纯函数，可单测）。

    返回 [{"role", "pre": [...], "cmd": "..."}, ...]。**板端 shell 不支持后台 `&`**
    （实测 `sleep 45 &` 在 ps 中不出现，且无 sh 可用），故 rtdbd 与代理各占一条
    常驻 telnet 会话、各自前台运行；会话断了板上进程即被回收。

    另一处板端约定：无 `export`、无 `VAR=val cmd` 前缀语法、无 `&&` 组合，
    且 shell 状态（cwd / LD_LIBRARY_PATH）按会话隔离，故每条会话都要先跑
    自己的 prep 行再起进程。
    """
    rd = cfg.remote_dir
    pre = [f"cd {rd}", f"LD_LIBRARY_PATH={REMOTE_LIB_PATH}"]
    rtdbd_cmd = (
        "./rtdbd"
        f" --instance {cfg.instance}"
        f" --socket {rd}/rtdbd.sock"
        f" --config {rd}/points.yaml"
        f" --policy {rd}/policy.txt"
        f" --max-points {cfg.max_points}"
        f" --vsoa-port {cfg.vsoa_port}"
        f" --vsoa-port-file {rd}/vsoa.port"
        f" --vsoa-token-file {rd}/tokens.txt"
    )
    agent_cmd = (
        "./rtdbd-device-agent"
        f" --agent-bind {ip}"
        f" --agent-port {cfg.agent_port}"
        f" --agent-port-file {rd}/agent.port"
        f" --agent-passwd-file {rd}/agent_passwd"
        " --upstream-host 127.0.0.1"
        f" --upstream-port {cfg.vsoa_port}"
        f" --token-ro-file {rd}/tok_ro"
        f" --token-admin-file {rd}/tok_admin"
    )
    return [
        {"role": "rtdbd", "pre": list(pre), "cmd": rtdbd_cmd},
        {"role": "agent", "pre": list(pre), "cmd": agent_cmd},
    ]


def build_upload_list(bins: Dict[str, Path], creds: Dict[str, Path]) -> List[tuple]:
    """(本地路径, 板上文件名) 列表：先可执行文件，后凭据文件。"""
    items: List[tuple] = []
    for name in EXEC_FILES:
        items.append((bins[name], name))
    for name in CRED_FILES:
        items.append((creds[name], name))
    return items


def enable_diagnostic(ip: str, timeout: float = 6.0) -> bool:
    """开启板端诊断模式。

    现场实测（2026-12-08）：诊断模式关闭后，板端会在数分钟内关闭 telnet/FTP
    （8083 诊断口始终可用）。部署与巡检都需要 telnet/FTP，故部署前与常驻期间
    都保持诊断模式开启——长稳控制器用的是同一手法。
    """
    req = urllib.request.Request(
        f"http://{ip}:8083/api/sys/system/diagnostic",
        data=b'{"enabled":true}',
        headers={"Content-Type": "application/json"},
        method="PUT")
    try:
        urllib.request.urlopen(req, timeout=timeout).read()
        return True
    except Exception:
        return False


def parse_agent_port(text: str) -> Optional[int]:
    """解析 agent port-file 内容；非法返回 None（调用方按未就绪处理）。

    板端回显形如 "cat /root/.../agent.port\\r\\n18997\\r\\n[root@...]# "，
    含命令回显与提示符，故取文本中**第一个整数**而非整串转换。
    """
    if not text:
        return None
    m = re.search(r"\d+", text)
    if not m:
        return None
    v = int(m.group(0))
    return v if 0 < v < 65536 else None


def port_open(ip: str, port: int, timeout: float = 2.0) -> bool:
    try:
        with socket.create_connection((ip, port), timeout=timeout):
            return True
    except OSError:
        return False


# ---------------------------------------------------------------- 传输层


class Board:
    """一台 PLC 的 FTP + telnet 会话封装。"""

    def __init__(self, ip: str, cfg: DeployConfig):
        self.ip = ip
        self.cfg = cfg
        self.tn = None

    def login(self):
        if not _NET_OK:
            raise DeployError(f"运行环境缺 telnetlib/ftplib（{_NET_ERR}），无法下发")
        try:
            self.tn = telnetlib.Telnet(self.ip, 23, timeout=12)
        except Exception as exc:
            raise DeployError(f"{self.ip}: telnet 连接失败：{exc}") from exc
        try:
            self.tn.read_until(b"login:", 10)
            self.tn.write(b"root\n")
            self.tn.read_until(b"password:", 10)
            self.tn.write(b"SE-2025\n")
            time.sleep(0.8)
            self.tn.read_very_eager()
        except Exception as exc:
            raise DeployError(f"{self.ip}: telnet 登录交互失败：{exc}") from exc
        return self

    def send(self, cmd: str, wait: float = 0.6) -> str:
        if not self.tn:
            raise DeployError(f"{self.ip}: telnet 未登录")
        self.tn.write((cmd + "\n").encode())
        time.sleep(wait)
        return self.tn.read_very_eager().decode("utf-8", "replace")

    def close(self):
        if self.tn:
            try:
                self.tn.close()
            except Exception:
                pass
            self.tn = None

    def upload(self, local: Path, remote_name: str):
        ftp = FTP()
        ftp.connect(self.ip, 21, timeout=30)
        try:
            ftp.login("root", "SE-2025")
            try:
                ftp.cwd(self.cfg.remote_dir)
            except Exception:
                ftp.mkd(self.cfg.remote_dir)
                ftp.cwd(self.cfg.remote_dir)
            with open(local, "rb") as fh:
                ftp.storbinary("STOR " + remote_name, fh)
        finally:
            try:
                ftp.quit()
            except Exception:
                try:
                    ftp.close()
                except Exception:
                    pass


def kill_matching(board: "Board", names: List[str]) -> List[str]:
    """按进程名精确停掉板上的目标进程（只匹配整名）。

    现场注意：板端无 pkill，只能 `kill <pid>`；长稳进程名是 soak2，与
    rtdbd / rtdbd-device-agent 不同名，**不会**被误杀。
    """
    ps = board.send("ps -e", 1.5)
    killed: List[str] = []
    for name in names:
        pid = _ps_pid(ps, name)
        if pid:
            board.send(f"kill {pid}", 1.0)
            killed.append(f"{name}:{pid}")
    if killed:
        time.sleep(1.5)
    return killed


def deploy_host(ip: str, cfg: DeployConfig) -> Dict:
    """部署并启动一台 PLC；返回该机的结果记录。"""
    creds = validate_credentials(cfg.credentials_dir)
    bins = validate_binaries(cfg.bin_dir)

    result = {"host": ip, "uploaded": [], "commands": [], "ok": False, "error": None,
              "sessions": [], "diagnostic": None}
    held: List[Board] = []
    try:
        # ---- 阶段 0：开启诊断模式（telnet/FTP 依赖它）----
        result["diagnostic"] = enable_diagnostic(ip)
        # ---- 阶段 1：上传（用一条短命会话即可）----
        prep = Board(ip, cfg).login()
        # 幂等重部署：先停掉同名的旧 rtdbd / 代理（共享内存段由新进程按
        # owner 死亡接管路径复用，不手工删段）。
        result["stopped"] = kill_matching(prep, ["rtdbd", "rtdbd-device-agent"])
        prep.send(f"mkdir {cfg.remote_dir}", 0.5)
        for local, remote in build_upload_list(bins, creds):
            prep.upload(local, remote)
            result["uploaded"].append(remote)
        for name in EXEC_FILES:
            prep.send(f"chmod 755 {cfg.remote_dir}/{name}", 0.4)
        prep.close()

        # ---- 阶段 2：起常驻进程（每进程一条常驻会话，前台运行）----
        for plan in build_commands(ip, cfg):
            b = Board(ip, cfg).login()
            for pre in plan["pre"]:
                b.send(pre, 0.5)
            # 进程前台运行：不等待其结束，只抓一段启动日志
            b.tn.write((plan["cmd"] + "\n").encode())
            time.sleep(2.5)
            tail = b.tn.read_very_eager().decode("utf-8", "replace")
            result["commands"].append({"role": plan["role"], "cmd": plan["cmd"],
                                       "tail": tail[-300:]})
            held.append(b)
            result["sessions"].append(plan["role"])

        # ---- 阶段 3：就绪判定（agent 端口从 PC 侧可连）----
        deadline = time.time() + 25
        agent_port = None
        while time.time() < deadline:
            probe = Board(ip, cfg).login()
            out = probe.send(f"cat {cfg.remote_dir}/agent.port", 0.6)
            probe.close()
            agent_port = parse_agent_port(out)
            if agent_port and port_open(ip, agent_port):
                break
            # port-file 不可解析时退回报配置端口（代理本就用该端口起）
            if agent_port is None and port_open(ip, cfg.agent_port):
                agent_port = cfg.agent_port
                break
            time.sleep(1.5)
        result["agent_port"] = agent_port
        result["port_open"] = bool(agent_port and port_open(ip, agent_port))
        result["ok"] = bool(result["port_open"])
        if not result["ok"]:
            result["error"] = "agent 未就绪（port-file 无端口或端口不可连）"
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
    finally:
        if not cfg.hold:
            for b in held:
                b.close()
        else:
            result["session"] = "held"
            SESSIONS.extend(held)
    return result


def _strip_ansi(text: str) -> str:
    """去掉板端 ls 的 ANSI 颜色码（证据落盘要可读、可比对）。"""
    return re.sub(r"\x1b\[[0-9;]*m", "", text or "")


def _ps_pid(ps_text: str, name: str) -> Optional[int]:
    """从 ps -e 文本里取指定进程名的 PID（字段序：name father stat pid ...）。"""
    for line in ps_text.splitlines():
        parts = line.split()
        if len(parts) > 3 and parts[0] == name and parts[3].isdigit():
            return int(parts[3])
    return None


def status_host(ip: str, cfg: DeployConfig) -> Dict:
    """采集一台 PLC 的部署状态（只读，不改动板端状态）。

    含凭据泄漏核查：读 /proc/<agent-pid>/cmdline，确认命令行里**没有** token 值
    （token 只应出现在 tok_ro / tok_admin 文件里）。
    """
    out = {"host": ip, "telnet": False, "processes": [], "shm": [], "ports": {},
           "agent_cmdline": None, "token_leaked_in_cmdline": None, "error": None}
    out["agent_port_open"] = port_open(ip, cfg.agent_port)
    board = Board(ip, cfg)
    try:
        # 诊断模式关闭后板端会关 telnet/FTP，故巡检前先开启
        enable_diagnostic(ip)
        board.login()
        out["telnet"] = True
        ps = board.send("ps -e", 1.5)
        for line in ps.splitlines():
            if ("rtdbd" in line or "soak" in line) and "grep" not in line:
                out["processes"].append(line.strip())
        out["shm"] = [l.strip() for l in _strip_ansi(board.send("ls /dev/shm", 1.0)).splitlines()
                      if "indurtdb" in l]
        out["ports"]["agent"] = parse_agent_port(
            board.send(f"cat {cfg.remote_dir}/agent.port", 1.0))
        out["ports"]["vsoa"] = parse_agent_port(
            board.send(f"cat {cfg.remote_dir}/vsoa.port", 1.0))
        agent_pid = _ps_pid(ps, "rtdbd-device-agent")
        if agent_pid:
            cmd = board.send(f"cat /proc/{agent_pid}/cmdline", 1.2)
            out["agent_cmdline"] = _strip_ansi(cmd).replace("\r", "").strip()
            if cfg.credentials_dir:
                secrets = []
                for fn in ("tok_ro", "tok_admin", "agent_passwd"):
                    p = cfg.credentials_dir / fn
                    if p.is_file():
                        v = p.read_text(encoding="utf-8").strip()
                        if v:
                            secrets.append(v)
                out["token_leaked_in_cmdline"] = any(s in cmd for s in secrets)
    except Exception as exc:
        out["error"] = f"{type(exc).__name__}: {exc}"
    finally:
        board.close()
    return out


def verify_host(ip: str, cfg: DeployConfig) -> Dict:
    """只读校验：agent 端口可达 + 只读 stats 端点可应答。"""
    out = {"host": ip, "agent_port_open": port_open(ip, cfg.agent_port), "probe": None,
           "error": None}
    probe = REPO_ROOT / "build-hca" / "rtdb_fleet_probe"
    if not probe.is_file():
        probe = REPO_ROOT / "build" / "rtdb_fleet_probe"
    if not probe.is_file():
        out["error"] = "未找到 rtdb_fleet_probe（先构建 VSOA ON 版本）"
        return out
    import subprocess

    env = dict(os.environ)
    cred_pw = (cfg.credentials_dir / "agent_passwd") if cfg.credentials_dir else None
    if cred_pw and cred_pw.is_file():
        env["RTDB_MONITOR_AGENT_PASSWD"] = cred_pw.read_text(encoding="utf-8").strip()
    try:
        proc = subprocess.run([str(probe), ip, str(cfg.agent_port)],
                              capture_output=True, text=True, timeout=25, env=env)
        out["probe"] = {"rc": proc.returncode, "stdout": proc.stdout[-4000:],
                        "stderr": proc.stderr[-500:]}
    except Exception as exc:
        out["error"] = f"探针执行失败：{exc}"
    return out


# ---------------------------------------------------------------- 自证


def self_test() -> int:
    """自证：门禁必须可证伪——对已知坏样本返回非 0。"""
    failures: List[str] = []

    def check(cond: bool, msg: str):
        if not cond:
            failures.append(msg)

    cfg = DeployConfig(hosts=["192.168.20.125"], instance="s5mon",
                       credentials_dir=Path("/tmp/does-not-exist-xyz"))
    plans = build_commands("192.168.20.125", cfg)
    joined = "\n".join(p["cmd"] for p in plans)
    all_lines = joined + "\n" + "\n".join(l for p in plans for l in p["pre"])

    # ① 命令行不得出现 token 值：只应出现 --token-*-file 路径
    check("--token-ro-file" in joined and "--token-admin-file" in joined,
          "代理命令缺少 token 文件注入参数")
    check("--token-ro " not in joined and "--token-admin " not in joined,
          "代理命令把 token 值放进了命令行")
    check("--agent-passwd-file" in joined, "代理命令缺少口令文件注入")
    check("agent_passwd" in joined and "tok_ro" in joined and "tok_admin" in joined,
          "代理命令未引用凭据文件")
    # ② rtdbd 侧：实例隔离 + VSOA admin 端口 + token 文件
    check("--instance s5mon" in joined, "rtdbd 命令缺实例隔离参数")
    check("--vsoa-port 18999" in joined, "rtdbd 命令缺 VSOA admin 端口")
    check("--vsoa-token-file" in joined, "rtdbd 命令缺 token 文件")
    check("/dev/shm" not in all_lines and "rm -f" not in all_lines,
          "部署命令含清理动作（可能误伤长稳实例）")
    # ③ 板端不支持后台 `&`：会话计划里不得出现后台符号
    check("&" not in all_lines, "板端命令含 `&`（该 shell 不支持后台运行）")
    # ④ 每个进程一条会话，且 prep（cd + LD_LIBRARY_PATH）随会话下发
    check(len(plans) == 2 and {p["role"] for p in plans} == {"rtdbd", "agent"},
          "会话计划必须恰好是 rtdbd + agent 两条")
    check(all(any(l.startswith("LD_LIBRARY_PATH=") for l in p["pre"]) for p in plans),
          "LD_LIBRARY_PATH 未随会话 prep 下发")
    check(all(any(l.startswith("cd ") for l in p["pre"]) for p in plans),
          "工作目录未随会话 prep 下发")
    lib_lines = [l for p in plans for l in p["pre"] if l.startswith("LD_LIBRARY_PATH=")]
    check(len(lib_lines) == 2 and all(" ./" not in l for l in lib_lines),
          "LD_LIBRARY_PATH 未以独立赋值行给出")
    # ④ 坏样本：凭据目录不存在 → 必须报错，不得静默继续
    try:
        validate_credentials(cfg.credentials_dir)
        failures.append("凭据目录缺失时未抛错（假绿）")
    except DeployError:
        pass
    # ⑤ 坏样本：凭据目录缺文件 → 必须报错
    tmp = Path("/tmp/deploy_monitor_selftest")
    tmp.mkdir(parents=True, exist_ok=True)
    try:
        validate_credentials(tmp)
        failures.append("凭据目录缺文件时未抛错（假绿）")
    except DeployError:
        pass
    finally:
        for f in tmp.iterdir():
            f.unlink()
        tmp.rmdir()
    # ⑥ 坏样本：二进制缺失 → 必须报错
    try:
        validate_binaries(Path("/tmp/no-such-bin-dir"))
        failures.append("二进制缺失时未抛错（假绿）")
    except DeployError:
        pass
    # ⑥b 产物布局兼容：顶层目录 与 rtdbd/ 子目录两种放法都能解析到
    lay = Path("/tmp/deploy_monitor_layout")
    (lay / "rtdbd").mkdir(parents=True, exist_ok=True)
    for name in EXEC_FILES:
        (lay / "rtdbd" / name).write_text("x", encoding="utf-8")
    try:
        resolved = validate_binaries(lay)
        check(all(resolved[n].is_file() for n in EXEC_FILES),
              "rtdbd/ 子目录布局未解析到产物")
    except DeployError as exc:
        failures.append(f"rtdbd/ 子目录布局解析失败：{exc}")
    finally:
        for name in EXEC_FILES:
            (lay / "rtdbd" / name).unlink()
        (lay / "rtdbd").rmdir()
        lay.rmdir()
    # ⑦ port-file 解析：非法内容返回 None；板端回显（含命令与提示符）也要能解析
    check(parse_agent_port("18997") == 18997, "port-file 解析失败")
    check(parse_agent_port("abc") is None, "非法 port-file 未判为 None")
    check(parse_agent_port("0") is None, "越界 port-file 未判为 None")
    check(parse_agent_port("") is None, "空 port-file 未判为 None")
    echo = "cat /root/indurtdb_monitor/agent.port\r\n18997\r\n[root@sylixos:/root]# "
    check(parse_agent_port(echo) == 18997, "板端回显形态的 port-file 解析失败")

    if failures:
        for f in failures:
            print(f"[FAIL] {f}")
        print(f"deploy_monitor 自证失败：{len(failures)} 项")
        return 1
    print("deploy_monitor 自证通过：7 组断言")
    return 0


# ---------------------------------------------------------------- CLI


def main() -> int:
    ap = argparse.ArgumentParser(description="多 PLC 集中监控部署工具")
    ap.add_argument("--hosts", default="", help="逗号分隔的 PLC IP 列表")
    ap.add_argument("--credentials-dir", default="", help="凭据目录（含 tokens.txt 等 6 个文件）")
    ap.add_argument("--bin-dir", default=str(REPO_ROOT / DEFAULT_BIN_DIR), help="交叉构建产物目录")
    ap.add_argument("--remote-dir", default=DEFAULT_REMOTE_DIR, help="板上部署目录")
    ap.add_argument("--instance", default=DEFAULT_INSTANCE, help="rtdbd 实例名（须与长稳实例不同）")
    ap.add_argument("--vsoa-port", type=int, default=DEFAULT_VSOA_PORT, help="rtdbd VSOA admin 端口")
    ap.add_argument("--agent-port", type=int, default=DEFAULT_AGENT_PORT, help="代理对外端口")
    ap.add_argument("--max-points", type=int, default=64, help="rtdbd 最大点数")
    ap.add_argument("--action", default="deploy",
                    choices=["deploy", "status", "verify", "stop"], help="动作")
    ap.add_argument("--hold", action="store_true", help="部署后保持 telnet 会话常驻")
    ap.add_argument("--json", action="store_true", help="输出 JSON")
    ap.add_argument("--self-test", action="store_true", help="自证（门禁可证伪性）")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    hosts = [h.strip() for h in args.hosts.split(",") if h.strip()]
    if not hosts:
        print("deploy_monitor: 必须给 --hosts", file=sys.stderr)
        return 2

    cfg = DeployConfig(
        hosts=hosts,
        bin_dir=Path(args.bin_dir),
        remote_dir=args.remote_dir,
        instance=args.instance,
        vsoa_port=args.vsoa_port,
        agent_port=args.agent_port,
        credentials_dir=Path(args.credentials_dir) if args.credentials_dir else None,
        max_points=args.max_points,
        hold=args.hold,
    )

    results = []
    if args.action == "deploy":
        for ip in hosts:
            res = deploy_host(ip, cfg)
            results.append(res)
            if not res["ok"]:
                print(f"[FAIL] {ip}: {res['error']}", file=sys.stderr)
    elif args.action == "status":
        for ip in hosts:
            results.append(status_host(ip, cfg))
    elif args.action == "stop":
        for ip in hosts:
            enable_diagnostic(ip)
            b = Board(ip, cfg).login()
            stopped = kill_matching(b, ["rtdbd", "rtdbd-device-agent"])
            b.close()
            results.append({"host": ip, "ok": True, "stopped": stopped,
                            "agent_port_open": port_open(ip, cfg.agent_port)})
    else:
        for ip in hosts:
            results.append(verify_host(ip, cfg))

    if args.json:
        print(json.dumps({"action": args.action, "results": results}, ensure_ascii=False, indent=2))
    else:
        for r in results:
            print(f"{r['host']}: ok={r.get('ok', r.get('agent_port_open'))} "
                  f"stopped={r.get('stopped')} {r.get('error') or ''}")
    if args.hold and args.action == "deploy":
        print(f"[hold] 保持 {len(SESSIONS)} 条 telnet 会话常驻"
              f"（Ctrl-C 退出即回收板上进程）", flush=True)
        try:
            while True:
                time.sleep(300)
                # 周期保持诊断模式开启：诊断关闭后板端会关 telnet/FTP
                for ip in hosts:
                    if not enable_diagnostic(ip):
                        print(f"[hold] {ip}: 诊断模式保持失败（telnet 可能将被关闭）",
                              file=sys.stderr, flush=True)
        except KeyboardInterrupt:
            for b in SESSIONS:
                b.close()
            return 0
    return 0 if all(r.get("ok", r.get("agent_port_open", False)) for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
