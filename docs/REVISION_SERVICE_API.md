# ForkFS Revision Service API 规范（v1）

日期：2026-12-13。状态：规范设计提案（配合 [`REVISION_SERVICE_DESIGN.md`](REVISION_SERVICE_DESIGN.md) 使用）。

本文定义 ForkFS **Revision Service** 的完整规范接口，覆盖三部分：
1. **远端仓库数据与控制协议（`/v1/repositories/{repo_id}`）**：面向独立部署的 `forkfs-revision-service`，覆盖能力协商、ref 发现与 CAS、分段上传与服务端闭包校验、Merkle inventory 增量比对、`FFPK0001` 二进制对象包、pin/lease 保留、回执对账与统一错误模型；
2. **服务端云端存储管理协议（`/v1/admin/storage/*`）**：用于 Revision Service 安全挂载（attach）、重新挂载（remount）、卸载（detach）与校验服务端私有云端存储后端，支撑冷启动灾备恢复、凭证轮换与防脑裂 fencing；
3. **`forkfsd` 进程内 `RevisionService` 抽象契约**：统一路由本地 Provider（`LevelStore` + `SegmentStore`）与远端 Provider、本地只读缓存（`ReadCache`）、`GcEngine` 持久发布根以及新增控制 RPC。

> **架构红线**：本协议是客户端与本机 `forkfsd` 访问远端 revision 的**唯一入口**。客户端永不直连 S3 或任意裸对象存储，永不持有底层存储桶凭据，协议中也不允许出现任意客户端指定的存储路径或外部上传/下载 URL。

---

## 1. 传输、编码与通用约定

### 1.1 传输与路径前缀
- 生产环境强制 **HTTPS（TLS 1.3）**，认证采用 `Authorization: Bearer <token>` 或 mTLS 客户端证书；明文 HTTP 仅允许用于本地 loopback 测试桩。
- 统一资源前缀：`R = /v1/repositories/{repo_id}`。
- 协议头：`X-ForkFS-Protocol: forkfs.revision-service/1`。
- 追踪头：`X-Request-Id: <opaque-id>`（可选入参；服务端在所有响应与错误体中回传）。

### 1.2 基础数据类型与严格解析

| 类型 | 规范格式 | 约束 |
| --- | --- | --- |
| `RepositoryId` | 32 位小写 hex（16 字节） | 匹配 `^[0-9a-f]{32}$` |
| `ObjectId` / `RevisionId` / `ManifestId` | 64 位小写 hex（32 字节 SHA-256） | 匹配 `^[0-9a-f]{64}$`；规范域分离哈希 `object_id(payload) = SHA-256("forkfs.object.v0" \|\| LE16(4) \|\| LE16(0) \|\| LE64(len(payload)) \|\| payload)`（与 `daemon/journal.cpp` 中 `Journal::object_id` 完全一致） |
| `RefName` | UTF-8 字符串，1..128 字节 | 字符集 `[a-zA-Z0-9._/-]`；禁止前导/尾随 `/`、禁止 `//`、禁止 `.` 或 `..` 路径段 |
| `Uint64String` | 十进制无符号整数字符串 | 匹配 `^(0\|[1-9][0-9]*)$` 且值 ≤ `2^64-1`；**所有 JSON u64 均用字符串表示**，避免跨语言精度丢失 |
| `Timestamp` | RFC 3339 UTC | 例如 `2026-12-13T14:00:00Z` |
| `OpaqueId` | `upload_id` / `pin_id` / `receipt_id` / `cursor` | 服务端生成的不可猜测 ASCII 字符串（1..128 字节） |

**严格 JSON 校验规则**：所有请求体拒绝未知字段、字段类型错误、重复键及非 UTF-8 字节，统一返回 `400 INVALID_ARGUMENT`；**禁止**忽略未知字段后静默按默认值执行。

### 1.3 幂等性与终态保留（Tombstone）
- 所有有副作用的 `POST` 接口（`uploads`、`uploads/*/packs`、`uploads/*:commit`、`refs/*:cas`、`pins`）**必须**携带 `Idempotency-Key`（1..128 可打印 ASCII）。
- 幂等作用域为 `(principal, repo_id, method_and_path, Idempotency-Key)`：
  - 相同规范化请求体重试 → 返回最初持久化的状态码与响应体，**不重复创建 pin、不重复推进 `generation`**；
  - 相同 `Idempotency-Key` 但规范化请求体不同 → 返回 `409 IDEMPOTENCY_CONFLICT`。
- 幂等记录与终态任务（`committed` / `failed` / `cancelled` / `expired` / `released`）至少保留 `idempotency_ttl_seconds`（默认 30 天，在 `/capabilities` 中公布）。过期或终态任务在保留期内仍可 `GET`，且重试原请求返回持久终态，不自动复活任务。

---

## 2. 规范对象模型与服务端校验契约

协议交换的逻辑对象严格对齐当前 `origin/main` 的 `daemon/` 二进制格式与上限（见 `daemon/filesystem_limits.h`、`daemon/namespace.cpp`、`daemon/metadata_tree.cpp`、`daemon/segment_store.h`）：

| 对象角色 | Magic | 规范字节布局 | 强校验规则 |
| --- | --- | --- | --- |
| Revision 描述符 | `FFREV001` | 80B：`magic(8)` + `manifest_id(32)` + `parent_revision_id(32)` + `source_sequence(u64 LE)` | 精确 80B；`manifest_id` 非零且指向合法 `FFTREE01`；非零 `parent_revision_id` 必须指向合法且已验证的父 revision |
| Namespace Manifest | `FFTREE01` | 40B：`magic(8)` + `tree_root_id(32)` | 精确 40B；`tree_root_id` 非零；树内必须包含 `\0forkfs/root` |
| CoW 树节点 | `FFTRNO01` | 108B + `key_len`：`magic(8)` + `key_len(u32 LE)` + `value_id(32)` + `left_id(32)` + `right_id(32)` + `key` | `key` 前 8 字节为 `\0forkfs/`，长度 `8..1024`；`value_id` 非零；整树满足 BST 键序、确定性 treap priority（`priority(key) = object_id("forkfs.metadata.priority.v1" \|\| key)`，即经 §1.2 域分离对象哈希封装，与 `daemon/metadata_tree.cpp` 一致；父节点必须严格满足 `higher(parent, child)`，即 `pa > pb` 或 `pa == pb && parent.key > child.key`）与最大深度 `256` |
| Inode 记录 | `FFINOD01`–`FFINOD05` | `01`(48B) / `02`(64B, atime & birthtime) / `03`(64B, >64 MiB 大文件，上限 1 TiB) / `04`(72B, BSD flags) / `05`(72B, UNIX socket) | `encoded_mode` 的最高位 `0x80000000` 为扩展属性存在标记（`has_xattrs = (encoded_mode & 0x80000000) != 0`），掩去该标记后的权限位 `mode = encoded_mode & ~0x80000000` 仅允许 `01777` 范围内位（与 `daemon/namespace.cpp` 中 `decode_inode()` 一致）；`nlink <= 32767`；文件大小 `<= 1 TiB`；flags 仅允许 `nodump(0x1) \| immutable(0x2) \| append(0x4) \| hidden(0x8000)`；保留字节必须为 0 |
| 叶对象 | 无 magic（裸字节） | 内联文件内容 / 64 KiB 分块内容 / symlink 目标 / xattr 值（`< 256 KiB`）/ 目录项值；单对象硬上限 `256 KiB` | **严格按父树键角色判定为叶对象**；文件内容即使以 `FFTRNO01` 等字节开头也按不透明字节处理，绝不按魔数猜测引用 |

