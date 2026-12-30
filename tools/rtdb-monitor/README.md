# rtdb-monitor — InduRTDB Web 监控台

类 Redis Insight 的 RTDB 监控软件：枚举全部点位、实时值推送、按名/id 查看、设置点位值。
Web 仪表盘形态，后端为纯 Python（FastAPI），经 UDS 连接 `rtdbd` 守护进程；浏览器侧 WebSocket
报文在 schema 层对齐 edge-framework node-server 的 `HmiPointValueDto`（统一接口，不耦合 VSOA）。

## 架构

```
浏览器 (原生 JS 单页)  ⇄  WebSocket / HTTP  ⇄  app.py (FastAPI)
                                                  │ UDS 二进制协议（rtdb_client.py 复刻 protocol.h）
                                                  ▼
                                               rtdbd  ⇄  共享内存 (RTDB)
```

- `rtdb_client.py`：UDS 协议客户端（**协议 v3**，PING/GET/LIST/WRITE/FIND_BY_NAME/GET_META/SUBSCRIBE→NOTIFY + 点位 CRUD），零第三方依赖。
- `app.py`：REST + WebSocket；`/ws` 连接即推全量清单，点位变更经 NOTIFY 实时推送 `update`。
- `static/`：前端单页（无构建，FastAPI 直接托管）；`web/`：Vite 前端工程（构建产物 `web/dist`）。

## 运行

```bash
cd tools/rtdb-monitor
pip install -r requirements.txt

# Vite 前端产物 web/dist 未入库，首次运行前构建（缺产物时首页 404）
npm --prefix web ci && npm --prefix web run build

# 依赖一个已启动的 rtdbd 实例（其 socket 路径）
export RTDBD_SOCK=/run/indurtdb/default.sock
# 可选：设置后需 token 鉴权
export RTDB_MONITOR_TOKEN=secret

python3 -m uvicorn app:app --host 127.0.0.1 --port 8080
# 浏览器打开 http://127.0.0.1:8080
```

或用参数：`python3 app.py --socket <rtdbd.sock> --host 127.0.0.1 --port 8080`

## 安全

- 默认仅绑 `127.0.0.1`；设 `RTDB_MONITOR_TOKEN` 后 WS/REST 需 `?token=...` 或 `Authorization: Bearer`。
- **写值权限最终由 rtdbd 策略决定**：web 服务以何种 uid 运行，须在 rtdbd 策略文件允许列表内
  （deny by default，无热加载——见 SDK 手册「已知行为约束」第 7 条）。

## 协议扩展（rtdbd 侧，协议 v3）

| opcode | 说明 | 鉴权 |
|---|---|---|
| `OP_GET 10` | 按 id 读当前值（未注册点返回 NOT_FOUND） | 免鉴权 |
| `OP_LIST 11` | 枚举已注册点位（`max+offset+partition` 分页；`partition=0xFFFFFFFF` 列出全部，否则仅该分区；响应项含 `partition`） | 免鉴权 |
| `OP_FIND_BY_NAME 7` | 在 `(partition, name)` 内按名查 id | 免鉴权 |
| `OP_CREATE/DELETE/RENAME_POINT 12/13/14` | 点位 CRUD（请求体末尾带 `partition`） | 须鉴权 |
| `OP_SELECT 17` | 连接级默认分区（Redis SELECT 语义） | 须鉴权 |
| `OP_SET_PEERS 23` | 成员表整组替换（原子；失败旧表不变） | 须鉴权 |
| `OP_GET_PEERS 24` | 读取成员表（4104B 定长响应） | 须鉴权 |

`OP_WRITE`（设值）沿用既有写入路径，受 `SO_PEERCRED` + uid 策略管控。
**协议主版本为 3**；v2 及更早客户端被 rtdbd 拒绝（`rtdb_client.py` 已同步 v3）。

## REST API（v3.9 T7 分区）

