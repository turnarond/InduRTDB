# rtdbd 嵌入式运行时指南（issue #42 + #44 + v3.13）

> 适用版本：3.13.0（`rtdbd_embed` 静态库 / `<rtdbd/rtdbd_embed.h>`，公共头 ABI
> `RTDBD_EMBED_ABI_VERSION = 3`；新增产品无关共享宿主库 `rtdbd_host` / `<rtdbd_host/*>`）。
> 同一份 rtdbd 运行时支持两种形态：
> 1. **独立进程**：`rtdbd` 可执行文件（CLI 解析、supervisor、进程信号、退出码映射）；
> 2. **嵌入宿主**：宿主进程链接 `rtdbd_embed`，按
>    `cfg_init → start → 循环 poll → stop → destroy` 或两阶段
>    `cfg_init → prepare →（catalog_scan/validate/register）→ start_prepared → 循环 poll → stop → destroy`
>    在进程内承载 dispatch 写权威、policy、UDS 兼容面与可选 VSOA/集群同步面。
>
> 两种形态共用同一运行时实现，协议 v3、UDS opcode、共享内存段版本 3 / `indurtdb_point_t`
> 128B 均未改变；独立 `rtdbd` 的既有命令行、退出码与行为保持兼容。
> issue #44 在公共头上新增宿主数据面（dispatch 写/读/列/元数据/查名）、程序化点表注册与
> 预启动旧段目录校验、跨线程 `wakeup`、能力/版本内省，以及 change 事件 v2（string + 来源）。
> v3.13（ABI v3）在此基础上新增：带基础质量的宿主写 `rtdbd_embed_dispatch_write_ex`
> （`rtdbd_embed_write_req_ex_t` 72B）、元数据设置 `rtdbd_embed_set_meta`、不归一化/
> 不推进 epoch/不通知的本地初始化写 `rtdbd_embed_local_init_write`、运行期纯追加目录
> `rtdbd_embed_catalog_append`；同步选源按 `struct_hash` 拒收不同构候选；以及共享宿主库
> `rtdbd_host`（点模型 / Runtime 端口 / EmbeddedRuntime / FakeRuntime，见 §10）。

---

## 1. 库目标与公共头

| 项 | 内容 |
|---|---|
| CMake 目标 | `rtdbd_embed`（别名 `InduRTDB::rtdbd_embed`，静态库） |
| 公共头 | `<rtdbd/rtdbd_embed.h>`（同时安装 `<rtdbd/protocol.h>`） |
| 链接依赖 | 公开链接 `InduRTDB::indurtdb`；`INDURTDB_ENABLE_VSOA=ON` 时额外透传 libvsoa 链接选项 |
| 安装 | 顶层构建 `cmake --install` 同时安装 `librtdbd_embed.a`、`rtdbd` 可执行与 `include/rtdbd/` |
| 消费 | `find_package(InduRTDB REQUIRED)` 后 `target_link_libraries(app PRIVATE InduRTDB::rtdbd_embed)` |
| 共享宿主库（v3.13） | `rtdbd_host`（别名 `InduRTDB::rtdbd_host`，静态库），公共头 `<rtdbd_host/*>`；公开链接 `InduRTDB::rtdbd_embed`，安装并纳入同一 `InduRTDBTargets` 导出集；见 §10 |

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
- 返回值：`RTDBD_EMBED_OK` 正常；`RTDBD_EMBED_ERR_ARG` 句柄无效/已停止；
  `RTDBD_EMBED_ERR_STATE` 处于 prepared（尚未 `start_prepared`）；`RTDBD_EMBED_ERR_IO` poll 失败等；
- 可从其它线程调用 `rtdbd_embed_wakeup(rt)` 提前打断当前阻塞（见 §7.4）。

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
| `int rtdbd_embed_prepare(const rtdbd_embed_cfg_t *cfg, rtdbd_runtime_t **out)` | 两阶段第一阶段：配置/策略/容量/peers 校验 + 打开/创建 SHM + epoch 恢复，进入 prepared；不启动前端/连接池/sync，不加载 YAML points/delta |
| `int rtdbd_embed_start_prepared(rtdbd_runtime_t *rt)` | 两阶段第二阶段：加载 YAML points/delta、配置校验/自检、启动 UDS/VSOA/连接池/定时器/唤醒管道，进入 running |
| `int rtdbd_embed_start(const rtdbd_embed_cfg_t *cfg, rtdbd_runtime_t **out)` | 兼容入口，等价 `prepare + start_prepared`；失败返回错误码且 `*out = NULL`。内部深拷贝 cfg 字符串，调用返回后可释放 cfg 及其字符串 |
| `int rtdbd_embed_poll(rtdbd_runtime_t *rt, int timeout_ms)` | 驱动一轮事件循环（仅 running） |
| `int rtdbd_embed_wakeup(rtdbd_runtime_t *rt)` | 任意线程唤醒阻塞的 `poll`（running 有效；与 stop/destroy 竞态语义见 §7.4） |
| `int rtdbd_embed_stop(rtdbd_runtime_t *rt, bool keep_shm)` | 优雅停止；幂等；支持 prepared/running。`keep_shm=true` 保段（`indurtdb_h_detach`），`false` 关闭并删除自身拥有的段 |
| `void rtdbd_embed_destroy(rtdbd_runtime_t *rt)` | 释放运行时对象；running 时先 `stop(rt, false)`；prepared 时若挂接既有段则保段（detach），新段则清理 |
| `int rtdbd_embed_health(const rtdbd_runtime_t *rt, rtdbd_health_t *out)` | 填充 72B 健康快照（仅 running；规则与 `RTDBD_OP_HEALTH` 一致） |
| `int rtdbd_embed_dump_stats(rtdbd_runtime_t *rt, const char *path)` | 将运行统计写入 `path`（`NULL` 用 `cfg.stats_file`），替代 CLI SIGUSR1（仅 running） |
| `const char *rtdbd_embed_strerror(int status)` | 生命周期/错误码的可读说明 |
| `const char *rtdbd_embed_result_strerror(int result)` | 数据面/目录逐项结果码的可读说明 |
| `uint64_t rtdbd_embed_capabilities(const rtdbd_runtime_t *rt)` | 返回 `RTDBD_EMBED_CAP_*` 编译期能力位集合（`rt` 可为 NULL） |
| 宿主数据面 API | `rtdbd_embed_dispatch_write/read/batch_read/list/get_meta/find_by_name`（见 §7） |
| 质量写/元数据/本地初始化（v3.13） | `rtdbd_embed_dispatch_write_ex`、`rtdbd_embed_set_meta`、`rtdbd_embed_local_init_write`（见 §7.1/§7.2） |
| 目录 API | `rtdbd_embed_catalog_scan/validate/register/append`（见 §7.3） |

### 4.2 返回码（`rtdbd_embed_status_t`）

