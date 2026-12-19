# rtdbd 嵌入式运行时指南（issue #42）

> 适用版本：3.12.1（`rtdbd_embed` 静态库 / `<rtdbd/rtdbd_embed.h>`）。
> 同一份 rtdbd 运行时支持两种形态：
> 1. **独立进程**：`rtdbd` 可执行文件（CLI 解析、supervisor、进程信号、退出码映射）；
> 2. **嵌入宿主**：宿主进程链接 `rtdbd_embed`，按 `cfg_init → start → 循环 poll → stop → destroy`
>    在进程内承载 dispatch 写权威、policy、UDS 兼容面与可选 VSOA/集群同步面。
>
> 两种形态共用同一运行时实现，协议 v3、UDS opcode、共享内存段版本 3 / `indurtdb_point_t`
> 128B 均未改变；独立 `rtdbd` 的既有命令行、退出码与行为保持兼容。

---

## 1. 库目标与公共头

| 项 | 内容 |
|---|---|
| CMake 目标 | `rtdbd_embed`（别名 `InduRTDB::rtdbd_embed`，静态库） |
| 公共头 | `<rtdbd/rtdbd_embed.h>`（同时安装 `<rtdbd/protocol.h>`） |
| 链接依赖 | 公开链接 `InduRTDB::indurtdb`；`INDURTDB_ENABLE_VSOA=ON` 时额外透传 libvsoa 链接选项 |
| 安装 | 顶层构建 `cmake --install` 同时安装 `librtdbd_embed.a`、`rtdbd` 可执行与 `include/rtdbd/` |
| 消费 | `find_package(InduRTDB REQUIRED)` 后 `target_link_libraries(app PRIVATE InduRTDB::rtdbd_embed)` |

> `INDURTDB_BUILD_RTDBD` 默认在顶层构建开启；作为子项目（FetchContent / add_subdirectory）
> 引入时 rtdbd 相关目标默认关闭（与既有约定一致）。嵌入消费请安装后 `find_package` 或顶层构建。

---

## 2. 快速开始（最小嵌入示例）

```c
#include <rtdbd/rtdbd_embed.h>

static void on_log(void *ctx, int level, const char *msg)
{
    (void)ctx;
    fprintf(stderr, "[rtdbd:%d] %s\n", level, msg);
}

int main(void)
{
    rtdbd_embed_cfg_t cfg;
    rtdbd_embed_cfg_init(&cfg);
    cfg.instance    = "datahub";
    cfg.socket_path = "/tmp/rtdbd.sock";
    cfg.policy_path = "/etc/indurtdb/policy.conf";
    cfg.config_path = "/etc/indurtdb/points.yaml";
    cfg.log_fn      = on_log;

    rtdbd_runtime_t *rt = NULL;
    int rc = rtdbd_embed_start(&cfg, &rt);
    if (rc != RTDBD_EMBED_OK) {
        fprintf(stderr, "start failed: %s\n", rtdbd_embed_strerror(rc));
        return 1;
    }

    /* 宿主事件循环：自己控制周期/退出条件；poll 驱动 UDS/VSOA/超时/同步/延迟动作 */
    for (;;) {
        rc = rtdbd_embed_poll(rt, 50);
        if (rc != RTDBD_EMBED_OK) break;
        /* ... 宿主业务 ... */
        /* if (should_exit) break; */
    }

    /* keep_shm=true：优雅停止但保留共享内存段，下一次 start 可 attach 既有段 */
    rtdbd_embed_stop(rt, true);
    rtdbd_embed_destroy(rt);
    return 0;
}
```

`poll(timeout_ms)`：
- `timeout_ms >= 0`：本次等待超时（毫秒）；`0` 表示只做一次非阻塞轮询；
- `timeout_ms < 0`：使用内部默认（UDS/主循环 500ms；仅同步拉取场景 5ms）；
- 返回值：`RTDBD_EMBED_OK` 正常；`RTDBD_EMBED_ERR_ARG` 句柄无效/状态错误；
  `RTDBD_EMBED_ERR_IO` poll 失败等。

### 独立进程形态