**关键不变式**：
- `LevelStore` 格式（`FFLDB003`）、`SegmentStore` 文件编号/偏移、本机打开句柄与 `open-unlink` 私有保留根均**不进入**协议。
- `FFREV001.source_sequence` 原样保留（不改变 `revision_id`），但**不是**远端排序键，也不能用于替代 `generation` 或推断事务恢复点。

---

## 3. 二进制传输编码

### 3.1 对象包格式：`FFPK0001`（`application/vnd.forkfs.pack.v1`）

用于 `POST R/uploads/{upload_id}/packs`（上传）和 `POST R/objects:batch-get`（下载）：

```text
Header (48 bytes):
  magic            8 bytes   ASCII "FFPK0001"
  context_hash    32 bytes   SHA-256("forkfs.revision-service.pack-ctx.v1\0"
                                     || repo_id_bytes[16]
                                     || scope_kind_ascii  // "upload" | "pin" | "revision"
                                     || "\0" || scope_id_ascii)
  record_count     4 bytes   u32 LE, 1..1024
  flags            4 bytes   u32 LE, must be 0

Records[record_count] (object_id 严格按原始 32 字节升序，禁止重复):
  object_id       32 bytes   §1.2 规范域分离哈希 object_id(payload)
  payload_len      4 bytes   u32 LE, 0..max_object_bytes (默认 262144)
  payload          payload_len bytes

Trailer (32 bytes):
  pack_digest     32 bytes   SHA-256("forkfs.revision-service.pack.v1\0" || all_preceding_bytes)
```

**校验规则**：
1. 接收端必须先验证 `magic`、`flags == 0`、`context_hash`、`record_count`（`1..max_pack_records`）、**payload 总字节数上限**（`sum(payload_len) <= max_pack_payload_bytes`，默认 `16 MiB`）及对应的**线缆编码大小上限**（`wire_bytes <= 48 + 36 * record_count + max_pack_payload_bytes + 32`，默认上限 `16,814,160` 字节，从而保证 64 个 256 KiB 最大对象组成的整包合法）、每条记录 `object_id` 严格递增且满足 §1.2 规范域分离哈希 `object_id(payload) == object_id`，以及尾部 `pack_digest` 和精确 EOF。
2. 服务端发送响应流中途若底层存储读取损坏，必须中止连接（截断流，**严禁**跳过对象或补发合法 trailer）。
3. 客户端不得在收到 HTTP 200 后跳过 `pack_digest` 或逐对象 `object_id(payload)` 规范哈希校验。

### 3.2 Merkle Inventory 节点格式：`FFIN0001`（`application/vnd.forkfs.inventory.v1`）

用于大闭包增量发现（`GET R/revisions/{revision_id}/inventory/{node_hash}`）。按对象 ID 的小写 hex 前缀构建 16 叉基数树（radix-16），新增对象不移动无关分支：

```text
"FFIN0001"                        8 bytes
kind                              1 byte   u8: 0 = leaf, 1 = branch
prefix_nibbles                    1 byte   u8: 0..64
prefix                            prefix_nibbles bytes (ASCII '0'-'9', 'a'-'f')
subtree_object_count              8 bytes  u64 LE
subtree_payload_bytes             8 bytes  u64 LE
if kind == 0 (leaf):
    entry_count                   4 bytes  u32 LE, == subtree_object_count, <= 1024
    entries[entry_count]:
        object_id                32 bytes  严格升序，且 hex 前缀匹配 prefix
        payload_len               4 bytes  u32 LE
if kind == 1 (branch):
    child_bitmap                  2 bytes  u16 LE (bit i 对应 nibble i)
    child_hashes[popcount]       32 bytes each (按 nibble 0..15 升序)
```

节点哈希：
```text
node_hash = SHA-256("forkfs.revision-service.inventory.v1\0" || node_bytes)
```

校验约束：`branch` 仅在 `subtree_object_count > 1024` 且 `prefix_nibbles < 64` 时出现；所有子节点 `count` 之和等于父节点 `subtree_object_count`，`payload_bytes` 之和等于父节点 `subtree_payload_bytes`；所有整数加法必须检查溢出；必须精确消费全部字节。

---

## 4. 能力协商与 Ref 发现接口

### 4.1 `GET R/capabilities`

查询服务端协议能力、支持的格式 codec、资源上限与当前调用者权限。客户端建连后必须先调用并校验所需 codec 受支持。

**响应 `200 OK`**：
```json
{
  "protocol": "forkfs.revision-service/1",
  "repository_id": "0123456789abcdef0123456789abcdef",
  "profiles": ["revision-closure/1"],
  "codecs": {
    "revisions": ["FFREV001"],
    "manifests": ["FFTREE01"],
    "tree_nodes": ["FFTRNO01"],
    "inodes": ["FFINOD01", "FFINOD02", "FFINOD03", "FFINOD04", "FFINOD05"],
    "packs": ["FFPK0001"],
    "inventory": ["FFIN0001"]
  },
  "limits": {
    "max_object_bytes": "262144",
    "max_pack_records": "1024",
    "max_pack_payload_bytes": "16777216",
    "max_missing_query_ids": "4096",
    "max_pin_revisions": "64",
    "default_lease_seconds": "900",
    "max_lease_seconds": "3600",
    "max_upload_lifetime_seconds": "86400",
    "idempotency_ttl_seconds": "2592000"
  },
  "durability_class": "service-committed",
  "gc_mode": "dry-run-only",
  "storage": {
    "state": "ready",
    "mode": "read_write",
    "mount_generation": "5",
    "server_incarnation": "12"
  },
  "principal": {
    "id": "node-mac-studio-01",
    "roles": ["reader", "publisher"]
  }
}
```

### 4.2 `GET R/refs`

分页枚举仓库中的命名 refs。

