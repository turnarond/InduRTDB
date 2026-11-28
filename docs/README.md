# InduRTDB 文档总览

> **v3.12.0 功能边界版交付说明（2026-11-26 更新）**：[`交付说明-v3.12.0.md`](./交付说明-v3.12.0.md)——功能盘点 + S1–S4 同步语义 + S5/S5b/S5c/S5d 6 板现场取证完成；发布门 **FAIL 7**（未放行）；含集群同步边界声明（13 号 D1：rtdbd 内自持、不依赖 node-server；主备切换不做）、能力清单、使用手册与 SDK 接口索引。**边界版 tag `v3.12.0-fence`**（非 `v3.12.0` 正式版）、`VERSION` 3.12.0、未合 main、对外口径"未验证、不支持生产部署"未改。（后续各阶段登记行中的 FAIL 8/未打 tag 为历史时点记录，保留作审计。）

> 文档是 InduRTDB 唯一的对外接口。本目录按「由浅入深」的阅读顺序组织，文件夹与文件均以数字前缀排序。当前对齐纯 C v3.10.0 实现与 v3.10 文档治理口径。

## 目录结构

| 目录 | 内容 | 适合读者 |
|------|------|---------|
| [`01-白皮书/`](./01-白皮书/) | 产品白皮书（统一版 4.0）、用户体验白皮书；历史版本见 `归档/` | 产品决策者、客户、初次了解者 |
| [`02-需求文档/`](./02-需求文档/) | 需求规格说明书（SRS）、编码规范 | 需求/架构/评审人员 |
| [`03-设计文档/`](./03-设计文档/) | 概要设计（HLD）、详细设计（LLD）、集成产品化设计 | 架构师、开发者 |
| [`04-技术文档/`](./04-技术文档/) | Seqlock 无锁算法、从 C++ 到 C 重写实践 | 进阶开发者 |
| [`05-SDK手册/`](./05-SDK手册/) | 快速入门、开发者指南、C API 参考、集成指南、**v1→v2 迁移指引** | 集成开发者 |
| [`06-开发规划/`](./06-开发规划/) | 开发总结、版本完成总结、任务规划、技术演进规划、产品化交付计划、**功能评审与下一步规划**、**文档一致性检查清单**、**v3.3/v3.4/v3.9 任务规划与 UDS 实测报告**、**Linux 产品化完善计划** | 维护者、贡献者 |
| [`07-部署运维/`](./07-部署运维/) | **安装配置、启动守护、监控诊断、故障排查与升级** | 集成开发者、运维人员 |
| [`08-验证记录/`](./08-验证记录/) | **验收证据**：端到端测试输出、协议/布局实测、功能视图截图（命名约定见目录内 README） | 维护者、评审人员 |