`rtdbd` 可执行就是该 API 的 CLI 外壳：解析并校验参数 → `rtdbd_embed_cfg_init/start` →
`while (!g_stop) rtdbd_embed_poll(rt, -1)` → `stop(rt, false)`；信号（`SIGINT/SIGTERM/SIGUSR1/SIGPIPE`）、
supervisor（fork+exec 自身、致命退出码 2/4 停止 respawn）、pidfile 与退出码映射仅在 CLI 入口实现。
嵌入调用方**不会**被安装/修改任何进程级信号处理。

---

## 3. 配置与优先级

`rtdbd_embed_cfg_init()` 写入默认值：`instance="default"`、`socket_path="/run/indurtdb/default.sock"`、
`stats_file="/tmp/rtdbd.stats"`、`max_points=10000`、`vsoa_peer_port=18998`、`enable_uds=true`；
其余字符串字段为 `NULL`（未配置），容量字段为 `0`（表示按 YAML/默认值）。

### 3.1 主要字段

| 类别 | 字段 |
|---|---|
| 基础 | `instance` / `socket_path` / `policy_path` / `config_path` / `stats_file` / `delta_file` |
| 容量 | `max_points` / `max_clients` / `initial_clients` / `max_subs` / `initial_subs` / `max_batch` / `timeout_ms` |
| 同步 | `sync_node_id` / `sync_self_addr` / `peers_file` / `pull_evidence_file` / `epoch_file` |
| VSOA | `vsoa_port` / `vsoa_bind` / `vsoa_port_file` / `vsoa_token_file` / `vsoa_peer_port` / `vsoa_peer_port_file` / `vsoa_peer_token_file` / `peer_token` / `peer_service` |
| 前端开关 | `enable_uds` / `enable_vsoa_admin` / `enable_vsoa_peer`（VSOA 项在 OFF 构建请求时返回 `RTDBD_EMBED_ERR_ARG`） |
| 语义 | `normalize_source_ts_ns` |
| 回调 | `log_fn` / `log_ctx`、`change_fn` / `change_ctx` |

**优先级**：CLI / embed cfg 的显式非空字段 > YAML（`rtdbd:` 容量段、`sync:` 段）> 内置默认。
容量字段 `0` 等价于「未显式设置」；`max_points` / `instance` 仍只来自 cfg/CLI。

### 3.2 `sync:` YAML 段

`--config` 指向的同一份 YAML 中，`points:` 之前的 `sync:` 段支持以下子集：

```yaml
sync:
  node_id: "plc-01"          # 同步节点 ID（epoch 复合序低 16 位节点索引来源）
  self_addr: 192.168.10.20   # 本节点 IPv4（peers 表拒绝包含该地址）
  peers_file: /etc/indurtdb/peers.txt
  enabled: true              # 是否请求同步（true/false/1/0/yes/no）
```

- 字符串支持单/双引号或裸值，可带行尾 `#` 注释；空字符串、超长、非法布尔值均 fail-fast。
- `sync:` 下的**其他键**（如 `listen`、`service_ids` 等当前未接线键）**不会被静默忽略**：
  解析返回失败行号，启动以配置错误退出（CLI 退出码 2 / `RTDBD_EMBED_ERR_CONFIG`）。
- `sync:` 段在 `points:` 之前生效；它与 `rtdbd:` 容量段一样只被 rtdbd 读取，核心点位解析器
  仍只处理 `points:` 之后的内容。
- `enabled: true` 语义：
  - OFF 构建（无 VSOA）：配置错误（`RTDBD_EMBED_ERR_CONFIG` / 退出码 2）；
  - VSOA 构建：当 CLI/embed 未显式开启 VSOA 前端时，请求同步等价于同时开启 admin + peer 前端
    （端口/鉴权等沿用 cfg/CLI 配置）；CLI/embed 已显式指定的前端开关优先。
  - `enabled: false` 等价「未请求同步」，不会关闭 CLI/embed 已显式启用的 VSOA 前端。

---

## 4. 生命周期与状态语义

### 4.1 API 一览

