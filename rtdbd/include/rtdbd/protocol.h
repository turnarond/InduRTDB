/**
 * @file protocol.h
 * @brief rtdbd 极简二进制协议（与 shm 点位结构对齐，几乎零序列化开销）
 *
 * 设计约束：
 * - 不引入 protobuf 等第三方依赖
 * - 协议头带 magic + version，版本不匹配立即拒绝（不静默）
 * - 定长结构，便于零拷贝/最小拷贝
 *
 * v3（v3.9 T5，点位分区）：
 * - 主版本 2 → 3。v2 及更早客户端**被拒绝**（magic/version 不匹配即断连），
 *   绝不静默按新布局解释旧请求体。
 * - 名称域请求体（FIND_BY_NAME / CREATE_POINT / RENAME_POINT / DELETE_POINT /
 *   LIST）在**末尾追加** `uint32 partition`（保持既有字段偏移不变，仅尺寸增大）；
 *   LIST 响应项 `POINT_INFO` 追加 `partition`；审计条目新增 `partition`。
 * - 新增 `OP_SELECT`：连接级设定默认分区（Redis SELECT 语义）。
 */
#ifndef RTDBD_PROTOCOL_H_
#define RTDBD_PROTOCOL_H_

#include <stdint.h>

/* 跨语言静态断言：C 用 _Static_assert 关键字，C++ 用 static_assert 关键字 */
#if defined(__cplusplus)
#define RTDBD_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define RTDBD_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define RTDBD_MAGIC        0x52424431u /* "RBD1" */
#define RTDBD_PROTO_VERSION 3u

/* ---- 操作码 ---- */
#define RTDBD_OP_PING        1u
#define RTDBD_OP_WRITE       2u
#define RTDBD_OP_AUDIT_DUMP  3u
#define RTDBD_OP_SUBSCRIBE   4u
#define RTDBD_OP_UNSUBSCRIBE 5u
#define RTDBD_OP_NOTIFY      6u /* 服务端→客户端推送（非请求响应） */
/* v3.4 T9 新增：按名查找与元数据管控通道 */
#define RTDBD_OP_FIND_BY_NAME 7u /* 请求：name[64]；响应：point_id（status==OK 时） */
#define RTDBD_OP_GET_META     8u /* 请求：point_id；响应：32B meta（status==OK 时） */
#define RTDBD_OP_SET_META     9u /* 请求：point_id + 32B meta；管控写，须鉴权 */
/* v3.5 监控只读通道（读免鉴权，同 FIND_BY_NAME / GET_META） */
#define RTDBD_OP_GET        10u /* 请求：point_id；响应：64B 点位值快照（status==OK 时） */
#define RTDBD_OP_LIST       11u /* 请求：max+offset+partition；响应：点位信息数组（id/type/access/name/partition） */

/* v3.6 管控写通道：点位 CRUD（须鉴权，deny by default，同 SET_META/WRITE）。
 * 运行时在共享内存注册表内增/删/改名；重命名/删除同步维护 name→id 索引。
 * 仅新增 opcode，不改动既有负载布局，故协议主版本仍为 2。 */
#define RTDBD_OP_CREATE_POINT 12u /* 请求：id+type+access+name[64]；管控写，须鉴权 */
#define RTDBD_OP_DELETE_POINT 13u /* 请求：point_id；管控写，须鉴权 */
#define RTDBD_OP_RENAME_POINT 14u /* 请求：point_id+name[64]；管控写，须鉴权 */

/* v3.6 运行日志（只读。与 AUDIT_DUMP 同类：无点位维度，故不按 point 鉴权）。
 * 仅含进程运行事件，不含点位值。 */
#define RTDBD_OP_GET_LOG      15u /* 请求：max；响应：日志条目数组（最旧→最新） */

/* v3.7 主题B B1 健康快照（只读、免鉴权，同 GET_LOG 定位：仅运维观测，无点位值）。
 * 仅新增 opcode，不改动既有负载布局，故协议主版本仍为 2（v3.6 monitor 不发该
 * opcode，行为完全不变）。 */
#define RTDBD_OP_HEALTH      16u /* 请求：无负载；响应：rtdbd_health_t 快照 */