> `06-开发规划/` 下的历史总结文档（v3.0.0 完成总结、早期工作总结等）为**当时快照**，其技术结论以最新设计文档与白皮书为准。
>
> 原 `docs/plans/`、`docs/superpowers/{plans,specs}/` 等英文/工具目录已收敛到 `03-设计文档/`（09–13）与
> `06-开发规划/`（15–20），引用链接已同步；新文档一律落中文序号目录。
>
> **v3.12 集群同步**：[`03-设计文档/13-2026-11-06-集群同步边界与假设裁决`](./03-设计文档/13-2026-11-06-集群同步边界与假设裁决.md)
> 是边界/拓扑/确认语义/规模/验收数值的**裁决单一真源**；`12-2026-10-27-集群同步设计` 为 DRAFT，与之冲突处以 13 号为准。
> **2026-11-06 首签结论「返工」**（见 [`reviews/v3.12-集群同步与VSOA双栈前端`](./03-设计文档/reviews/v3.12-集群同步与VSOA双栈前端.md) 与 13 号 §8）；同日 7 题重裁定稿，正式方案见 13 号 **§9**。
> **2026-11-07**：用户裁决拆分 §10 POC 门槛为 A（设计期）/ B（实现期）两段（**§10.2**）；A 段 6 项取证闭环，证据见 [`08-验证记录/v3.12-T0-VSOA通道取证`](./08-验证记录/v3.12-T0-VSOA通道取证.md)；
> 独立复评第二签结论 **「有条件通过」+ 4 条硬条件**（见 [`reviews/…-复评第二签`](./03-设计文档/reviews/v3.12-集群同步与VSOA双栈前端-复评第二签.md) 与 **§10.3**）。
> **当前状态：STOP（机械）**——2026-11-07 已修发布门缺陷（`conditional` 第三类 + `--conditions` 台账）并完成 4 条硬条件实现（TDD、canary 4→8 项）。独立整改复验第三签（[`reviews/…-独立第三签`](./03-设计文档/reviews/v3.12-整改复验-独立第三签.md)）裁定 HC1/HC2/HC4 置 `closed=true`、HC3 暂保持 false；独立 HC3 复验第四签（[`reviews/…-独立第四签`](./03-设计文档/reviews/v3.12-HC3复验-独立第四签.md)）**通过**，HC1–HC4 现已全部按裁定置 `closed=true`（并补 H-2 纵深：`verified_by` 必须 `ai-independent`）。但 B 段 7 项 `pending`、`ctest -N` 无 IR 用例，`release_gate.py --conditions` 实测 FAIL（8 条），**发布门仍不可放行**。**实现期计划见 [`14-…实现期计划`](./03-设计文档/14-2026-11-07-v3.12实现期计划.md)**（M0–M7 里程碑 + 可证伪退出门，M0 须用户拍板解除开工禁令）。见 13 号 **§10.3 / §11**。
> 版本基线已按用户拍板统一 **3.11.0**；`vsoa/` 246 文件不入库。**不得开工写代码、12 号文档暂不回填、对外发布口径不改**。
>
> **2026-11-14 设计文档补登记（15–20 号）**：[`15-M3.3-M4实施划分`](./03-设计文档/15-2026-11-11-M3.3-M4实施划分.md) · [`16-M3.3剩余切片执行计划`](./03-设计文档/16-2026-11-12-M3.3剩余切片执行计划.md) · [`17-IR5端到端通知定向方案`](./03-设计文档/17-2026-11-12-IR5端到端通知定向方案.md) · [`18-T1T2本机实测框架方案分析`](./03-设计文档/18-2026-11-12-T1T2本机实测框架方案分析.md) · [`19-M5阶段B段闭环方案分析`](./03-设计文档/19-2026-11-14-M5阶段B段闭环方案分析.md) · [`20-M5阶段B段闭环执行计划`](./03-设计文档/20-2026-11-14-M5阶段B段闭环执行计划.md)。
> **2026-11-19 补登记**：[`21-SylixOS适配可行性分析`](./03-设计文档/21-2026-11-19-SylixOS适配可行性分析.md)——SDD 第一步（独立评审通过 + q-A~q-D 裁决落痕）；分析 rtdbd/VSOA 在 SylixOS PLC 的移植可行性。配套变更卡 [`v3.12-SylixOS-G0G1单台功能测试`](./02-需求文档/changes/v3.12-SylixOS-G0G1单台功能测试.md)（评审通过）与实施报告 [`v3.12-SylixOS-G0G1单台测试实施报告`](./08-验证记录/v3.12-SylixOS-G0G1单台测试实施报告.md)：G0 交叉编译通过、G1 发现写路径 8 字节原子在 SylixOS 触发内核异常（阻塞缺陷，如实记录）。针对该缺陷的 bugfix 见变更卡 [`v3.12-SylixOS-atomic64-alignment修复`](./02-需求文档/changes/v3.12-SylixOS-atomic64-alignment修复.md)（评审通过，seqlock 写锁内普通自增）与实施报告 [`v3.12-SylixOS-atomic64修复实施报告`](./08-验证记录/v3.12-SylixOS-atomic64修复实施报告.md)：修复已实施，Linux 零回归、板上 `SMOKE_RESULT: PASS (4 passed, 1 N/A)`（崩溃点消除、并发写计数精确）。[`22-SylixOS-G2-rtdbd主路径移植方案分析`](./03-设计文档/22-2026-11-19-SylixOS-G2-rtdbd主路径移植方案分析.md)——G2 SDD 第一步（两轮独立评审通过 + h-A~h-D 裁决落痕）：VSOA socket 符号/ABI 已确认、运行未验；G2 裁决收窄为写入+NOTIFY 最短闭环（订阅重建/审计-health/网关另立）。实施变更卡 [`v3.12-SylixOS-G2实现`](./02-需求文档/changes/v3.12-SylixOS-G2实现.md) 与实施报告 [`v3.12-SylixOS-G2实现报告`](./08-验证记录/v3.12-SylixOS-G2实现报告.md)：G2 全部完成——代码侧 Linux 零回归 + 交叉编译零警告，板上端到端 `E2E_RESULT: PASS (5/5)`（VSOA 写入+定向 NOTIFY 最短闭环，loopback bind/datagram 实测可用），设备已清理。**单台板测不替代 F2/F3a/F4 取证、不改变平台支持口径、发布门仍 FAIL 8**。
> **2026-11-20 q2 补登记**：[`23-q2-GateT门禁加固方案分析`](./03-设计文档/23-2026-11-20-q2-GateT门禁加固方案分析.md)——两轮方案评审通过；用户批准变更 q2 实施时点（原"留 P4/P5"→契约部分提前独立实施）。变更卡 [`v3.12-q2-GateT门禁加固`](./02-需求文档/changes/v3.12-q2-GateT门禁加固.md)（评审通过）已实施：台账 `required_irs` 扩到 13 名（7 IR + 13 号 §11.1 的 6 个冻结 Gate/T 名）、`test_checkers.py` 新增"恰好缺一个 Gate 名 ⇒ FAIL"bad/good 样本；test_checkers ALL PASS、全量门禁 ALL GREEN（9 守卫）、基线顺序 RC=0。发布门仍 FAIL 8（快照未注册 6 名，预期收紧）；用例注册留 P2/P4、不改对外口径。
> **2026-11-20 G3 补登记**：[`24-G3单台语义与时钟方案分析`](./03-设计文档/24-2026-11-20-G3单台语义与时钟方案分析.md)——SDD 第一步（独立评审通过，无 P0）：把 G3 切三层（L1 单台可证伪事实 / L2 需 F4 整机重启 / L3 需 F2 多节点）；核实 IR6 两态、IR7 epoch 均**未实现**（仅注释与设计占位），无 digest/epoch 持久化判定载体；明确 SylixOS 无 fork 两进程编排与 `kill(pid,0)` 板上未验为 L1 前置。**聚合提交方案、暂不实现**，L1 探针待另行裁决+设备操作授权；发布门仍 FAIL 8、不改对外口径。
> **2026-11-20 h-A 补登记**：[`25-hA订阅真实重建方案分析`](./03-设计文档/25-2026-11-20-hA订阅真实重建方案分析.md)——SDD 第一步（独立评审通过，无 P0；1 P1 首要裁决点已补）；用户裁决 s-0=**必须自动重建**（推翻源码"重连即新连接/装空集正确"既有立场）、s-A=**客户端仍 hello**、s-B=**先交付方案**。实现变更卡 [`v3.12-hA订阅真实重建实现`](./02-需求文档/changes/v3.12-hA订阅真实重建实现.md)：**已实施并验证通过**——实行阶段评审发现 2 P0（断链入队被 stale 丢弃 / 无稳定身份匹配），用户裁决 s-A′=α（服务端 session_id + rebind URL）；实现改为"新会话就绪直接恢复"+session_id 精确匹配，IR3 纯逻辑 4 新增测绿、ON 60/60、真实断链重连 e2e PASS、OFF ALL GREEN（9 守卫）。发布门仍 FAIL 8、不改对外口径。
> **2026-11-20 h-B 补登记**：[`26-hB审计注入与health镜像方案分析`](./03-设计文档/26-2026-11-20-hB审计注入与health镜像方案分析.md)——SDD 第一步（独立评审通过，无 P0；3 P1 已修）；用户裁决 t-A 仅 `/health`、t-B 审计**要求可追溯**、t-E VSOA 等价连接检查、t-C 合并一卡、t-D 先交付方案。实现变更卡 [`v3.12-hB审计注入与health镜像实现`](./02-需求文档/changes/v3.12-hB审计注入与health镜像实现.md)：**已实施并验证通过**——实行评审发现 3 P0（logbuf 阻塞 / health uptime 致逐字节不可证 / 生产回调 static 不可测），改为纯内存 sid 环（service_id 旁路、零 I/O）+ 生产回调独立可测 TU + health 真纯函数（输入注入）+ VSOA /health 专有免鉴权分支；test_hB_audit/health 单测绿、ON 62/62、/health e2e PASS、h-A 回归绿、OFF ALL GREEN（9 守卫）。不改 opcode/24B 条目/ABI；发布门仍 FAIL 8、不改对外口径。
> **2026-11-21 h-C 补登记**：[`27-hC-VSOA-UDS网关方案分析`](./03-设计文档/27-2026-11-20-hC-VSOA-UDS网关方案分析.md)——SDD 第一步（独立评审发现 1 P0+3 P1+4 P2 全返工）；用户裁决 u-0=**设备侧代理**（hello 阶段 loopback 结构性阻断，改为设备上本地代理中转、不改核心鉴权模型，代理另立 SDD）、u-A=只读类含 GET_PEERS、u-B Linux x86_64、u-C 放弃经网关 peers set、u-D 单只读服务身份、u-E listener≤16。拓扑由"外部 PC 直连"改为**两跳**（设备侧代理 + 外部 PC 瘦网关）；不新增 opcode/ABI。**聚合提交方案、暂不实现**，实现另立变更卡+开工授权；发布门仍 FAIL 8、不改对外口径。
> **2026-11-23 h-C 设备侧代理补登记**：[`28-hC设备侧代理方案分析`](./03-设计文档/28-2026-11-23-hC设备侧代理方案分析.md)——27 号 u-0"代理另立 SDD"的第一步（两轮评审通过：首轮 7 P1 → v2 → 终验无新 P0）。用户裁决 d-A=指定管理网卡、d-B=N:2 聚合+RBE 语义适配（替代 27 号每 listener 独立会话）、d-C passwd+单只读身份足够、d-D RPC3s+先 rtdbd 后代理、d-E 正式 license+先交付方案、d-F 外部 PC 瘦网关另立 SDD。关键事实：role 互斥需双 token（plc+sync_admin）、4 只读 URL（list/find/meta/logs）依赖 rtdbd 补 handler 故代理不能独立交付、16×2 会话耗尽 32 槽故 N:2 聚合、同进程双角色须 spike。**聚合提交方案、暂不实现**；发布门仍 FAIL 8（用户裁决保持、不手填假绿）、不改对外口径。
> **2026-11-24 h-C 前置实现补登记**：[`v3.12-hC前置-rtdbd只读URL补齐实现`](./02-需求文档/changes/v3.12-hC前置-rtdbd只读URL补齐实现.md)——28 号 §3.2"4 只读 URL 是设备侧代理前置依赖"的实现已完成：4 个输入全注入纯函数（dispatch）+ UDS op_* 改造（字节不变）+ VSOA 4 URL 专有 listener（显式 β 门禁 plc 可读/sync_admin 拒、resp 8192B 截断）+ test_hC_readonly 6 测 + ON e2e 只读用例。两轮评审通过（2 P0+7 P1、终验新 P0 全闭环）；OFF ALL GREEN、ON 63/63、h-A/h-B 回归绿、dispatch 边界 ok。**不改 opcode/POD/对外口径/发布门 FAIL 8**；发布门仍 FAIL 8、未打 tag/合 main。
> **2026-11-24 h-C 主体设备侧代理实现补登记**：[`v3.12-hC主体-设备侧代理实现`](./02-需求文档/changes/v3.12-hC主体-设备侧代理实现.md)——新组件 `rtdbd-device-agent` 已实施：对外部 PC 暴露 VSOA server（d-A 指定网卡+passwd 准入）+ 2 条 loopback client（plc/sync_admin，d-B N:2）+ 并发 pending 表（按调用 arg 精确关联、无串台）+ URL 透传（订阅入口合法）+ RBE 适配（引用计数/首值缓存/二次扇出）+ 3s 超时/重连。spike 三进程 SPIKE_PASS、两轮评审通过（2 P0+9 P1）、OFF RBE 4 测绿、ON 三进程 e2e PASS（真实 rtdbd+代理+外部 client）、ON 65/65、前置全绿。**不改 opcode/ABI/对外口径/发布门 FAIL 8**；未打 tag/合 main。外部 PC 瘦网关（d-F）另立。
> **2026-11-24 生产发布阶段一补登记**：[`v3.12-阶段一-FAIL8建能力`](./02-需求文档/changes/v3.12-阶段一-FAIL8建能力.md)——生产发布四阶段之「建能力」已实施：门禁 `ir_snapshot` 从文本子串匹配改为 doc19 §5.5 现场 ctest -N 精确比对（三坏样本 RED）+ 并集快照脚本 `gen_ctest_snapshot.py` + 9 个冻结名真 ctest（5 IR Linux 近似真测试 + 4 Gate n/a 骨架、真达标靠阶段二现场独立工具）。两轮评审通过（5 P0+5 P1 全闭环）、OFF ALL GREEN、ON 74/74、13 名真实注册。**发布门仍 7 FAIL（B 段 pending 未填，阶段三处理）**、未改口径/版本/tag/main、不碰设备。
> **2026-11-25 同步语义 S1 补登记**：[`v3.12-S1-摘要与epoch地基`](./02-需求文档/changes/v3.12-S1-摘要与epoch地基.md)——按 13 号 D1（同步在 rtdbd 自持、不依赖 node-server）实施同步语义第一层地基：进程级全局 epoch 模块（next/is_stale/advance_to/字典序键，会话级 epoch 不参与裁决）+ 点快照数组输入的确定性 digest 纯函数（FNV-1a-64、按 type 有效字节、`fnv1a64-v1:` 版本标记，不改 lib ABI）。两轮评审 2 P0+5 P1 全闭环；RED 证据归档、OFF 68/68、门禁 ALL GREEN、红线零。S2 同步通道已实施（见下）。