**查询参数**：
- `prefix`（可选，默认空）：按 `RefName` 前缀过滤
- `cursor`（可选）：上一页返回的 opaque cursor
- `limit`（可选，默认 `100`，上限 `1000`）

**响应 `200 OK`**（含 `ETag` 头）：
```json
{
  "repository_id": "0123456789abcdef0123456789abcdef",
  "refs": [
    {
      "name": "main",
      "revision_id": "<64-hex>",
      "manifest_id": "<64-hex>",
      "generation": "42",
      "updated_at": "2026-12-13T13:45:00Z",
      "publisher": "node-mac-studio-01",
      "durability": "service-committed"
    }
  ],
  "next_cursor": "<opaque-or-null>",
  "view_expires_at": "2026-12-13T14:15:00Z"
}
```

> 分页游标仅固定名称快照视图，**不固定**对象存活；游标过期或服务端重启返回 `410 REF_VIEW_EXPIRED`，客户端从头重新分页即可。

### 4.3 `GET R/refs/{ref}`（支持 `?at=<RFC3339>` 按时间点解析）

查询单个 ref 的当前状态或历史时间点状态。若 `ref` 包含 `/` 须进行 URL 编码（如 `heads%2Fmain`）。

**查询参数**：
- `at`（可选，RFC3339 UTC 时间戳，如 `2026-12-14T12:00:00Z`）：按服务端 reflog 解析该 ref 在 `<= at` 时刻的最新有效指向。

**响应 `200 OK`**：
- 未指定 `at`：返回单个 `RefInfo` 对象（结构同上）；不存在返回 `404 NOT_FOUND`。
- 指定 `at`：返回对应历史时刻的 `RefInfo`，并附带 `"resolved_at"`、`"as_of"` 与 `"receipt_id"` 字段：
  - 若 `<= at` 尚无记录或当时该 ref 已被删除：返回 `404 NOT_FOUND`。
  - 若当时指向的 revision 已超出 `reflog_retention_seconds` 并被服务端 GC 物理回收：返回 `410 GONE`（`code: "REVISION_EXPIRED"`）。

### 4.4 `GET R/refs/{ref}:log`（服务端 Reflog 时间线）

按提交逆序（最新在前）分页查询指定 ref 的完整变更日志（覆盖所有 `:cas` 发布与 `DELETE` 删除事件，即便 ref 当前已被删除仍可查询）。

**查询参数**：
- `limit`（可选，默认 `64`，范围 `1..256`）
- `cursor`（可选，翻页游标，基于只增不减的日志索引，在并发追加新事件时分页稳定）
- `since` / `until`（可选，RFC3339 UTC 时间窗口过滤，须满足 `since <= until`）

**响应 `200 OK`**：
```json
{
  "ref": "main",
  "items": [
    {
      "generation": "42",
      "action": "cas",
      "revision_id": "<64-hex-or-null>",
      "manifest_id": "<64-hex-or-null>",
      "previous_revision_id": "<64-hex-or-null>",
      "publisher": "node-mac-studio-01",
      "timestamp": "2026-12-14T12:00:00Z",
      "receipt_id": "rcpt_...",
      "available": true
    }
  ],
  "next_cursor": "<opaque-or-null>"
}
```

> **时间窗口 GC 保护（`reflog_retention_seconds`）**：在服务端配置 `reflog_retention_seconds > 0`（如 `604800` = 7 天）时，服务端 GC Mark 阶段会将任意在 `[now - reflog_retention_seconds, now]` 窗口内曾处于激活状态的 reflog `cas` 版本（及其完整祖先闭包）纳入活根保护，确保即便 ref 被强推覆盖或删除，窗口内任意历史时刻仍可完整还原。

---

## 5. 上传与服务端闭包校验接口（Client → Service）

### 5.1 上传状态机

```text
open ──(commit)──> verifying ──> committed   (revision 变为可引用)
 │                     │
 ├──(cancel)──> cancelled
 ├──(ttl)─────> expired
 └─────────────────────┴──────> failed       (校验失败或超限，携带结构化原因)
```

- 创建 `open` 状态前，服务端必须**先持久化 staging pin**。
- `committed` / `failed` / `cancelled` / `expired` 均为不可逆终态；`DELETE` 对终态幂等且不改写终态。

### 5.2 `POST R/uploads`

创建一个面向目标 `revision_id` 的 staging 上传会话。

**请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
**请求体**：
```json
{
  "revision_id": "<64-hex>",
  "expected_object_count": "83421",
  "expected_payload_bytes": "190238172",
  "lease_seconds": "900"
}
```
- `expected_object_count`、`expected_payload_bytes`、`lease_seconds` 均可选；若超出仓库配额或单任务限额，直接拒绝并返回 `413 QUOTA_EXCEEDED`。
- 若该 `revision_id` 已在服务端完成闭包验证，服务端仍可返回已完成的 `upload`（`state: "committed"`），避免客户端重复上传。

**响应 `201 Created`**（含 `Location: R/uploads/{upload_id}`）：
```json
{
  "upload_id": "<opaque-id>",
  "repository_id": "0123456789abcdef0123456789abcdef",
  "revision_id": "<64-hex>",
  "state": "open",
  "received_objects": "0",
  "received_payload_bytes": "0",
  "expires_at": "2026-12-13T14:15:00Z",
  "max_expires_at": "2026-12-14T14:00:00Z"
}
```

### 5.3 `GET R/uploads/{upload_id}` / `POST R/uploads/{upload_id}/renew` / `DELETE R/uploads/{upload_id}`

- `GET`：查询上传状态、已接收对象/字节数、校验进度或失败原因（`error` 字段）。
- `POST .../renew`：请求体 `{"lease_seconds": "900"}`；仅延长 `expires_at`（不超过 `max_expires_at`），不改变 `revision_id`。终态返回 `409 UPLOAD_CLOSED` 或 `410 UPLOAD_EXPIRED`。
- `DELETE`：取消 `open`/`verifying` 会话并释放 staging pin，返回 `200 OK` 与终态对象；对已 `committed` 的会话返回 `200 OK`（保持 `committed` 不变，绝不撤回已发布数据）。

### 5.4 `POST R/uploads/{upload_id}/objects:missing`

批量探测本机闭包中哪些对象在服务端尚未持久化，实现跨 World / 跨 revision 去重。

**请求体**（`object_ids` 必须按 32 字节升序、去重，1..4096 条）：
```json
{
  "object_ids": ["<64-hex-1>", "<64-hex-2>"]
}
```
**响应 `200 OK`**：
```json
{
  "upload_id": "<opaque-id>",
  "missing_object_ids": ["<64-hex-2>"],
  "already_present_count": "1"
}
```
> 服务端对“已存在”的对象必须同时受本上传会话的 staging pin 或已提交根保护，防止探测返回“已存在”后在 `:commit` 前被服务端 GC 删掉。