| 码 | 值 | 含义 | CLI 退出码对应 |
|---|---|---|---|
| `RTDBD_EMBED_OK` | 0 | 成功 | 0 |
| `RTDBD_EMBED_ERR_GENERAL` | 1 | 一般运行时错误（VSOA 创建/绑定失败等） | 1 |
| `RTDBD_EMBED_ERR_CONFIG` | 2 | 配置/策略/peer 文件校验失败 | 2 |
| `RTDBD_EMBED_ERR_SHM` | 3 | 共享内存打开/初始化失败 | 3 |
| `RTDBD_EMBED_ERR_SELFCHECK` | 4 | 段头自检失败 | 4 |
| `RTDBD_EMBED_ERR_ARG` | 5 | 参数非法（空 cfg/实例名/端口范围/显式无效 self_addr/无效 vsoa_bind/未编译 VSOA 却请求；对已停止句柄调用 poll/health/dump_stats；空/错误句柄调用 wakeup） | 1 |
| `RTDBD_EMBED_ERR_STATE` | 6 | 生命周期状态非法（如重复 start、prepared 状态调用 poll/health/dump_stats/wakeup、运行未启动/已停止时调用 wakeup）/跨线程违约 | 1 |
| `RTDBD_EMBED_ERR_IO` | 7 | stats dump 文件写入失败、wakeup 写管道失败等 | 1 |

**数据面/目录结果码**（`rtdbd_embed_result_t`，通过 `int` 返回或写入逐项 `status`）：
`OK=0`、`NOT_FOUND=1`、`DENIED=2`、`READ_ONLY=3`、`TYPE_MISMATCH=4`、`INVALID_ARG=5`、
`BUSY=6`、`INTERNAL=7`、`NOT_READY=8`、`STRING_TOO_LONG=9`、`BUFFER_TOO_SMALL=10`、
`UNREGISTERED=11`、`FULL=12`、`DUPLICATE=13`、`UNSUPPORTED=14`、`STATE=15`。
它们与生命周期 `rtdbd_embed_status_t` 分属两个枚举，按 API 上下文解释。

### 4.3 停止 / 保段与重启

- `rtdbd_embed_stop(rt, true)`：关闭连接、释放 adapter/connector/连接池/线程本地状态，调用
  `indurtdb_h_detach(g_h)` 保留共享内存段（不 `shm_unlink`），并在段头置
  `IRT_HDR_FLAG_DETACHED` 标记；下一次 `rtdbd_embed_start`（或其它进程 `indurtdb_h_open`）
  attach 时自动重新接管 owner 并清标记。段内点位/值保留，可读回。
  **并发约束**：detach 与后续 attach 须串行（旧 runtime/句柄释放后新进程再 attach），
  不做无协调并发接管；fork 子进程调用 detach 按非 owner 处理，不修改父进程段头。
- `rtdbd_embed_stop(rt, false)`：若本运行时是 owner，关闭时删除段；非 owner 只解除映射。
- 启动/启动两阶段失败：既有旧段保留（detach），本次新建段清理删除（同 `stop(false)`）。
- 启动时若检测到遗留奇数 `write_seq`，由既有 shm 逻辑推进为偶数后再使用。
- `stop` 幂等：已停止句柄再次 `stop` 返回 `RTDBD_EMBED_OK`；生命周期间接 API（poll/health/
  dump_stats）对已停止句柄返回 `RTDBD_EMBED_ERR_ARG`，数据面/目录 API 返回
  `RTDBD_EMBED_RESULT_NOT_READY`，`wakeup` 对空/错误句柄返回 `ERR_ARG`，对 prepared/已停止
  句柄返回 `ERR_STATE`。
- **两阶段生命周期（issue #44）**：`prepare` 成功进入 prepared 状态（`poll/health/dump_stats`
  返回 `ERR_STATE`，数据面只读与目录 scan/validate/register 可用，dispatch 写返回
  `RTDBD_EMBED_RESULT_NOT_READY`）；`start_prepared` 成功进入 running 并失效 prepared。
  失败路径清理并保留既有旧段（本次新建段删除）；句柄需重新 `prepare`。`destroy` 在
  prepared 状态对既有旧段按 `keep_shm=true` 保段，对新段清理。
- `indurtdb_h_detach(indurtdb_t *h)` 是 v2 公共 API（见 `03-C-API参考手册`），v1
  `indurtdb_detach()` 委托之；公开 API 计数为 118 = 62 + 56。

### 4.4 两阶段生命周期（prepare → 目录校验/注册 → start_prepared）

状态机：`idle → prepared → running → stopped`（失败清理回 idle/不可用句柄）。

1. **`rtdbd_embed_prepare(cfg, &rt)`**：完成配置/YAML 顶层键（容量/分区/`sync:`）/policy/peers/
   容量校验，打开或创建共享内存段并恢复 epoch sidecar；**不**绑定 UDS/VSOA、不启动
   connector/sync、不加载 YAML `points:`/delta、不分配连接池与唤醒管道，进入 **prepared**。
   prepared 状态允许 `catalog_scan/validate/register` 与只读数据面（read/list/get_meta/
   find_by_name）；`poll/health/dump_stats/wakeup` 返回 `ERR_STATE`，dispatch 写返回
   `RTDBD_EMBED_RESULT_NOT_READY`。
2. **目录校验/注册**：宿主可先 `catalog_scan` 枚举旧段全部命名点，再用
   `catalog_validate` 与期望目录全量比对；确认后调用 `catalog_register` 批量注册新点。
3. **`rtdbd_embed_start_prepared(rt)`**：才执行 YAML `points:` 加载、delta 回放/启用、
   配置校验与自检，随后启动 UDS/VSOA 前端、连接池、定时器与 wakeup 管道，进入 **running**。
   失败路径清理并保留既有旧段（本次新建段删除），句柄不可继续使用。
4. `rtdbd_embed_start(cfg, &rt)` 等价于 `prepare + start_prepared`，保持 #43 调用兼容。

顺序与边界：
- **owner/attach/detach 顺序**：`prepare` 内部经 `indurtdb_h_open` 竞争/接管 owner；保段
  `stop(rt, true)` 走 `indurtdb_h_detach` 并置段头 `DETACHED`，旧 runtime 释放后新
  runtime/句柄再 attach；同一实例禁止并发 attach/接管。
- **宿主只读查询句柄**：宿主可另用 `indurtdb_h_open()` 以同进程非 owner 身份 attach 同实例
  做只读查询（close 不 unlink）；该句柄**仅限只读**，写必须统一走 `rtdbd_embed_dispatch_write`，
  否则会绕过 policy/epoch/change sink/写权威。attach 时 `max_points` 须与本运行时一致、
  `max_subscribers` 须为 `RTDBD_MAX_CLIENTS=128`（否则返回 `INDURTDB_ERR_ARG`）。
- **与 YAML/delta 的边界**：YAML `points:` 与 delta 在 `start_prepared` 才施加，所以 prepare
  后的 `catalog_scan/validate` 看到的是启动前原始旧段；宿主使用程序化目录时不应在 YAML
  `points:` 中声明同 ID 点。旧段 `max_points` 与 `max_subscribers`（嵌入固定
  `RTDBD_MAX_CLIENTS=128`）均必须与本次配置完全一致：不一致时核心 `indurtdb_h_open`
  拒绝 attach（issue #31 缺陷 B/#44 P2-2 fail-closed），`prepare` 返回
  `RTDBD_EMBED_ERR_SHM` 并保留旧段。
