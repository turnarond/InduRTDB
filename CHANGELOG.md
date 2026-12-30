# Changelog

All notable changes to InduRTDB.

---

## [3.13.0] — 2026-12-30「共享宿主库 rtdbd_host 与 rtdbd_embed ABI v3」（含 issue #35/#36/#34/#38/#42/#44/#31 未发布变更）

### Added（v3.13 — 共享宿主库 rtdbd_host 与 rtdbd_embed ABI v3）

- **`rtdbd_embed` 公共头 ABI v3（`RTDBD_EMBED_ABI_VERSION=3`）**：新增
  `rtdbd_embed_write_req_ex_t`（72B，64B 请求 + `base_quality` + 7B 保留）与
  `rtdbd_embed_dispatch_write_ex`：按 `INDURTDB_QUALITY_MAKE(base_quality, lim)` 合成
  基础质量（0..10）与 EURange 量程位，非法基础码/非 0 保留逐项 `INVALID_ARG` 且不写其余
  项继续；旧 `rtdbd_embed_dispatch_write` 保持 64B/GOOD 行为不变。新增
  `rtdbd_embed_set_meta`（flags 白名单 + 已注册点校验）、`rtdbd_embed_local_init_write`
  （prepared/running 可调；不归一化 0 时间戳、不推进 epoch、不触发 change sink/NOTIFY，
  量程位恒 0）、`rtdbd_embed_catalog_append`（prepared/running 运行期纯追加：ID 从当前
  最大 +1 连续、失败零副作用、失败逆序回滚）。既有结构尺寸/偏移/UDS/VSOA 协议/SHM 布局
  均不变。
- **选源同构拒收**：`rtdbd_select_source_ex` 新增同构门槛——候选 `struct_hash` 与本机
  struct_hash 不一致者不参与选源并计入 `struct_mismatch_dropped`，全部不一致返回 false
  （上层不拉取）；旧 `rtdbd_select_source` 行为不变；rtdbd 同步 tick 计算本机
  struct_hash（流式 `rtdbd_digest_*`）并启用校验。
- **`rtdbd_host` 共享宿主库**：新增产品无关 C++17 静态库目标 `rtdbd_host`
  （`InduRTDB::rtdbd_host`，公开链接 `InduRTDB::rtdbd_embed`，安装并纳入
  `InduRTDBTargets` 导出）与公共头 `<rtdbd_host/point_model.h|change_sink.h|runtime.h|fake_runtime.h|embedded_runtime.h>`：
  点模型（类型/权限数值与 InduRTDB 宏静态锁定）、Runtime 端口与业务码域、
  `EmbeddedRuntime`（专用 runtime 线程串行 `rtdbd_embed_*`、旧段目录协调、元数据/启动初值、
  质量写/本地初始化/运行期目录追加、变更通知抑制与回调重入拒绝、`Stop(kPreserve)` 保段）、
  `FakeRuntime` 纯内存契约替身。
- **测试**：新增 `tests/host/test_host_point_model.cpp`、
  `tests/host/test_host_embedded_runtime.cpp`（质量/元数据/初值/追加/变更抑制/保段重启/
  回调重入/元数据与只读初值预检/大规模纯追加/目录失配/就绪与分页/能力位）、
  `tests/host/test_host_fake_runtime.cpp`（FakeRuntime 生命周期/40901/质量/归一化/变更/
  分页/追加初值）、`tests/host/test_host_consumer_link.cpp`（仅公共头链接
  `InduRTDB::rtdbd_host`）；`test_embed_runtime` 增 `DispatchWriteExCarriesBaseQualityAnd
  RejectsBadCode`、`SetMetaAndLocalInitWriteDoNotEmitChangeOrNormalizeTs`、
  `CatalogAppendWhileRunningAndRejectsGaps`、`DispatchWriteExInvalidItemDoesNotPolluteOthers`、
  `LocalInitWriteRejectsInvalidItemsWithNoSideEffects`、
  `CatalogAppendReturnsFullWhenCapacityExhaustedAndStoppedIsState`；`test_c_select_source` 增
  `SelectSource.StructHashMismatchCandidatesAreDropped`、`StructHashMismatchReportedInJson`；
  `catalog_append` 容量满返回 `FULL`；独立复核 6 项 Important 修复闭环（见变更卡与
  `docs/03-设计文档/reviews/v3.13.0-rtdbd_host与ABI-v3-独立复核.md`）。

### Added
- **rtdbd_embed 宿主数据面 API（issue #44，ABI v2）**：公共头新增
  `rtdbd_embed_prepare/start_prepared` 两阶段生命周期（`start` 保持兼容）、
  `rtdbd_embed_dispatch_write`（单点/批量 ≤1024，7 类型含 STRING ≤31B、uid+partition
  policy/分区白名单、EURange/epoch/change sink、逐项细分结果与 effective source_ts，
  数值写同步向 UDS/VSOA 订阅者发 NOTIFY）、`rtdbd_embed_read/batch_read/list/get_meta/
  find_by_name`、`rtdbd_embed_catalog_scan/validate/register`（旧段全量枚举/差异比对、
  重名/类型/权限/容量/分区/ID 连续性预校验与零副作用注册）、跨线程 `rtdbd_embed_wakeup`
  （self-pipe + 轻量锁保护 stop 竞态）、`RTDBD_EMBED_ABI_VERSION=2`/`RTDBD_EMBED_CAP_*`/
  `rtdbd_embed_capabilities()`；`rtdbd_embed_change_t` 尾部追加 `value_str[32]/source/
  value_len`（72B，前 32B 偏移不变），区分 dispatch 与 sync apply 来源。不改核心
  `indurtdb.h` API 计数（仍 118）、UDS/VSOA 协议与共享内存布局/段版本。
- **rtdbd 可嵌入运行时（issue #42，两种形态并存）**：拆出静态库目标 `rtdbd_embed`
  （别名 `InduRTDB::rtdbd_embed`，安装并纳入 `InduRTDBTargets` 导出）与公共头
  `<rtdbd/rtdbd_embed.h>`；`rtdbd` 可执行退化为薄 CLI（参数解析/supervisor/信号/退出码映射），
  行为与协议零回归。嵌入 API：`rtdbd_embed_cfg_init/start/poll/stop(keep_shm)/destroy/health/
  dump_stats/strerror`，结构化返回码对齐退出码语义（配置 2/SHM 3/自检 4），单进程单 runtime、
  单线程串行零锁、不安装进程信号（发送用 `MSG_NOSIGNAL`）。
- **语义与回调**：`normalize_source_ts_ns`（CLI `--normalize-source-ts`）将写入口
  `source_ts_ns==0` 归一化为墙钟；`change_fn` 在 dispatch 写成功与快照 apply 成功点逐点回调
  （载荷 point_id/type/quality/value_bits/timestamp/source_ts；鉴权拒绝/LWW 跳过/失败不触发）；
  `log_fn` 接管 logbuf 与模块级诊断输出（全局 sink），不污染宿主 stdout/stderr。
- **`sync:` YAML 段解析**：`rtdbd_conf.c` 支持 `node_id/self_addr/peers_file/enabled` 子集
  （CLI/embed 显式字段优先）；未支持键（`listen`/`service_ids` 等）fail-fast 报行号；OFF 构建
  `enabled: true` 配置错误，ON 构建可在未显式给 VSOA 开关时启用同步前端。
- **保段 API**：公开 v2 API `indurtdb_h_detach()`（API 计数 118 = 62 + 56；计划目标 119=62+57），
  owner detach 置 `IRT_HDR_FLAG_DETACHED` 并清零 owner_pid，下一次 attach 重新接管；v1
  `indurtdb_detach()` 委托之；`rtdbd_embed_stop(rt, true)` 与启动失败路径使用 detach 保段。
- **内嵌资源/缺陷**：`rtdbd_vsoa_adapter_destroy()` 释放 session/subtab（issue #42 W1 泄漏）；
  单线程请求路径大缓冲（原 40KB/6KB/3KB 栈帧）改静态复用，降低嵌入线程栈占用；文档新增
  `docs/05-SDK手册/06-rtdbd嵌入式运行时指南.md`（API、线程契约、资源预算实测）。

### Tests
- **issue #44 宿主数据面/目录/唤醒/规模（`test_embed_runtime`）**：prepare/prepared 状态、
  catalog 注册/分页扫描/差异校验/失败零副作用/保段重启、dispatch 写 7 类型（含 string
  31B/空串/超长/类型错/只读/未注册/越界/策略拒绝/批量部分失败）、read/batch_read/list/
  get_meta/find_by_name、change 事件 string/source/value_len、UDS 订阅通知、wakeup 打断
  长 poll 与 stop 后错误、prepared destroy 保段、ABI/结构/能力位、262144 点规模注册+
  校验+全量批量写+事件计数；`test_c_snapshot_apply` 增 string + sync apply 来源断言。
- 新增 `tests/integration/test_embed_runtime.cpp`（UDS PING/HEALTH/LIST/GET/WRITE/BATCH_READ/
  BATCH_WRITE、鉴权拒绝无 change、normalize、keep_shm 重启、连续 8 轮 start/stop fd 泄漏断言、
  log/enable_uds + stdout/stderr 静默断言、SIGPIPE/信号处置、sync YAML 覆盖/非法 self_addr/
  不支持键/`enabled` OFF 拒绝；ON 追加 VSOA admin+peer 嵌入启停/端口文件清理/fd 与非法
  `vsoa_bind` 拒绝）；ASan/LSan/UBSan 下离线 13/13 通过（含 LSan 泄漏检测），ON 15 用例。
- `test_rtdbd_config` 增 supervisor 非法 `--sync-self-addr`/YAML `sync.self_addr` 回归
  （修复前 RED：5s 超时无限 respawn；修复后 20ms 退出码 1/2）；`test_c_api_v2` 增 fork 子进程
  detach 不改父段头与 non-owner detach；`test_c_snapshot_apply` 增陈旧/未注册整组拒绝不发 sink；
  `test_c_logbuf` 增任意对齐字节缓冲导出用例（3/3）。
- 新增 `tests/unit/test_c_logbuf.cpp`（实例/全局 sink）、`tests/unit/test_c_rtdbd_conf.cpp`
  （sync 段 6 用例）；`test_c_snapshot_apply` 增 change sink 成功/LWW 跳过/部分失败用例；
  `test_rtdbd_config` 增 CLI `--normalize-source-ts` 默认/开启与 sync fail-fast 用例；
  `test_c_api_v2` 增 `indurtdb_h_detach` 保段用例；`scripts/verify_consume.sh` 增
  `find_package` 消费 `InduRTDB::rtdbd_embed` 回归。

### Fixed
- **UDS BATCH_READ/BATCH_WRITE 非对齐线缆缓冲（issue #42 测试中 UBSan 暴露）**：`count(4B)`
  后紧跟含 `uint64` 的项结构，旧实现直接强转成对齐指针访问（对齐架构/UB 风险）。改为
  逐项 `memcpy` 到对齐局部变量再处理，线缆字节布局与响应顺序不变。
- **issue #44 合入前评审整改**：`rtdbd_embed_poll` 在 ON 构建仅对 VSOA fd 段做就绪收集，
  排除后追加的 wakeup fd（避免 `fd >= FD_SETSIZE` 时越界访问 `fd_set`）；`prepare/start`
  失败时保留既有旧段但清理本次新建段；`rtdbd_dispatch_write_ex` 失败时同步写回
  `out_res->status`；修正 `rtdbd_embed_stop/read` 注释、指南 `MISSING` 语义与完整示例头文件。
- **SylixOS 交叉编译 CLI 可移植性（issue #44 验证暴露的 #42 遗留）**：`rtdbd_main.c` 补
  `<sys/socket.h>`（SylixOS 下 `AF_INET/inet_pton` 需要），并把 supervisor 相关变量/
  `g_cli_logbuf` 在非 Linux 平台下正确收口，消除 `-Werror` 未使用变量/函数错误；
  SylixOS aarch64 与 arm32（VSOA=ON）交叉编译 `rtdbd_embed`/`rtdbd` 零警告通过。
- **attach 容量一致性 fail-closed（issue #31 缺陷 B / #44 复核整改）**：`irt_shm_init` attach
  既有段时要求请求 `max_points` 与 `max_subscribers` 均与段头记录严格相等，不一致返回
  `IRT_SHM_ERR_ARG` 并保留旧段；`indurtdb_h_open` 对应返回 `INDURTDB_ERR_ARG`。
  `irt_index_bind` 桶数改以段头 `max_points` 为单一真源；避免按小尺寸 mmap 却按段头偏移访问
  索引（越界/静默隐藏旧点）。
- **同步摘要/旧快照全量覆盖（issue #31 缺陷 A）**：`rtdbd_digest` 新增流式增量上下文 API
  （`init/update/finalize`，与批量 `compute` 结果逐字节一致）；`/sync/hello` 的
  `struct_hash/value_digest/n_points` 改为流式遍历当前容量内全部已注册命名点（不再截断
  512）；旧分页端点 `/sync/snapshot` 复用命名点 id 缓存按全部命名点分页（≤512 点/页，
  `total_pages` 全量计算）；`/sync/delta` 扫描上限同口径回退。`/sync/snapshot/full` 的
  262,144 点应用上限保持不变。
- **issue #42 独立评审整改（P1/P2）**：`indurtdb_h_detach()` 增加 fork/owner_pid 保护
  （子进程/非 owner 不改写存活父进程段头）；`--sync-self-addr` 在 supervisor 分支前校验，
  YAML `sync.self_addr` 非法按配置错误(2)处理，避免 worker 无限 respawn；嵌入 `vsoa_bind`
  非法提前返回 `ERR_ARG`；VSOA `/session/rebind` 的 40KB 订阅 ID 缓冲改为静态复用；
  `dispatch_list_snapshot`/`dispatch_log_snapshot` 改为对齐局部写回/`irt_logbuf_dump_bytes`
  逐条 memcpy，消除非对齐强转 UB；`verify_consume.sh` 增强断言并补充 ON VSOA 嵌入、stdout/stderr
  静默、非 owner/fork detach、陈旧/未注册快照不发 sink 等测试。