### 5.5 `POST R/uploads/{upload_id}/packs`

上传一个 `FFPK0001` 二进制对象包。

- **请求头**：`Content-Type: application/vnd.forkfs.pack.v1`，`Idempotency-Key: <pack-key>`（必填）。
- **服务端行为**：流式校验 `FFPK0001` 帧、`context_hash`、每对象 SHA-256 与 256 KiB 上限、尾部 `pack_digest`，持久化落盘并登记进本 `upload_id` 的 staging 集合后再返回 `200 OK`。
- **响应 `200 OK`**：
```json
{
  "upload_id": "<opaque-id>",
  "accepted_objects": "512",
  "deduplicated_objects": "12",
  "accepted_payload_bytes": "8388608",
  "total_received_objects": "1024",
  "total_received_payload_bytes": "16777216"
}
```

### 5.6 `POST R/uploads/{upload_id}:commit`

提交上传并触发服务端完整闭包校验（§2 全部规则）。

- **请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
- **请求体**：
```json
{
  "expected_object_count": "83421",
  "expected_payload_bytes": "190238172"
}
```
（两个字段可选；若提供则服务端核对完整闭合对象数与总字节精确相等，不符返回 `422 INVALID_CLOSURE`。）
- **响应**：
  - 同步校验完成：`200 OK`，`state: "committed"`，包含已生成的 `inventory_root`、`object_count`、`payload_bytes`、`codecs_used`。
  - 大闭包异步校验：`202 Accepted`，`state: "verifying"`，客户端轮询 `GET R/uploads/{upload_id}`（期间可 `renew`）直至 `committed` 或 `failed`。

```json
{
  "upload_id": "<opaque-id>",
  "revision_id": "<64-hex>",
  "state": "committed",
  "revision": {
    "revision_id": "<64-hex>",
    "manifest_id": "<64-hex>",
    "parent_revision_id": "<64-hex-or-64-zeros>",
    "source_sequence": "12345",
    "inventory_root": "<64-hex>",
    "object_count": "83421",
    "payload_bytes": "190238172",
    "verified_at": "2026-12-13T14:02:11Z"
  }
}
```

---

## 6. 原子 Ref 推进与回执对账接口

### 6.1 `POST R/refs/{ref}:cas`

将命名 ref 原子推进到**已完成服务端闭包校验**的 `revision_id`。

**请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
**请求体**：
```json
{
  "revision_id": "<64-hex>",
  "expected_generation": "42",
  "expected_revision_id": "<64-hex-optional>",
  "writer_epoch": "7",
  "allow_non_fast_forward": false
}
```
- `expected_generation`：`null` 表示**仅允许创建新 ref**（若已存在返回 `409 REF_CONFLICT`）；非 `null` 时必须与服务端当前 `generation` 精确一致。
- `expected_revision_id`（可选）：额外保护当前 head ID 未变化。
- `allow_non_fast_forward`（默认 `false`）：为 `false` 时，若旧 ref 存在，服务端校验旧 `revision_id` 必须是新 `revision_id` 的祖先，否则返回 `409 NON_FAST_FORWARD`。
- `writer_epoch`（可选）：与未来受管单写者 fencing 对接；过期 epoch 返回 `409 EPOCH_FENCED`。
- 若目标 `revision_id` 尚未在服务端通过闭包验证，返回 `422 REVISION_NOT_VERIFIED`。

**响应 `200 OK`**：
```json
{
  "ref": {
    "name": "main",
    "revision_id": "<64-hex>",
    "manifest_id": "<64-hex>",
    "generation": "43",
    "updated_at": "2026-12-13T14:02:12Z",
    "publisher": "node-mac-studio-01",
    "durability": "service-committed"
  },
  "receipt": {
    "receipt_id": "<opaque-id>",
    "request_id": "<idempotency-key>",
    "repository_id": "0123456789abcdef0123456789abcdef",
    "ref": "main",
    "revision_id": "<64-hex>",
    "manifest_id": "<64-hex>",
    "inventory_root": "<64-hex>",
    "generation": "43",
    "durability": "service-committed",
    "committed_at": "2026-12-13T14:02:12Z",
    "retention_expires_at": null
  }
}
```

**冲突响应 `409 REF_CONFLICT`**（错误体的 `details.current_ref` 返回服务端当前 `RefInfo`，客户端保留本地 revision 供用户处理，绝不静默覆盖）。

### 6.2 `GET R/receipts/{receipt_id}` 与 `GET R/receipts?ref={ref}&request_id={key}`

用于在 `refs:cas` 网络超时/响应丢失后按回执 ID 或原 `(principal, ref, Idempotency-Key)` 对账，返回持久化的 `PublishReceipt`；未找到返回 `404 NOT_FOUND`。

- 按 `request_id` 查询时**必须**同时传入目标 `ref`（如 `GET R/receipts?ref=main&request_id=K3`），与 §1.3 包含 `method_and_path` 的幂等作用域一一对应，避免同一主体对不同 ref 复用同一 `Idempotency-Key` 时产生歧义；缺少 `ref` 或 `request_id` 返回 `400 INVALID_ARGUMENT`。

---

## 7. 读取、祖先遍历、Inventory 与批量对象拉取接口（Service → Client）

### 7.1 `GET R/revisions/{revision_id}`

查询已验证 revision 的元信息（不含文件内容）。

**响应 `200 OK`**：
```json
{
  "repository_id": "0123456789abcdef0123456789abcdef",
  "revision_id": "<64-hex>",
  "manifest_id": "<64-hex>",
  "parent_revision_id": "<64-hex-or-64-zeros>",
  "source_sequence": "12345",
  "inventory_root": "<64-hex>",
  "object_count": "83421",
  "payload_bytes": "190238172",
  "codecs_used": ["FFREV001", "FFTREE01", "FFTRNO01", "FFINOD02", "FFINOD04"],
  "verified_at": "2026-12-13T14:02:11Z"
}
```

### 7.2 `GET R/revisions/{revision_id}/ancestry`

沿 `FFREV001.parent_revision_id` 链分页返回祖先摘要（用于跨机 `fs-history` 展示，不下载文件树）。
- 参数：`cursor`（可选）、`limit`（默认 `100`，上限 `1000`）。
- 响应 `200 OK`：`{"items": [...], "next_cursor": "..."}`。

### 7.3 `GET R/revisions/{revision_id}/inventory/{node_hash}`