- **prepared 状态销毁**：`rtdbd_embed_destroy(rt)` 对既有旧段按 `keep_shm=true` 保段，
  对新创建段执行清理；`rtdbd_embed_stop(rt, keep_shm)` 也可用于 prepared 状态。
- **v3.13 新增 API 状态面**：`rtdbd_embed_set_meta`、`rtdbd_embed_local_init_write`、
  `rtdbd_embed_catalog_append` 在 prepared 与 running 均可调用（`data_read_ready`），
  已停止句柄返回 `NOT_READY`（`catalog_append` 对显式 stopped 句柄返回 `STATE`）。

---

## 5. 线程/重入契约

1. **单进程单 runtime**：运行时沿用模块进程级单例（epoch/peers/defer/stats/snapshot_apply/
   connector 等）。同一进程同一时刻只允许一个活动 runtime；重复 `start` 返回
   `RTDBD_EMBED_ERR_STATE`。`stop` 后可在同进程再次 `start`（模块状态显式复位）。
2. **单线程串行、内部主循环零锁**：`prepare` / `start_prepared` / `start` / `poll` /
   `stop` / `destroy` / `health` / `dump_stats`、所有数据面/目录 API 及所有回调必须在同一
   线程调用，或由宿主用互斥量串行到该 runtime 线程。禁止两个线程并发调用 runtime API。
   **唯一例外**：`rtdbd_embed_wakeup(rt)` 线程安全，可由任意线程调用；内部仅以轻量锁保护
   self-pipe 写端与 stop/destroy 的 fd 生命周期（主循环仍零锁）。
3. **回调同步执行**：
   - `log_fn(ctx, level, msg)`：在调用 `poll`/`start`/`start_prepared` 的线程同步执行；
   - `change_fn(ctx, ev)`：在写成功（dispatch 提交后）与同步快照 apply 每点成功后同步执行；
   - 回调内**禁止**再次调用任何 `rtdbd_embed_*` API（包括 `poll`/`health`/`stop`/`wakeup`）；
     需要异步处理请投递到宿主自己的队列。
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

### 6.2 变更通知 sink（`change_fn`，ABI v2）

事件结构 `rtdbd_embed_change_t`（72B；前 32B 保持 #43 布局，尾部追加 v2 字段）：

```c
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  quality;
    uint8_t  reserved[2];
    uint64_t value_bits;     /* 数值类型位模式；STRING 时为 0 */
    uint64_t timestamp_ns;   /* 入库时刻墙钟 */
    uint64_t source_ts_ns;   /* 采集时刻（归一化后可非 0） */
    /* ---- ABI v2 追加 ---- */
    char     value_str[32];  /* STRING 值（NUL 结尾，≤31B）；非 string 清零 */
    uint8_t  source;         /* RTDBD_EMBED_CHANGE_SRC_DISPATCH=0 / SYNC_APPLY=1 */
    uint8_t  value_len;      /* STRING 字节长度（0..31） */
    uint8_t  reserved2[6];
} rtdbd_embed_change_t;
```

触发时机：
- dispatch 写成功（UDS/VSOA/宿主 `rtdbd_embed_dispatch_write` 提交后）：**每次成功写入一条**，
  `source=RTDBD_EMBED_CHANGE_SRC_DISPATCH`；
- 同步快照 apply（`rtdbd_snapshot_apply`）：**每个实际写入点一条**，
  `source=RTDBD_EMBED_CHANGE_SRC_SYNC_APPLY`；
- 不触发：鉴权/只读/参数拒绝、写失败、LWW 跳过点、陈旧快照整组拒绝、未注册点整组拒绝；
- STRING 值经 `value_str`/`value_len` 提供；全局单 sink 不按点分配回调槽，覆盖 262144 点规模；
- 回调载荷为提交后读回的点位快照（只读拷贝），回调内不得重入 runtime；
- ABI v2 追加字段保持前 32B 偏移兼容；使用方应以 `RTDBD_EMBED_ABI_VERSION` 门禁。

### 6.3 `source_ts_ns == 0` 归一化

- 默认关闭：沿用既有契约，`source_ts_ns` 原样为 0。
- `cfg.normalize_source_ts_ns = true`（CLI：`--normalize-source-ts`）：dispatch 写入口在
  `source_ts_ns == 0` 时填入当前 `CLOCK_REALTIME`；`rtdbd_dispatch_notify` 对 0 请求时间戳
  回落取库内落值，保证通知与读回一致。
- 同步 apply 的 LWW 比较时间戳**不**归一化（保持对端原始采集时刻语义）。

---

## 7. 宿主数据面 API（issue #44）

所有数据面/目录 API 遵循 §5 单线程串行契约（`wakeup` 例外）；返回 `int` 结果码见 §4.2。

### 7.1 dispatch 写：`rtdbd_embed_dispatch_write`

```c
typedef struct {
    uint32_t point_id;
    uint8_t  type;          /* RTDBD_TYPE_*（0..6，含 STRING） */
    uint8_t  reserved[3];
    uint64_t value_bits;    /* 数值类型位模式（与 indurtdb_point_t.value 一致） */
    char     value_str[32]; /* STRING 值（≤31B + NUL） */
    uint64_t source_ts_ns;  /* 采集时刻；0 且 normalize_source_ts_ns=true 时归一化 */
    uint32_t uid;           /* policy 主体 uid */
    uint32_t partition;     /* 请求/连接级分区（policy 与白名单） */
} rtdbd_embed_write_req_t;             /* 64B */

typedef struct {
    uint32_t point_id;
    uint16_t status;        /* rtdbd_embed_result_t */
    uint16_t reserved;
    uint64_t effective_source_ts_ns; /* 实际落库采集时刻（成功时；失败为 0） */
    uint64_t timestamp_ns;           /* 入库墙钟时刻（成功时） */
    uint8_t  type;                   /* 实际点位类型（成功时） */
    uint8_t  quality;                /* 实际质量（含量程位，成功时） */
    uint8_t  reserved2[6];
} rtdbd_embed_write_resp_t;            /* 32B */

int rtdbd_embed_dispatch_write(rtdbd_runtime_t *rt,
                               const rtdbd_embed_write_req_t *reqs,
                               size_t count,
                               rtdbd_embed_write_resp_t *out);
```

语义：
- 仅 running 可用；单点/批量 `1..1024` 且 `≤cfg.max_batch`。顶层返回 `OK` 表示批次已处理，
  逐项结果看 `out[i].status`；顶层参数/状态错误返回 `INVALID_ARG/NOT_READY` 等。