- **rtdbd 全量快照 >10 万点（m580cn/1.9.9 前置）**：`/sync/snapshot/full` 源端改为 page 0 建命名点 id 缓存、按页只读（去 100k 静态点阵）；入站 apply 页数/总点数上限 200 页/102,400 → **512 页/262,144**，`g_pull_*` 按总点数（34.6MB）重组；页契约不变。
- **全量快照拉取期间源端写导致整次拉取重置（issue #36/I-1）**：`/sync/snapshot/full`
  响应改为 page 0 钉住本次拉取 epoch、后续页回放该值（per-cli `pull_epoch_pin`，
  断链清零）。源端拉取期间的本地写仍推进 current，但同组页 epoch 不再变化，接收端
  `(epoch,total_pages,node_id)` 判据不再把拉取重置回 page 0；完成后的 applied epoch
  可能落后源端 current，下一轮 refresh 因 `winner>current` 再拉（保留更新窗口）。
- **大表全量拉取偶发启动停滞（issue #38）**：① 通用 hello 在连接存活但回调丢失时
  按周期重发（否则 `hello_ok` 永久为 0，永不发 sync hello/无候选）；② 拉取页进度
  停滞看门狗（5s 无任一页发送/响应 → 丢弃本次拉取状态，并**断开该 peer 连接**由
  retry 重建，覆盖“is_connect 仍真但响应不再返回”的半死连接）；③ 越界页空响应
  （窗口预取 page≥total）忽略，不再触发接收端按坏帧整次重置；④ 拉取在途窗口
  32→1 页——512 点/页≈65KB SAR，32 页≈2MB 突发会使 VSOA client 连接周期性重置
  （真机 430 页复现：hello/拉取状态反复清零、永不完成）；窗口 2/4 仍有偶发长恢复，
  **窗口=1 在 126/128 连续重启 3/3 稳定（430 页约 45s）**。

### Changed
- **点级 LWW（issue #34）**：`rtdbd_snapshot_apply` 按 `source_timestamp_ns` 逐点比较，
  入站更旧的值跳过（保留本地较新值）、相等/更新则应用；跳过不计失败。存在跳过时在
  `advance_to(snapshot_epoch)` 后再 `next()` 推高本机 epoch，触发对端（epoch 胜者）
  回拉本地较新值，避免 epoch 判据下单侧永久分叉。`applied` 为实际写入点数，新增
  `rtdbd_snapshot_apply_last_skipped()` 观测跳过数。**多写部署须保证节点时钟同步**
  （LWW 正确性依赖 `source_timestamp_ns` 可比）。

### Tests
- **大表覆盖（#35）**：219,980 点源端分页（page 0/195/429/越界）与 430 页 apply 乱序重组；126/128 ARMv7 真机 219,980 点全量拉取/应用、高站号（id=200000）写触发、双机 RSS 约 80MB、点数一致（静默源；叠加 #38 恢复机制后连续重启 3/3 收敛，约 45s）。
- 新增 `test_c_sync_pull_pin`（12 用例：page 0 钉住/后续页回放/重拉重钉/中途页退化/
  NULL 退化 + 停滞看门狗 4 + 越界空页 3）；真机大表复测见 issue #36/#38。
- 新增 `test_c_snapshot_apply` LWW 用例（旧值跳过+推高 epoch / 新值应用 / 相等应用 /
  并发不同点双方保留）；真机复测见 issue #34。

---

## [3.12.1] — 2026-12-04「正式版（发布门归零）」

> **正式版**：B 段 P3/P6/P7/P8/P9/P10/P11 七项均按现场机器证据置 `measured` 并经独立签；`release_gate.py --conditions` FAIL=0、`check_all.sh` ALL GREEN、OFF ctest 80/80、API 117。正式 tag `v3.12.1`，已合入 `main`/`release/v3.12`。历史边界版 `v3.12.1-fence` / `v3.12.0-fence` 不删除、不移动。生产支持口径仍按长稳验收另行确定，本版不宣称生产支持。

### Added
- **S2b 跨机同步 connector**：rtdbd 产品内 VSOA client connector（peers-file 解析/跨机 bind 拒 0.0.0.0/双 server 端口隔离、fd/input 分流）、入站四段 apply（header 56B+ids 252B / points 8064B<8192B）、多页重组（8 页×63 点、TTL/重复页拒）、主动 `/sync/hello` + `peer_state[]`；P7 `deny_non_loopback` 真取（0x82=130，4/4 字段齐）与独立复验签。
- **P10/P11 真值路径（逻辑层 + host 仿真）**：逻辑选源 `(epoch,node_id)` + 候选合并 + sync_tick + `/sync/snapshot/full` 拉全量 + 文件证据；双源反恒真取证工具（`s5_forensics p10`）；agent 不伪造、字段不全保持 unavailable。
- **S5e rtdbd 内部快照应用**：cluster 内部 apply（point_ids 映射/真失败路径/陈旧拒绝）+ epoch 栅门真接线 3 处受控 view（hello/delta/候选集）；原子性仅同步受控 view，不宣称全局原子。
- **收敛链修复**：本地写推进 epoch → connector 出站 URL 版本前缀修复 → epoch 分离 `known_max`/`current`（hello 只观察、apply 才发布）+ `rtdbd_pull_decide` 纯判据（变异测试证伪）。host 两节点收敛仿真验证完整链，秒级可证伪、替代真机拔线。
- **发布门豁免字段机器判据**：权威字段全 7 项 + `unavailable_exempt` 白名单机检 + 二签强制（拒"白名单+自签"假绿），16 项 self-test 全绿。

### Known limits
- 发布门已归零，但**生产支持口径**仍需按长稳与现场运行验收另行确定；本版只宣告正式版本与 B 段真值闭环，不宣称生产支持。
- P3 现场取证为隔离两节点 `.123→.124` 的完整单轮 100k 链，不等同于 6 台同时 100k 压力证据；报告已留痕。
- 历史 `unavailable_exempt` 机制保留为工程能力，但本版七项 measured 未依赖豁免。

### Release state
- VERSION / CMake / `indurtdb.h` / README / CHANGELOG 均为 3.12.1；正式 tag `v3.12.1`；已合入 `main`/`release/v3.12`；发布门 FAIL=0。红线：lib API 117、UDS opcode、共享内存 ABI/POD 未改；`v3.12.1-fence` / `v3.12.0-fence` 不移动。

---

## [3.12.0] — 2026-11-26「功能边界版（fence）」

> **边界版**：以当前已实现功能为边界发布；**不是生产可用版**。发布门仍 FAIL 7（B 段 P3/P6/P9/P10/P11 pending），对外口径维持"未验证、不支持生产部署"。tag `v3.12.0-fence`（非 `v3.12.0`），不合 main。

### Added
- **S1–S4 同步语义地基**：进程级全局 epoch + 确定性 digest（FNV-1a-64）；`/sync/hello|snapshot|delta|wait` 四个专有 VSOA URL + delta 扫描游标水位 + WAIT 延迟动作异步回包；逻辑选源（归一化 `(epoch,node_id)`、有界去重、P10 字段隔离）；VSOA NOTIFY 延迟旁路环 + `/stats/notify` 只读 URL。
- **S5/S5b/S5c/S5d 现场取证**：6 板 SylixOS ARM64 取证工具链（`s5_forensics` + `s5_capture` 纯函数 + 来源标注 JSON + 三模式 f2/f3a/f4）、body 捕获、四类 client、F4 主机侧两态比对、digest 现场重算、P7/P8 缺失字段补齐；6 板现场证据齐全（24+8+12 份 JSON 全核验）。
- **生产发布阶段一门禁**：`release_gate.py` 的 `ir_snapshot` 改为现场 `ctest -N` + 结构化快照并集精确比对；9 个冻结名 ctest 注册。

### Changed
- README 权威表/交付说明 §1.2：集群/跨节点同步按 13 号 D1 移入本库边界（rtdbd 内自持、v3.12 主特性）；主备切换/选主不做；node-server 直连 SHM 写入不参与同步。

### Not included / Known limits
- **P3 完整 T3**（100k 点全量性能）、**P6 延迟动作队列**（生产计数出口）、**P9 推送定向**（RBE 生产计数）、**P10 分区收敛**（跨节点同步链/注入工具）、**P11 重启语义**（`machine_restart_pull_full` 产品语义不足）——均保持 pending/unavailable，不伪造。
- `deny_non_loopback`、`join_triggers_full`、F3a 两字段、P10 全场：产品语义不足、不可得。
- F4 digest 为**空表弱证据**（`weak:empty-set`），不宣称数据收敛。

### Release state
- VERSION 3.12.0；tag `v3.12.0-fence`；发布门 FAIL 7（未放行）；对外平台口径"未验证、不支持生产部署"；未合 main。签名链见 `docs/08-验证记录/v3.12-现场取证签名链.md`（用户本人自签实测项）。

---

## [3.11.0] — 2026-10-22「单连接 1 万订阅与批量 I/O」

协议主版本升到 **3**，共享内存段版本仍为 **3**，`indurtdb_point_t` 仍为 **128 B**，
公开 C API 计数保持 **117**。目标：单连接 10,000 订阅、128 连接、批量读写与可观测扩容。

### Added
- **`BATCH_READ`（19）/ `BATCH_WRITE`（20）**：单请求最多 **1024** 点，逐项返回
  `point_id + status + payload`；允许重复 id，部分失败不回滚；请求/响应大小有硬上限，
  `count==0`、超限或长度不匹配直接 `BAD_REQUEST`。批量请求/响应分别计入
  `n_batch_read_reqs` / `n_batch_write_reqs`。
- **`CAPS`（21）**：返回 `proto_version/max_clients/initial_clients/max_subs_per_conn/
  initial_subs_per_conn/max_batch/flags/reserved`；成功后本连接 `caps_negotiated=true`。
- **`SNAPSHOT_DONE`（22）**：10k `SET_SUBS` 快照流完成后发送，带实际快照帧数与
  `COMPLETE` 标志；**仅对发送过 `CAPS` 的连接发送**，旧客户端不受影响。
- **10k 流式快照**：`SET_SUBS` 上限从 1024 提到 **10000**，先 `qsort` + 相邻去重，
  再每轮最多 64 帧推进；快照帧在 `reserved[1]` 置 `NOTIFY_F_SNAPSHOT`。出站队列
  仍为 1024 帧，其中 **767 快照 + 256 实时 + 1 控制**；快照/控制帧不丢，实时帧按
  `notify_drop_live` 规则淘汰。
- **动态订阅表**：`rtdbd_subtab_t` 由固定 1024 槽改为按需扩容（初始 2048，最大
  32768，50% 负载增长）；扩容失败保留旧表并返回 `NO_MEM`。
- **连接池 128 / 预创建 32**：新增 `--max-clients`、`--initial-clients`、
  `--initial-subs`、`--max-batch`，并支持 `rtdbd:` YAML 段；CLI 覆盖 YAML，
  容量非法启动即退出码 **2**。`--max-points` / `--instance` 仍只能 CLI。
- **扩容统计**：`conn_alloc_fail`、`subs_alloc_fail`、`notify_drop_live`、
  `notify_drop_snapshot` 进入 `rtdbd_stats_t` 与 SIGUSR1 dump；`OP_HEALTH` 线格式
  仍为 72 B，未改公开 ABI。
- **Python 客户端/监控台**：`probe_caps()` 协商上限，`NotifyListener` 识别快照标记
  与 `SNAPSHOT_DONE`，新增 `batch_read()` / `batch_write()`；旧服务端探测失败后
  重连并回退 1024、禁用批量。监控台订阅切片改用协商值。
- **规模矩阵**：新增 `scripts/run_scale_matrix.py`（2k/20k/200k/500k/1M × 1/5/10 Hz，
  JSON/CSV + 原始日志）；`run_station_load.sh` 改为 `--max-subs 10000`。

### Changed
- `--max-subs` 默认值与范围改为 **1..10000**（默认 10000）；段内订阅槽位仍固定
  `RTDBD_MAX_CLIENTS=128`，不随该参数变化。
- 出站队列槽从 32 B `rtdbd_notify_t` 改为 40 B 通用帧，以同时排队 NOTIFY 与控制帧；
  主循环按 `POLLOUT`/`POLLIN` 门控，支持 `MSG_DONTWAIT` 部分发送与 `outq_sent` 续发。
- `write_one` 抽出单点写路径；单点 `OP_WRITE` 仍保持“响应先、通知后”，批量写为
  “通知先入队、响应直接写出”。

### Upgrade Notes
- **段兼容**：v3.10 / v3.11 段版本均为 3、`max_subscribers` 均为 128，可原地升级；
  v3.9.x 及更早的 32 槽旧段仍需按 v3.10 升级步骤删除后重建。
- **旧客户端 + 新 rtdbd**：≤1024 订阅、单点 GET/WRITE、NOTIFY 均可用；未发
  `CAPS` 不会收到 `SNAPSHOT_DONE`，可忽略 `reserved[1]` 快照位。
- **新客户端 + 旧 rtdbd**：`CAPS` 被拒绝/断连后重连，回退 `max_subs=1024`、禁用
  批量与新帧；不要依赖 `NOT_IMPLEMENTED`。
- 回退方式：显式 `--max-subs 1024 --max-clients 128 --max-batch 1024`，旧监控台/客户端
  无需改动。

---

## [3.10.0] — 2026-10-21「单站规模化：批量订阅、质量推送与分页监控」

单站目标：**20,000 点位 × 1 Hz × 50 客户端 × 每客户端 500 订阅**。协议主版本仍为 2，
共享内存段版本仍为 3，点位布局与 128B 大小不变；但 rtdbd 的段内订阅者槽位固定为
`RTDBD_MAX_CLIENTS=128`，**旧版本创建的段（`max_subscribers=32`）不能直接 attach**。

### Added
- **`SET_SUBS`（opcode 18）批量整组订阅**：payload 为 `u32 count + u32 ids[count]`，
  单次最多 1024 点；先全量校验（存在性、分区、策略、数量），通过后一次性替换订阅集；
  失败保持旧订阅不变。成功后软清空该连接出站队列（**不计 `notify_drop`**），
  按 id 升序推送当前点位快照，便于首屏一次收齐。