| 函数 | 说明 |
|---|---|
| `void rtdbd_embed_cfg_init(rtdbd_embed_cfg_t *cfg)` | 填充默认配置 |
| `int rtdbd_embed_start(const rtdbd_embed_cfg_t *cfg, rtdbd_runtime_t **out)` | 启动运行时；失败返回错误码且 `*out = NULL`。内部深拷贝 cfg 字符串，调用返回后可释放 cfg 及其字符串 |
| `int rtdbd_embed_poll(rtdbd_runtime_t *rt, int timeout_ms)` | 驱动一轮事件循环 |
| `int rtdbd_embed_stop(rtdbd_runtime_t *rt, bool keep_shm)` | 优雅停止；幂等。`keep_shm=true` 保段（`indurtdb_h_detach`），`false` 关闭并删除自身拥有的段 |
| `void rtdbd_embed_destroy(rtdbd_runtime_t *rt)` | 释放运行时对象；若仍在运行则先 `stop(rt, false)` |
| `int rtdbd_embed_health(const rtdbd_runtime_t *rt, rtdbd_health_t *out)` | 填充 72B 健康快照（规则与 `RTDBD_OP_HEALTH` 一致） |
| `int rtdbd_embed_dump_stats(rtdbd_runtime_t *rt, const char *path)` | 将运行统计写入 `path`（`NULL` 用 `cfg.stats_file`），替代 CLI SIGUSR1 |
| `const char *rtdbd_embed_strerror(int status)` | 结构化返回码的可读说明 |

### 4.2 返回码（`rtdbd_embed_status_t`）

| 码 | 值 | 含义 | CLI 退出码对应 |
|---|---|---|---|
| `RTDBD_EMBED_OK` | 0 | 成功 | 0 |
| `RTDBD_EMBED_ERR_GENERAL` | 1 | 一般运行时错误（VSOA 创建/绑定失败等） | 1 |
| `RTDBD_EMBED_ERR_CONFIG` | 2 | 配置/策略/peer 文件校验失败 | 2 |
| `RTDBD_EMBED_ERR_SHM` | 3 | 共享内存打开/初始化失败 | 3 |
| `RTDBD_EMBED_ERR_SELFCHECK` | 4 | 段头自检失败 | 4 |
| `RTDBD_EMBED_ERR_ARG` | 5 | 参数非法（空 cfg/实例名/端口范围/显式无效 self_addr/无效 vsoa_bind/未编译 VSOA 却请求；对已停止句柄调用 poll/health/dump_stats） | 1 |
| `RTDBD_EMBED_ERR_STATE` | 6 | 生命周期状态非法（如重复 start）/跨线程违约 | 1 |
| `RTDBD_EMBED_ERR_IO` | 7 | stats dump 文件写入失败等 | 1 |

### 4.3 停止 / 保段与重启

- `rtdbd_embed_stop(rt, true)`：关闭连接、释放 adapter/connector/连接池/线程本地状态，调用
  `indurtdb_h_detach(g_h)` 保留共享内存段（不 `shm_unlink`），并在段头置
  `IRT_HDR_FLAG_DETACHED` 标记；下一次 `rtdbd_embed_start`（或其它进程 `indurtdb_h_open`）
  attach 时自动重新接管 owner 并清标记。段内点位/值保留，可读回。
  **并发约束**：detach 与后续 attach 须串行（旧 runtime/句柄释放后新进程再 attach），
  不做无协调并发接管；fork 子进程调用 detach 按非 owner 处理，不修改父进程段头。
- `rtdbd_embed_stop(rt, false)`：若本运行时是 owner，关闭时删除段；非 owner 只解除映射。
- 启动失败路径同样保留既有段（与 CLI fail-fast 退出码 2/4 保段一致）。
- 启动时若检测到遗留奇数 `write_seq`，由既有 shm 逻辑推进为偶数后再使用。
- `stop` 幂等：已停止句柄再次 `stop` 返回 `RTDBD_EMBED_OK`；其它 API 对已停止句柄返回
  `RTDBD_EMBED_ERR_ARG`。
- `indurtdb_h_detach(indurtdb_t *h)` 是 v2 公共 API（见 `03-C-API参考手册`），v1
  `indurtdb_detach()` 委托之；公开 API 计数为 118 = 62 + 56。

---

## 5. 线程/重入契约

1. **单进程单 runtime**：运行时沿用模块进程级单例（epoch/peers/defer/stats/snapshot_apply/
   connector 等）。同一进程同一时刻只允许一个活动 runtime；重复 `start` 返回
   `RTDBD_EMBED_ERR_STATE`。`stop` 后可在同进程再次 `start`（模块状态显式复位）。