- 逐项与 UDS/VSOA `/point/write` 等价：`uid + partition` 走 `irt_policy_allows` 与分区白名单
  （deny-by-default，不绕过）；读 meta 计算 EURange 量程位；成功推进 epoch；成功出口触发
  `change_fn`；数值类型成功写还会像 UDS/VSOA 一样向已订阅的 UDS/VSOA 会话投递 NOTIFY
  （共享 RBE 门控；线缆 NOTIFY 无 `value_str`，STRING 写仅经 `change_fn` 通知）。
  宿主进程内调用方受信任：`uid/partition` 由宿主提供，策略只约束经本 API 的调用，
  不等同于进程内安全隔离；VSOA 通知不记录 S4 写延迟样本（无对应 VSOA 写 t0）。
- 额外校验：点位必须已注册（否则 `UNREGISTERED`；越界 `NOT_FOUND`）；请求 `type` 必须与
  已注册点类型一致（否则 `TYPE_MISMATCH`）；只读点返回 `READ_ONLY`；STRING 必须 NUL 结尾且
  ≤31B（否则 `STRING_TOO_LONG`）；内部写冲突/失败返回 `BUSY/INTERNAL`。
- `cfg.normalize_source_ts_ns=true` 且 `source_ts_ns==0` 时以 `CLOCK_REALTIME` 归一化，并在
  `effective_source_ts_ns` 回传实际值；默认关闭保持 0。
- **LWW 说明**：与既有 UDS/VSOA 写入口一致，dispatch 写按提交顺序生效并推进 epoch，不做
  `source_ts_ns` 旧值拒绝；点级 LWW 比较仅存在于同步快照 apply 侧。
- 批量逐项提交、部分失败不回滚；失败项不推进 epoch、不触发 `change_fn`、不计 `n_writes`。
- 回调内禁止重入任何 `rtdbd_embed_*` API。

#### 7.1.1 带基础质量的宿主写：`rtdbd_embed_dispatch_write_ex`（ABI v3）

```c
typedef struct {
    rtdbd_embed_write_req_t base;   /* 64B，与既有 dispatch_write 请求一致 */
    uint8_t  base_quality;          /* 基础质量码 GOOD(0)..CONFIG_ERROR(10)，不含量程位 */
    uint8_t  reserved[7];           /* 必须为 0 */
} rtdbd_embed_write_req_ex_t;       /* 72B */

int rtdbd_embed_dispatch_write_ex(rtdbd_runtime_t *rt,
                                  const rtdbd_embed_write_req_ex_t *reqs,
                                  size_t count,
                                  rtdbd_embed_write_resp_t *out);
```

- 语义与 `rtdbd_embed_dispatch_write` 等价（policy/分区/EURange/epoch/change_fn/NOTIFY/
  逐项错误），每次写按 `INDURTDB_QUALITY_MAKE(base_quality, lim)` 合成最终质量：`lim`
  由点位元数据 `INDURTDB_META_FLAG_EUR` 与 `eur_min/eur_max` 计算（低于下限 `LIMIT_LOW`、
  高于上限 `LIMIT_HIGH`、区间内 `LIMIT_NONE`）。
- 逐项校验：`base_quality > INDURTDB_QUALITY_CONFIG_ERROR(10)` 或 `reserved` 任一字节非 0
  → 该项返回 `RTDBD_EMBED_RESULT_INVALID_ARG`，不写该点、不推进 epoch、不触发通知，其余
  项继续；成功项在 `rtdbd_embed_write_resp_t.quality` 回传合成后的质量。
- 旧 `rtdbd_embed_dispatch_write` 行为不变：等价于 `base_quality=GOOD(0)`，结构体 64B 不变。

### 7.2 读取 / 列表 / 元数据 / 查名

```c
int rtdbd_embed_read(rtdbd_runtime_t *rt, uint32_t point_id,
                     rtdbd_get_resp_t *out);
int rtdbd_embed_batch_read(rtdbd_runtime_t *rt, const uint32_t *point_ids,
                           size_t count, rtdbd_get_resp_t *out,
                           uint16_t *out_status);
int rtdbd_embed_list(rtdbd_runtime_t *rt, uint32_t partition, uint32_t offset,
                     rtdbd_point_info_t *out, size_t cap,
                     size_t *out_count, uint32_t *next_offset);
int rtdbd_embed_get_meta(rtdbd_runtime_t *rt, uint32_t point_id,
                         rtdbd_meta_payload_t *out);
int rtdbd_embed_set_meta(rtdbd_runtime_t *rt, uint32_t point_id,
                         const rtdbd_meta_payload_t *meta); /* v3.13 / ABI v3 */
int rtdbd_embed_local_init_write(rtdbd_runtime_t *rt,
                                 const rtdbd_embed_write_req_ex_t *reqs,
                                 size_t count,
                                 rtdbd_embed_write_resp_t *out); /* v3.13 / ABI v3 */
int rtdbd_embed_find_by_name(rtdbd_runtime_t *rt, uint32_t partition,
                             const char *name, uint32_t *out_point_id);
```

- `read`/`batch_read`：复用 GET 语义，`rtdbd_get_resp_t`（64B）覆盖 7 类型（STRING 在
  `value_str[32]`）；越界或未注册返回 `NOT_FOUND`。批量上限 `1..1024` 且 `≤cfg.max_batch`，
  顶层 `OK` + 逐项 `out_status`，失败项 `out[i]` 清零。
- `list`：按 ID 升序从 `offset` 扫描，`cap` 必须 >0；返回条数与 `next_offset`（无更多时为
  `RTDBD_EMBED_CURSOR_END`）。分区白名单语义同 UDS LIST：非法具体分区返回 OK+空；
  `RTDBD_PARTITION_ALL` 不过滤。
- `get_meta`：返回 32B `rtdbd_meta_payload_t`；未注册/越界返回 `NOT_FOUND`。
- `set_meta`（v3.13）：prepared/running 可调；先校验 `flags` 仅含
  `INDURTDB_META_FLAG_EUR/DEADBAND/DEADBAND_PCT/TIMEOUT` 且 `reserved[4..7] == 0`
  （否则 `INVALID_ARG`），点位须已注册（否则 `NOT_FOUND`）；写入 eur_min/eur_max/deadband/
  flags 供后续 `dispatch_write_ex` 合成量程位。
- `local_init_write`（v3.13）：prepared/running 可调；逐项校验已注册点、类型匹配、string
  ≤31B、`base_quality ≤ 10` 与 `reserved == 0`；成功直接落共享内存，**不归一化 0 时间戳、
  不推进 epoch、不触发 change sink、不发线缆 NOTIFY**，量程位恒 0（`quality =
  MAKE(base_quality, 0)`），响应 `effective_source_ts_ns` 回传请求 `source_ts_ns`、
  `timestamp_ns` 为入库墙钟。用于启动初值/本地初始化，不参与集群同步语义。
- `find_by_name`：按 `(partition, name)` 查 ID；分区白名单拒绝按 `NOT_FOUND`；空名/长度 ≥64
  返回 `INVALID_ARG`。
- `read/list/get_meta/set_meta/local_init_write/find_by_name` 在 prepared 与 running 均可
  调用；`NOT_READY` 表示运行时尚未 prepare/已停止。

### 7.3 程序化点表与预启动旧段目录校验