| 端点 | 说明 |
|---|---|
| `GET /api/points` | 枚举全部点位（列全部分区，v3.8 行为不变） |
| `GET /api/points?partition=N` | 仅返回分区 N 的点位 |
| `GET /api/partitions` | 已注册点位的分区列表（升序去重）：`{"partitions": [0, 1, ...]}` |
| `GET /api/peers` | 集群成员运行时表：`{"peers": [...], "count": N, "notes": "..."}`；**`boot_id`/`applied_offset`/`lag` 为协议预留字段，当前恒 0**（IR1/IR6 未实现），见 v3.12 M3.2 ⑥ |

`/api/points` 每项新增 `partition` 字段（纯增量）；`/ws` 与内部清单仍列出全部。

### v3.12 M3.2 ⑥：集群成员视图

- 前端菜单「**集群成员**」（`PeersView.vue`）：3s 可切换自动刷新，`el-table` 展示 `addr / node_id / state / boot_id / applied_offset / lag`，并有**预留字段提示条**（不假装有同步进度）。
- 命令终端新增 `peers get` 与 `peers set <addr...>`（1..32 个 IPv4，整组替换）；`help` 已列出。
- 端到端用例：`python3 tests/test_peers_view.py`（启真实 rtdbd + FastAPI TestClient，验证端点、终端命令与前端源码契约）。
- `/api/peers` 的 `channels` 字段：后端**真实探测** `RTDBD_VSOA_PORT_FILE`
  （由 `rtdbd --vsoa-port-file` 写出的端口文件）回报 `vsoa_enabled` / `vsoa_port`；
  未设置时明确显示「未启用」，不臆测线上状态。前端「集群成员」视图顶部展示
  UDS 与 VSOA 两个通道标签。


## 测试

```bash
# 协议编解码单测（无需 rtdbd）
python3 tests/test_rtdb_client.py

# 端到端冒烟：启真实 rtdbd + Python 客户端 list/set/get 往返
bash run_smoke.sh

# 端到端（REST+WS+CRUD+日志）：启真实 rtdbd + FastAPI TestClient
python3 tests/test_e2e.py

# 分区端到端：/api/partitions + 按分区过滤 + 前端源码契约
python3 tests/test_partitions.py

# 集群成员视图端到端：/api/peers + 终端命令 + 前端源码契约
python3 tests/test_peers_view.py

# 多 PLC 总览源码契约（无需 rtdbd）
python3 tests/test_fleet_view.py

# 远端点位视图黑盒（假探针，无需 rtdbd / PLC）
python3 tests/test_fleet_nodes.py
```

## 多 PLC 集中监控

每台 PLC 上运行 `rtdbd-device-agent`，对外绑管理网卡 IP；PC 侧监控台经 VSOA
轮询各代理的只读 `/stats/*`，不直接访问 PLC 的 UDS。

```bash
# 构建设备代理与 PC 探针
cmake -S . -B build-monitor -DINDURTDB_ENABLE_VSOA=ON -DINDURTDB_BUILD_AGENT=ON \
  -DVSOA_SDK_ROOT=<vsoa-sdk> -DVSOA_LIB_SUBDIR=lib/linux/x86_64
cmake --build build-monitor --target rtdbd-device-agent rtdb_fleet_probe

# PC 侧配置（示例复制后按现场修改）
cp fleet.example.json fleet.json
export RTDB_FLEET_CONFIG=$PWD/fleet.json
export RTDB_FLEET_PROBE=<repo>/build-monitor/rtdb_fleet_probe
export RTDB_MONITOR_AGENT_PASSWD=<设备代理连接口令>
uvicorn app:app --host 127.0.0.1 --port 8080
```

浏览器菜单「PLC 总览」显示各节点在线状态、epoch、peer 连接、pull 次数、
快照帧/点、墙钟、RBE/defer 计数，以及「成员」与「点位数」。

> v3.12.1 口径更正：原「帧/点」实为 `snapshot.frames / snapshot.point_count`（快照传输计数器），
> 未开 connector 时恒为 `0/0`，**不是配置点位数**。配置点位数改由 `cluster.point_total` 单独成列。