> **2026-11-25 生产发布 S2 同步通道补登记**：[`v3.12-S2-同步通道`](./02-需求文档/changes/v3.12-S2-同步通道.md)——按 13 号 D1 在本库 rtdbd 内实现 server 侧同步通道：4 专有 URL（`/sync/hello|snapshot|delta|wait`）+ 定长 POD + 全局 epoch/digest 交换 + snapshot 分页（param/data 分离）+ delta 扫描游标水位 + WAIT 延迟动作（回调零阻塞、pump 异步回写）。两轮评审（3 P0+6 P1 全闭环）；unit 8 测、ON 两进程 loopback e2e PASS、ON 79/79、OFF 门禁 ALL GREEN、前置 13 测绿、dispatch 边界 ok、红线零。实施期修复 delta_scan 20 亿次循环卡死。**跨机 connector/全量源裁决/真实 wal 留 S2b/S3**；发布门仍 FAIL 8、未打 tag/合 main。
> **2026-11-25 生产发布 S3 逻辑选源补登记**：[`v3.12-S3-终态裁决`](./02-需求文档/changes/v3.12-S3-终态裁决.md)——按用户"不落 shm"裁决，S3 交付归一化 `(epoch,node_id)` 逻辑选源器（boot_id 禁入真值）+ 有界去重候选集（不写 shm）+ adapter 本机候选注入 accessor + JSON `logic-only`。**P10 三字段名隔离**（nodes_converged/terminal_hash/dict_max_snapshot_match 归 S5 现场独立采集），修复首轮"判据同值双赋恒真"假绿；不宣称数据收敛。两轮评审（1 P0+4 P1 全闭环）；unit 9 测、ON 81/81、OFF 门禁 ALL GREEN、前置 15 测绿、P10 grep 守卫+arch/dispatch 边界 ok、红线零。IR7 6 节点 fixture 留 S5。
> **2026-11-25 生产发布 S4 VSOA NOTIFY 延迟埋点补登记**：[`v3.12-S4-Notify延迟埋点`](./02-需求文档/changes/v3.12-S4-Notify延迟埋点.md)——按用户四契约裁决（只 VSOA / 独立 getter+URL / 每客户端一样本 / t1=cli_datagram 调用时刻）交付纯追加旁路环（write_seq+sample_count+dropped_unpaired、一 t0 多 t1 多样本）+ VSOA 两打点（写成功 t0、两层 guard 后 cli_datagram 后 t1）+ 只读 URL `/stats/notify`（仅 PLC 可读，S5 现场工具经此读延迟）。**不改任何冻结 POD**（rtdbd_notify_t 32B/notify_counters 32B/health 72B 零改动，新 stats POD 48B 锁死）；"尝试发出非确认送达"口径留痕。两轮评审（1 P0 状态机矛盾+5 P1 全闭环）；unit 6 测+ON e2e 非零延迟、ON 82/82、OFF 门禁 ALL GREEN、前置 19 测绿、arch/dispatch 边界 ok、红线零。
> **2026-11-25 生产发布 S5 现场取证工具建设补登记**：[`v3.12-S5-现场取证工具建设`](./02-需求文档/changes/v3.12-S5-现场取证工具建设.md) + 设计 `docs/plans/2026-11-25-S5现场取证设计.md`。按用户裁决"P10 全场 + P11 machine_restart_pull_full 保持 pending 不放行"，S5 只建工具：双角色（PLC + sync_admin loopback）板载 `s5_forensics`（三模式 f2/f3a/f4、自写 JSON、来源标注）+ 现场指令文档 + `v3.12-S5-capture-schema.md` 映射表 + `check_s5_capture.py`（三坏样本 RED）+ `test_c_s5_capture` 7 测。**不可得字段标 null+unavailable**（P10 三字段/F3a 两字段/P3 性能等），logic-only 禁填 measured；不硬防手改（签名链 + 回显交叉比对）。两轮评审（2 P0 双角色/F3a + 4 P1 全闭环）；SylixOS 交叉编译 AArch64 ELF 零警告、unit 7 测、self-test 全绿、OFF 74/74、ON 83/83、门禁 ALL GREEN、红线零。S5 真机预检：6 板全 PASS（双角色 hello + 23 字段 JSON + 核验 PASS，临时 JSON/进程已清）。
> **2026-11-25 生产发布 S5b 取证工具补强补登记**：[`v3.12-S5b-取证工具补强`](./02-需求文档/changes/v3.12-S5b-取证工具补强.md) + 设计 `docs/plans/2026-11-25-S5b取证工具补强设计.md`。因 S5 工具只采可达性、B 段字段 MISSING，用户裁决补强。S5b：body 捕获（`rpc_reply_t` 4224B ≥ 4104 peers POD、回调内 memcpy）+ 四类 client（PLC/sync_admin/sync_peer/bad-token）+ P7 负例（deny_bad_token/deny_peer_write）+ P8 peers 真值/拒绝 + S4 `notify_latency_ns` + **F4 主机侧两态比对**（不依赖板上持久；digest_match/peers_restored on-site，epoch_before/after 降级）。VALUE_LEN 8192、超长报错不静默截断、两处禁用集合同步。两轮评审（2 P0 F4持久/body尺寸 + 4 P1 全闭环）；unit 11 测、self-test good+5 坏样本 RED、AArch64 ELF 零警告、OFF 74/74、ON 83/83、门禁 ALL GREEN、红线零。P10/P11 保持 pending、未填 measured、发布门仍 FAIL 8。**6 板重部署/正式采集与 F4 重启另授权**。
> **2026-11-26 生产发布 S5c digest 现场采集补强补登记**：[`v3.12-S5c-Digest现场采集补强`](./02-需求文档/changes/v3.12-S5c-Digest现场采集补强.md)。因 S5b F4 JSON 缺 digest 字段，用户裁决补强。S5c：工具用现有 `/point/list`+`/point/get`（PLC 只读）现场装配点集 + 链 S1 `rtdbd_digest.c` 独立重算 digest；防假绿（`s5_f4_compare` 比对前校验 `_source=="on-site"`、双侧 null→false、空表 `weak:empty-set` + `digest_n_points` 机检），零产品改动、不新增 URL、不重传 rtdbd。两轮评审（3 P0+5 P1 全闭环）；unit 14 测、RED 归档、AArch64 ELF 零警告、4 板再次整机重启重采 F4 两态、24/24 JSON 核验 OK、主机比对 4 板一致、OFF 74/74、ON 83/83、门禁 ALL GREEN、红线零。**空表 digest 恒等为弱证据（机检标 weak:empty-set），不宣称数据收敛；P10/P11 仍 pending、发布门仍 FAIL 8、未打 tag/合 main**。
> **2026-11-26 正式发版准备与制度裁决**：[`正式发版准备评估`](./plans/2026-11-26-正式发版准备评估.md)（B 段 5 项约 30–45 人日）+ [`正式发版制度裁决决议`](./plans/2026-11-26-正式发版制度裁决决议.md)（用户逐项裁决：P7/P8 豁免字段白名单机器判据、P10/P11 rtdbd 内部应用不动 117）。[`发布门豁免字段机器判据`](./02-需求文档/changes/v3.12-发布门豁免字段机器判据.md) 已在 `feature/release-gate-exempt` 实施：权威字段全 7 项 + 白名单机检 + 二签强制（拒"白名单+自签"假绿）+ 16 项 self-test 全绿；RED 证据归档、2 份 fresh-context 独立签落盘、台账 `unavailable_exempt` 就位。**status 仍 pending、发布门仍 FAIL 7、不放行**；OFF 74/74、ON 83/83、门禁 ALL GREEN、红线零。
> **2026-11-26 生产发布 S5d P7/P8 字段补齐补登记**：[`v3.12-S5d-P7P8字段补齐`](./02-需求文档/changes/v3.12-S5d-P7P8字段补齐.md)。只改 f2 取证分支：loopback 临时预置→三字段真值→恢复初始表。补 P7 `deny_peer_write=130`、P8 `set_peers_idempotent=1`/`old_table_unchanged=1`（3 板一致、AArch64 ELF 零警告、3/3 JSON 核验）；现场指令三处修正（三角色 token/11 参数/`--vsoa-token-file`）+窗口期安全提示。台账 **P7 3/4、P8 5/6 fields 补齐，status 仍 pending**（无独立工程师签名、不置 measured）；`deny_non_loopback`/`join_triggers_full` 永久 unavailable；`.225` 离线留空、OFF 74/74、ON 83/83、门禁 ALL GREEN、红线零、发布门仍 FAIL 7（阶段一已修 ir_snapshot，历史 FAIL 8 口径作废）。
> **2026-11-26 签名链 + 离线板补取 + 发布门口径更新**：用户授权本人自签实测项——[`v3.12-现场取证签名链`](./08-验证记录/v3.12-现场取证签名链.md)（P7/P8 `verified_by` 指向该文件、`verified_at=2026-11-26`；P3/P6/P9/P10/P11 与不可得字段保持 pending/unavailable，不伪造）。`.225/.226/.227` 上电后补取 12/12 JSON 全 PASS，**6 板证据齐**；[`交付说明-v3.12.0`](./交付说明-v3.12.0.md) §4.1 口径更新为 FAIL 7（ir_snapshot 已修、B 段 7 项 pending），结论同步。**签名≠放行**：发布门仍 FAIL 7、VERSION 仍 3.11.0、未打 tag/合 main、对外口径未改。
> 15–18 号为 M3.3 切片规划与方案（已实施并合入 `release/v3.12`）；19/20 号为**纯规划文档**，经三阶段方案评审 + 第四签补证闭环（四签通过，[`reviews/M5阶段B段闭环方案分析-评审`](./03-设计文档/reviews/M5阶段B段闭环方案分析-评审.md)）。**发布门仍 FAIL 8、B 段 7 项 `pending`、未打 tag**；q1/q2/q4 已于 2026-11-15 书面裁决（均按推荐，方向已定），q2 实施时点 2026-11-20 经用户批准变更并提前实施（见上）；6 节点/现场取证待 M5/M6，本阶段不授权开工。