读取该 revision 闭包对应的 `FFIN0001` Merkle inventory 节点（`Accept: application/vnd.forkfs.inventory.v1`）。
- 服务端校验 `node_hash` 确实属于 `revision_id` 的 inventory 树，防止跨仓库/越权读取任意节点；否则返回 `403 OBJECT_NOT_IN_SCOPE` 或 `404 NOT_FOUND`。
- 响应：`200 OK`，`Content-Type: application/vnd.forkfs.inventory.v1`，`Cache-Control: private, max-age=31536000, immutable`，`Vary: Authorization`（认证后的受保护元数据**禁止**设置 `Cache-Control: public`，防止共享 HTTP 缓存绕过鉴权向未授权调用方泄露对象哈希与闭包统计）。

### 7.4 `POST R/objects:batch-get`

核心数据面读取接口，同时服务于 **FSKit/FUSE 冷读按需拉取**、**目录树预取** 与 **跨机 Fork/Hydrate 批量下载**。

**请求头**：`Content-Type: application/json`，`Accept: application/vnd.forkfs.pack.v1`。
**请求体**：
```json
{
  "scope": {
    "pin_id": "<opaque-pin-id>"
  },
  "object_ids": ["<64-hex-1>", "<64-hex-2>"]
}
```
- `scope` 必须恰好为 `{"pin_id": "..."}` 或 `{"revision_id": "..."}` 二选一（同时传或都缺返回 `400 INVALID_ARGUMENT`）：
  - **推荐 `pin_id`**：挂载/hydrate/fork 等长生命周期读取必须先建 pin，保证读取期间不被远端 GC 回收。
  - `revision_id`：仅用于单次短读取（如快速拉取 `FFREV001` + `FFTREE01` 根节点）。
- `object_ids`：严格按 32 字节升序、去重，1..1024 条，请求对象总 payload 字节数（不含 `FFPK0001` 帧头/记录头/trailer 开销）不得超过 `/capabilities` 公布的 `max_pack_payload_bytes`（默认 `16 MiB`）；编码后响应包总长度不得超过 §3.1 定义的线缆编码上限 `48 + 36 * record_count + max_pack_payload_bytes + 32`。
- **成员关系校验**：服务端必须验证每个 `object_id` 都属于该 `scope` 所覆盖的已授权 revision 闭包（禁止把该接口当成仓库内任意对象探测 oracle），否则返回 `403 OBJECT_NOT_IN_SCOPE`。
- **响应 `200 OK`**：`Content-Type: application/vnd.forkfs.pack.v1`，响应体为规范 `FFPK0001` 二进制包。

---

## 8. 保留租约接口（Pin / Lease）

### 8.1 `POST R/pins`

为只读远端挂载、跨机 fork 或离线 hydrate 申请服务端保留租约，防止服务端 GC 回收目标 revision 闭包。

**请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
**请求体**：
```json
{
  "selectors": [
    {"ref": "main", "expected_revision_id": "<64-hex>"},
    {"revision_id": "<another-64-hex>"}
  ],
  "ttl_seconds": "900",
  "reason": "mount_ro"
}
```
- `selectors` 规则（1..64 项）：每项必须恰好为 `{"revision_id"}`、`{"ref"}` 或 `{"ref", "expected_revision_id"}` 之一；全部在同一提交边界解析，任一项失败则整体失败。若 `expected_revision_id` 与当前 ref 不符，返回 `409 REF_CHANGED`（绝不静默 pin 错版本）。
- `reason` 枚举：`mount_ro` | `fork_lazy` | `hydrate` | `export`。

**响应 `201 Created`**：
```json
{
  "pin_id": "<opaque-id>",
  "repository_id": "0123456789abcdef0123456789abcdef",
  "state": "active",
  "revision_ids": ["<sorted-distinct-64-hex>"],
  "reason": "mount_ro",
  "expires_at": "2026-12-13T14:15:00Z",
  "max_expires_at": "2026-12-14T14:00:00Z"
}
```

### 8.2 `GET R/pins/{pin_id}` / `POST R/pins/{pin_id}/renew` / `DELETE R/pins/{pin_id}`

- `GET`：查询 pin 状态与到期时间。
- `POST .../renew`：请求体 `{"ttl_seconds": "900"}`；仅续租，不可修改 `revision_ids`；已过期返回 `410 PIN_EXPIRED`。
- `DELETE`：幂等释放 pin，返回 `200 OK`（`state: "released"`）；对已过期/已释放的 pin 幂等返回原终态。

---

## 9. 服务端云端存储挂载与重挂载接口（`/v1/admin/storage/*`）

本节所有接口仅面向 `admin` 角色（或独立运维监听端口），强制记录审计日志；所有写操作必须携带 `Idempotency-Key`。**云端存储凭据与后端配置仅由服务端管理，绝不向任何客户端接口暴露。**

### 9.1 服务端存储状态机

```text
detached ──(attach)──> attaching ──> recovering ──> ready ──(detach/remount)──> draining ──> detached
                           │             │            │
                           └─────────────┴────────────┴──(凭据失效/校验损坏/fencing 失锁)──> degraded
```

- `detached`：进程启动但未挂载云端存储；仓库数据面统一返回 `503 STORAGE_DETACHED`。
- `attaching` / `recovering` / `draining`：挂载、重挂载或卸载过渡态；仓库数据面统一返回可重试的 `503 STORAGE_REMOUNTING`（含 `Retry-After`），**严禁**返回 `404 NOT_FOUND`。
- `ready`：正常服务；若以 `read_only` 模式挂载，所有仓库写操作（`uploads`、`refs:cas`）返回 `503 STORAGE_READ_ONLY`。
- `degraded`：检测到云端后端损坏、凭据失效或 `incarnation_epoch` 被新实例接管；立即停止写入与服务端 GC，需运维排查后通过 `remount` 或 `detach` 恢复。

### 9.2 `GET /v1/admin/storage/status`

查询当前服务端云端存储挂载状态、代次、恢复水位与 GC 宽限期。

**响应 `200 OK`**：
```json
{
  "state": "ready",
  "mode": "read_write",
  "backend": {
    "profile": "cloud-primary-ap-northeast",
    "kind": "object-storage",
    "backend_id": "89abcdef0123456789abcdef01234567",
    "format_version": "FFCBS001",
    "kms_key_fingerprint": "<64-hex>"
  },
  "mount_generation": "5",
  "incarnation_epoch": "12",
  "catalog_generation": "9041",
  "recovered_repositories": "18",
  "gc_grace_until": "2026-12-13T14:30:00Z",
  "active_operation_id": null,
  "last_verified_at": "2026-12-13T14:00:00Z",
  "degraded_reason": null
}
```
> `backend` 仅返回脱敏后的 profile 名称与身份指纹，**绝不**回显云端访问密钥或签名串。

### 9.3 `POST /v1/admin/storage/attach`

在 `detached`（或显式脱离后的 `degraded`）状态下挂载既有云端存储后端，支持空机冷启动恢复。