2. **单线程串行、内部零锁**：`start` / `poll` / `stop` / `health` / `dump_stats` 及所有回调
   必须在同一线程调用，或由宿主用互斥量串行到该 runtime 线程。禁止两个线程并发调用。
3. **回调同步执行**：
   - `log_fn(ctx, level, msg)`：在调用 `poll`/`start` 的线程同步执行；
   - `change_fn(ctx, ev)`：在写成功（dispatch 提交后）与同步快照 apply 每点成功后同步执行；
   - 回调内**禁止**再次调用任何 `rtdbd_embed_*` API（包括 `poll`/`health`/`stop`）；需要异步处理
     请投递到宿主自己的队列。
4. **不安装进程信号**：运行时不修改 `SIGINT/SIGTERM/SIGUSR1/SIGPIPE` 处置；socket 写使用
   `MSG_NOSIGNAL`，对端断开不会触发 `SIGPIPE` 杀死宿主。统计 dump 用显式 API。
5. **UDS 前端开关**：`enable_uds=false` 时不创建 socket、不监听，但运行时仍可 `start/poll/stop`
   （例如只使用 VSOA 或宿主仅用 change sink 的场景）。

---

## 6. 回调与语义选项

### 6.1 日志回调

- `cfg.log_fn == NULL`：保持默认 stdout/stderr 与控制台行为（独立 `rtdbd` 默认即如此）。
- 设置 `log_fn` 后：环形日志（`OP_GET_LOG`）仍记录，控制台输出被替换为回调；runtime 内的
  模块级诊断（连接器 defer/retry、epoch 饱和告警等）也经全局 sink 送入同一 `log_fn`，不污染
  宿主 stdout/stderr。
- `level` 取值 `RTDBD_LOG_INFO(0)` / `RTDBD_LOG_WARN(1)` / `RTDBD_LOG_ERROR(2)`。

### 6.2 变更通知 sink（`change_fn`）

事件结构 `rtdbd_embed_change_t`（32B）：

```c
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  quality;
    uint8_t  reserved[2];
    uint64_t value_bits;     /* 数值类型位模式，与 rtdbd_get_resp_t.value_bits 一致 */
    uint64_t timestamp_ns;   /* 入库时刻墙钟 */
    uint64_t source_ts_ns;   /* 采集时刻（归一化后可非 0） */
} rtdbd_embed_change_t;
```

触发时机：
- UDS/VSOA dispatch 写成功（`rtdbd_dispatch_write` 提交后、通知前）：**每次成功写入一条**；
- 同步快照 apply（`rtdbd_snapshot_apply`）：**每个实际写入点一条**；
- 不触发：鉴权/只读/参数拒绝、写失败、LWW 跳过点、陈旧快照整组拒绝、未注册点整组拒绝。
- 回调载荷为提交后读回的点位快照（只读拷贝），回调内不得重入 runtime。

### 6.3 `source_ts_ns == 0` 归一化

- 默认关闭：沿用既有契约，`source_ts_ns` 原样为 0。
- `cfg.normalize_source_ts_ns = true`（CLI：`--normalize-source-ts`）：dispatch 写入口在
  `source_ts_ns == 0` 时填入当前 `CLOCK_REALTIME`；`rtdbd_dispatch_notify` 对 0 请求时间戳
  回落取库内落值，保证通知与读回一致。
- 同步 apply 的 LWW 比较时间戳**不**归一化（保持对端原始采集时刻语义）。

---

## 7. 资源预算与部署约束

以下为 Release x86_64 实测（2026-12-19，默认构建与 VSOA 构建）：