> **2026-11-27 生产发布 S5e rtdbd 内部快照应用补登记**：[`v3.12-S5e-rtdbd内部快照应用`](./02-需求文档/changes/v3.12-S5e-rtdbd内部快照应用.md)。按用户裁决"S3 不落 shm → rtdbd 内受控应用"，在 cluster 新增内部 apply（point_ids 映射、真失败路径、陈旧拒绝、失败不回滚）+ epoch 栅门**真接线**到 3 处同步受控 view（hello/delta/候选集）；原子性仅同步受控 view，GET/LIST/直连 SHM 仍可能见逐点进度，不宣称全局原子。两轮评审（首轮 3 P0：失败注入假绿/id 映射缺失/语义原子夸大 → v2 全修 → 终验通过）；unit 6 测（RED 反例+GREEN 正例+失败陈旧负例）、语义 RED 与构建前置 RED 双归档、`ai-independent` 独立第二签落盘；117 守卫绿、门禁 ALL GREEN、OFF 75/75、ON 83/83、AArch64 ELF 零警告、发布门仍 FAIL 7、P10/P11 pending、不放行。本切片在 `feature/sync-apply-internal` 分支、未合入。

> **2026-11-27 生产发布 S2b 跨机 connector 补登记**：[`v3.12-S2b-跨机同步connector`](./02-需求文档/changes/v3.12-S2b-跨机同步connector.md)。两轮评审（首轮 2 P0：127.0.0.2 loopback 真取不可证伪 / 入站 POD 8372B>8192B → v2 真实非 loopback 地址 192.168.30.210 + param/data 四段分离 308B/8064B 全修 → 终验通过）。部分实施：connector 建连+fd/input 分流、跨机 bind（禁 0.0.0.0）、hello epoch 取 max、入站单页 apply、P7 豁免撤销、unit 5 测绿；117 绿、OFF 76/76、ON 85/85、AArch64 ELF 零警告、发布门仍 FAIL 7。**2026-11-28 三缺口已补齐**：多页重组（8组×8页×63点/TTL5s/收齐才apply）、connector 主动 hello、非 loopback e2e 真取 `deny_non_loopback=130`（P7 4/4 字段齐）、独立签落盘；独立复验修 R1（hello body→data）/R2（未收齐返回 true），unit 7 测全绿。P10 三字段仍不可真取、P7/P8/P10/P11 status 仍 pending、发布门 FAIL 7 不放行。本切片在 `feature/sync-connector` 分支（含合入的 release-gate-exempt 前置）、未合入。