/* v3.9 T5 协议 v3：连接级选择默认分区（Redis SELECT 语义）。
 * 请求：uint32 partition；响应：空负载。
 * 成功即把本连接后续请求的默认分区设为该值（连接断开即复位，不持久化）。 */
#define RTDBD_OP_SELECT      17u /* 请求：uint32 partition；响应：空负载 */

/* v3.10 T4：连接级批量订阅（整组替换 + 当前值快照）。
 * 请求：uint32 count; uint32 ids[count]；响应：空负载。
 * 本任务只预留 opcode 常量，处理器与快照在任务 4 落地。 */
#define RTDBD_OP_SET_SUBS    18u

/* v3.11：批量 I/O、能力协商与快照完成屏障（协议主版本仍为 3，纯加法）。 */
#define RTDBD_OP_BATCH_READ     19u /* 请求：count + point_ids[]；响应：逐项状态+值 */
#define RTDBD_OP_BATCH_WRITE    20u /* 请求：count + write_req[]；响应：逐项状态 */
#define RTDBD_OP_CAPS           21u /* 请求：无负载；响应：rtdbd_caps_t */
#define RTDBD_OP_SNAPSHOT_DONE  22u /* 服务端→客户端：快照流完成屏障 */

/* OP_LIST 的分区哨兵：请求 partition == 该值时列出**全部**分区点位。
 * 取 uint32 最大值（真实分区号几乎不可能用到该值；分区无表、任意值合法，
 * 但该哨兵是显式的“不过滤”语义，非普通分区）。 */
#define RTDBD_PARTITION_ALL  0xFFFFFFFFu

/* 单连接最大订阅点数（v3.11：1024 → 10000，服务端按 --max-subs 再收紧） */
#define RTDBD_SUB_MAX_PER_CONN 10000u
#define RTDBD_SUB_MAX          RTDBD_SUB_MAX_PER_CONN   /* 兼容旧引用 */
/* SET_SUBS 单次整组替换的 id 上限（与每连接上限一致） */
#define RTDBD_SET_SUBS_MAX     RTDBD_SUB_MAX_PER_CONN
/* 单次批量读写的点位数上限 */
#define RTDBD_BATCH_MAX        1024u

/* NOTIFY.reserved[1] 的 bit0：该帧属于 SET_SUBS 快照流。 */
#define RTDBD_NOTIFY_F_SNAPSHOT 0x01u

/* CAPS.flags */
#define RTDBD_CAPS_F_BATCH_READ    0x01u
#define RTDBD_CAPS_F_BATCH_WRITE   0x02u
#define RTDBD_CAPS_F_SNAPSHOT_DONE 0x04u

/* SNAPSHOT_DONE.flags */
#define RTDBD_SNAPSHOT_DONE_F_COMPLETE 0x01u

/* ---- 状态码 ---- */
#define RTDBD_ST_OK               0u
#define RTDBD_ST_BAD_REQUEST      1u
#define RTDBD_ST_DENIED           2u
#define RTDBD_ST_INTERNAL         3u
#define RTDBD_ST_NOT_FOUND        4u /* 按名未找到 / 越界 id */
#define RTDBD_ST_NO_MEM           5u /* 有界分配失败，旧状态保持不变 */
#define RTDBD_ST_NOT_IMPLEMENTED  9u

/* ---- 点位类型（与 indurtdb.h 保持一致） ---- */
#define RTDBD_TYPE_BOOL   0u
#define RTDBD_TYPE_INT32  1u
#define RTDBD_TYPE_DOUBLE 2u
#define RTDBD_TYPE_STRING 3u
#define RTDBD_TYPE_INT64  4u
#define RTDBD_TYPE_UINT32 5u
#define RTDBD_TYPE_FLOAT  6u

#define RTDBD_AUDIT_CAPACITY 256u

/* 请求头 12B */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t opcode;
    uint32_t payload_len;
} rtdbd_req_hdr_t;

/* 响应头 12B */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t status;
    uint32_t payload_len;
} rtdbd_resp_hdr_t;