- **NOTIFY 携带质量**：快照与广播帧的 `reserved[0]` 写入 `quality`，字符串点快照
  `value_bits=0`；前端不再伪造 Good。
- **点位超时**：rtdbd 新增 `--timeout-ms` 全局默认，点位 YAML 新增 `timeout_ms`
  覆盖（优先级：点位 `timeout_ms` > `--timeout-ms` > 0=不启用）；1 Hz 扫描，
  仅在 Good→TIMEOUT 跃迁时推送一次，写路径恢复 Good；单次扫描最多 50,000 点。
- **监控台服务端分页**：`GET /api/points` 支持 `partition/offset/limit/q/type/access`，
  返回 `{points,total,offset,limit,has_more}`；无分页参数时保持旧数组响应。
- **每 WS 独立订阅**：每个 WebSocket 一个 `NotifyListener`（最多 32 个连接），
  两个页面互不覆盖订阅；连接建立时先订阅前 32 点，前端随后用 `set_subs` 整组替换。
- **前端按页订阅**：默认 50 点/页，翻页/过滤只订阅当前页（≤500 点）；质量列显示
  Good / Bad / Timeout / Uncertain / Comm Failure，字符串点仍按需走 REST。
- **旧服务端降级**：新监控台探测不到 `SET_SUBS` 时自动退回 32 点/页，并用
  `UNSUBSCRIBE` + `SUBSCRIBE` 模拟整组替换；`legacy` 提示条明确告警。
- **负载脚本**：`scripts/run_station_load.py` / `run_station_load.sh`，生成 20k 点配置、
  启动 rtdbd、8 写进程 × 50 读进程 × 500 订阅，输出每客户端帧数、写 ACK P99、
  `notify_drop`、RSS/CPU，并对 `notify_drop == 0` 与断链做硬断言。
  使用进程而非线程：单解释器内 8 写线程 + 50 读线程受 GIL 限制，只能产生约
  1.5k 写/s，会把负载生成器上限误判为 rtdbd 上限。

### Changed
- `--max-subs` 语义从“段内订阅者槽位上限”改为“**每连接**订阅点位上限”，默认
  **1024**，范围 `1..1024`；段内订阅者槽位固定为 128，不再由该参数决定。
- 每连接出站队列由 64 帧扩至 **1024 帧**，连接表上限 128；`notify_drop` 仍表示
  队列满丢最旧、连接关闭未发完、flush 失败和停机排空超时的通知丢弃。
- 监控台默认每页 50 点；2 万点不再一次性经 REST/WS 传输。

### Fixed
- **50 客户端并发建连丢握手**：`rtdbd` 的 `listen()` backlog 原为 8，50 个读客户端
  同时连接时 accept 队列溢出，负载端出现连接失败/零帧。现与连接表容量对齐为
  `RTDBD_MAX_CLIENTS`（128）。

### Upgrade Notes
- 从 v3.9.x 升级：先停 `rtdbd`（正常 SIGTERM 会删除旧段），确认
  `/dev/shm/indurtdb_<instance>` 不存在后再启动 v3.10；若旧段残留，必须手动删除。
- 停机会丢失共享内存中的当前值，启动后由 `--config` 重新加载；运行时 CRUD 点位
  需继续使用 `--delta-file` 持久化。
- 旧监控台连新 rtdbd：逐点 `SUBSCRIBE` 仍可用；新监控台连旧 rtdbd：自动降级
  32 点/页，无 `SET_SUBS` 与批量快照。

---

## [3.9.1] — 2026-10-20「监控台实时链路与时间戳修复」

Web 管理台（`tools/rtdb-monitor`）实测暴露的缺陷修复；无协议、段格式与 API 变更。
结构与 ABI 和 3.9.0 兼容；注意 `timestamp_ns` 的时钟源语义由单调时钟改为墙钟 epoch，
3.9.0 遗留点位在首次写入前仍是旧时钟值。

### Fixed
- **实时推送 2 秒后静默失效**：`NotifyListener` 的 socket 为等待 NOTIFY 设了 2s 超时，
  而 `_loop` 把超时当致命 `OSError` 吞掉，线程在链路空闲 2s 后永久退出——连接仍在、
  前端永远收不到 `update`。现仅在**帧边界**把空闲超时视为「继续等待」，帧内超时仍按断链处理；
  前端在收到 `list` 后显式 `subscribe` 当前清单，覆盖自动重连与新增点位。
- **`GET /api/logs` 返回未初始化栈内存**：`irt_logbuf_emit` 用局部 `msg[116]` 组装日志后
  按整块 `memcpy` 入环形缓冲，NUL 之后的栈残留一并回传（信息泄露 + 界面乱码）。
  现先 `memset` 清零再格式化，NUL 之后恒为 0。
- **点位时间戳被渲染成 40432 年**：`indurtdb_point_t.timestamp_ns` 原取 `CLOCK_MONOTONIC_RAW`，
  对外却按 Unix epoch 毫秒解释。新增 `irt_time_realtime_ns()`（POSIX / SylixOS 两实现），
  点位入库时刻改用墙钟；`check_timeouts` 同步改用同一时钟，心跳/订阅超时仍用单调时钟不受影响。
  前端 `formatTs` 同步按「纳秒 → 毫秒」转换，详情抽屉不再显示 40432 年或 `Invalid Date`。
- **质量列为空**：WS 推送按 HMI DTO 把 `quality` 字符串化（`"0"`），前端用 `"0" === 0` 严格比较恒为
  假，且只识别 Good 一种状态。现统一归一化为数字，并按 `INDURTDB_QUALITY_*` 渲染
  Good / Bad / Timeout / Uncertain / Comm Failure 等标签及量程位（`· Lo` / `· Hi` / `· Const`）。
  NOTIFY 帧不携带质量，实时更新会保留最近一次 REST 读取的质量，不再伪造 Good。
- **错误响应一律返回 200**：新版 FastAPI 不再把 `(body, status)` 元组解释为状态码，而是序列化成 `200` + JSON 数组，导致创建/写入/读取失败的调用在前端看起来「成功」。现统一改为 `JSONResponse(status_code=...)`，恢复 400/401/404 语义。
- **新建点位 ID 从 0 开始**：新建对话框默认值与最小值改为 **1**（自动取下一个空闲 ID），
  REST `POST /api/points` 对 `id < 1` 返回 400；ID 0 仍作为底层合法索引保留给配置/历史点位。

### Added
- 回归用例：监控台 E2E 增加「静默 >2s 后仍收到 update」；C 侧增加 `msg` 尾零断言与
  `irt_time_realtime_ns()` 墙钟合理性断言（沿用既有测试二进制，`ctest` 仍为 **42** 项）。

### Changed
- 版本号四处同步至 **3.9.1**（`VERSION` / CMake `project(VERSION)` / `indurtdb.h` / README+CHANGELOG）。

---

## [3.9.0] — 2026-10-20「点位分区 / 命名空间」

点位获得 `uint32` 分区维度：共享内存段版本升到 3，`name→id` 索引键改为 `partition‖name`，
同名点位可跨分区共存；协议升到 v3，`rtdbd`/`irtcli`/监控台全链路支持分区选择与过滤；
迁移工具扩展到 v1→v3 与 v2→v3。默认分区 0 与 v3.8 语义等价，旧调用零改动。

### Changed
- **段版本 `IRT_SHM_VERSION` 2 → 3（ABI 相关）**：`indurtdb_point_t` 的 `reserved[0:4)` 更名并具名为
  `uint32 partition`，偏移 **120**；`sizeof(indurtdb_point_t)` 仍为 **128**，其余字段偏移逐字节不变
  （`name`@45 / `quality`@41 / `source_timestamp_ns`@112）。v2 段被 v3 库**拒绝挂载**，不静默按新布局解释。
- **索引分区化**：哈希输入改为 `FNV1a32(partition_le32 ‖ name)` 加 2 步尾混，冲突比较同时比对
  `partition` 与 `name[64]`；`irt_index_*` 增加分区参数。分区 0 的注册/查找结果与 v3.8 语义一致。
- **策略格式统一为 4 段** `<uid>:<partition|*>:<min_id>:<max_id>`：`*` 放行全分区，分区限定行生效，
  deny-by-default 不变。旧 **3 段写法 fail-fast（退出码 2）**。
- **协议 v3**：`RTDBD_PROTO_VERSION` 2 → 3；名称域请求体在末尾追加 `partition`（默认分区 0 的线格式
  对读路径逐字节兼容），新增 `RTDBD_OP_SELECT = 17` 与 `RTDBD_PARTITION_ALL` 哨兵；v2 客户端被拒。
- **工具链**：`irtcli` 新增 `--partition N` 与 `select N`（`irtcli_select` / `find_by_name_in` / `list_in`）；
  监控台新增 `GET /api/partitions`、`/api/points?partition=N` 与 `partitions` 视图。

### Added
- **API 分区重载族**（v2 句柄函数 **50 → 55**）：名称域 `_in` 系列 4 个
  （`find_by_name_in` / `create_point_in` / `rename_point_in` / `delete_point_in`）+
  `indurtdb_h_set_partition`。默认值跟随句柄状态（`h_default_partition`），显式形参优先；
  既有无 `_in` 函数保留为委托，`partition==0` 时逐位等价。公开 API 共 **117 个**（v1 **62** + v2 **55**）。
- **迁移工具 v2→v3**（`tools/irt_migrate`）：在保留 v1→v3 的同时新增 v2→v3。目标段 `partition` 强制置 0、
  v2 元数据区（32B/点）逐字节保留、索引按 `partition‖name` 从最终点位字节重建、Header 版本改写为 3
  并重封 CRC32，源版本（v3/未知）受保护拒绝。Python 镜像 `layout.py` 与 C 侧经 `Mirror.PythonLayoutMatches` 对齐。
- `docs/08-验证记录/v3.9-T8-迁移与回退演练.md`：真机 rtdbd 上 v3.8 建 v2 段 → 迁移 → v3.9 挂载实读 →
  v3.8 挂载 v3 段被拒 → 回退重迁的完整证据（`checked=4096`、`crc_ok=true`、`meta_preserved=true`）。
- `tests/integration/test_rtdbd_proto_v3.cpp`、`test_irtcli_cli`、`test_c_mirror` 等分区/协议/镜像用例；
  `docs/08-验证记录/v3.9-T7-分区视图.png` 截图留档。

### Notes
- **性能（x86_64 / Release `-O2`，`run_bench.sh --quick`，2026-10-20）**：P99 全部远优于 10 μs，
  与 v3.8 无显著退化。write_int32 P50 **0.183** / P99 **0.478 μs**；write_double **0.101** / **0.239**；
  read_int32 **0.044** / **0.081**；read_double **0.045** / **0.083**；peek **0.036** / **0.070**；
  read_range P50 **0.231 μs**；write_range P50 **1.400 μs**；mixed_rw ≈ **21.1M op/s**。
  （v3.8 基线 write_int32 P99 0.103 μs，属机器差异。）
- **SylixOS / ARM：未实测**（不阻塞发布），性能结论不外推。
- **分区不是安全隔离边界**：鉴权仍为 uid × id 区间（可选按分区限定），读路径免鉴权不变（评审 Q7）。
- 分区为点位属性，无独立分区表与管理 API；创建后固定，跨分区移动需 `delete` + `create`（Q8/Q9）。
- 迁移前不支持新旧进程混跑；`rtdbd` 正常退出会 `shm_unlink` 段，停机迁移须先备份（见 T8 记录）。

---

## [3.8.0] — 2026-10-08「部署能力补齐 + 文档治理 + 缺陷修复」

### Added
- **`examples/peek_lifetime_example.c`**（U2）：可运行的 `peek()` 单拷贝陷阱复现。
  打印两个 peek 指针的地址证明它们相等，并显示用第一个指针取值拿到的是第二个点位的值；
  同时给出三种正确用法（立即消费 / `read_point` / 批量遍历逐个消费）。
- **`docs/05-SDK手册/05-v1到v2迁移指引.md`**（U5）：面向存量 v1 用户的迁移指引。
  明确「v1 零改动可继续跑」，并讲清 v3.8 唯一需要改代码的地方——错误码语义变化
  （`ERR_BUSY(-5)` / `ERR_READ_ONLY(-6)`）。含两个此前未记录的缺口：
  `detach` 无 v2 对应物；`get_last_error` 是线程局部**全局**而非 per-handle，
  多句柄并发下可能读到别的句柄的错误。
- **`scripts/check_rtdbd_health.py`**（U4）：rtdbd 健康检查与告警基线。消费 UDS 协议
  `RTDBD_OP_HEALTH`（rtdbd 只监听 AF_UNIX，无 HTTP/metrics 端点，故非 Prometheus 抓取），
  输出人可读表格与 node_exporter textfile 格式；`--state` 支持按两次快照求速率，
  这是「notify_drop 持续增长」这类告警唯一可靠的判据。退出码 0 健康 / 1 告警 / 2 无法判定
  ——**2 不等于健康**，监控侧须一并当故障处理。
- **`scripts/verify_deploy.sh`**（U3）：一条命令验证**已安装的部署**。
  18 项检查覆盖平台、库产物、版本一致性、三条消费路径、rtdbd 与诊断工具、
  配置样例，最后实跑 rtdbd 并巡检共享内存段。可检出 `.pc` 的 prefix 与实际
  安装路径不一致、配置点位被静默丢弃、`policy.conf` 有效规则数为 0 等问题。
  与既有脚本分工：那些针对构建树验「代码没问题」，本脚本针对安装树验
  「这台机器的安装没问题」。
- **安装规则补齐**（D4-prime）：`cmake --install` 现安装 `rtdbd`、
  `irtcli`、`irt_diag_harness` 及其头文件；`irtcli` 纳入 CMake export set，
  消费方 `find_package(InduRTDB)` 可直接用 `InduRTDB::irtcli`。
  修复 `irtcli` 的 `INTERFACE_INCLUDE_DIRECTORIES` 含源码树绝对路径导致
  CMake 拒绝导出的问题（改用 `$<BUILD_INTERFACE:>` / `$<INSTALL_INTERFACE:>`）。