> **2026-11-28 生产发布 P10/P11 真值路径补登记**：[`v3.12-P10P11-真值路径`](./02-需求文档/changes/v3.12-P10P11-真值路径.md)。两轮评审（首轮 4 P0：反恒真证据错位/可观测量POD不存在/出站POD不兼容/主动hello回包断层 → v2 全修 → 终验通过）。部分实施：/sync/hello 出站解析 peer_state、候选合并+选源 sync_tick、pull_full 文件证据、反恒真机检（P10 双赋/空表坏样本 RED）；unit 4 测 + check_s5_capture 9 项全绿、OFF 77/77、ON 86/86、门禁 ALL GREEN、117 绿、AArch64 ELF 零警告、发布门仍 FAIL 7。**缺口如实标注**：产品自动 /sync/snapshot/full 拉取+apply、s5_forensics p10/f3b 取数、6 板现场/F3b/独立签另授权；P10/P11 仍 pending、不填假 measured、不放行。本切片在 `feature/p10p11-field-truth` 分支、未合入。

> **2026-11-28 生产发布 S2c 双 VSOA 端口补登记**：[`v3.12-S2c-双VSOA端口`](./02-需求文档/changes/v3.12-S2c-双VSOA端口.md)。现场暴露单端口互斥（PLC 仅 loopback vs sync_peer 跨机 bind）→ 用户裁决双端口。两轮评审（首轮 3 P0：P10 源 A 被 sync_gate 拒 / sync_peer token 无注入载体 / S2b 测试必失效 → v2 全修 → 终验通过）。实施：adapter FULL/SYNC_ONLY + admin loopback:18999（PLC/sync_admin token）+ peer 管理IP:18998（sync_peer token）+ fd 三级分流 + WAIT 双 pump + connector 18998 + p10 源 A 改 sync_peer client；integration `test_vsoa_auth` 7/7 PASS（双 server 实测）、OFF 77/77、ON 86/86、门禁 ALL GREEN、117 绿、AArch64 ELF 零警告、发布门仍 FAIL 7。**现场 6 板双端口部署/p10 双源取证/F3b 物理注入另授权**，P10/P11 仍 pending、不填假 measured、不放行。本切片在 `feature/p10p11-field-truth` 分支、未合入。