```c
typedef struct {
    char     name[64];    /* NUL 结尾，1..63 字节 */
    uint32_t point_id;
    uint32_t partition;
    uint8_t  type;        /* RTDBD_TYPE_* */
    uint8_t  access;      /* INDURTDB_ACCESS_READ_ONLY / READ_WRITE */
    uint8_t  reserved[2];
} rtdbd_embed_point_def_t;              /* 76B */

typedef struct {
    uint8_t kind;         /* MISSING=1 / EXTRA=2 / MISMATCH=3 */
    uint8_t fields;       /* MISMATCH 字段掩码：NAME/TYPE/ACCESS/PARTITION */
    uint8_t reserved[2];
    rtdbd_embed_point_def_t actual;   /* 旧段点（MISSING 时零值） */
    rtdbd_embed_point_def_t expected; /* 期望点（EXTRA 时零值） */
} rtdbd_embed_catalog_diff_t;           /* 156B */
```

- **`rtdbd_embed_catalog_scan`**：按 `point_id` 升序分页枚举旧段全部命名点（含额外/残留/
  不同分区），`cap>0`，`next_offset=RTDBD_EMBED_CURSOR_END` 表示结束；prepared/running 可调。
- **`rtdbd_embed_catalog_validate`**：先校验期望目录（规则同 register，失败返回
  `INVALID_ARG/DENIED/DUPLICATE` 且 `out_diff_count=0`），再与旧段全量比对：按 ID 对齐，
  旧段多出→`EXTRA`、旧段缺失（期望存在）→`MISSING`、同 ID 字段差异→`MISMATCH`（`fields` 位掩码
  `RTDBD_EMBED_DIFF_F_NAME/TYPE/ACCESS/PARTITION`）。差异总数写入 `out_diff_count`；
  最多写 `diffs_cap` 条，总数超过时返回 `BUFFER_TOO_SMALL`（前 `diffs_cap` 条已写），
  `diffs=NULL, diffs_cap=0` 可用于仅查询总数。
- **`rtdbd_embed_catalog_register`**（仅 prepared）：整批预校验 name/type/access/id/容量/
  分区白名单、批内 ID 与同分区重名唯一、**ID 连续性**（排序后无空洞，允许任意起点，如
  1..N 或 0..N-1）、与旧段已有槽位/(partition,name) 不冲突；全部通过后才逐点创建，
  落库阶段意外失败则逆序回滚本批已创建点。任一失败**零副作用**（不创建任何点、不改旧段）。
  `count==0` 返回 OK；running 返回 `STATE`，未就绪返回 `NOT_READY`。
- **`rtdbd_embed_catalog_append`（v3.13，运行期纯追加）**：
  ```c
  int rtdbd_embed_catalog_append(rtdbd_runtime_t *rt,
                                 const rtdbd_embed_point_def_t *defs,
                                 size_t count);
  ```
  prepared/running 可调（stopped 返回 `STATE`，未就绪 `NOT_READY`）；`count == 0` 返回 OK。
  定义校验规则同 `catalog_register`；追加 ID 必须从「当前已注册最大 ID + 1」起连续
  （否则 `INVALID_ARG`），容量不足 `FULL`，重名/重 ID `DUPLICATE`；全部通过后先预检空槽/
  名称冲突再逐点创建（失败逆序回滚），失败零副作用。**仅支持纯追加**：删除、改类型/权限、
  重排 ID 仍须停服清段重建（旧段 fail-closed 由 `catalog_validate` 的 EXTRA/MISMATCH 拦截）。
- **保段重启校验流程**：
  1. `prepare`（attach 旧段）→ `catalog_scan`/`catalog_validate` 与期望目录对比；
  2. 有额外/残留/字段差异时宿主决定拒绝启动或提示重建；可继续 `catalog_register` 补缺失点；
  3. `start_prepared` 进入 running；如失败保留旧段供排查。
- 目录校验的临时索引在调用内用有界 malloc 建立（`validate` 约 `4*max_points` +
  名称哈希表，262144 点约数 MB，调用结束释放，不驻留）；不改变核心库零堆不变式。

### 7.4 跨线程唤醒：`rtdbd_embed_wakeup`

- `rtdbd_embed_wakeup(rt)` 可在任意线程调用，向 runtime 的非阻塞 self-pipe 写一个字节，
  立即打断阻塞在 `rtdbd_embed_poll()` 的 runtime 线程；多次唤醒允许合并（管道满返回 OK）。
- 仅 running 有效：空/错误句柄返回 `ERR_ARG`，prepared/已停止句柄返回 `ERR_STATE`。
- 与 stop/destroy 的竞态：内部轻量锁串行化写端与 close；`stop` 返回后再调用只会得到
  `ERR_STATE`，不会写入已关闭/复用 fd。`stop/destroy` 本身须在 runtime 线程调用（宿主应先
  停止其它线程的 wakeup 调用再 destroy）。回调内仍禁止调用 `wakeup`。
- `poll(timeout_ms)` 在无唤醒时仍按原超时阻塞（`<0` 默认 500ms/5ms，`>=0` 指定毫秒）。

### 7.5 版本与能力内省

```c
#define RTDBD_EMBED_ABI_VERSION 3u
uint64_t rtdbd_embed_capabilities(const rtdbd_runtime_t *rt);
```

- `RTDBD_EMBED_ABI_VERSION`：1 为 #43 初始公共头；2 为 #44（change 结构后缀扩展 + 数据面/
  目录 API）；3 为 v3.13（新增 `rtdbd_embed_write_req_ex_t` 72B 与
  `dispatch_write_ex`/`set_meta`/`local_init_write`/`catalog_append`，既有结构尺寸/偏移
  不变）。结构体尺寸由头内静态断言锁死（change 72B / write req 64B / write req ex 72B /
  resp 32B / point_def 76B / catalog_diff 156B）。
- `RTDBD_EMBED_CAP_*`：`UDS`、`VSOA`、`VSOA_ADMIN`、`VSOA_PEER`、`NORMALIZE_TS`、`STRING`、
  `READ`、`BATCH_READ`、`LIST`、`META`、`FIND_BY_NAME`、`DISPATCH_WRITE`、`CATALOG`、
  `WAKEUP`、`CHANGE_SOURCE`。`rtdbd_embed_capabilities(NULL)`（或运行句柄）返回编译期能力
  矩阵：UDS/normalize/string/read/list/dispatch/catalog/wakeup 恒置位；VSOA 相关位仅
  `INDURTDB_ENABLE_VSOA=ON` 构建置位；前端是否启用仍由 `cfg.enable_*` 控制。宿主可在
  `prepare` 前做编译期 fail-closed，并按 cfg 判断实际启用的前端。

### 7.6 完整宿主示例（Modbus/VSOA 直调 + 目录校验 + 唤醒）