- **配置解析器支持 int64 / uint32**（D6）：`irt_config_parse_type()` 补两个分支，
  `indurtdb_h_load_config` 的类型过滤上限由 `INDURTDB_TYPE_STRING` 改为 `INDURTDB_TYPE_FLOAT`。
  此前 YAML 中写 `type: int64` / `uint32` 会被解析为 `0xff` 并**静默丢弃**，
  而 rtdbd 仍以退出码 0 正常启动。
- **`INDURTDB_ERR_READ_ONLY(-6)`**：只读点位拒写的专用错误码（纯追加，向后兼容）。
- 官方配置样例 `config/rtdbd/`（policy.conf / points.yaml / README），
  11 个点位经「rtdbd 启动 → 写段 → 逐点回读」实测验证。
- 部署运维文档 `docs/07-部署运维/`（5 篇：安装配置 / 启动守护 / 监控诊断 / 故障排查升级）。

### Fixed
- **`peek()` 文档表述具误导性**：SDK 手册原写「不要长期持有此指针, 跨写入边界时数据
  可能变化」。实际覆盖是**确定性**的——同线程下一次 `peek()` 必然覆盖，且多个
  peek 指针指向同一块缓冲。已改为准确表述并补可运行复现。
- **CI 从 v3.7 主题A 起全程为红**：API 计数门禁（流水线第一步）期望 47+43=90，
  而 v3.7 主题A/B 新增 API 后实际为 62+50=112，每次 push 都在 10 秒内失败。
  `v3.7.0` 的 tag 正是在 CI 为红的状态下打的。已修正门禁基准与 SDK 手册首段计数，
  并在脚本注释中写明「改动 API 时须同步三处」。
- **写冲突语义文档失真**：U1 的代码改动使 7 处文档（SDK 手册 ×2、产品白皮书、
  用户体验白皮书、LLD、发布检查清单、交付说明）描述过时。已同步当前有效文档；
  属历史快照的 v3.2/v3.3 任务表与 v3.7.0 交付说明保留原样并加版本提示——
  改写它们会伪造历史。
- **写路径错误码与文档契约不符**：`h_write_and_notify` 原样透传 pm 层内部负值，
  而两套编码不一致——内部 -2（写冲突）恰好等于 `ERR_NOT_FOUND`、-3（只读拒写）恰好等于
  `ERR_FULL`。结果 `indurtdb_h_write_*` **从不返回头文件承诺的 `INDURTDB_ERR_BUSY`**，
  且只读拒写被误报为「索引已满」。已新增 `h_translate_write_rc()` 统一对齐。
- **并发写丢写**：`pm_write_impl_q` 遇 seqlock 冲突直接返回、不重试。
  2 线程 × 500 次写同一点位实测丢写率 **~50%**。已加入库内有限重试
  （复用 `IRT_SEQLOCK_MAX_RETRY=3` + `sched_yield`，与 CRUD 路径同一模式），
  丢写率降至 **<2%**；配截止时间重试（4 线程 1000 次写）可达 **零丢失**。
- 配置解析器类型过滤上限用 `INDURTDB_TYPE_STRING`(3) 而非类型集合上限，
  导致 int64(4)/uint32(5)/float(6) 一律被丢弃。
- **`test_c_reliability` 的 `SkippedIsObservable` 断言依赖线程调度概率**：
  `scan_skipped` 仅在超时扫描的 `irt_seqlock_write_begin()` 返回奇数时 +1，
  而 `write_seq` 是整段共用的**单锁**；核数少时 8 个自旋写者自身被调度器
  反复抢占，全局锁空闲比例反而上升、扫描者更易 CAS 成功，计数恒为 0。
  实测同一 commit 在 112 核 25/25 通过、2 核 6/15 失败、4 核 2/10 失败，
  GitHub runner(2~4 核) 失败 —— 表现为 `v3.8.0` 在 main 上 CI 红、
  在 release/3.8 上全绿。已替换为三个**确定性**断言（未初始化安全返回 0 /
  无争用时恒 0 / 跨扫描单调不减），并移除随 `-Werror` 失效的无关包含。
  三条补救路径（加大争用 / 每轮重新老化 / 测试侧持锁注入）均实测证伪，
  根因是读端自旋与写端 CAS 的时序不对称，已连同实测数据记入测试注释。

### Changed
- `tests/unit/test_c_concurrency.cpp` 的 `ConcurrentWriteSamePoint` 断言由 `> 250`
  （1000 次写只要求过半成功）收紧为 `>= 980` —— 原断言等于固化「冲突即丢写」的缺陷行为。
- 新增 `ConcurrentWriteHighContentionNoDroppedWrites`，固化**截止时间重试**范式
  （固定次数重试在无界竞争下必有残余尾部；本项目以确定性执行时间为原则，不无限自旋）。

### Notes
- `type: float` 仍映射到 `double`（单精度丢失）。`INDURTDB_TYPE_FLOAT(6)` 虽在类型集合内
  但解析器不产出该值，改动会使既有配置的点位静默降为单精度，故维持原状。
- 性能：改动前后同机 `run_bench.sh --quick` 对比，P50 基本不变
  （write_int32 0.305→0.310 μs，write_double 0.162→0.163 μs），全部指标远优于 P99 ≤ 10 μs。

---

## [3.7.0] — 2026-10-06 / 10-07「核心语义深化 + 运维硬化」

本版本含两个主题：
- **主题A 死区/RBE + EURange 生效**（设计见 `docs/06-开发规划/16-2026-10-06-v3.7主题A实施记录.md`）
- **主题B 运维硬化**（设计见 `docs/06-开发规划/17-2026-10-06-v3.7主题B实施记录.md`）

### 主题 A：死区/RBE + EURange 生效

让此前"只存不下发"的 `deadband` / `eur_min`/`eur_max` 元数据真正生效：`rtdbd` 作为写权威在写入时施加 EURange 量程位，并按死区 / EURange 边界做**按订阅者**的 Reporting-By-Exception 通知。默认路径行为零变更。

### Added
- **语义纯函数公共 API**（`src/core/irt_semantics.c`）：`indurtdb_value_to_double`（6 种数值类型归一化）、`indurtdb_eurange_limit`（计算量程位 LOW/HIGH/NONE）、`indurtdb_deadband_exceeded`（绝对/百分比死区，含 `eur_max==eur_min` 除零保护）。
- **质量感知写入口**：`indurtdb_write_quality_ts` / `indurtdb_h_write_quality_ts`，一次 seqlock 写入「值 + 调用方算好的 quality（含量程位）」。
- **rtdbd 通知门控（RBE）**：新增 `rtdbd/src/rbe.c`，每连接定长 RBE 状态（内嵌于 `rtdbd_conn_t`），仅在死区越过或 EURange 边界跨越时推送 `NOTIFY`；首值必发、退订/重订阅重置、连接断开清理。状态仅在 rtdbd 进程内存，**零 ABI 变更**。
- **测试**：`tests/unit/test_c_rbe.cpp`（4 套件，覆盖各类型归一化 / 除零保护 / 双向 / 边界）；`tests/integration/test_rtdbd_proto_v2.cpp` 新增 `EurangeLimitOnWrite`、`RbeSuppressesNotify`、`NotifyEurCrossing`、`NotifyDeadbandPercent`、`NotifyDefaultUnchanged`。

### Changed
- `rtdbd` 的 `do_write` 改为：读取点位 meta → 计算量程位 → 经质量感知写入口落值（量程位在**写权威**统一计算，跨进程直读者看到一致语义）。
- 版本号四处同步为 3.7.0（`VERSION` / CMake `project(VERSION)` / `indurtdb.h` 宏 / CHANGELOG）。

### Notes / 已知限制
- **默认 `indurtdb_write_*` 行为完全不变**：核心热路径仍强制 `quality = GOOD`、**零 meta 读**（守住 v3.4 T3「meta 不进热路径」不变式）；仅 rtdbd 走新入口。`flags=0` 时 RBE 恒通知，由 `NotifyDefaultUnchanged` 守护。
- 仅开启 `INDURTDB_META_FLAG_EUR`（无死区）时，rtdbd 推送**仅在跨量程边界触发**，区间内变化不推送（值仍落库、GET 轮询可见）——「按订阅者 RBE」预期行为，非缺陷。
- `indurtdb_value_to_double` 对 `string` 等非数值类型返回 `0.0`，调用方责任仅对数值类型使用（RBE 仅对数值类型生效）。

### 主题 B：运维硬化（健康 / 背压 / 优雅退出 / 配置 fail-fast）

把"单测全绿但线上偶发"的隐患堵上，分三项。

#### B1 健康 / 错误计数 + 进程自检
- **核心自检 API**：`indurtdb_h_self_check()` / `indurtdb_self_check()`，纯读校验共享内存段头
  `magic` / `version`，返回 `INDURTDB_HEALTH_OK` / `UNHEALTHY`（`DEGRADED` 预留给调用方分层）。
- **rtdbd 运行统计**：新增 `rtdbd/src/stats.{h,c}`，定长计数器单例（零堆）：
  `n_writes` / `n_notifies` / `decode_fail` / `write_rejected` / `write_error` /
  `notify_drop` / `notify_send_fail` / `uptime_ns` / `health`。
- **`RTDBD_OP_HEALTH`（opcode 16）**健康快照：**只读、免鉴权**（同 `GET_LOG`，负载仅计数与
  连接数，不含点位值）。**协议主版本仍为 2**（仅新增 opcode，v3.6 monitor 行为完全不变）。
- **SIGUSR1 dump**：写入 `--stats-file`（默认 `/tmp/rtdbd.stats`）。信号处理器**只置
  `volatile sig_atomic_t` 标志**，实际 dump 在主循环执行（信号安全）。
- **健康判定用 60s 滑动窗口**：`DEGRADED` 可自愈，避免一次瞬时误请求让进程余生永久告警。

#### B2 背压 + 优雅退出
- **每连接有界出站队列**（`outq[64]` 定长环形，内嵌于 `rtdbd_conn_t`，零堆）：
  写成功只入队，队列满则**丢最旧（保序）**并计 `notify_drop`；主循环仅在
  `outq_count > 0` 时监听 `POLLOUT`。**慢消费者不再拖垮服务端**（消除 head-of-line 阻塞）。
- **`outq_flush` 用 `MSG_DONTWAIT` + `outq_sent` 做部分发送**：`POLLOUT` 就绪只保证缓冲有
  *部分*空间，若沿用阻塞 `send_all`，嵌入式小缓冲下会卡死整个单线程服务端。
- **连接关闭 / flush 失败的待发队列计入 `notify_drop`**，消除不可观测的静默丢失。
- **优雅退出**：SIGTERM/SIGINT 后**限时（≤ `RTDBD_SHUTDOWN_DELAY_SEC`）排空所有出站队列**
  再关 fd / unlink socket / 退出（超时不阻塞强退）。该宏此前已定义未启用，本版本正式启用。

#### B3 配置校验 + fail-fast
- **配置校验 API**：`indurtdb_validate_point_meta()`（纯函数）、`indurtdb_validate_config()`、
  `indurtdb_cfg_error_reason()`、`indurtdb_meta_pct_without_range()`。
  规则：EUR 启用时须 `eur_min < eur_max`；`deadband >= 0`；百分比死区 ∈ [0,100]；
  `flags` 仅含已知位；点位 `type` / `access` / 名称合法。
- **YAML 点位配置新增可选语义字段** `eur_min` / `eur_max` / `deadband` / `flags`
  （未声明则保持段内原值，向后兼容）。此前配置无法表达语义，该校验在生产上无从触发。
- **`indurtdb_h_set_meta()` 增加写入前语义校验**：非法 meta 一律拒写（`INDURTDB_ERR_ARG`），
  从源头堵住"非法 meta 落盘 → 下次启动 fail-fast"。
- **rtdbd 启动三阶段 fail-fast**（服务前完成，不进入半初始化态）
  | 退出码 | 含义 | 场景 |
  |---|---|---|
  | 0 | 正常退出 | — |
  | 1 | 通用 / 启动错误 | 参数解析、policy 加载失败等 |
  | 2 | 配置校验失败 | `load_config` 失败、点位语义非法 |
  | 3 | 共享内存损坏 / 初始化失败 | `indurtdb_initialize` 失败 |
  | 4 | 启动自检失败 | 段头 `magic` / `version` 不通过 |
- **supervisor 对致命码（2 / 4）停止 respawn** 并透传退出码，避免坏配置陷入重启风暴。

#### 主题 B Added / Changed / Notes
- **Added**：`indurtdb_detach()`——脱离实例但**保留共享内存段（不 `shm_unlink`）**。
  fail-fast 退出改用它：此前用 `indurtdb_shutdown()` 会因 owner 语义删除整段，
  把「配置写错」升级为「数据销毁」（评审 Critical 项）。
- **Changed**：`conns[]` 连接表移到文件域 `.bss`（B2 后每连接约 2KB，32 连接约 64KB，
  留在 `main` 栈帧对 SylixOS 小栈配置是隐患）。
- **Notes / 已知限制**：
  - 未给 `--config` 时，段内残留的非法 meta **只告警不致命**（避免 v3.6 时代部署被砖化）；
    给了 `--config` 才按严格模式 exit 2。
  - 百分比死区与 EUR 位**正交**：不要求二者同时启用。跨度无效（`eur_max <= eur_min`）时
    阈值退化为 0、死区永不触发，启动时打 WARN 而非拒绝——曾一度做成致命校验并误拒合法配置，已撤销。
  - **通知为异步投递**：B2 起写响应后通知在下一轮 `POLLOUT` 送达（缓冲有空间时亚毫秒级），
    不再与写响应同轮同步送达。
  - systemd 部署需配套 `RestartPreventExitStatus=2 4`：in-process 的「不 respawn」只挡得住
    rtdbd 自身，若 systemd 配了 `Restart=always`，重启风暴会转移到 systemd 层面。

### 主题 B 延展：B4 配置持久化 + B5 v1 API 退役（2026-10-07）

#### B4 运行时配置持久化（delta 日志）
解决「v3.6 CRUD 重启即丢」：运行时 `CREATE/DELETE/RENAME` 的点位跨重启保留。
- 新增 `src/core/irt_delta.{h,c}`：**定长 80B 记录**（静态断言锁死）、追加写 + `fsync`、
  回放解析（末尾残片丢弃；坏 `magic`/`version`/`op` 停止，已应用部分保留）。