> **2026-11-28 生产发布本地写推进 epoch 补登记**：[`v3.12-本地写推进epoch`](./02-需求文档/changes/v3.12-本地写推进epoch.md)。F3b 30s 现场取证实锤 6 板 epoch 全 0、本地写不推进 → 不收敛；本切片在 dispatch 成功唯一出口挂 `rtdbd_epoch_next()`（VSOA/UDS 覆盖、失败写不推进、apply/config 不污染）+ 4 target 补链 + unit 写前后 epoch 断言；两轮评审（首轮无 P0、1 P1 补链漏 hc_agent + 5 P2 全修 → 终验通过）；RED 归档、GREEN 全绿、门禁 ALL GREEN、117 绿、OFF 77/77、ON 86/86、AArch64 ELF 零警告、发布门仍 FAIL 7。**F3b 现场复测另授权**，P10/P11 仍 pending、不填假 measured、不放行。本切片在 `feature/epoch-on-write` 分支、未合入。

## 推荐阅读路径

- **想了解产品** → `01-白皮书/01-产品白皮书` → `01-白皮书/02-用户体验白皮书`
- **要集成开发** → `05-SDK手册/01-快速入门指南` → `02-开发者指南` → `03-C-API参考手册` → `04-集成指南`
- **用的是 v1 API** → `05-SDK手册/05-v1到v2迁移指引`（含错误码语义变化与段迁移）
- **要理解架构** → `03-设计文档/01-概要设计文档` → `02-详细设计文档（LLD）` → `05-读写分离与双通道架构设计` → `04-技术文档`
- **要贡献代码** → `02-需求文档/02-编码规范` → `06-开发规划/08-功能评审与下一步规划`
- **要了解 v3.3** → `06-开发规划/10-v3.3任务规划` → `11-v3.3-T0-UDS延迟实测报告`
- **要了解 v3.4** → `03-设计文档/07-v3.4-布局v2与APIv2方案设计` → `06-开发规划/12-v3.4任务规划`
- **要了解 v3.9.x（已发布）** → `03-设计文档/08-v3.9-点位分区与命名空间方案设计` → `06-开发规划/14-v3.9任务规划`
- **要知道下一步做什么** → `06-开发规划/08-功能评审与下一步规划`（差距与版本边界） → `06-开发规划/13-Linux产品化完善计划`（Linux 三线落地计划）
- **要部署运行** → `07-部署运维/README`（含已知缺口与必读坑） → `01-安装与配置` → `02-启动与守护`
- **出故障了** → `07-部署运维/04-故障排查与升级`

## 文档约定

- 文件夹名、文件名使用中文，并以数字前缀排序。
- 修改功能 / API / 架构时，必须同步更新对应文档，保持代码与文档一致（防止文档腐败）。
- **对外口径唯一来源**是 `01-白皮书/01-产品白皮书.md`。历史白皮书移入 `01-白皮书/归档/` 并标注"口径废弃"。
- 版本号在 `VERSION` 文件、CMake `project(VERSION)`、`indurtdb.h` 版本宏三处保持一致。修改版本时须同步更新三者。
- **发布（打 tag）前必须逐项勾选** [`06-开发规划/09-文档一致性检查清单.md`](./06-开发规划/09-文档一致性检查清单.md)。
- **变更卡**落 [`02-需求文档/changes/`](./02-需求文档/changes/)，**评审证据**落 [`03-设计文档/reviews/`](./03-设计文档/reviews/)，
  两者由 `scripts/check_change_card.py` / `check_review_evidence.py --require-second` 机械校验；
  合入与发版的统一出口是本地门禁 `bash scripts/check_all.sh`（见 `CODEBUDDY.md`《工程闸门与流程》）。