```c
#include <rtdbd/rtdbd_embed.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static uint64_t g_changes = 0;
static void on_change(void *ctx, const rtdbd_embed_change_t *ev)
{
    (void)ctx;
    g_changes++;
    if (ev->type == RTDBD_TYPE_STRING)
        fprintf(stderr, "change id=%u str=%s src=%u\n",
                ev->point_id, ev->value_str, ev->source);
}

static rtdbd_embed_point_def_t def(const char *name, uint32_t id,
                                   uint8_t type, uint8_t access)
{
    rtdbd_embed_point_def_t d = {0};
    snprintf(d.name, sizeof(d.name), "%s", name);
    d.point_id = id; d.type = type; d.access = access; d.partition = 0;
    return d;
}

int main(void)
{
    rtdbd_embed_cfg_t cfg;
    rtdbd_embed_cfg_init(&cfg);
    cfg.instance = "vplc";
    cfg.socket_path = "/run/indurtdb/vplc.sock"; /* 可 enable_uds=false */
    cfg.policy_path = "/etc/indurtdb/policy.txt";
    cfg.max_points = 262144u;
    cfg.normalize_source_ts_ns = true;
    cfg.change_fn = on_change;

    rtdbd_runtime_t *rt = NULL;
    int rc = rtdbd_embed_prepare(&cfg, &rt);
    if (rc != RTDBD_EMBED_OK) return rc;

    /* 1) 枚举/比对旧段（保段重启）；全新段为空 */
    rtdbd_embed_point_def_t page[1024];
    size_t n = 0, old_points = 0; uint32_t off = 0;
    for (;;) {
        if (rtdbd_embed_catalog_scan(rt, off, page, 1024, &n, &off)
            != RTDBD_EMBED_RESULT_OK) break;
        old_points += n;
        if (off == RTDBD_EMBED_CURSOR_END) break;
    }

    /* 期望目录（示例：2 点；实际由宿主配置生成） */
    rtdbd_embed_point_def_t want[2] = {
        def("mb/40001", 0, RTDBD_TYPE_DOUBLE, 3),
        def("rt/svc/status", 1, RTDBD_TYPE_STRING, 3),
    };
    rtdbd_embed_catalog_diff_t diffs[8]; size_t ndiff = 0;
    rc = rtdbd_embed_catalog_validate(rt, want, 2, diffs, 8, &ndiff);
    if (rc == RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL || ndiff > 0) {
        /* 宿主策略：记录差异 → 拒绝启动或重建段；已有旧段时按差异决定是否补注册 */
    }
    /* 全新段注册（失败零副作用）；旧段目录一致时跳过 */
    if (old_points == 0 &&
        rtdbd_embed_catalog_register(rt, want, 2) != RTDBD_EMBED_RESULT_OK) {
        rtdbd_embed_destroy(rt); return -1;
    }

    rc = rtdbd_embed_start_prepared(rt);
    if (rc != RTDBD_EMBED_OK) { rtdbd_embed_destroy(rt); return rc; }

    /* 2) 宿主业务线程：本示例在 runtime 线程直接调用数据面 API；跨线程须由宿主队列
     *    串行化后由 runtime 线程消费，需要立即驱动下一轮 I/O 时可 wakeup。 */
    rtdbd_embed_write_req_t w = {0};
    w.point_id = 0; w.type = RTDBD_TYPE_DOUBLE; w.uid = 1000; w.partition = 0;
    double v = 23.5; memcpy(&w.value_bits, &v, sizeof(v));
    rtdbd_embed_write_resp_t wr;
    if (rtdbd_embed_dispatch_write(rt, &w, 1, &wr) == RTDBD_EMBED_RESULT_OK &&
        wr.status == RTDBD_EMBED_RESULT_OK) {
        rtdbd_embed_wakeup(rt); /* 示例：需要立即驱动下一轮 I/O 时 */
    }

    /* 示例 STRING 写 + 读回 */
    rtdbd_embed_write_req_t ws = {0};
    ws.point_id = 1; ws.type = RTDBD_TYPE_STRING; ws.uid = 1000;
    snprintf(ws.value_str, sizeof(ws.value_str), "RUN");
    if (rtdbd_embed_dispatch_write(rt, &ws, 1, &wr) == RTDBD_EMBED_RESULT_OK &&
        wr.status == RTDBD_EMBED_RESULT_OK) {
        rtdbd_get_resp_t rd;
        rtdbd_embed_read(rt, 1, &rd); /* rd.value_str == "RUN" */
    }

    for (int i = 0; i < 100; ++i) {
        rc = rtdbd_embed_poll(rt, 50);
        if (rc != RTDBD_EMBED_OK) break;
    }
    rtdbd_embed_stop(rt, true); /* 保段，下次 prepare 可校验旧段 */
    rtdbd_embed_destroy(rt);
    return 0;
}
```

> 说明：示例展示“全新段注册 / 旧段已有目录”两条路径；实际宿主应以
> `catalog_validate` 的差异结果决定是否调用 `catalog_register`（对已存在的同 ID 点调用
> register 会返回 `DUPLICATE` 并零副作用）。

---

## 8. 资源预算与部署约束

以下为 Release x86_64 实测（2026-12-19，默认构建与 VSOA 构建）：

| 项 | OFF 构建（无 VSOA） | ON 构建（`INDURTDB_ENABLE_VSOA=ON`） |
|---|---|---|
| `rtdbd`/嵌入库 BSS | 约 0.95 MiB（`size` 实测 998,400B） | 约 67.3 MiB（70,543,968B；其中 `vsoa_adapter` ~34.9MB、`vsoa_connector` ~34.6MB 静态表） |
| 共享内存段 | 由配置点位容量决定；262,144 点实测约 46.1 MB（46,139,520B，含点位/索引/元数据/订阅槽） | 同左 |
| 线程 | 运行时不创建线程；由宿主单线程驱动 `poll` | 同左；libvsoa 后端行为由 SDK 决定，本库按单线程 pump |
| fd | 1 个 UDS listen + 最多 `max_clients` 个连接（默认上限 128）+ 2 个 wakeup self-pipe fd + 端口/统计文件句柄（临时关闭） | 另加 admin/peer VSOA 监听 socket、connector 到每个 peer 的 client socket + SDK 内部 fd |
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
- `destroy` 后不得复用旧句柄指针（`g_rt_obj` 为静态单例地址）；句柄内 `uid/partition`
  由宿主进程提供，策略只约束经本 API 的调用，不等同于进程内安全隔离；
- 回调内可能更新宿主订阅队列，但不得重入 runtime API；日志/变更回调应保持短小、非阻塞；
- issue #44 目录校验/注册的临时堆内存仅在调用期间存在：262144 点校验约数 MB 级别，
  262144 点批量注册/校验 + 全量写入实测在 Release x86_64 约 0.35s（`test_embed_runtime`
  规模用例）；SylixOS 交叉编译应与既有目标一致验证，真机耗时需现场测量；
- 运行时不创建线程；`wakeup` 仅写 self-pipe，不引入后台线程。

---

## 9. 兼容性与排障

- **UDS 协议兼容**：协议主版本仍 3；`PING/HEALTH/WRITE/GET/LIST/FIND_BY_NAME/GET_META/BATCH_READ/
  BATCH_WRITE/CAPS/GET_PEERS/GET_LOG/AUDIT_DUMP` 等与独立进程一致；`RTDBD_OP_HEALTH` 只读免鉴权。