/* 写请求负载 24B */
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  reserved[3];
    uint64_t value_bits;    /* int32/double 的位模式；bool 用最低位 */
    uint64_t source_ts_ns;  /* T5 落地后写入 source_timestamp_ns；当前保留 */
} rtdbd_write_req_t;

/* 审计条目 24B（结构体按 4B 对齐）。
 * v3.9 T5：`partition` 插在 `point_id` 之后——恰好填入原 12..15 的 4B 空洞，
 * 故 sizeof 仍为 24，`ts_ns` 仍 @16（无尺寸变化）。 */
typedef struct {
    uint32_t pid;
    uint32_t uid;
    uint32_t point_id;
    uint32_t partition;   /* v3.9：操作所属分区 */
    uint64_t ts_ns;
} rtdbd_audit_entry_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_audit_entry_t) == 24, "rtdbd_audit_entry_t must be 24B");

/* 订阅/退订请求负载 4B */
typedef struct {
    uint32_t point_id;
} rtdbd_sub_req_t;

/* 变更通知负载 32B（服务端主动推送） */
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  reserved[3];    /* [0] = quality（v3.10 T5）；[1..2] 保留，须为 0 */
    uint64_t value_bits;
    uint64_t timestamp_ns;   /* 入库时刻 */
    uint64_t source_ts_ns;   /* 采集时刻 */
} rtdbd_notify_t;

/* ---- v3.4 T9 新操作负载 ---- */

/* FIND_BY_NAME 请求负载 68B（与 indurtdb_point_t.name[64] 等长 + v3 分区） */
typedef struct {
    char     name[64];
    uint32_t partition;   /* v3.9 T5：在 (partition, name) 内查找 */
} rtdbd_find_req_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_find_req_t) == 68, "rtdbd_find_req_t must be 68B");

/* FIND_BY_NAME 响应负载 4B（仅 status==OK 时携带） */
typedef struct {
    uint32_t point_id;
} rtdbd_find_resp_t;

/* 元数据负载 32B：与 indurtdb_meta_t 逐字段布局一致，服务端可直接 memcpy */
typedef struct {
    double   eur_min;    /* 0–7   : 工程量程下限 */
    double   eur_max;    /* 8–15  : 工程量程上限 */
    float    deadband;   /* 16–19 : 变化阈值（只存参数） */
    uint32_t flags;      /* 20–23 : 是否启用量程 / 死区等 */
    uint8_t  reserved[8];/* 24–31 : [0..3] = timeout_ms（小端）；[4..7] 须为 0 */
} rtdbd_meta_payload_t;

/* GET_META 请求负载 4B */
typedef struct {
    uint32_t point_id;
} rtdbd_meta_req_t;

/* SET_META 请求负载 36B（point_id + 32B meta） */
typedef struct {
    uint32_t             point_id;
    rtdbd_meta_payload_t meta;
} rtdbd_set_meta_req_t;

/* ---- v3.5 监控只读通道：GET / LIST ---- */

/* GET 请求负载 4B */
typedef struct {
    uint32_t point_id;
} rtdbd_get_req_t;

/* GET 响应负载 64B：点位当前值快照（无锁读，与 indurtdb_point_t 布局对齐） */
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  quality;
    uint8_t  reserved[2];
    uint64_t value_bits;    /* 数值类型的位模式（bool/int32/int64/uint32/float/double） */
    char     value_str[32]; /* 字符串类型的值（仅 TYPE_STRING 有意义） */
    uint64_t timestamp_ns;
    uint64_t source_ts_ns;
} rtdbd_get_resp_t;

/* LIST 请求负载 12B */
typedef struct {
    uint32_t max;       /* 单包最大条数，0 = 全部 */
    uint32_t offset;    /* 起始 id（分页） */
    uint32_t partition; /* v3.9 T5：过滤分区；RTDBD_PARTITION_ALL = 不过滤 */
} rtdbd_list_req_t;

/* LIST 单条点位信息 76B */
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  access;
    uint8_t  reserved[2];
    char     name[64];
    uint32_t partition; /* v3.9 T5：该点位所属分区 */
} rtdbd_point_info_t;