- 新增 `indurtdb_enable_delta()` / `indurtdb_delta_replay()` 及 `_h_` 版本。
- `rtdbd --delta-file <path>`：**默认关闭**（未指定则行为与现状完全一致）；
  启用时启动顺序 `load_config(base)` → 回放 delta → 校验 → 服务。
- **base 配置不可变**：只追加 delta，不回写 YAML（保审计性、避免并发写冲突）。**ABI 不变**。

#### B5 v1 API 退役（技术债，**不含删除**）
- 新增 `INDURTDB_DEPRECATED` 宏，为 **51 个 v1 单例封装函数**标注弃用（编译期告警）。
- **`examples/` 与 `demo/` 已迁移到 v2 句柄 API**。
- 测试 / rtdbd / 诊断 harness / bench 脚本**刻意保留 v1**，经 `INDURTDB_NO_DEPRECATE_WARN` 关告警。
- **真正删除推迟到 v4.0**；v1 在此之前仍受支持且行为不变。

**为何不把测试整体迁到 v2（对 roadmap §3.4 的偏离，已评审确认）**：
roadmap 原文为「迁移 `examples/`、`demo/`、测试到 v2」，本版本只迁 examples/demo——
v1 到 v4.0 前都是受支持公共 API，测试正是它的回归网，整体迁移反而**减少**覆盖；
且约 500 处 / 35 文件的机械改动零行为收益却担全量 churn 风险；
消除告警用一行宏即可达成，成本收益不对称。

#### 延展项测试
- `tests/unit/test_c_delta.cpp`（9）：布局、空/缺失文件、顺序回放、残片丢弃、
  坏 magic/version/op 停止、append-replay 往返、**delta 已启用时 replay 不回写**。
- `tests/integration/test_rtdbd_delta.cpp`（6）：CREATE 跨重启存活、DELETE/RENAME 持久化、
  **base 配置点的 DELETE/RENAME 跨重启存活**、回放幂等不增长、
  未启用 delta 时行为不变、残片可容忍。

#### 评审修复（B4/B5 评审，2026-10-08）
- **C1（Critical）`delta_fd` 未初始化为 -1**：`memset` 使其为 0，而 0 是合法 fd（stdin）→
  "未启用 delta"的守卫 `delta_fd < 0` 永不成立，每次 CRUD 向 stdin 写 80B 记录，
  且 `inst_shutdown` 会 `close(stdin)`，之后任意 `open()` 复用 fd 0 会被误关（实测可段错误）。
  修复：`inst_alloc` 与 `inst_init` 双重显式置 -1（结构性保证，不再依赖 memset 语义）。
- **C2（Critical）rtdbd 的 delta 回放位于 `load_config` 之前**：与代码注释、plan、
  CHANGELOG、SDK 手册四处自述相反；`load_config` 无条件覆盖槽位，导致运行时
  DELETE 的 base 配置点被"复活"、RENAME 被覆盖回原名 —— B4 的核心承诺对 base
  点（最常见操作对象）完全失效。修复：把 delta 块移到 `load_config` 之后。
- **C3（Critical）`delta_replay` 在 delta 已启用时会把记录写回同一文件**：
  `delta_apply` 走真实 CRUD 后照常追加，回放随即读到自己刚写的记录 →
  无限循环 + 持续 fsync 打满磁盘（实测 10s 写出 4.7MB 后挂死）。rtdbd 因顺序正确
  不受影响，但这是新公开 API。修复：回放期间摘下 `delta_fd` 并置 -1，结束再恢复。
- **I1** `delta_log` 曾丢弃 `irt_delta_append` 返回值 → 磁盘满时 CRUD 仍返回 OK 而变更永久丢失，
  且一次短写留下的残片会静默截断整个 delta 日志。改为记录到 `last_error`。
- **I2** `irt_delta_replay` 契约与实现不符（声称负值表示错误但从不返回负值，
  连带 rtdbd 的 `applied < 0` 分支成死代码）→ 读错误改为返回 -1。
- **I3** 补测试盲区（正是它掩盖了 C2）：base 点变更跨重启、回放幂等、replay 不回写。
- **Minor**：SDK 手册修正 `indurtdb_validate_config` 归类（它依赖默认实例、非纯函数）；
  plan 措辞对齐实现（`INDURTDB_NO_DEPRECATE_WARN` 而非 `-Wno-deprecated-declarations`）；
  修 examples 既有缺陷（点位 id 1001/2001/3001/4001 越界于 `max_points=100`，
  四个写全部失败、`write_count` 恒为 0）。

**护栏有效性已回退验证**：C2 与 C3 的新增用例在回退对应修复后分别表现为 FAIL 与挂死，
确为有效护栏（非"回退后仍通过"的假护栏）。

### 主题 B 测试
- `tests/unit/test_c_config.cpp`：新增 14 个 `ConfigValidate.*` 用例（并入原 3 个 `CConfig.*`，共 17）。
- `tests/integration/test_rtdbd_health.cpp`（5）：HEALTH OK、SIGUSR1 dump、`n_notifies` 语义钉定、
  deny→DEGRADED、坏负载→`decode_fail`。
- `tests/integration/test_rtdbd_config.cpp`（10）：合法启动、配置缺失→2、EUR 颠倒→2、
  未知 flags→2、百分比无跨度仍启动、instance 非法→1、max-points 0→1、max-subs 超限→1、
  **SET_META 非法被拒**、**exit 2 后段仍存在**。
- `tests/integration/test_rtdbd_backpressure.cpp`（3）：慢消费者丢最旧、快消费者不受影响、优雅退出码 0。

### 主题 B 评审修复（合并前）
- Critical：exit 2/4 曾 `shm_unlink` 销毁数据段 → 改用 `indurtdb_detach()` 保留段；
  同时补 `set_meta` 写入前校验 + 残留段降级为告警。
- `outq_flush` 阻塞风险 → `MSG_DONTWAIT` 部分发送。
- 连接关闭的静默通知丢失 → 计入 `notify_drop`。
- `DEGRADED` 永久锁存 → 60s 滑动窗口。
- 连接表占栈 → 移入 `.bss`。
- supervisor 留孤儿 worker → 新增 `terminate_and_reap()`（SIGTERM→退避等待→SIGKILL→回收）。

#### 复审（第二轮，针对上述修复本身）
- Critical：**部分发送帧混合**。队列满时若淘汰"已部分上线"的队首（`outq_sent > 0`），
  下轮会用新帧从旧偏移续发，线上出现「旧帧前缀 + 新帧后缀」的混合帧（长度仍 44B，
  只数帧数的测试会漏）。修复：队首已部分发送时**禁止淘汰**，改丢弃本次新通知。
- Critical：**supervisor 仍可能留活 worker**。`recv_all()` 的 EINTR 分支是
  `continue` 重试 recv、不检查 `g_stop`，故阻塞在 recv 的 worker 无法被 SIGTERM 终止。
  修复：`terminate_and_reap()` 用 SIGKILL 兜底；且内层 waitpid 重试循环在
  EINTR 且 `g_stop` 时改为主动终止回收（否则 supervisor 自己卡死在 waitpid，
  实测使 `test_rtdbd_recovery` 从 67ms 涨到 15.2s 并每测试留 1 个孤儿）。
- Important：优雅退出超时路径的剩余队列计入 `notify_drop`；`conn_discard_outq`
  触发健康窗口；config 数值严格解析（拒 NaN / 畸形 / 溢出，经 `bad_value` 判为配置非法）；
  `validate_point_meta` 加 `isfinite` 纵深防御；CLI `parse_u32_cli`（挡 `-1` → UINT32_MAX）
  与 `--max-points` 上界 1e6；supervisor fatal 路径清理 socket；supervisor 注册 SIGUSR1
  （避免文档中的 `kill -USR1` 打到 supervisor 时默认终止整个服务）。
- **API 修正**：`indurtdb_validate_config` 改为「返回状态码 + 输出 `bad_id`」——
  原契约用返回值 `0` 表示全部合法，但点 id 0 是合法点，非法点若为 id 0 会被误判为
  配置合法而绕过 fail-fast。

#### 测试护栏（复审新增）
- `test_rtdbd_recovery.NoOrphanWorkerAfterStop`：supervisor 停止后断言 worker 一并消失
  （**已验证回退修复后该用例挂死**，确为有效护栏）。
- `test_rtdbd_backpressure.FramesStayIntactUnderBackpressure`：重背压下逐帧校验
  magic / version / opcode / payload_len 与取值单调性。
  **诚实边界**：已实测该用例**不能**确定性复现帧混合（回退修复后仍通过）——
  该缺陷需「发送缓冲剩余空间 >0 且 <44B」的窄窗口，而 `MSG_DONTWAIT` 下缓冲满时
  `send` 直接返回 `EAGAIN`（0 字节），`outq_sent` 恒为 0。故此处仅作"帧结构完整性"
  回归守卫，不宣称覆盖该窄窗口；修复本身由代码评审确认（构造上禁止淘汰已部分上线的队首）。

---

## [3.6.0] — 2026-10-06「点位管控写 / 命令终端 / 运行日志」(设计见 `docs/03-设计文档/09-2026-10-05-监控台设计.md` Phase 2)

把 `rtdb-monitor` 从「只读监控」推进到「可管理 + 类 Redis CLI + 运行日志」：点位支持运行时增/删/改名，提供命令终端、专业前端工程化界面与运行日志查看。

### Added
- **rtdbd 协议扩展（加法式，协议主版本仍为 2）**：新增三个**管控写** opcode（与 `OP_WRITE`/`OP_SET_META` 同权，走 `SO_PEERCRED` + uid 策略，deny by default）
  - `RTDBD_OP_CREATE_POINT`(12)：`id + type + access + name[64]` 注册点位（72B）。
  - `RTDBD_OP_DELETE_POINT`(13)：注销点位（清空 `name[0]` 并移除 name→id 索引）。
  - `RTDBD_OP_RENAME_POINT`(14)：`id + name[64]` 改名并同步索引（持写锁内原子完成）。
  - `RTDBD_OP_GET_LOG`(15)：拉取 rtdbd 运行日志（定长环形缓冲 128 条），`LOG_REQ` 4B / `LOG_ENTRY` 128B（`ts_ns` + `level` + `msg[116]`）。**只读、未走 uid 鉴权**，与 `OP_AUDIT_DUMP` 同策略（日志无 point 维度，且只含进程运行事件、不含点位值）；Web 层 `/api/logs` 仍受 `--token` 网关保护。