### v3.12.1 远端点位只读视图

点位页新增「数据源」下拉（`GET /api/fleet/nodes` 提供节点目录，只读 `fleet.json`、不探测）：

| 端点 | 说明 |
|---|---|
| `GET /api/fleet/nodes` | 节点目录：`{"nodes":[{"id","host","port"}]}`，不发起 RPC |
| `GET /api/points?node=<id\|host>` | 经设备代理 `point/list` + 逐点 `point/get` 取远端点位（只读） |
| `GET /api/fleet` | `stats` 中新增 `cluster{members,point_total,point_total_capped}` |

- 探针用法：`rtdb_fleet_probe <ip> <port> [stats|points]`，缺省 `stats`。
- 远端点位为**拉取瞬间快照**，不订阅、不推送；写入/CRUD 在远端数据源下隐藏。
- `GET /api/points?node=` 的过滤/分页语义与本机路径一致；未知节点 400，探针失败 502；
  点表被探针截断时响应带 `capped:true`，前端总数显示 `N+`。
- 已知限制：VSOA 侧未镜像 `batch_read`（opcode 19 无分支、回空体），故探针逐点 `point/get`；
  大批量点位（>100）时首页拉取会变慢。
- 测试：`python3 tests/test_fleet_nodes.py`（假探针黑盒，无需 rtdbd/PLC）。

### 设备侧部署（PLC）

用仓内部署工具把「VSOA FULL rtdbd + rtdbd-device-agent」下发到 PLC：

```bash
# 交叉构建（ARM32 SylixOS）
cmake -S . -B build-sylixos-arm32 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=<sylixos.toolchain.cmake> \
  -DINDURTDB_ENABLE_VSOA=ON -DINDURTDB_BUILD_AGENT=ON \
  -DVSOA_SDK_ROOT=<vsoa-sdk> -DVSOA_LIB_SUBDIR=lib/sylixos/arm
cmake --build build-sylixos-arm32 -j$(nproc)

# 凭据目录（仓库外，不入库；6 个文件）
#   tokens.txt  agent_passwd  tok_ro  tok_admin  policy.txt  points.yaml
#   tokens.txt 每行：<token值> <uid> <partition> <service_id> <role>
#   service_id 必须与代理 hello 逐字一致：agent-ro(plc) / agent-admin(sync_admin)
python3 scripts/deploy_monitor.py --hosts 192.168.20.125 \
  --credentials-dir ~/.config/indurtdb/monitor \
  --bin-dir build-sylixos-arm32 --action deploy --hold
```

要点：

- **凭据不进命令行**：代理口令走 `--agent-passwd-file`，两个预共享 token 走
  `--token-ro-file` / `--token-admin-file`；板上 `ps` 看不到 token 值。
- **实例隔离**：默认 rtdbd 实例 `s5mon`（共享内存段 `/dev/shm/indurtdb_s5mon`），
  与长稳用的 `s5soak` 互不干扰；部署命令不清理任何既有段。
- **板端 shell 不支持后台 `&`**：rtdbd 与代理各占一条常驻 telnet 会话、各自前台运行，
  故部署工具需要 `--hold` 常驻；会话断了板上进程即被回收。
- **端口**：代理对外 `18997`（绑该板管理网卡 IP）；rtdbd 的 VSOA admin 端口 `18999`
  恒绑 loopback，PC 侧不可直连（这是设计约束，不是故障）。
- 巡检：`python3 scripts/deploy_monitor.py --hosts <ip,...> --action status|verify`
  （`verify` 会调 PC 侧探针做只读 stats 往返）。

## 限制（v1）

- 字符串点位写值受 8B `value_bits` 负载限制，未支持（读值仍可用 `value_str`）。
- 无历史趋势（RTDB 无持久化）、无用户体系；多 PLC 状态为 3s 轮询，不是流式推送。