**请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
**请求体**：
```json
{
  "backend_profile": "cloud-primary-ap-northeast",
  "expected_backend_id": "89abcdef0123456789abcdef01234567",
  "mode": "read_write",
  "fencing_mode": "fail_if_active",
  "recovery_pin_grace_seconds": "900",
  "verify_level": "catalog_only"
}
```
- `backend_profile`：服务端配置中预注册的云端存储 profile 引用（避免在 HTTP 请求体里传明文云密钥）。
- `expected_backend_id`：挂载已有后端时强烈建议填写；若云端 `backend_manifest.json` 的 `backend_id` 不匹配，立即拒绝并返回 `409 BACKEND_MISMATCH`。
- `mode`：`read_write` | `read_only`（只读容灾排查时不推进 `incarnation_epoch` 写锁）。
- `fencing_mode`（`read_write` 必填）：
  - `fail_if_active`（默认）：若云端活跃租约仍被其他存活实例持有，拒绝并返回 `409 STORAGE_FENCED`；
  - `takeover`：原子推进云端单调 `incarnation_epoch` 强行接管，使旧实例在下次写/GC 屏障处立即失活。
- `recovery_pin_grace_seconds`（默认 `900`，范围 `0..86400`）：进入 `ready` 后禁止破坏性服务端 GC 的宽限窗口，供在线客户端重建/续租 `pin`。
- `verify_level`：`catalog_only`（默认，校验 manifest + 最新 catalog + 增量日志）| `sample`（额外随机抽检对象/pack）| `full_scrub`（后台全量对象与闭包核对）。

**响应 `202 Accepted`**（含 `Location: /v1/admin/storage/operations/{op_id}`）：
```json
{
  "operation_id": "<opaque-op-id>",
  "kind": "attach",
  "state": "running",
  "storage_state": "attaching",
  "started_at": "2026-12-13T14:15:00Z"
}
```

### 9.4 `POST /v1/admin/storage/remount`

对已挂载的云端存储执行原子化的**安全重挂载**（用于云凭证轮换、切主/切换 endpoint、从 `read_only` 升 `read_write`、或从 `degraded` 恢复）。内部严格执行 `draining → detached → attaching → recovering → ready`，并单调递增 `mount_generation`。

**请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
**请求体**：
```json
{
  "backend_profile": "cloud-primary-ap-northeast-rotated",
  "expected_backend_id": "89abcdef0123456789abcdef01234567",
  "mode": "read_write",
  "fencing_mode": "takeover",
  "drain_timeout_seconds": "30",
  "recovery_pin_grace_seconds": "900",
  "verify_level": "catalog_only",
  "rebuild_local_index": false
}
```
- `drain_timeout_seconds`（默认 `30`）：等待在途 `:commit` / `refs:cas` 完成并向云端刷盘 catalog checkpoint 的最长时限；超时后中止未提交请求并安全卸载，不损坏已提交状态。
- `rebuild_local_index`（默认 `false`）：为 `true` 时丢弃本机派生索引缓存并完全从云端 catalog 重建（用于本地盘异常后的干净恢复）。

**响应 `202 Accepted`**（同 `attach`，通过 `GET /v1/admin/storage/operations/{op_id}` 轮询结果）。

### 9.5 `POST /v1/admin/storage/detach`

计划卸载当前云端存储：排空在途提交、将最新 catalog checkpoint 持久化到云端、释放本实例写锁，然后进入 `detached`。

**请求头**：`Idempotency-Key`（必填），`Content-Type: application/json`。
**请求体**：
```json
{
  "drain_timeout_seconds": "30",
  "force": false
}
```
- `force: false`（默认）：若在 `drain_timeout_seconds` 内无法刷新最终 catalog checkpoint 到云端，返回 `409` 保持原状态不强退；
- `force: true`：仅用于云端已不可达或 `degraded` 时的紧急脱离（本地未刷盘的非权威缓存直接放弃，不会污染云端已提交历史）。

**响应 `202 Accepted`**（或快速完成时 `200 OK`）。

### 9.6 `POST /v1/admin/storage/verify` 与 `GET /v1/admin/storage/operations/{op_id}`

- `POST /v1/admin/storage/verify`：请求体 `{"scope": "all" | "repository", "repository_id": "<optional-32-hex>", "level": "catalog_only" | "sample" | "full_scrub"}`；触发只读一致性核对，返回 `202 Accepted` + `operation_id`。发现损坏对象或缺失闭包时将其标记为受损并触发告警，**绝不**自动静默删除或覆盖。
- `GET /v1/admin/storage/operations/{op_id}`：查询 `attach` / `remount` / `detach` / `verify` 进度（`running` | `succeeded` | `failed`）、已恢复仓库数、校验对象数、损坏条目摘要与失败错误体。

---

## 10. 统一错误模型与重试契约

所有非 2xx 错误响应均返回 `Content-Type: application/json`：

```json
{
  "error": {
    "code": "REF_CONFLICT",
    "message": "ref 'main' is at generation 43, expected 42",
    "retryable": false,
    "request_id": "req_01j...",
    "details": {
      "current_ref": {
        "name": "main",
        "revision_id": "<64-hex>",
        "generation": "43"
      }
    }
  }
}
```