/* 布局锁死：与 rtdbd.c 的编解码、Python 端复刻保持一致 */
RTDBD_STATIC_ASSERT(sizeof(rtdbd_get_resp_t) == 64, "rtdbd_get_resp_t must be 64B");
RTDBD_STATIC_ASSERT(sizeof(rtdbd_point_info_t) == 76, "rtdbd_point_info_t must be 76B");
RTDBD_STATIC_ASSERT(sizeof(rtdbd_list_req_t) == 12, "rtdbd_list_req_t must be 12B");

/* ---- v3.6 管控写通道：点位 CRUD 负载 ---- */

/* CREATE_POINT 请求负载 76B（id + 类型 + 权限 + 名称 + v3 分区） */
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  access;
    uint8_t  reserved[2];
    char     name[64];
    uint32_t partition;   /* v3.9 T5：新建点位所属分区 */
} rtdbd_create_req_t;

/* DELETE_POINT 请求负载 8B */
typedef struct {
    uint32_t point_id;
    uint32_t partition;   /* v3.9 T5：点位须属该分区，否则 NOT_FOUND */
} rtdbd_delete_req_t;

/* RENAME_POINT 请求负载 72B（id + 新名称 + v3 分区） */
typedef struct {
    uint32_t point_id;
    char     name[64];
    uint32_t partition;   /* v3.9 T5：点位须属该分区，否则 NOT_FOUND */
} rtdbd_rename_req_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_create_req_t) == 76, "rtdbd_create_req_t must be 76B");
RTDBD_STATIC_ASSERT(sizeof(rtdbd_delete_req_t) == 8, "rtdbd_delete_req_t must be 8B");
RTDBD_STATIC_ASSERT(sizeof(rtdbd_rename_req_t) == 72, "rtdbd_rename_req_t must be 72B");

/* ---- v3.12 M3.2：集群成员管控（尾部可加，协议主版本仍为 3） ----
 * 裁决 doc 13 §8.3-6 / §9.1：OP_SET_PEERS(23) / OP_GET_PEERS(24) 为**纯可加项**，
 * 既有 22 个 opcode 与 libindurtdb.a ABI 一字不改。沿用 :74-78 的 v3.11 范式。
 * rtdbd_peer_t 原在 rtdbd/src/cluster/rtdbd_peer_table.h，按方案评审结论提升为
 * **协议单一真源**（本文件）；irtcli 公共头按既有惯例重新声明同构结构对外暴露，
 * 本头随 rtdbd 头目录安装（issue #42 起 include/rtdbd/ 与 rtdbd_embed 一起安装，
 * 供嵌入宿主使用）；irtcli 公共头仍不包含本头，保持客户端 SDK 隔离。
 */
#define RTDBD_OP_SET_PEERS 23u
#define RTDBD_OP_GET_PEERS 24u

#define RTDBD_PEER_MAX          32u
#define RTDBD_PEER_ADDR_MAX     64u
#define RTDBD_PEER_NODE_ID_MAX  32u

/* 成员状态（lag / degraded 语义留字段，不在本协议裁决） */
#define RTDBD_PEER_ST_UNKNOWN   0u
#define RTDBD_PEER_ST_JOINING   1u
#define RTDBD_PEER_ST_ACTIVE    2u
#define RTDBD_PEER_ST_DEGRADED  3u
#define RTDBD_PEER_ST_LOST      4u

/* 单条成员 128B：addr[64] + node_id[32] + state(4) + 隐式填充(4)
 * + boot_id(8) + applied_offset(8) + lag(4) + 尾部填充(4)。
 * 显式填充由镜像侧用 `4x` 复刻，保证 C/Python 字节布局一致。 */
typedef struct {
    char     addr[RTDBD_PEER_ADDR_MAX];
    char     node_id[RTDBD_PEER_NODE_ID_MAX];
    uint32_t state;
    uint64_t boot_id;
    uint64_t applied_offset;
    uint32_t lag;
} rtdbd_peer_t;

/* SET_PEERS 请求 / GET_PEERS 响应共用：count + 显式 reserved(4，保证 peers 8 对齐)
 * + 定长 32 条。sizeof = 8 + 32*128 = 4104B。 */