| 项 | OFF 构建（无 VSOA） | ON 构建（`INDURTDB_ENABLE_VSOA=ON`） |
|---|---|---|
| `rtdbd`/嵌入库 BSS | 约 0.95 MiB（`size` 实测 998,400B） | 约 67.3 MiB（70,543,968B；其中 `vsoa_adapter` ~34.9MB、`vsoa_connector` ~34.6MB 静态表） |
| 共享内存段 | 由配置点位容量决定；262,144 点实测约 46.1 MB（46,139,520B，含点位/索引/元数据/订阅槽） | 同左 |
| 线程 | 运行时不创建线程；由宿主单线程驱动 `poll` | 同左；libvsoa 后端行为由 SDK 决定，本库按单线程 pump |
| fd | 1 个 UDS listen + 最多 `max_clients` 个连接（默认上限 128）+ 端口/统计文件句柄（临时关闭） | 另加 admin/peer VSOA 监听 socket、connector 到每个 peer 的 client socket + SDK 内部 fd |
| 线程栈 | 见下 | 另含 libvsoa 调用栈，不可仅按本库帧估算 |

**线程栈（`-fstack-usage` 实测，OFF；ON 适配层同源改造）**：已把原栈上大缓冲移为静态复用
（原 `uds_snapshot_restore` 约 40KB、`op_audit_dump` 约 6KB、`outq_flush` 约 3KB，以及 VSOA
`/session/rebind` 约 40KB 的订阅 ID 缓冲）；当前 OFF 主要单帧：`rtdbd_embed_start` 约 1.4KB、
`runtime_teardown` 约 1.1KB、`rtdbd_embed_poll` 约 1.0KB、`rtdbd_dispatch_write` 约 640B、
`op_batch_write` 约 512B。典型请求链（`poll → op_batch_write → dispatch_write`）静态帧合计
约 2.2KB，尚未计 libc 与动态帧。**结论：不建议在 4KiB 线程栈直接调用 runtime**（余量不足）；
OFF 构建建议调用线程栈 ≥ 16KiB，ON 构建另含 libvsoa 调用栈，须在目标平台实测后再定预算。

**其它约束**：
- VSOA 构建占用约 67MB BSS，仅需写权威/UDS 的宿主应使用 OFF 构建；
- 共享内存段按 `max_points` 预分配，嵌入前按点位规模估算内存；
- 单进程不支持同时运行多个 rtdbd runtime；需要多实例请使用独立进程形态或分进程部署；
- 回调内可能更新宿主订阅队列，但不得重入 runtime API；日志/变更回调应保持短小、非阻塞。

---

## 8. 兼容性与排障

- **UDS 协议兼容**：协议主版本仍 3；`PING/HEALTH/WRITE/GET/LIST/FIND_BY_NAME/GET_META/BATCH_READ/
  BATCH_WRITE/CAPS/GET_PEERS/GET_LOG/AUDIT_DUMP` 等与独立进程一致；`RTDBD_OP_HEALTH` 只读免鉴权。
- **鉴权**：沿用 `policy.c` 的 `<uid>:<partition|*>:<min_id>:<max_id>` 与 deny-by-default；
  写权限依据 UDS `SO_PEERCRED` 或 VSOA 握手身份，无热加载。
- **已有配置行为**：配置解析行为与 CLI 一致，YAML `rtdbd:` 容量可被 cfg 显式字段覆盖；
  `--instance` 字符集 `[A-Za-z0-9_-]`；未知 `rtdbd:` 键与未知 `sync:` 键 fail-fast（错误行号）。
- **常见失败**：
  - `RTDBD_EMBED_ERR_CONFIG`：检查 YAML 行号、policy 行号、peers 文件（含自地址/格式错误）、
    `sync:` 不支持键或 `sync.enabled=true` 在 OFF 构建；
  - `RTDBD_EMBED_ERR_ARG`：空实例、非法 max_points/socket、显式无效 `sync_self_addr`、无效 `vsoa_bind`、OFF 构建请求 VSOA；
  - YAML 中的 `sync.self_addr` 非法按 `RTDBD_EMBED_ERR_CONFIG`（退出码 2）处理，使 supervisor 停止 respawn。
  - `RTDBD_EMBED_ERR_SHM`：共享内存打开失败或已有段容量/版本不匹配；
  - `RTDBD_EMBED_ERR_SELFCHECK`：段头 magic/version/CRC 校验失败。
- 未验证边界：SylixOS 交叉编译链接与 ON 构建真机运行未在本变更内实机验证；
  ON 构建同进程多 VSOA server（admin+peer+第三 server）共存已有 spike 证据，但属于 SDK 行为验证
  范围，宿主升级 libvsoa 后需复测。