| Error Code | HTTP | Retryable | 触发条件与客户端要求 |
| --- | --- | --- | --- |
| `INVALID_ARGUMENT` | 400 | 否 | 未知字段、非法 ID/RefName、selector 格式错误、未排序或重复 `object_ids` |
| `UNAUTHORIZED` | 401 | 否 | 缺失或无效/过期凭证；需刷新令牌后重试 |
| `FORBIDDEN` | 403 | 否 | 角色无权限访问该仓库或执行该动作 |
| `OBJECT_NOT_IN_SCOPE` | 403 | 否 | 请求的对象/inventory 节点不属于当前授权 `scope` 闭包 |
| `NOT_FOUND` | 404 | 否 | 仓库、ref、revision、upload、pin 或 receipt 不存在 |
| `REF_CHANGED` | 409 | 否 | `POST /pins` 中 `expected_revision_id` 与当前 ref 不一致 |
| `REF_CONFLICT` | 409 | 否 | `refs:cas` 中 `expected_generation` / `expected_revision_id` 冲突；保留本地 revision 交由用户决策 |
| `NON_FAST_FORWARD` | 409 | 否 | `allow_non_fast_forward=false` 且旧 head 不是新 revision 的祖先 |
| `EPOCH_FENCED` | 409 | 否 | `writer_epoch` 落后于服务端当前 fencing epoch；停止写入 |
| `IDEMPOTENCY_CONFLICT` | 409 | 否 | 同 `Idempotency-Key` 提交了不同的规范化请求体 |
| `UPLOAD_CLOSED` | 409 | 否 | 向已 `committed`/`cancelled`/`failed` 的 upload 继续传包或续租 |
| `REF_VIEW_EXPIRED` | 410 | 是（重扫） | `GET /refs` 分页游标过期；重新发起分页 |
| `UPLOAD_EXPIRED` | 410 | 否（新建） | staging upload 租约到期；已校验对象可被新 upload 复用 |
| `PIN_EXPIRED` | 410 | 否（重建） | pin 租约到期；需重新申请 pin |
| `PAYLOAD_TOO_LARGE` | 413 | 否 | 单对象超过 256 KiB 或单包超过 `max_pack_payload_bytes` |
| `QUOTA_EXCEEDED` | 413 | 否 | 超出仓库容量或单身份 staging 配额；不淘汰既有历史 |
| `HASH_MISMATCH` | 422 | 否 | 上传 pack 的 `pack_digest` 或任意对象 SHA-256 校验失败 |
| `INVALID_CLOSURE` | 422 | 否 | 闭包缺少依赖、CoW 树非法、inode 格式非法或 `expected_object_count` 不符 |
| `UNSUPPORTED_CODEC` | 422 | 否 | 对象使用了服务端未协商支持的新格式版本 |
| `REVISION_NOT_VERIFIED` | 422 | 否 | `refs:cas` 指向了尚未通过 `:commit` 闭包校验的 `revision_id` |
| `RATE_LIMITED` | 429 | 是 | 触发速率限制；遵守 `Retry-After` 头退避重试 |
| `INTEGRITY_ERROR` | 500 | 否 | 服务端检测到内部对象损坏；客户端必须向上报错，不得静默降级 |
| `SERVICE_UNAVAILABLE` | 503 | 是 | 服务端临时过载或维护；带抖动指数退避重试 |
| `STORAGE_DETACHED` | 503 | 是（低频） | 服务端尚未挂载云端存储；客户端等待运维 `attach` 完成，**不得**当作 `404` |
| `STORAGE_REMOUNTING` | 503 | 是 | 服务端正在执行云端存储 `attach` / `remount` / `recovering`；遵守 `Retry-After` 退避重试，**不得**当作 `404` |
| `STORAGE_READ_ONLY` | 503 | 否 | 服务端当前以 `read_only` 模式挂载云端存储，拒绝写与发布请求 |
| `BACKEND_MISMATCH` | 409 | 否 | 管理面 `attach`/`remount` 时 `expected_backend_id`、格式版本或 KMS 指纹与云端不一致 |
| `STORAGE_FENCED` | 409 | 否 | `fail_if_active` 模式下检测到另一活跃写实例，或旧实例 `incarnation_epoch` 已被接管 |
| `BACKEND_CORRUPT` | 500 | 否 | 挂载/恢复时检测到云端 `backend_manifest` 或权威 catalog 损坏；中止挂载并拒绝初始化覆盖 |

---

## 11. 鉴权矩阵、限额与审计

### 11.1 角色与接口权限矩阵

| 端点 | `reader` | `publisher` | `maintainer` | `admin` |
| --- | :---: | :---: | :---: | :---: |
| `GET capabilities`, `GET refs*`, `GET revisions*`, `GET inventory*` | ✓ | ✓ | ✓ | ✓ |
| `POST objects:batch-get`, `POST/GET/DELETE pins*` | ✓ | ✓ | ✓ | ✓ |
| `POST/GET/DELETE uploads*`, `POST uploads/*/objects:missing`, `POST refs:cas`, `GET receipts*` | — | ✓ | ✓ | ✓ |
| 服务端 retention 策略、GC 触发、显式删除未锁定 ref（`/v1/admin/retention/*`、`/v1/admin/gc/*`） | — | — | ✓ | ✓ |
| 服务端云端存储挂载/重挂载/卸载/校验（`/v1/admin/storage/*`）、仓库配额、成员/凭证与审计查询 | — | — | — | ✓ |

- `publisher` **没有**删除或覆盖既有 revision 的权限；即使凭证泄露，也受单身份写入速率与 staging 配额上限约束，无法挤占或淘汰受保留规则保护的历史。
- 审计日志强制记录：`timestamp`, `request_id`, `principal_id`, `repository_id`, `action`, `target_ref_or_revision`, `result_code`；严禁记录明文令牌、云端存储密钥或文件正文。

---

## 12. `forkfsd` 进程内 `RevisionService` 契约与本地控制 RPC

### 12.1 `daemon/` 内部三层组件

1. **`LocalRevisionProvider`**：直接封装本机 `LevelStore`（`FFLDB003`）+ `SegmentStore` + `GcEngine`，满足单机/离线零网络运行。
2. **`RemoteRevisionProvider`**：实现第 4–10 节 HTTP/TLS + `FFPK0001` 客户端，负责连接池、退避重试（含 `503 STORAGE_REMOUNTING` 感知与 `mount_generation` 变化后的 pin 自动重建）、幂等键持久化与 SHA-256 强校验。
3. **`TieredRevisionService`**（`forkfsd` 默认注入的统一实现）：
   - **读路由**：`LevelStore`（权威本地）→ `ReadCache`（本机有界 LRU 只读缓存，独立目录与配额，不进 `GcEngine` 域）→ `RemoteRevisionProvider`（带 singleflight 合并）。
   - **错误映射**：远端不可达或校验失败映射为明确 `EIO`（并在控制面状态报告 `REMOTE_UNAVAILABLE` / `INTEGRITY_ERROR`），**严禁**向 FSKit/FUSE 返回 `ENOENT` 或全零空洞。
   - **本机 GC 集成**：在 `LevelStore` 新增持久前缀 `P/publish/<job_id>` 记录进行中的 publish job 及其 `revision_id`；`GcEngine` mark 阶段将其作为存活根，直至 `PublishReceipt` 落盘且任务结束才移除。

### 12.2 新增本地控制 RPC（`forkfsd request`）

沿用现有 `daemon/rpc.cpp` 认证会话模型，仅暴露显式版本边界命令（不修改热路径 POSIX RPC）：

| 本地控制命令 | 语义 |
| --- | --- |
| `fs-remote-refs [PREFIX]` | 通过 `RevisionService` 列出远端 refs 与 generation |
| `fs-publish REVISION REMOTE_REF [--expected-gen N]` | 固定本机 revision，异步/同步执行 §5–§6 发布并返回 `job_id` / `PublishReceipt` |
| `fs-publish-status [JOB_ID]` | 查询本地 `publish_jobs` 持久状态（区分 `LOCAL_DURABLE` 与 `REMOTE_PUBLISHED`） |
| `fs-pull REMOTE_REF [--revision ID] [--hydrate]` | 从远端导入 revision：默认拉取并校验完整元数据树（内容按需拉取，持远端 pin）；`--hydrate` 完整拉取全部内容块实现 100% 离线可用 |
| `fs-hydrate REVISION` | 将已按需导入的远端 revision 补齐全部内容块至本机 `SegmentStore`，完成后释放远端读依赖 |