- **indurtdb 库新增 CRUD API**：`indurtdb_h_create_point/delete_point/rename_point` 及 v1 同名薄封装；复用 `load_config` 的 seqlock 写锁模式，索引用 `_locked` 变体保证原子性；建点位时拒绝同名（指其他 id）与已占用 id，删除/改名对不存在的点位返回 `NOT_FOUND`。
- **布局静态断言**：`CREATE_REQ` 72B / `DELETE_REQ` 4B / `RENAME_REQ` 68B 与 Python 客户端逐字节对齐。
- **rtdbd 运行日志**：新增 `logbuf.c/h` 定长环形缓冲（128 条、无堆分配、墙上时钟 CLOCK_REALTIME）；启动/监听/策略与配置加载失败、worker 重启、以及建/删/改名点位均写入日志，并保留既有控制台输出。
- **Python 客户端**：`create_point`（支持类型名如 `int32`）/ `delete_point` / `rename_point`；`get_logs(max_n)`。
- **Web 后端**：REST `POST /api/points`（新建）、`DELETE /api/points/{id}`、`POST /api/points/{id}/rename`（改名）、`GET /api/logs`；`POST /api/cmd` 命令终端支持 `ping/list/find/get/set/meta/create/del/rename/logs`（参数可用点位名）。
- **前端工程化**：迁移到 **Vite + Vue3 SFC + Element Plus**（构建产物 `web/dist` 由 FastAPI 托管）；点位表支持分页、名称/类型/**权限**（1=只读/3=读写）过滤、行内重命名与删除、新建点位对话框；新增**命令终端**页（历史/上下键/清屏）与**运行日志**页（时间/级别/消息、3s 自动刷新）；点位详情抽屉含实时曲线；深色模式与专业布局。
- **测试**：`tests/integration/test_rtdbd_proto_v2.cpp` 新增 `PointCrud`（create→get→rename→find→delete）、`PointCrudRequiresAuth`（默认策略须拒绝）、`GetLog`（首条为启动事件、create 后日志增长且含 `create point`）；`tests/test_rtdb_client.py` 新增 CRUD/日志编解码与类型解析用例；`tests/test_e2e.py` 覆盖 REST CRUD/日志与终端命令。

### Changed
- 前端由原生 HTML/JS（`static/`）迁至 `web/` 工程；`app.py` 优先托管 `web/dist`，未构建时回退 `static/`。
- 版本号四处同步为 3.6.0（`VERSION` / CMake `project(VERSION)` / `indurtdb.h` 宏 / CHANGELOG）。
- 合并前评审修复：`app.py` 的写类端点（`set`/`create`/`rename`/`cmd`）由 `async` 改为同步 `def`（避免阻塞事件循环，rtdbd 无响应时不再冻结 WS 推送）；启动连接 rtdbd 失败仅告警、Web 照常启动；`indurtdb_h_create_point` 索引插入失败（含 BUSY）一律回滚注册、约束 `access` 仅 1/3；前端权限显示/筛选对齐库常量（1=只读/3=读写），详情抽屉元数据改用真实字段（范围/死区/标志）。

### Notes / 已知限制
- 运行时 CRUD 落在**共享内存注册表**，进程重启后不保留（需持久化则另立版本规划，配合配置回写）。
- 新建点位受 `--max-points` 上限约束；点位类型受 8B `value_bits` 限制，字符串点位写值仍不可用。
- **点位分区（类似 Redis db0/db1）不在本版本**：已在 `docs/01-白皮书/01-产品白皮书.md` 演进路线登记为 **v3.7 规划项**，属数据模型层改动，待独立评估。

---

## [3.5.0] — 2026-10-05「RTDB 监控台 rtddb-monitor」(设计见 `docs/03-设计文档/09-2026-10-05-监控台设计.md`)

新增可选监控工具 `tools/rtdb-monitor/`（纯 Python，零 C 依赖），提供类 Redis Insight 的 Web 监控台——枚举全部点位、实时值推送、按名/id 查看、设置点位值。

### Added
- **rtdbd 协议扩展（加法式，协议版本仍为 2）**：新增**只读、免鉴权** opcode
  - `RTDBD_OP_GET`(10)：按 `point_id` 读当前值（共享内存无锁读，不进入写热路径）。
  - `RTDBD_OP_LIST`(11)：枚举全部已注册点位（id/name/type/access），按 `max/offset` 分片流式返回。
  - 与 `FIND_BY_NAME`/`GET_META` 同权；写值仍走 `OP_WRITE`、元数据写走 `OP_SET_META`，继续受 `SO_PEERCRED` + uid 策略管控。
- **协议布局静态断言**：`rtdbd.c` 为 `GET_RESP`/`POINT_INFO` 等新增负载补 `RTDBD_STATIC_ASSERT` 锁死字节布局，与 `tools/rtdb-monitor/rtdb_client.py` 逐字节对齐。
- **Python 客户端 `rtdb_client.py`**：纯 `socket`+`struct` 复刻 `rtdbd/protocol.h` 报文，支持 PING/GET/LIST/WRITE/FIND_BY_NAME/GET_META 与 `SUBSCRIBE→NOTIFY` 后台推送线程。
- **Web 后端 `app.py`（FastAPI）**：REST（`/api/points`、`/api/points/{id}`、`/api/points/{id}/set`、`/api/meta/{id}`）+ WebSocket（`/ws` 实时推送 `update`，报文 schema 对齐 node-server `HmiPointValueDto`）；默认仅绑 `127.0.0.1`，可选 Bearer 校验。
- **原生前端 `static/`**：单页（无构建、`StaticFiles` 托管），点位表格 + 实时刷新 + 按 id 设值。
- **测试**：`tests/integration/test_rtdbd_proto_v2.cpp` 新增 `GetPointValue`/`ListPoints` 用例；`tools/rtdb-monitor/tests/test_rtdb_client.py` 协议编解码单测；`tools/rtdb-monitor/run_smoke.sh` + `scripts/run_monitor_smoke.sh` 端到端冒烟。

### Notes
- 写值权限最终由 rtdbd uid 策略决定；监控 Web 服务运行 uid 须在策略允许列表内（deny by default，无热加载，需重启 rtdbd 生效）。
- 新增 opcode 不 bump 协议主版本；若未来改负载布局需 bump `RTDBD_PROTO_VERSION` 并做协商拒绝。

## [3.4.0] — 2026-10-04「布局 v2 与 API v2」(路线乙，方案见 `docs/03-设计文档/07-v3.4-布局v2与APIv2方案设计.md`)

**⚠️ ABI / 布局变更**：v3.4 段格式版本由 1 升至 2，Header 由 64B 扩至 128B。
**v1 段一律拒绝挂载**（返回 `IRT_SHM_ERR_VERSION`），需经迁移工具或停机清理后重建；**不支持新旧进程混跑**。详见方案 §6。

### Added（T1 — Header v2）
- 共享内存 Header 扩至 **128 字节**：新增 `crc32`(44)、`flags`(48)、保留位(52)、四个区段偏移 `off_points/off_index/off_meta/off_subs`(56–68)、`index_count`(72)、`scan_skipped`(76) 与保留区。前 44 字节（magic / version / max_points / max_subscribers / write_seq / owner_pid / stats）**偏移与语义不变**，便于迁移工具定位。`scan_skipped`  deliberately 置于保留区(76)、**不在 CRC 范围[48..71]**——否则运行时自增会使 attach 校验失败（见 T7）。
- **Header CRC32**（位运算实现，无查表、无静态存储）：覆盖**布局描述字段**（magic/version/容量 + flags/区段偏移），**刻意排除**易变字段（write_seq / owner_pid / stats / scan_skipped）——否则段一旦被写过 CRC 即失效，attach 将永远失败（T1 绿阶段实测踩到）。
- **版本协商**：段版本与布局不匹配即拒绝挂载并返回独立错误码 `IRT_SHM_ERR_VERSION`（-2），另区分 `IRT_SHM_ERR_ARG`(-1) 与 `IRT_SHM_ERR_CRC`(-3)。绝不按新布局解释旧段。
- **区段偏移写进 Header**：`irt_shm_points()` / `irt_shm_subscribers()` 改读 `hdr->off_*`，不再按 `sizeof(irt_header_t)` 硬算；布局计算集中于 `irt_layout_*()` 内联函数，为 T2（索引区）/ T3（元数据区）预留。

### Added（T2 — name→id 索引）

- **共享内存内 name→id 索引**（`src/core/irt_index.{h,c}`）：开放寻址（线性探测）+ 墓碑删除，条目 8B `{hash32, point_id}`，桶数 `roundup_pow2(max_points × 2)`（负载因子 ≤ 0.5），哈希 FNV-1a 32；冲突比较复用点位区内 `name[64]`，**不重复存字符串**。定长预分配、**零堆分配**。
- **公共 API `indurtdb_find_by_name(const char* name, uint32_t* out_id)`**：索引在共享内存内，对同段所有进程**全局一致**，集成方不必各自维护映射层。
- **语义化错误码**：`INDURTDB_OK / ERR_ARG(-1) / ERR_NOT_FOUND(-2) / ERR_FULL(-3) / ERR_NOT_INIT(-4) / ERR_BUSY(-5)`。既有接口仍返回 -1，只判 `< 0` 的旧代码行为不变。
- `indurtdb_load_config()` 在写入点位名后自动注册进索引（注册期集中写，不入热路径）。

### Added（T3 — 元数据区）

- **共享内存内元数据区**（`irt_shm_meta` / `irt_meta_set` / `irt_meta_get`，定义于 `irt_shm.{h,c}`）：每点 **32B** 冷数据，按 `point_id` O(1) 索引，布局与方案 §3.3 一致：`eur_min(8B) / eur_max(8B) / deadband(4B) / flags(4B) / reserved(8B)`。
- **公共 API** `indurtdb_get_meta(uint32_t id, indurtdb_meta_t*)` / `indurtdb_set_meta(uint32_t id, const indurtdb_meta_t*)`。返回值沿用 T2 语义化错误码（`OK / ERR_ARG(越界 id) / ERR_NOT_INIT / ERR_BUSY`）。
- **热路径隔离**：`irt_meta_set` 走全局 seqlock 写锁（注册/配置期），`irt_meta_get` 走无锁读重试；元数据区**不进入读写热路径**（用例 `Meta.NotInHotPath` 以字节级探针验证：1000 次点位值写读后元数据区原封不动）。
- 新增 `indurtdb_meta_t`（32B，`align(32)`），含 `IRT_STATIC_ASSERT(sizeof == 32)` 与字段偏移断言锁死 ABI。
- owner 建段时元数据区清零（`eur_min/max=0, deadband=0, flags=0`），符合 `Meta.DefaultIsZero`。
- 段布局新增元数据区：点位区 → 索引区 → **元数据区** → 订阅者心跳区；`off_meta / off_subs` 相应顺延。`test_c_shm` 总大小公式随之加入 `irt_layout_meta_size(max_points)`。

**段内存开销（累计）**：索引 `8B×roundup(2N)` + 元数据 `32B×N`。10000 点约 +256KB（索引）+ **320KB（元数据）** → 段约 **1.86MB**（v3.3 为 1.28MB）。均为一次性定长预分配，运行期不增长。

### Added（T4 — API v2 句柄化 / 去单例）

- **API v2 句柄化**：同一进程可同时持有多个实例。`indurtdb_t` 为不透明句柄，`indurtdb_h_open(indurtdb_t** out, instance_id, cfg*)` / `indurtdb_h_close(h)`；`indurtdb_cfg_t { max_points, max_subscribers }`。
- **全量 v2 函数**：`indurtdb_h_*` 覆盖 v1 全部操作（读写 / 区间 / 订阅 / 配置 / 心跳 / 索引 / 元数据 / 校验 / 统计），入参首位是 `indurtdb_t* h`，返回语义化错误码（`OK / ERR_ARG / ERR_NOT_FOUND / ERR_FULL / ERR_NOT_INIT / ERR_BUSY`）。
- **v1 保留为薄封装**：v1 全局函数 = 默认句柄 `g_default` 的转发，行为**完全不变**（既有调用方零改动）。`g_default` 仍走原 fork 检测逻辑（子进程自动重置 owner）。
- **实例表定长零堆**：`static indurtdb_t g_registry[64]` + 位图 `g_used_mask`，满足"核心层无堆"不变式；槽位耗尽管 `indurtdb_h_open` 返回 `ERR_FULL`。
- 公共头引入 `INDURTDB_DEPRECATED` 预留宏（本期**未**标注 v1，因 -Werror 会使调用 v1 的既存测试/示例编译失败）；v1 标注 `deprecated` 并移除推迟到 v3.5（届时同步迁移测试与调用方）。

**实测 / 验证**：
- 用例 `ApiV2.MultipleInstancesInOneProcess`：同进程两实例写同一 id 互不污染。
- `ApiV2.FindByNameIsPerInstance`：同名 `sensor.x` 在两实例注册到不同 id，各自只解析到自己（索引按实例隔离）。
- `ApiV2.SingletonRegression`：旧 `indurtdb_initialize` 仍可用。
- 22 个既有 v1 测试全量无回归。

### Changed
- 段布局 v2 新增元数据区段（v3.4 T3）。
- Header 新增 `index_count`（offset 72，取自保留区）：索引当前装载条目数，供巡检/诊断使用（易变，不入 CRC）。

**实测（负载 0.5，桶 1024 / 装载 512）**：平均探测长度 **0.246**，最长 **7**，冲突率 **14.1%** —— 远优于 O(B) 最坏界。满负载（对抗性填满全部桶）查找仍在**有限步内终止**并报 `ERR_FULL`，不死循环、不越界写。

### Changed
- 段格式版本 `IRT_SHM_VERSION` 1 → 2。
- 段布局：点位区与订阅者心跳区之间插入**索引区**（预留的元数据区在 T3 启用）。既有布局测试随之改为按 `hdr->off_*` 断言，不再假设"点位区紧邻心跳区"。
- 既有布局测试随之上移：`test_c_layout_seqlock` 期望 Header 128B / version 2；`test_c_shm` 总大小公式改为 `128 + N*128 + 索引区 + M*16`。

### Notes
- 点位 `sizeof(indurtdb_point_t)` 仍为 **128**、既有字段偏移不变；bench 回归无退化（P99 peek / read / write 均 PASS）。
- **段内存开销**：新增 Header 64B + 索引区 `8B × roundup_pow2(2N)`。例：10000 点由 1.28MB → 约 1.54MB（索引 256KB）。索引为一次性的定长预分配，运行期不增长。
- 升级流程：停机 → 迁移（T5 工具）或清理 `/dev/shm/indurtdb_*` → 全进程同时升级。回退：重新部署 v3.3.x + 清理段。

### Added（T5 — 离线迁移工具 + 双版本共存验证）

- **离线迁移工具 `tools/irt_migrate`**（纯 Python，符合工具集约定，不依赖 C 库）：`v1` 段 → `v2` 段。
  - 逐字节搬运点位值 / 类型 / 质量 / `timestamp_ns`（入库时刻）；点位名随点位搬运，并在 v2 段内**重建 name→id 索引**（FNV-1a + 开放寻址 + 墓碑，与 `src/core/irt_index.c` 算法逐字节一致）。
  - `source_timestamp_ns`（采集时刻）默认**置 0**（`--source-ts-mode keep` 可保留）；元数据区清零、订阅者心跳区清零（离线迁移，由新 `rtdbd` 重建）。
  - Header 按 v2 布局构造并写入 **CRC32**（覆盖 `[0:16]+[48:72]`，与 `irt_header_crc32_of` 逐字节一致，复用标准 CRC-32/IEEE 802.3）。
  - **版本保护**：源段非 v1（即已是 v2）时拒绝迁移，避免误覆盖。
  - 子命令：`migrate --src <id> --dst <id> [--source-ts-mode zero|keep] [--force]`、`validate`、`info`；迁移后自动执行独立校验。
- **独立校验**（与实现语言解耦）：重新解析 v1 源段与 v2 目标段，逐项比对容量 / 点位字节 / 索引一致性 / Header CRC，任一不一致即报错。
- **双版本共存验证**：`v3.4` 库对 v1 段**版本协商拒绝挂载**（`IRT_SHM_ERR_VERSION`），印证"不支持新旧进程混跑"；迁移工具对 v2 源段拒绝，印证离线工具只认 v1。
- **集成测试 `tests/unit/test_c_migration.cpp`**（TDD 红→绿）：进程内造 v1 段 → 驱动 Python 工具迁移 → 用**真实库 `indurtdb_h_open` 回挂 v2 段**并逐项校验（点位字段 / `source_ts` 清零 / `find_by_name` 索引）；库能成功 attach 即证明 v2 段字节级兼容。并验证 v3.4 拒绝挂载 v1 段。
- **工具自测** `tools/irt_migrate/tests/test_migrate.py`：布局尺寸 / CRC / FNV-1a / 索引 / 完整迁移往返 / 版本拒绝，可直接 `python3 tests/test_migrate.py` 运行（无需 pytest）。

### Added（T6 — 语义补齐：类型扩展 + 质量 OPC UA 映射）

- **类型扩展**：点位 `value` union 新增 `int64 / uint32 / float`，复用既有 32B 联合体（**布局不变**，结构体仍为 128B、`align(128)`）。新增枚举 `INDURTDB_TYPE_INT64(4) / UINT32(5) / FLOAT(6)`。
- **读写 API（v1 + v2 句柄）**：`indurtdb_{h_}write_int64/uint32/float`、`read_int64/uint32/float` 及携带采集时刻的 `write_*_ts`（v1 薄封装指向默认句柄，行为不变）。`irt_point_manager` 的 `pm_write_impl` switch 与 `_ts` 包装补齐三类型；读路径沿用既有模式（直接读 union 成员，与现有 int32/double 一致）。
- **质量 OPC UA 映射（纯函数，无状态）**：`indurtdb_quality_to_status_code(uint8_t)` / `indurtdb_status_code_to_quality(uint32_t)` 双向可逆。base 码决定 severity(bit30-31)+子状态(code,bit0-15)，**量程位映射到 StatusCode 保留位(bit28-29)**（远离 severity、且避开 OPC UA 已定义位 bit24/25，仅用于本库产物回读，不得原样投递第三方 OPC UA 栈），与 severity/code 正交；未知 StatusCode 回退 `BAD`。映射表参考 OPC UA Part 4（Good/Bad/Uncertain、LocalOverride、OutOfService、NoCommunication、SensorFailure、ConfigurationError、LastUsableValue、InitialValue、SensorNotAccurate），可按现场需求调整。
- **可用性判定**：`indurtdb_quality_is_usable(uint8_t)`——「值是否可用」只看基础码（量程位正交）。
- **quality 分层宏**（bit0–3 基础码 + bit4–5 量程位 + bit6–7 预留，`QUALITY_BASE/LIMIT/MAKE` 与 0–10 基础码）已随 v3.4 Header 落地并由 `test_c_point_fields` 覆盖，本任务补齐其北向映射与可用性语义。
- **质量写契约**：`write_*` 将 quality 置为纯 `GOOD`（量程位清零）；如需量程位，应在写之后调用 `set_quality`。`check_timeouts` 超时刻**保留**量程位（基础码改为 `TIMEOUT`，量程位不丢）。
- **测试** `tests/unit/test_c_semantics.cpp`（11 例）：类型扩展 v1/v2 往返（int64 负值 / uint32 大值 / float / `_ts` 保采集时刻）、StatusCode 全 base×limit 双向往返、已知常量、未知回退 BAD、量程位存活、is_usable 只看基础码。

### Added（T7 — 可靠性：issue #19 修复，热写者下超时扫描不再饿死）

- **L1 写锁冲突让步退避**：`irt_seqlock_write_begin` 遇他人持锁（seq 奇数）不再立即返回，改为**有限次重试（默认 3 次）+ 指数退避 + `sched_yield()`**，给持锁方完成窗口。修复 issue #19——热写者无间隙自旋时，全局单 seqlock 偶数窗口极短，`check_timeouts()` 整轮取不到写锁而返回 0。写路径无冲突时零开销（首抢即中，不进入退避）。
- **L2 可观测计数**：Header 新增 `scan_skipped`（offset 76，保留区，**刻意置于 CRC 范围[48..71]之外**——否则运行时自增会使 attach 校验 CRC 失败而拒掉合法段）。超时扫描在让步退避后仍冲突、跳过某点时 `__atomic_fetch_add(&hdr->scan_skipped, 1)`，使"饿死"可被运维观测而非静默。
- **新 API**：`indurtdb_get_scan_skipped()` / `indurtdb_h_get_scan_skipped(h)`（v2），返回被跳过的点数累计。
- **测试** `tests/unit/test_c_reliability.cpp`（3 例）：`NotStarvedByHotWriter`（热写者自旋下全部陈旧点仍被检测，修复前 ≈0）、`SkippedIsObservable`（skip 计数 > 0）、`NoRegressionOnIdle`（无并发写时全检测且 scan_skipped 恒 0）。
- **注意**：`scan_skipped` 布局位从初版的 52 调整为 76（保留区），因 52 落在 CRC 覆盖区[48..71]内，运行时自增会破坏 CRC；既有字段偏移与迁移工具 CRC 字节级兼容保持不变。

### Added（T8 — 诊断与工具集：巡检 / 冒烟 / 泄漏检测 / 覆盖率）

- **诊断工具 `tools/irt_diag`**（纯 Python，`stdlib` only，不依赖 C 库；自带 `pyproject.toml` / `README.md` / 模块划分）：
  - `inspect`：在线读取 `/dev/shm/indurtdb_<id>` Header，输出版本 / 点数 / CRC / owner pid / 段大小，并判定 `healthy`。CRC 覆盖区间（`[0:16]+[48:72]`）与 `irt_header_crc32_of` 逐字节一致；`scan_skipped` 位于保留区[76:80]、不计入 CRC。
  - `smoke`：驱动 C harness 完成「起服务 → 写 → 读 → 订阅 → 停」全流程，退出码透传。
  - `leak`：驱动 harness 反复启停，比较 `/proc/self/fd` 计数，**检测 fd 增长**（delta>0 即告警）。
  - 统一参数 / 退出码 / 日志，可独立运行，可接入 CI。
- **C harness `tools/irt_diag/c_harness/smoke_leak.c`**（由 CMake 构建为 `irt_diag_harness`，仅 Linux）：复用公共 API，零 C++ 依赖；冒烟逐步骤打印 `SMOKE_*` 标记，泄漏模式打印 `LEAK_INIT_FD` / `LEAK_FINAL_FD`。
- **覆盖率插桩**（TDD 红→绿的基础设施）：顶层 `INDURTDB_ENABLE_COVERAGE=ON` 以 `--coverage -O0 -g` 构建库；`coverage` 自定义目标运行 `ctest` 并（若 `gcovr` 可用）生成 `coverage.xml` / `coverage.html`。
- **测试** `tests/unit/test_c_diag.cpp`（4 例）：`Tools.InspectReportsHealth`（巡检输出版本/点数/CRC/owner 且 crc_ok）、`Tools.SmokeEndToEnd`（harness 全流程退出 0）、`Tools.DetectsFdLeak`（反复启停无 fd 增长）、`Coverage.TargetBuildsAndRuns`（coverage 配置+构建库通过并产出 `.gcno`）。

### Added（T9 — rtdbd / irtcli 协议 v2）

- **协议版本 `RTDBD_PROTO_VERSION` 1 → 2**：新增 opcode `OP_FIND_BY_NAME`(7) / `OP_GET_META`(8) / `OP_SET_META`(9)，及状态 `RTDBD_ST_NOT_FOUND`(4)。线结构 `rtdbd_find_req_t`(name[64]) / `rtdbd_find_resp_t`(point_id) / `rtdbd_meta_payload_t`(32B，与 `indurtdb_meta_t` 逐字段布局一致，服务端零转换 `memcpy`) / `rtdbd_meta_req_t` / `rtdbd_set_meta_req_t`。版本不匹配仍**立即关闭连接**（不静默），新旧客户端不混跑。
- **服务端 `rtdbd`**：`FIND_BY_NAME` / `GET_META` 为只读、无需鉴权；`SET_META` 为**管控写**，复用 `SO_PEERCRED` 取对端 uid，经 `irt_policy_allows`（`deny by default`）鉴权，失败返回 `RTDBD_ST_DENIED`，成功记录审计。新增 `--config <path>` 在启动时调用 `indurtdb_load_config` 注册点位名进共享索引（rtdbd 作为索引注册方，使 FIND_BY_NAME 端到端可用）。
- **客户端 `irtcli`**（同步请求-响应，绕过异步写队列）：`irtcli_find_by_name` / `irtcli_get_meta` / `irtcli_set_meta`；返回码新增 `IRTCLI_ERR_NOT_FOUND`(-6)，服务端状态 `DENIED/NOT_FOUND` 映射为对应客户端码。通用 `rt_submit` 助手处理连接/收发/重连。
- **测试** `tests/integration/test_rtdbd_proto_v2.cpp`（4 例）：`ProtoV2.FindByName`（按名查到 id，未注册返回 NOT_FOUND）、`ProtoV2.MetaWriteRequiresAuth`（默认策略拒写元数据）、`ProtoV2.MetaWriteAuthorizedSucceeds`（授权 uid 写成功且读回 round-trip）、`ProtoV2.RejectsV1Client`（v1 客户端被断连）。

### Notes（v3.4.0）
- **ABI 冻结**：共享内存段版本固定为 `IRT_SHM_VERSION = 2`；Header v2（128B）、name→id 索引区、32B 元数据区布局与字段偏移均经静态断言锁死。v1 段被版本协商拒绝挂载，升级需经迁移工具或停机清理后重建。
- **SylixOS / ARM**：本机 x86_64 实测全绿；**SylixOS / ARM 未实测**，按 T10 风险约定**不阻塞**发布，待硬件到位后补实测数据。
- **v1 全局 API**：v3.4 仍全部保留且行为不变；计划于 **v3.5** 起标注 `deprecated` 并最终移除（届时同步迁移测试与调用方）。
- 发布 tag：`v3.4.0`。

---

## [3.3.0] — 2026-10-02「读写分离与双通道」

### Added
- `rtdbd` 写权威守护进程：UDS 监听、极简二进制协议（magic + 版本，不匹配即拒）、单线程串行写、`SO_PEERCRED` 鉴权、定长审计环形缓冲（T1）。
- `indurtdb-client`（`irtcli_*`）：本地写队列（默认 256，同点位合并去重，满则告警不静默丢）、断连重放、同步/异步两种写入模式（T3）。
- 跨进程变更通知：复用已建立的 UDS 连接广播变更，订阅者收到 `RTDBD_OP_NOTIFY`（T4）。
- `source_timestamp_ns`（偏移 112，占原 padding）与 `COMM_FAILURE` 质量码落地，**`sizeof(indurtdb_point_t)` 仍为 128，既有字段偏移不变，ABI 保持 v1**（T5）。
- supervisor 自动拉起 + 重启 attach 已有段（不重建），RTO 实测 ≈12ms（T2）。
- 端到端混合角色测试 `tests/integration/test_e2e_mixed.cpp`：驱动（客户端写）→ rtdbd → 共享内存 → 控制逻辑（核心库直读）/ HMI（跨进程通知），含服务重启后重放场景（T6）。
- `scripts/run_e2e.sh`：端到端脚本（清理残留守护进程/socket/shm → 构建 → 混合角色用例 → rtdbd 集成回归），已接入 CI 双配置。
- UDS 往返延迟实测报告 `docs/06-开发规划/11-v3.3-T0-UDS延迟实测报告.md`（16B：P50 11.585μs / P99 18.182μs；门槛通过）。

### Fixed
- **`indurtdb-client` 未屏蔽 `SIGPIPE`**：`rtdbd` 崩溃后客户端向失效 socket 写入会被内核投递 `SIGPIPE` 直接终止，与 fail-operational 目标相悖。改为 `send(..., MSG_NOSIGNAL)`，失败由返回码表达（T6 端到端发现并修复）。
- `irtcli_flush()` 在旧连接失效时不重连，导致服务恢复后需二次 flush 才重放。现 IO 失败后先重连再重试一次，"恢复后一次 flush 完成重放"成立。
- 测试守护进程继承测试进程 stdio：父进程异常退出后成为孤儿并持有输出管道，挂住 ctest / CI 采集。测试中改为 `setsid()` + stdout/stderr 重定向到 `/dev/null`。
- `test_c_quality` 的 `TimeoutDetectionConcurrentWriteSurvives` 使用 `timeout_ns = 1`，断言依赖"并发写恰好落在纳秒级窗口内"，属**竞态断言**：Debug 构建与 CI 多任务争用下 writer 线程被抢占即失败（CI Debug 红灯、Release 绿）。改为确定性超时窗口（1s），并新增 DQ-07「陈旧点位在并发写期间仍须被标记」补回覆盖率（写者限速 200µs 保证确定性）。
- 附带发现并**文档化**边界：`check_timeouts()` 在写入者无间隙自旋时可能整轮取不到全局 seqlock 而返回 0（真实采集周期下不触发）——已写入 README / SDK 手册约束第 4 条，并立 [issue #19](https://github.com/turnarond/InduRTDB/issues/19) 供 v3.4 评估。

### Changed
- **版本一致性由构建系统守护**：`test_c_version` 不再硬编码版本号，期望值由 CMake `project(VERSION)` 注入（`INDURTDB_EXPECT_VERSION_*`）。此前每次发布都需手改测试，否则红灯（本次发布实测踩到）。
- 白皮书 4.0 → 4.1、用户体验白皮书 4.0 → 4.1：新增读写分离与双通道、受控通道实测延迟、跨进程通知已可用，并修正"不支持跨进程通知""无鉴权审计"等已过时表述。
- SDK 手册新增「indurtdb-client（受控通道 API）」章节（`irtcli_*` 函数、返回码与语义）。

### 发布信息
- 版本号四处同步：`VERSION` / CMake `project(VERSION)` / `indurtdb.h` 版本宏 / README + CHANGELOG 均为 **3.3.0**。
- **ABI 保持 v1**：`sizeof(indurtdb_point_t)` 仍为 128，既有字段偏移不变，与 v2.x 逐字节兼容。
- 发布前按 `docs/06-开发规划/09-文档一致性检查清单.md` 逐项勾选（见该文"v3.3.0 勾选记录"）。
- 验证：Debug / Release 零警告；`ctest` 22/22；`verify_consume.sh`、`run_soak.sh`(30s)、`run_bench.sh --quick`、`run_e2e.sh` 全部通过。

---

## [3.2.0-docs] — 2026-09-23「文档治理基线」（仅文档，库版本仍为 3.1.0）

### 定位统一
- 对外口径统一为「**node-server 底层共享内存实时数据层**」；北向 OPC UA、持久化/历史、集群同步一律归 node-server / Bridge，本库不重复造轮子。

### Added
- **统一版白皮书 4.0**（`docs/01-白皮书/01-产品白皮书.md`）成为对外口径唯一来源。
- `docs/06-开发规划/08-功能评审与下一步规划.md`：功能盘点、竞品对标（iceoryx / IoTDB / openHistorian / OPC UA）、差距清单 G8–G20、版本边界。
- `docs/06-开发规划/09-文档一致性检查清单.md`：发布前 Release Checklist，防止文档腐败。
- README / 白皮书 / SDK 手册统一声明 **6 条已知行为约束**（peek 单拷贝、单进程单例、写冲突 busy 不重试、超时检测 best-effort、订阅为进程内回调、无鉴权/加密/持久化）。
- `docs/05-SDK手册/03-C-API参考手册.md` 补齐缺失的 `indurtdb_check_timeouts()` 条目。

### Changed
- 白皮书 1.0 / 2.0 移入 `docs/01-白皮书/归档/` 并加"口径废弃"横幅；用户体验白皮书升级至 4.0 并重编号为 `02-用户体验白皮书.md`。
- `docs/README.md` 更新目录索引、阅读路径与文档约定（含 Release Checklist 要求）。
- `.gitignore` 增加 AI / 插件中间目录忽略：`.codegraph/`、`.superpowers/`、`.omc/`、`.claude/`、`.codebuddy/memory/`。

### Fixed（11 条文档与实现不符）
1. `peek()` "零拷贝、返回共享内存指针" → 实为**单拷贝到 `_Thread_local`**
2. "多实例隔离 / 分片 ✅" → 实为**单进程单例**（跨进程实例隔离正常）
3. OSAL 抽象 `IThreading` / `INotification` → 实仅有**时间 + 共享内存**两类能力
4. "24 个函数" → 实为 **26 个函数**
5. "订阅推送延迟 ≤50μs（通知到订阅进程）" → **跨进程订阅不存在**，指标删除
6. 集群 / VSOA RPC 作为卖点 → **未实现且已不在边界内**，口径下线
7. 安全对比表把 VSOA 认证/加密算作本库能力 → 本库**零鉴权零加密**，`access` 是静态只读标记
8. 吞吐"≥50k 点/秒" → 替换为 **x86 实测值**（5.2M op/s）
9. 未声明多写者写冲突语义 → 明确 **`write_*` 返回 -2（busy），不阻塞、不重试**
10. 测试数量口径不清（各处写 14 / 15 / 26 不等） → 统一为**双口径**：gtest **26 套件 / 126 用例**，ctest 注册 **16 个**（15 单元 + 1 多进程集成）。两者是不同粒度，此前被误当成互相矛盾（SRS / 演进规划 / Seqlock 技术文档 / 用户体验白皮书 / 评审文档 / CODEBUDDY.md 均已统一）
11. `04-技术文档/01-Seqlock算法设计文档.md` 仍描述已移除的 `irt_seqlock_read()` → 已标注"早期设计、已移除"并说明现行单拷贝 `peek` 实现

### Notes
- 本次为**纯文档版本**：不改代码、不改 ABI，**库版本号保持 3.1.0**（`VERSION` / CMake / `indurtdb.h` 宏不变），避免"版本号前进但功能未变"造成误导。
- 建议打 tag `v3.2.0-docs` 作为文档基线；v3.3 起进入能力版本，届时再同步 bump 库版本号。

---

## [3.1.0] — 2026-08-09

### Added
- **崩溃恢复** (irt_shm): owner 进程崩溃后, attacher 通过 `kill(pid, 0)` 存活检查接管所有权 (`irt_shm_os_claim_ownership`)
- **Seqlock 奇数恢复**: attach 时检测到遗留的奇数 write_seq (写锁内崩溃) 自动推进到偶数, 恢复一致性
- header 填充区新增 `owner_pid` 字段 (128 字节布局保持不变)
- OSAL 新增 `irt_shm_os_claim_ownership()` 接口 (posix/sylixos 双平台)
- **集成产品化**: 三种方式将 InduRTDB 作为库引入 C/C++ 工程
  - `find_package(InduRTDB)`: install 规则 + CMake 包导出 (Config/Version/Targets)
  - pkg-config: `indurtdb.pc` 生成与安装
  - FetchContent / add_subdirectory: 源码内嵌, 默认子项目隔离
- `InduRTDB::indurtdb` 命名空间目标 (三条消费路径统一链接名)
- 子项目隔离: `INDURTDB_IS_TOP_LEVEL` 检测 + `INDURTDB_BUILD_TESTS`/`INDURTDB_BUILD_EXAMPLES` 选项门控
- 版本宏 `INDURTDB_VERSION_MAJOR/MINOR/PATCH/STRING` + 一致性测试 (`test_c_version`)
- 开箱即用 starter 模板 (`templates/indurtdb-starter`, find_package/FetchContent 双模式)
- 外部消费回归脚本 (`scripts/verify_consume.sh`, 含 pkg-config 前缀一致性校验)
- 集成指南 (`docs/05-SDK手册/04-集成指南.md`)

### 产品化交付 (v3.1.0 发布缺口, 2026-08-10)
- **测试覆盖强化**: 边界/异常/质量路径 49 用例 (`test_c_edge_cases`)
- **soak 长稳测试**: 多进程持续读写 + 数据完整性校验 (`tests/soak/`, `scripts/run_soak.sh`)
- **故障注入测试**: kill-owner 崩溃自愈 / 奇数 write_seq 恢复 / SIGKILL 活跃 owner (`tests/soak/fault_injection_test.c`)
- **x86 性能基准**: P99 write_int32 0.39μs / read_int32 0.07μs / peek 0.06μs, 全部超越 10μs 设计目标 (`tests/bench/`, `scripts/run_bench.sh`)
- **CI 流水线**: GitHub Actions, Debug/Release 双配置, build+ctest+verify_consume+soak+bench (`.github/workflows/ci.yml`)
- **定位与边界文档**: README 前列定位/边界表, 明确与 node-server 分工

### Changed
- demo 改为经 pkg-config 消费已安装库 (`demo/Makefile`, `INDU_PREFIX` 可覆盖)

### Fixed
- fork 后子进程 owner 标记未清除导致 `shm_unlink` 误删父进程共享内存段 (`indurtdb_initialize`)

### Notes
- VERSION 文件、CMake project(VERSION)、indurtdb.h 版本宏已统一为 3.1.0
- `indurtdb.pc` 的 `prefix` 在 configure 阶段写入; 安装前缀须经 `-DCMAKE_INSTALL_PREFIX` 指定

---

## [3.0.0] — 2026-07-27

### 概述
纯 C 重写。所有模块从 C++ (v2.x) 直译为 C11，保证共享内存布局逐字节一致。

### 收益
- **API 面积极小**：全部功能浓缩为单一头文件 `indurtdb.h`，仅 100 行、26 个函数，学习成本几乎为零
- **零 C++ 运行时依赖**：不依赖 STL、异常、RTTI、虚表，可在任何 C11 编译器上构建和链接
- **代码量大幅缩减**：核心 C 源码仅 ~760 行 + 内部头 ~300 行，远少于原 C++ 实现（含 C API 桥接层）
- **编译速度显著提升**：无模板展开、无 STL 头文件包含链，增量编译接近 C 编译速度
- **确定性执行**：去除虚函数调用（间接跳转），所有调用路径编译期确定，更利于 WCET 分析
- **跨语言 FFI 原生兼容**：纯 C API 可被 C++、Python ctypes、Rust FFI、Go cgo 直接调用，无需桥接层
- **SylixOS 友好**：避免 SylixOS 对 C++17 特性支持不完整的问题（特别是 stdatomic），全部使用 `__atomic` builtins
- **单例无锁设计**：全局 Seqlock + 无堆分配，运行时无内存碎片，适合 7x24 工业场景

### Added
- 纯 C 公共 API (`include/indurtdb/indurtdb.h`): 26 个函数，单头文件，零 C++ 依赖
- C11 OSAL 层 (`irt_osal.h`): POSIX + SylixOS 双平台，无虚表
- irt_shm 共享内存段管理: shm_open/mmap, owner 检测, magic/version 校验
- irt_point_manager: 4 种类型写入 (bool/int32/double/string), seqlock 读, 单拷贝 peek, 超时检测
- irt_subscription: 回调注册/通知/心跳/僵尸清理, 定长 Slot 数组
- irt_config: 轻量 key=value 解析器 + YAML 点位元数据解析
- 单元测试 x14 (C API, config, layout+seqlock, osal, point_manager, shm, subscription, boundary, concurrency, data_model, multi_instance, performance, quality)
- 集成测试 x1 (多进程 fork + 布局回归): 6 用例, 覆盖父子进程读写和原始字节布局校验
- `indurtdb_peek()`: 单拷贝读取, 返回线程本地缓冲指针（同线程下次 peek 覆盖, 需长期持有请用 read_point）
- `indurtdb_read_range()` / `indurtdb_write_range_*()`: 批量读写接口
- `indurtdb_subscribe()` / `indurtdb_unsubscribe()`: 变更订阅
- `indurtdb_load_config()`: 从 YAML 配置文件加载点位元数据
- `indurtdb_update_heartbeat()` / `indurtdb_is_initialized()`: 心跳与状态查询
- `indurtdb_check_timeouts()`: 超时检测, 将超时点标记为 QUALITY_TIMEOUT
- `indurtdb_get_write_count()` / `indurtdb_get_timeout_count()` / `indurtdb_get_last_error()`: 统计与错误查询
- _Thread_local error storage (indurtdb_get_last_error)
- Shared memory layout byte-identical to v2.x
- C11 _Static_assert for layout verification

### Changed
- **语言**: C++17 → C11 (gcc), 测试保留 C++17+gtest
- **构建**: `-std=c++11` → `-std=c11` (库), `-std=c++17` (测试)
- **编译选项**: C 文件 `-Wall -Wextra -Werror`
- **头文件**: `<indurtdb/api/c/indurtdb_c.h>` → `<indurtdb/indurtdb.h>`
- **单例模式**: C++ static local + PIMPL → C static global struct
- **API 设计**: 模板 write<T>() → 显式类型函数 (write_bool/int32/double/string)
- **模块命名**: irt_ 前缀 (InduRTDB C 实现), 内部头不暴露给用户
- **测试框架**: 7 个独立 test suite → 统一 C API 测试套件
- **项目结构**: include/ 精简为单一公共头, src/ 按 core/api/osal/internal 组织

### Fixed
- 消除所有虚函数开销 (OSAL, PointManager, SubscriptionManager)
- 消除所有 STL 容器依赖 (vector/map/function/mutex/unique_ptr)
- 消除所有异常处理路径
- 修复 Seqlock 多进程 ABA 防护 (uint64_t 保证不溢出)

### Removed
- C++ PIMPL 实现层 (`src/api/cpp/`)
- C ABI 桥接层 (`src/api/c/`)
- `ISeqlock` / `ISharedMemory` / `ITime` / 所有虚接口
- `std::function` / `std::vector` / `std::unordered_map` / `std::mutex`
- POSIX C++ 封装 (`src/osal/posix/` C++ 文件)
- C++ 单元测试 (API/config/layout/seqlock/osal/pm/shm/sub — 全部以 C 重写)
- `SeqlockFactory` / `SubscriptionManagerUtils` 等工具类

### 兼容性
- 共享内存布局逐字节兼容 v2.x: Header (64B) + PointData (128B) + SubscriberEntry (16B)
- magic (0x1DBA1DBA), version (1) 保持不变
- C API 函数签名与 v2.x C ABI 向后兼容

---

## [2.1.0] — 2026-05-11

### Added
- 多进程集成测试 (6 用例)：AllDataTypes, ZeroCopyPeek, MultipleReaders, BulkMixedTypes, HeartbeatVisible, InstanceIsolation
- `safe_fork_and_run` 模式：子进程通过 `_exit()` 安全退出，避免继承的析构函数错误地 `shm_unlink`
- 轻量 YAML 配置解析器 (`ConfigLoader`)，零第三方依赖
- `InduRTDB::write(PointId, const char*)` 非模板重载，修复字符串字面量类型推导
- `SharedMemorySegment` 公共头文件 (`shared_memory_segment.hpp`)
- `VERSION` 文件

### Changed
- **Seqlock 重构**：200+ 行 OOP 层次（ISeqlock/SeqlockException/Factory/Utils）→ 70 行轻量 inline 自由函数 (`seqlock_write_begin/end/read`)
- **PointManager 重写**：虚接口 + `vector<unique_ptr<ISeqlock>>` → 非虚类 + 直接操作共享内存 `PointData*` 数组 + 全局 `header_->write_seq` Seqlock
- **SubscriptionManager 重构**：`std::unordered_map`/`std::vector`/`std::function`/`std::mutex` → 定长 `SubscriberSlot[256]` + C 函数指针回调
- **API 层**：去掉全局 `std::mutex`，`subscribe`/`loadConfig`/`updateHeartbeat` 从 stub 改为完整实现
- **C ABI**：17 个函数从 stub 改为完整桥接实现
- **OSAL**：删除重复的 `linux/` wrapper 层和废弃的 `interface/` stubs，统一为 POSIX 实现
- SharedMemorySegment 修复：`unique_ptr<ISharedMemory>` 生命周期从局部变量提升为成员变量
- PointManager::peek() 从 `static temp` 拷贝改为真正零拷贝（直接返回 `&points_[id]`）
- 构建：`libindurtdb.a` 编译通过，零警告；59 tests 全部通过

### Fixed
- Seqlock `s1` 可能未初始化 (`-Werror=maybe-uninitialized`)
- `SubscriptionManager` 测试缓冲区溢出（`shm_table_[4]` 传入 `max_subscribers=32`）
- `AlignmentTest` 两处断言逻辑错误（栈对齐假设 / `posix_memalign` 最小对齐要求）
- `write("string literal")` 类型推导为 `const char[N]` 导致的链接错误

### Removed
- `ISeqlock` / `Seqlock` / `SeqlockException` / `SeqlockFactory` / `SeqlockUtils` 类层次
- `ISubscriptionManager` 虚接口
- `src/osal/linux/` 目录（POSIX 重复封装）
- `src/osal/interface/` 目录（废弃 base 类）
- 各测试文件独立的 `main()` 函数（统一使用 `GTest::gtest_main`）

---

## [1.0.0] — 2026-03-27

### Added
- 初始项目脚手架
- 四层架构：Application / API / Core / OSAL
- 类型系统：`PointData` (128B), `InduRTDBHeader` (64B), `SubscriberEntry` (16B)
- OOP 风格 Seqlock 实现 (`ISeqlock` / `Seqlock` / `SeqlockFactory`)
- `PointManager` 虚接口 + `PointManagerImpl`
- `SubscriptionManager`（STL 容器实现）
- `SharedMemorySegment` 接口定义（空壳）
- `ConfigLoader` 接口定义（空壳）
- C++/C API stub
- POSIX OSAL 实现 (shm_open/mmap, Unix Domain Socket, pthread)
- Google Test 框架集成
- 需求文档 (SRS, 编码规范)
- 设计文档 (HLD, 工程框架架构, LLD)
- 技术文档 (Seqlock算法设计)
- 开发规划