- **鉴权**：沿用 `policy.c` 的 `<uid>:<partition|*>:<min_id>:<max_id>` 与 deny-by-default；
  写权限依据 UDS `SO_PEERCRED` 或 VSOA 握手身份，无热加载。
- **已有配置行为**：配置解析行为与 CLI 一致，YAML `rtdbd:` 容量可被 cfg 显式字段覆盖；
  `--instance` 字符集 `[A-Za-z0-9_-]`；未知 `rtdbd:` 键与未知 `sync:` 键 fail-fast（错误行号）。
- **STRING 与同步边界（issue #44）**：STRING（≤31B）仅在 embed 数据面写/读/change 事件开放；
  UDS/VSOA 写协议保持 8B 数值语义不变。同步**全量快照**已可携带完整 `indurtdb_point_t`
  （含 string），但同步 **delta** 记录仍仅有 `value_bits`，string 变化不经 delta 通道传播，
  依赖全量快照或宿主侧另行同步。
- **LWW/写语义**：dispatch 写入口（UDS/VSOA/宿主）按提交顺序生效并推进 epoch；点级
  `source_timestamp_ns` LWW 跳过仅存在于同步快照 apply；宿主不应假设 dispatch 写拒绝旧
  `source_ts_ns`。
- **宿主数据面兼容**：`rtdbd_embed_change_t` 从 32B 扩展为 72B（前 32B 偏移不变），
  `RTDBD_EMBED_ABI_VERSION=2`；`rtdbd_embed_dispatch_write` 数值写额外触发 UDS/VSOA 订阅
  NOTIFY（与写入口共用 RBE 门控），STRING 写因线缆 NOTIFY 无 `value_str` 只触发 `change_fn`。
  v3.13（ABI v3）保持上述结构尺寸/偏移与旧 API 行为不变，仅追加 `rtdbd_embed_write_req_ex_t`
  与新函数；旧 ABI v2 消费者可继续使用既有接口。
- **同步选源同构门槛（v3.13）**：集群选源按候选 `struct_hash` 与本机 struct_hash 比对，
  不一致的候选不参与选源并计入 `struct_mismatch_dropped`；全部候选不同构时选源返回 false
  （上层不拉取，不制造伪胜者）。同步 tick 在该计数变化时写 WARN 日志（含剔除数/候选数/
  是否选中），`rtdbd_select_source_json` 输出 `struct_mismatch_dropped` 字段供诊断。
  异构点表节点需清段/统一目录后再加入集群。
- **目录/保段约束**：旧段 `max_points` 与 `max_subscribers` 必须与本次配置完全一致；
  不一致时 attach 被 fail-closed 拒绝（`prepare` 返回 `RTDBD_EMBED_ERR_SHM` 且保留旧段，
  同时规避 issue #31 缺陷 B 的按小尺寸 mmap 越界风险）。
  `prepare` 不加载 YAML `points:`/delta，`start_prepared` 才加载；宿主使用程序化点表时
  不要在 YAML `points:` 声明同 ID 点。
- **同步规模与摘要（issue #31）**：`/sync/hello` 摘要与旧 `/sync/snapshot` 分页覆盖当前
  `max_points` 内全部已注册命名点（不再截断 512）；`/sync/snapshot/full` 单轮应用上限为
  512 页 × 512 点 = 262,144 点，超过该容量的部署需分域或限制点表规模。
- **常见失败**：
  - `RTDBD_EMBED_ERR_CONFIG`：检查 YAML 行号、policy 行号、peers 文件（含自地址/格式错误）、
    `sync:` 不支持键或 `sync.enabled=true` 在 OFF 构建；
  - `RTDBD_EMBED_ERR_ARG`：空实例、非法 max_points/socket、显式无效 `sync_self_addr`、无效 `vsoa_bind`、OFF 构建请求 VSOA；
  - YAML 中的 `sync.self_addr` 非法按 `RTDBD_EMBED_ERR_CONFIG`（退出码 2）处理，使 supervisor 停止 respawn。
  - `RTDBD_EMBED_ERR_SHM`：共享内存打开失败或已有段容量/版本不匹配；
  - `RTDBD_EMBED_ERR_SELFCHECK`：段头 magic/version/CRC 校验失败；
  - 数据面 `NOT_READY`：未 prepare/已停止，或 prepared 状态调用 dispatch 写；
    `STATE`：already prepared/running 重复调用或 running 状态调用 catalog_register；
    `UNREGISTERED`：id 在容量内但未注册；`TYPE_MISMATCH`：请求类型与注册类型不一致；
    `STRING_TOO_LONG`：string 无 NUL 或 >31B；`DENIED`：policy/分区白名单拒绝。
- 未验证边界：SylixOS aarch64/arm32（VSOA=ON，`lib/sylixos/aarch64` 与 `lib/sylixos/arm`）
  交叉编译 `rtdbd_embed` 与 `rtdbd` 已在本变更验证零警告；**真机运行**、`wakeup` 线程行为
  与 262144 点规模耗时未在本环境实机测量，需现场验证；
  ON 构建同进程多 VSOA server（admin+peer+第三 server）共存已有 spike 证据，但属于 SDK 行为验证
  范围，宿主升级 libvsoa 后需复测。

---

## 10. 共享宿主库 `rtdbd_host`（v3.13）

`rtdbd_host` 是位于 `rtdbd_embed` 之上的产品无关 C++17 宿主库（静态库，
别名 `InduRTDB::rtdbd_host`，公开链接 `InduRTDB::rtdbd_embed`；头文件安装到
`<install-prefix>/include/rtdbd_host/`，纳入 `InduRTDBTargets` 导出）。它把
「点模型 + 运行时端口 + 专用 runtime 线程封装 + 契约替身」抽成两产品线共用内核，
宿主（datahub / node-server 等）只需实现自己的协议前端与业务适配。

| 公共头 | 内容 |
|---|---|
| `<rtdbd_host/point_model.h>` | `PointType`（数值与 `INDURTDB_TYPE_*` 静态锁定：Bool=0/Int32=1/Double=2/String=3/Int64=4/UInt32=5/Float=6）、`PointAccess`（ReadOnly=1/ReadWrite=3）、`PointValue`、`PointMeta`（eur_min/eur_max/deadband/flags/timeout_ms）、`PointDef`（含 `has_meta`/`has_initial`/`initial_quality`）、`ValidatePointValue`、`IsValidPointName` |
| `<rtdbd_host/change_sink.h>` | `ChangeOrigin`（kDispatch/kSyncApply/kTimeoutQuality）、`ChangeEvent`（point/value/quality/effective_ts_ns/origin/changed）、`ChangeSink` |
| `<rtdbd_host/runtime.h>` | `StopMode`（kPreserve/kDestroy）、`RuntimeCapabilities`、`RuntimeConfig`、响应类型（`ReadItemResult`/`ReadResponse`/`WriteItem`（含 `base_quality`）/`WriteItemResult`（含 `quality`）/`WriteResponse`/`ListRequest`/`ListResponse`/`PointInfo`）、错误码常量（0/40001/40101/40301/40401/40901/42901/50001）与抽象端口 `Runtime` |
| `<rtdbd_host/fake_runtime.h>` | `FakeRuntime`：纯内存契约替身（能力全开、生命周期日志、`SetReady`/`SetStorageDown` 注入） |
| `<rtdbd_host/embedded_runtime.h>` | `RuntimeOptions`、`EmbeddedRuntime`：基于 `rtdbd_embed` 的真实实现 |