---

## 13. 端到端交互序列与契约测试清单

### 13.1 序列 A：本地发布与响应丢失恢复

```mermaid
sequenceDiagram
    participant C as forkfsd (TieredRevisionService)
    participant S as Revision Service
    C->>S: GET R/capabilities (校验 FFINOD05 / FFPK0001)
    C->>C: LevelStore 写入 publish_job + 本地 GC pin
    C->>S: POST R/uploads (Idempotency-Key=K1, revision_id)
    S-->>C: 201 {upload_id, state=open}
    loop 分批探测与上传
        C->>S: POST R/uploads/{id}/objects:missing
        S-->>C: 200 {missing_object_ids}
        C->>S: POST R/uploads/{id}/packs (FFPK0001)
        S-->>C: 200 {accepted_objects}
    end
    C->>S: POST R/uploads/{id}:commit (Idempotency-Key=K2)
    S->>S: 完整闭包校验 (FFREV001 -> FFTREE01 -> FFTRNO01 -> FFINOD* -> leaves)
    S-->>C: 200 {state=committed, inventory_root}
    C->>S: POST R/refs/main:cas (Idempotency-Key=K3, expected_generation=42)
    Note over C,S: 若响应丢失，客户端用同一 K3 重试或 GET R/receipts?ref=main&request_id=K3
    S-->>C: 200 {ref(gen=43), PublishReceipt}
    C->>C: 持久化 PublishReceipt，标记 REMOTE_PUBLISHED，释放本地 pin
```

### 13.2 序列 B：跨机只读挂载（按需冷读）

```mermaid
sequenceDiagram
    participant V as FSKit / FUSE
    participant C as forkfsd (TieredRevisionService)
    participant S as Revision Service
    C->>S: POST R/pins (selectors=[{ref:"main", expected_revision_id}], reason="mount_ro")
    S-->>C: 201 {pin_id, revision_ids, expires_at}
    C->>S: POST R/objects:batch-get (scope={pin_id}, [rev_id, manifest_id, root_node_id])
    S-->>C: 200 FFPK0001
    C->>C: SHA-256 校验并写入 ReadCache
    V->>C: read(inode, offset, len) -> 本地缓存 miss
    C->>S: POST R/objects:batch-get (scope={pin_id}, chunk_ids [singleflight])
    S-->>C: 200 FFPK0001
    C->>C: SHA-256 校验 -> 写 ReadCache -> 返回数据
    Note over C,S: 后台定时 POST R/pins/{pin_id}/renew；卸载时 DELETE R/pins/{pin_id}
```

### 13.3 序列 C：服务端云端存储重挂载与客户端无损重连

```mermaid
sequenceDiagram
    participant Ops as Admin / Ops
    participant S as Revision Service
    participant Cloud as 服务端私有云端存储
    participant C as forkfsd (只读挂载/发布中)
    Ops->>S: POST /v1/admin/storage/remount (expected_backend_id, takeover, grace=900s)
    S-->>Ops: 202 {operation_id, storage_state=draining}
    S->>Cloud: 刷新 catalog checkpoint 并安全卸载旧连接
    C->>S: POST R/objects:batch-get (scope={old_pin_id})
    S-->>C: 503 STORAGE_REMOUNTING (Retry-After: 2)
    S->>Cloud: 校验 backend_manifest + 原子推进 incarnation_epoch (fencing)
    S->>Cloud: 加载权威 catalog (refs / receipts / tombstones / retention)
    S->>S: 进入 ready (mount_generation++, 开启 900s GC 宽限期)
    Ops->>S: GET /v1/admin/storage/operations/{op_id}
    S-->>Ops: 200 {state=succeeded, mount_generation=6}
    C->>S: 退避后重试 -> 若返回 410 PIN_EXPIRED，按同一 revision_id 重新 POST R/pins
    S-->>C: 201 {new_pin_id}
    C->>S: POST R/objects:batch-get (scope={new_pin_id})
    S-->>C: 200 FFPK0001 (挂载无损恢复)
```

### 13.4 规范契约验收测试矩阵（Phase 2–4 必过项）

1. **格式与边界**：未知 JSON 字段拒绝；`FFREV001`/`FFTREE01`/`FFTRNO01`/`FFINOD01`–`05`（含 `0x80000000` xattr 标记位）逐项畸形拒绝；文件内容以 `FFTRNO01` 开头保持叶对象语义；超过 `256 KiB` 单对象或超过 `max_pack_payload_bytes`（`16 MiB` payload）的 pack 拒绝，且精确 `16 MiB` payload（含 `FFPK0001` 帧开销）的合法 pack 必须接受。
2. **闭包完整性**：缺单个 chunk、缺父 revision、错误 treap priority、篡改单字节 pack payload 或 trailer 均导致 `:commit` 返回 `422`，且 `refs:cas` 拒绝未验证 revision。
3. **并发与幂等**：双客户端并发 `refs:cas` 恰一个成功一个 `409 REF_CONFLICT`；同 `Idempotency-Key` 重试返回同一 `PublishReceipt` 且 `generation` 不二次增长；异请求体同 key 返回 `409 IDEMPOTENCY_CONFLICT`。
4. **缓存、离线与故障**：冷读 singleflight 去重；远端返回篡改对象直接拒收并报 `EIO`；断网时命中 `ReadCache` 可读、未命中返回 `EIO`（绝不返回 `ENOENT` 或空洞）；本机 `GcEngine` 并发运行不回收活跃 `publish_job` 对象。
5. **鉴权与隔离**：`reader` 调用 `uploads`/`refs:cas` 返回 `403`；`publisher` 越权删除或覆写历史被拒；`batch-get` 探测 scope 外已有对象返回 `403 OBJECT_NOT_IN_SCOPE`；过期 `pin_id` 返回 `410 PIN_EXPIRED`；非 `admin` 调用 `/v1/admin/storage/*` 返回 `403`。
6. **云端存储挂载、重挂载与防脑裂**：
   - 空机零本地状态 `attach` 既有云端存储后，全部 refs、`generation`、`PublishReceipt`、幂等 tombstone 与完整对象闭包 100% 可读可对账；
   - `expected_backend_id` / KMS 指纹不匹配返回 `409 BACKEND_MISMATCH`，绝不覆盖旧数据；
   - 重挂载期间数据面返回 `503 STORAGE_REMOUNTING`（绝不返回 `404`），重挂载后客户端在 GC 宽限期内无损重建 pin 并恢复读取；
   - `takeover` 推进 `incarnation_epoch` 后，旧实例后续任何 `refs:cas` 或服务端 GC 提交均被 fencing 拒绝并立即进入 `degraded`。