typedef struct {
    uint32_t     count;
    uint32_t     reserved;
    rtdbd_peer_t peers[RTDBD_PEER_MAX];
} rtdbd_peers_resp_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_peer_t) == 128, "rtdbd_peer_t must be 128B");
RTDBD_STATIC_ASSERT(sizeof(rtdbd_peers_resp_t) == 4104, "rtdbd_peers_resp_t must be 4104B");

/* ---- v3.6 运行日志 ---- */

/* 单条日志消息上限（含结尾 '\0'） */
#define RTDBD_LOG_ENTRY_MSG_MAX 116u

/* 日志级别 */
#define RTDBD_LOG_INFO  0u
#define RTDBD_LOG_WARN  1u
#define RTDBD_LOG_ERROR 2u

/* 服务端环形缓冲容量（监控台最多可见条数） */
#define RTDBD_LOG_CAPACITY 128u

/* GET_LOG 请求负载 4B */
typedef struct {
    uint32_t max;   /* 最多返回条数，0 = 全部（上限 RTDBD_LOG_CAPACITY） */
} rtdbd_log_req_t;

/* GET_LOG 单条日志 128B */
typedef struct {
    uint64_t ts_ns;                          /* 墙上时钟(CLOCK_REALTIME) 纳秒 */
    uint8_t  level;                          /* RTDBD_LOG_* */
    uint8_t  reserved[3];
    char     msg[RTDBD_LOG_ENTRY_MSG_MAX];
} rtdbd_log_entry_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_log_req_t) == 4, "rtdbd_log_req_t must be 4B");
RTDBD_STATIC_ASSERT(sizeof(rtdbd_log_entry_t) == 128, "rtdbd_log_entry_t must be 128B");

/* ---- v3.7 主题B B1：健康快照 ---- */

/* 健康状态（与核心 indurtdb.h 的 INDURTDB_HEALTH_* 数值一致） */
#define RTDBD_HEALTH_OK        0
#define RTDBD_HEALTH_DEGRADED  1
#define RTDBD_HEALTH_UNHEALTHY 2

/* HEALTH 响应负载 72B（在 rtdbd_stats_t 基础上补充 n_conns；无请求负载） */
typedef struct {
    uint64_t n_writes;          /* 成功写次数 */
    uint64_t n_notifies;        /* 成功发出的 NOTIFY 数 */
    uint64_t decode_fail;       /* 请求解析失败 */
    uint64_t write_rejected;    /* 鉴权拒绝 */
    uint64_t write_error;       /* 写入返回非 0（非类型不支持） */
    uint64_t notify_drop;       /* 背压丢弃 */
    uint64_t notify_send_fail;  /* 出站发送失败 */
    uint64_t uptime_ns;         /* 进程启动至今纳秒 */
    uint32_t health;            /* RTDBD_HEALTH_* */
    uint32_t n_conns;           /* 当前连接数 */
} rtdbd_health_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_health_t) == 72, "rtdbd_health_t must be 72B");

/* ---- v3.11：能力协商、批量 I/O 与快照完成屏障 ---- */

typedef struct {
    uint32_t proto_version;
    uint32_t max_clients;
    uint32_t initial_clients;
    uint32_t max_subs_per_conn;
    uint32_t initial_subs_per_conn;
    uint32_t max_batch;
    uint32_t flags;
    uint32_t reserved;
} rtdbd_caps_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_caps_t) == 32, "rtdbd_caps_t must be 32B");

typedef struct {
    uint32_t         point_id;
    uint16_t         status;
    uint16_t         reserved;
    rtdbd_get_resp_t value;
} rtdbd_batch_read_item_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_batch_read_item_t) == 72,
                    "rtdbd_batch_read_item_t must be 72B");

typedef struct {
    uint32_t point_id;
    uint16_t status;
    uint16_t reserved;
} rtdbd_batch_write_item_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_batch_write_item_t) == 8,
                    "rtdbd_batch_write_item_t must be 8B");

typedef struct {
    uint32_t count;
    uint32_t flags;
} rtdbd_snapshot_done_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_snapshot_done_t) == 8,
                    "rtdbd_snapshot_done_t must be 8B");

#endif /* RTDBD_PROTOCOL_H_ */