### 10.1 端口语义

- `Prepare(config, catalog, &error)` 校验并建立目录/存储；`Start(&error)` 仅 Prepare 成功后
  允许；`IsReady()` 为 false 时 Read/Write/WriteLocalInit/List 整批返回请求级 40901 且无
  `results`/`points`；`Stop(mode, &error)` 幂等。宿主目录点名全局唯一（按 name 寻址，
  不区分 partition 同名点）。
- `Read` 逐项返回 `value/quality/ts_ns`（`ts_ns` 口径：`source_ts_ns` 非 0 取之，否则入库
  `timestamp_ns`）；点名非法 40001、未注册 40401。
- `Write` 最终值语义：逐项校验点名/存在/可写/类型与值（`ValidatePointValue`）/时间戳非负/
  `base_quality ≤ 10`；单批 `source_ts_ns==0` 共享同一墙钟归一化时刻；逐项回传 effective
  `source_ts_ns` 与最终 `quality`（含 EURange 量程位）。部分失败不回滚。
- `WriteLocalInit`：本地初始化写，校验同上但不归一化 0 时间戳、不触发变更通知、量程位恒 0；
  用于启动初值和本地初始化（不参与集群同步）。
- `List`：按点名字节序升序 + prefix 过滤 + cursor 严格大于续页 + limit 缺省 256/上限 1024。
- `AppendCatalog(defs, &error)`：纯追加点表目录（ID 从当前最大 +1 连续）；与 `EmbeddedRuntime`
  的冻结目录映射同步更新。定义在追加前完整校验（点名/类型/权限/元数据语义/初值与只读
  冲突等），非法定义不改目录；若极端内部故障导致追加后初值写失败，错误文本会注明目录可能
  已包含追加点。
- `SetChangeSink(sink)`：不持有所有权；回调在 runtime 线程同步执行，仅值或质量变化时通知；
  失败写不通知；回调内重入公共 API 返回 50001（生命周期返回 false）；`Stop` 清空 sink 并
  join 后无回调。

### 10.2 `EmbeddedRuntime`

- 构造 `EmbeddedRuntime(RuntimeOptions options = {})`；`RuntimeOptions` 含
  `enable_uds`（默认 true）、`enable_vsoa_admin`/`enable_vsoa_peer`（默认 false）、
  `normalize_source_ts_ns`（默认 true）、`write_uid`/`write_partition`。与 `RuntimeConfig`
  同名字段合并规则：构造期 options 非默认值时覆盖 config，否则采用 config 值。
- 专用 runtime 线程串行执行全部 `rtdbd_embed_*` 调用（任务队列 + `rtdbd_embed_wakeup`，
  poll 50ms）；公共方法任意线程可调；`Stop` 在 runtime 线程执行并 join。
- `Prepare`：入口先做完整预检（点名/类型/权限；元数据镜像 `indurtdb_validate_point_meta`
  语义：EUR 有限且 `min < max`、deadband ≥ 0、百分比 ≤ 100、`TIMEOUT` 位与 `timeout_ms > 0`
  一致；`initial_quality ≤ 10` 且初值类型/值合法；只读点带 `has_initial` 直接拒绝）→
  `rtdbd_embed_prepare` → 旧段为空时全量 `catalog_register`；旧段非空时 `catalog_validate`
  取回**全量**差异（不设 4096 上限，支持大规模纯追加保段重启）：MISSING 按 ID 连续分组
  `catalog_register` 增量补齐（记为新建点，保留旧点值），EXTRA/MISMATCH fail-closed 返回
  false 且不改旧段；`has_meta` 的点调用 `rtdbd_embed_set_meta`（`timeout_ms` 小端写入
  `reserved[0..3]`），既有旧段点先应用元数据（失败回滚旧元数据）再注册 MISSING 点，避免
  set_meta 失败时旧段已被写入新点。
- `Start`：`rtdbd_embed_start_prepared` → 仅对本次新建点且 `has_initial` 的点调用
  `rtdbd_embed_local_init_write` 应用初值（`source_ts_ns=0` 不归一化、不触发变更通知），
  `Stop(kPreserve)` 后同目录重启的旧点值不会被初值覆盖；初值失败时新建段（旧段无命名点）
  以 `stop(false)` 清理、既有旧段保留并复位本地状态。
- `Write` 映射 `rtdbd_embed_dispatch_write_ex`（`base_quality` 与 EURange 量程位合成）；
  `WriteLocalInit` 映射 `rtdbd_embed_local_init_write`；`AppendCatalog` 映射
  `rtdbd_embed_catalog_append` 并更新目录映射（运行期追加前已完成元数据/初值/只读校验，
  running 状态对带初值新点立即本地初始化，prepared 阶段追加则延到 Start 按新建点处理）。
- `Stop(kPreserve)` 使用 `keep_shm=true`，`Stop(kDestroy)` 使用 `keep_shm=false`；
  `Capabilities()` 由 `rtdbd_embed_capabilities(NULL)` 映射，不虚报能力位。
- 错误码映射沿用数据面业务码域：NOT_FOUND/UNREGISTERED→40401；INVALID_ARG/DENIED/
  READ_ONLY/TYPE_MISMATCH/STRING_TOO_LONG/DUPLICATE 等→40001；BUSY/INTERNAL/STATE/FULL→50001；
  NOT_READY 提升为请求级 40901。

### 10.3 `FakeRuntime` 与消费方式

- `FakeRuntime` 为纯内存契约替身，`Capabilities()` 全开；支持 `SetReady(bool)`、
  `SetStorageDown(bool)`、`LifecycleLog()`、`PreparedConfig()`、`PreparedCatalog()`、
  `PointCount()` 等测试观测接口；语义与端口对齐（生命周期、读写/分页、40901、0 时间戳
  单批归一化、只读/类型/质量校验、变更回调锁外触发、本地初始化不通知、初值应用）。
- 消费：

```cmake
find_package(InduRTDB REQUIRED)
target_link_libraries(app PRIVATE InduRTDB::rtdbd_host)
```

```cpp
#include <rtdbd_host/embedded_runtime.h>

rtdbd::host::RuntimeConfig cfg;
cfg.instance_name = "my_host";
cfg.socket_path = "/tmp/my_host.sock";
cfg.policy_file = "/etc/indurtdb/policy.txt";
rtdbd::host::EmbeddedRuntime rt;
std::string err;
if (!rt.Prepare(cfg, catalog, &err)) { /* 记录 err */ }
if (!rt.Start(&err)) { /* 记录 err */ }
```
