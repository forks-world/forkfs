# ForkFS Revision Service 架构与协议设计

日期：2026-12-13。状态：架构定型与协议设计提案（生产网络服务与客户端 Provider 待按 §10 分阶段实施）。
完整接口契约（HTTP 端点、JSON Schema、`FFPK0001`/`FFIN0001` 二进制编码、错误码与测试矩阵）见 [`REVISION_SERVICE_API.md`](REVISION_SERVICE_API.md)。

本文确立 ForkFS 的统一版本与远端存储架构：**彻底废弃客户端直连 S3 / 裸对象存储的思路**，将本地与远端不可变 revision 的寻址、读取、发布、引用更新与保留协调统一收归专门的 **Revision Service**。本文基于当前 `origin/main` 的 revision-only 运行时（`forkfsd`、`FFLDB003` + `SegmentStore`、CoW 元数据树与在线 `GcEngine`）编写，作为后续代码重构与服务端实现的规范依据。

---

## 1. 架构决策与边界

### 1.1 为什么彻底废弃客户端直连对象存储

1. **安全与权限边界无法成立**：向客户端或节点分发 bucket 凭据（哪怕限制前缀或使用临时签名）都难以从协议层防止覆盖已完成恢复点、绕过配额/速率限制或越权枚举。
2. **语义正确性依赖服务端校验**：对象存储单对象条件写与 ETag 不能提供跨对象闭包验证、DAG 完整性检查或可审计的权威 ref 推进；“上传字节成功”不等于“可恢复的合法 revision”。
3. **GC 与多端演进受阻**：远端回收必须由服务端权威 retention catalog 和 pin/fencing 驱动；客户端直连模型既无法安全做远端 GC，也难以演进到写者迁移、pack 合并传输或服务端校验修复。
4. **存储后端应成为服务端内部细节**：无论远端采用本地磁盘、分布式存储还是云端对象存储，都只应是 Revision Service 内部的存储实现，对客户端与 `forkfsd` 完全透明。

**硬性约束**：客户端与本机 `forkfsd` **永不**持有底层对象存储凭据，**永不**直接读写对象存储 bucket，**永不**解析服务端物理存储路径、segment 偏移或对象存储 ETag。

### 1.2 总体分层：`forkfsd` 依赖统一的 `RevisionService`

`forkfsd` 的文件系统热路径与版本存储解耦：上层文件系统引擎不关心某个不可变 revision 的对象此刻位于本机还是远端，统一通过进程内的 **`RevisionService`** 抽象访问；本地与远端路由、只读缓存、按需拉取与发布状态机封装在 `RevisionService` 内部。

```mermaid
flowchart TD
    App[Agent / 编辑器 / CLI / World 编排层] --> VFS[FSKit / FUSE / 控制 RPC]
    VFS --> Engine[forkfsd 文件系统引擎<br/>活跃 World · POSIX 语义 · 句柄与锁 · 本地热路径]

    Engine --> LocalMut[本地可变状态<br/>LevelStore FFLDB003 · 活跃 World 根 · Open-Unlink 保留根]
    Engine --> RevSvc[RevisionService 抽象层<br/>统一解析 · 批量/按需读取 · 本地只读缓存 · Pin/Publish 协调]

    RevSvc --> LocalProv[LocalRevisionProvider<br/>本机 LevelStore + SegmentStore + GcEngine Pin]
    RevSvc --> RemoteProv[RemoteRevisionProvider<br/>认证 TLS/mTLS 客户端 · Singleflight · 幂等重试]

    RemoteProv --> RemoteSvc[独立 Revision Service<br/>AuthN/AuthZ · 闭包校验器 · Ref CAS · Retention Catalog · 服务端 GC]
    RemoteSvc --> Backend[(服务端私有存储后端<br/>本地盘 / 分布式存储 / 对象存储 —— 对客户端不可见)]
```

### 1.3 本地与远端必须显式保留的 3 条硬边界

`RevisionService` 可以隐藏**不可变对象的位置**，但**绝不**伪装本地与远端完全等价：

| 边界 | 约束 |
| --- | --- |
| **1. 活跃写留在本地（Local-first）** | 可写 World 的 `open/read/write/rename/fsync/flock` 热路径全部由本机 `forkfsd`（`LevelStore` + `SegmentStore`）完成，禁止热路径 syscall 同步等待远端网络。`RevisionService` 只在**冷读 miss** 与**显式版本边界**（`snapshot / publish / pull / fork / restore / gc`）介入。 |
| **2. 持久性等级显式区分** | 严格区分 `LOCAL_DURABLE`（本机 `SegmentStore` + `LevelStore` 同步落盘）与 `REMOTE_PUBLISHED`（远端 Revision Service 校验完整闭包、提交 ref 并签发持久 `PublishReceipt`）。远端不可达或对象缺失必须返回明确错误，**禁止**伪造 `ENOENT` 或 sparse hole。 |
| **3. GC 与配额分域隔离** | 本机可淘汰只读缓存（仅限已验证的远端只读对象）按缓存配额驱逐；本机未发布 revision 受本地根/pin 保护，绝不自动淘汰；远端对象回收完全由远端 Revision Service 的权威 retention catalog 控制，本机 refcount 永不触发远端删除。 |

单机/离线模式下，`RevisionService` 仅装配 `LocalRevisionProvider`，行为与现有 `forkfsd` 完全一致、零网络依赖。

---

## 2. 规范对象模型与格式契约（对齐 `origin/main`）

Revision Service 传输与校验的唯一对象单位是**不可变、内容寻址的规范字节对象**。对象 ID 采用与 `daemon/journal.cpp` 中 `Journal::object_id` 完全一致的域分离 SHA-256（32 字节 / 64 位小写 hex）：`object_id(payload) = SHA-256("forkfs.object.v0" || LE16(4) || LE16(0) || LE64(len(payload)) || payload)`；Repository ID 为 16 字节 / 32 位小写 hex。所有 JSON 中的 `uint64` 字段一律序列化为无前导零的十进制字符串，避免跨语言精度丢失。

### 2.1 当前支持的规范对象与上限

与当前 `origin/main` 的 `daemon/` 实现保持严格一致：

| 对象角色 | Magic / 编码 | 长度与结构 | 校验规则 |
| --- | --- | --- | --- |
| **Revision 描述符** | `FFREV001` | 固定 80 字节：`magic(8)` + `manifest_id(32)` + `parent_revision_id(32, 全 0 表示无父)` + `source_sequence(u64 LE)` | 校验长度、magic、引用的 `manifest_id` 存在且合法；非零 `parent_revision_id` 存在且为合法 revision |
| **Namespace Manifest** | `FFTREE01` | 固定 40 字节：`magic(8)` + `tree_root_id(32)` | 指向合法 CoW treap 根节点（全 0 不合法，命名空间必须包含 `\0forkfs/root`） |
| **CoW 树节点** | `FFTRNO01` | ≥ 108 字节：`magic(8)` + `key_len(u32 LE)` + `value_id(32)` + `left_id(32)` + `right_id(32)` + `key` | `key` 以 `\0forkfs/` 开头且长度在 `8..1024`；`value_id` 非零；满足 BST 键序、确定性 treap priority（`priority(key) = object_id("forkfs.metadata.priority.v1" \|\| key)`，与 `daemon/metadata_tree.cpp` 一致，等优先级时按 `key` 降序破平，即 `pa == pb ? a.key > b.key : pa > pb`）与最大深度 `256` |
| **Inode 记录** | `FFINOD01`–`FFINOD05` | `FFINOD01`(48B) / `FFINOD02`(64B, atime & birthtime) / `FFINOD03`(64B, >64 MiB 大文件，上限 1 TiB) / `FFINOD04`(72B, BSD `hidden`/`nodump` flags) / `FFINOD05`(72B, UNIX domain socket) | 校验长度、type 枚举、`encoded_mode` 掩去 `0x80000000` xattr 存在标记后权限位仅限 `01777`（与 `daemon/namespace.cpp::decode_inode()` 一致）、reserved 字段为 0 与对应键位约束 |
| **叶数据对象** | 无 magic（裸字节） | 内容块 / 内联内容 / symlink 目标 / xattr 值 / 目录项值；单对象硬上限 `256 KiB`（`SegmentStore::max_payload_bytes`） | **严格按父键角色判定为叶对象**，绝不因文件内容恰巧以 `FF...` 开头而误判为元数据节点 |

> **历史兼容与未来演进**：旧 `FFMAN001`/`FFMAN002`/`FFRUN001` 仅作只读兼容（默认拒绝新发布，除非能力协商显式开启）。未来若引入多父 revision（如 `FFREV002`）或新 inode 版本（如 `FFINOD06`），必须通过 `/capabilities` 显式协商；服务端遇到未声明支持的新格式版本必须拒绝发布，不得静默降级或改写字节（保持 `object_id` 跨机器不变）。

### 2.2 绝不跨协议边界泄漏的本机实现细节

以下内容仅属于本机 `forkfsd` 存储实现，**绝不**进入 Revision Service 协议或对象字节：
- `LevelStore` 格式标记（`FFLDB001`/`FFLDB002`/`FFLDB003`）、LevelDB 内部键前缀、对象长度索引与 SST/WAL 状态；
- `SegmentStore` 的 `DATA-<hex>.seg` 文件编号、28 字节位置描述符、文件偏移；
- 本机打开文件句柄、session/mount lease、open-unlink 私有保留根（`open-unlink` 对象不进入公共 revision 快照）；
- `FFREV001` 中的 `source_sequence` 仅作为源仓库历史 provenance 保留原字节，**不得**当作远端或目标仓库的全局顺序号，更不得在跨仓库还原时伪造空事务凑齐该序号。

---

## 3. `forkfsd` 进程内 `RevisionService` 接口抽象

`forkfsd`（`Container` / `Namespace` / `GcEngine`）通过统一的 C++ 抽象依赖 `RevisionService`，而不是直接耦合网络协议或某个特定存储实现：

```cpp
namespace forkfs {

enum class Durability { LocalDurable, RemotePublished };

struct RefInfo {
    std::string name;
    ObjectId revision_id{};
    uint64_t generation = 0;        // 单调递增，用于 CAS 防 ABA
    Durability durability = Durability::LocalDurable;
    std::string updated_at;
};

struct PublishRequest {
    std::string remote_ref;
    ObjectId revision_id{};
    std::optional<uint64_t> expected_generation; // nullopt 表示仅允许创建新 ref
    std::optional<uint64_t> writer_epoch;        // 可选 fencing epoch
    std::string request_id;                      // 幂等键
};

struct PublishReceipt {
    std::string receipt_id;
    std::string repository_id;
    std::string ref;
    ObjectId revision_id{};
    uint64_t generation = 0;
    std::string durability;                      // 如 "service-committed"
    std::string committed_at;
};

struct PinLease {
    std::string pin_id;
    std::vector<ObjectId> revision_ids;
    std::string expires_at;
};

class RevisionService {
public:
    virtual ~RevisionService() = default;

    // 引用发现与解析（本地/远端统一）
    virtual std::optional<RefInfo> resolve_ref(const std::string& ref) const = 0;
    virtual std::vector<RefInfo> list_refs(const std::string& prefix,
                                           const std::string& cursor,
                                           size_t limit) const = 0;

    // 不可变对象读取：校验 SHA-256；支持单读与批量读（用于目录预取/冷读/导入）
    virtual Bytes get_object(const ObjectId& id) const = 0;
    virtual std::vector<std::pair<ObjectId, Bytes>>
    get_objects_batch(const std::vector<ObjectId>& ids) const = 0;

    // 闭包发布与条件更新（仅针对支持远端发布的组合实现）
    virtual PublishReceipt publish_revision(const PublishRequest& req) = 0;

    // 保留租约（保护在途读取、远端只读挂载与发布任务免受 GC 回收）
    virtual PinLease acquire_pin(const std::vector<ObjectId>& revisions,
                                 uint64_t ttl_seconds,
                                 const std::string& reason) = 0;
    virtual PinLease renew_pin(const std::string& pin_id, uint64_t ttl_seconds) = 0;
    virtual void release_pin(const std::string& pin_id) = 0;
};

} // namespace forkfs
```

### 本地组合实现（`TieredRevisionService`）职责

1. **读路径（`get_object` / `get_objects_batch`）**：
   - 先查本机 `LevelStore`（权威本地对象）→ 再查本机 `ReadCache`（已验证的远端只读对象缓存）→ miss 时通过 `RemoteRevisionProvider` 发起批量拉取。
   - 相同 `ObjectId` 的并发冷读在 `TieredRevisionService` 内做 **singleflight 合并**，避免多线程/多句柄重复请求网络。
   - 任何从远端返回的对象在写入本地 `ReadCache` 或返回调用方之前，**强制重算 SHA-256 校验**；摘要或长度不符立即丢弃并返回完整性错误。
2. **缓存与离线边界**：
   - `ReadCache` 独立计配额（与本机活跃 World 数据隔离），仅保存已在远端存在的不可变对象，可按 LRU 安全驱逐；绝不驱逐本机尚未发布的 revision 对象。
   - 离线时，命中本机权威存储或 `ReadCache` 的读正常返回；miss 时立即返回 `EIO` / `REMOTE_UNAVAILABLE`，**绝不**伪装成空文件或不存在。
3. **写路径（`publish_revision`）**：
   - 仅接受已通过本机 `fs-snapshot` 固化并满足 `LOCAL_DURABLE` 的不可变 `revision_id`；不接受正在修改中的 dirty overlay。

---

## 4. 远端 Revision Service 网络协议（`/v1/repositories/{repo}`）

所有网络通信强制使用加密且认证的传输通道（TLS + Bearer Token 或 mTLS）。统一前缀记为 `R = /v1/repositories/{repo}`。所有写操作必须携带 `Idempotency-Key`（对应 `request_id`）。

### 4.1 端点总览

| 方法与路径 | 用途 | 幂等性 |
| --- | --- | --- |
| `GET R/capabilities` | 协商协议版本、支持的 codec（如 `FFREV001`, `FFTREE01`, `FFTRNO01`, `FFINOD01`..`05`）、单对象/单包上限与已启用 profile | 是 |
| `GET R/refs?prefix=...&cursor=...&limit=...` | 分页枚举已发布命名 refs 及其 `revision_id` / `generation` | 是 |
| `GET R/refs/{ref}` | 查询单个 ref 的当前 `revision_id`、单调 `generation`、更新时间与发布者 | 是 |
| `POST R/refs/{ref}:cas` | 以 `expected_generation`（与可选 `writer_epoch`）原子推进 ref；仅允许指向**已完成服务端闭包校验**的 `revision_id`；返回持久 `PublishReceipt` | 按 `request_id` 幂等 |
| `POST R/uploads/{upload_id}/objects:missing` | 在当前上传会话下提交一批候选 `object_id`，服务端返回缺失集合并对已存在对象纳入 staging 保护（大 DAG 可结合 Merkle inventory） | 是 |
| `POST R/uploads` | 创建有界 staging 上传会话（声明目标 `revision_id`、预期对象数与总字节），服务端登记 staging pin | 按 `request_id` 幂等 |
| `POST R/uploads/{upload_id}/packs` | 分块上传对象包（每个对象带 `id` + `length` + 原始字节；服务端逐个校验 SHA-256 与 256 KiB 上限） | 按 `pack_seq` / 对象去重幂等 |
| `POST R/uploads/{upload_id}:commit` | 触发服务端完整闭包校验（`FFREV001` → 祖先/manifest → `FFTREE01` → `FFTRNO01` → `FFINOD*` → 叶对象全可达），校验通过后原子使该 `revision_id` 变为可引用状态 | 按 `request_id` 幂等 |
| `DELETE R/uploads/{upload_id}` | 取消未完成的 staging 上传并释放 staging pin | 幂等 |
| `GET R/revisions/{revision_id}` | 获取已校验 revision 的描述符、祖先摘要、对象数/字节统计与可达性状态 | 是 |
| `GET R/revisions/{revision_id}/inventory/{node_hash}` | （大 DAG 增量同步）按固定 radix Merkle inventory 树逐层比对缺失对象集合 | 是 |
| `POST R/objects:batch-get` | 批量拉取授权 revision 闭包内的对象包（用于冷读、目录预取、跨机 fork 与全量 hydrate）；拒绝探测未授权对象 | 是 |
| `POST R/pins` | 为指定 `revision_id` 集合申请服务端保留 lease（用于远端只读挂载、下载恢复或跨机 fork） | 按 `request_id` 幂等 |
| `POST R/pins/{pin_id}/renew` | 续租已有 pin；不改变其绑定的 revision 集合 | 幂等 |
| `DELETE R/pins/{pin_id}` | 释放 pin | 幂等 |
| `GET R/receipts/{receipt_id}` | 按回执 ID 或 `request_id` 查询已持久化的 `PublishReceipt`（用于响应丢失后对账） | 是 |

### 4.2 Pack 帧格式（用于上传与批量下载）

无论是 `POST R/uploads/{upload_id}/packs` 还是 `POST R/objects:batch-get`，均使用紧凑二进制帧（`application/vnd.forkfs.pack.v1`），避免大批量小对象的 HTTP/JSON 放大：

```text
PackHeader:  magic("FFPK0001", 8B) | context_hash(32B) | record_count(u32 LE) | flags(u32 LE, 0)
Record[i]:   object_id(32B) | payload_len(u32 LE, <= 262144) | payload(payload_len bytes)
PackTrailer: pack_digest(32B, SHA-256("forkfs.revision-service.pack.v1\0" || Header + 所有 Record))
```

- 服务端与客户端均先校验 `pack_digest` 与 `context_hash`，再逐条校验 §2 规范域分离哈希 `object_id(payload) == object_id`（详细帧定义与完整端点契约见 [`REVISION_SERVICE_API.md`](REVISION_SERVICE_API.md)）。
- 单个 pack 的对象 payload 总字节数默认上限为 `max_pack_payload_bytes = 16 MiB`（可经 `GET R/capabilities` 协商；不含 `FFPK0001` 帧头/记录头/trailer 开销，线缆编码上限为 `48 + 36 * max_pack_records + max_pack_payload_bytes + 32`），支持断点按批次续传。

### 4.3 服务端闭包校验规则（Fail-Closed）

`POST R/uploads/{upload_id}:commit` 只有在服务端独立验证全部条件成立后才返回成功：
1. `revision_id` 对应字节合法解析为 `FFREV001`（或已协商的扩展版本），且规范域分离哈希 `object_id(bytes) == revision_id`；
2. 若 `parent_revision_id` 非全零，父 revision 必须已在服务端完成验证（或随本次上传一并闭环校验，拒绝悬空父引用）；
3. `manifest_id` 解析为合法 `FFTREE01`，整棵 `FFTRNO01` CoW 树通过键序、treap priority、深度（≤ 256）及 `\0forkfs/root` 存在性校验；
4. 所有引用的 `FFINOD01`–`FFINOD05` 记录格式、类型、大小与保留位合法；
5. 所有引用的内容块、xattr、symlink 与目录项叶对象均已在服务端持久落盘且摘要匹配。

**绝不允许**：仅上传完部分对象或跳过树验证就允许 `refs/{ref}:cas` 指向该 `revision_id`。

---

## 5. 核心工作流与故障恢复

### 5.1 发布流程（Publish）

```text
LOCAL_DURABLE → PINNED → UPLOADING → SERVER_VERIFIED → REF_COMMITTED → REMOTE_PUBLISHED
                                 ↘ 可重试网络失败          ↘ 409 CONFLICT（保留本地 revision）
```

1. **本机固定**：在 `LevelStore` 持久写入 `publish_job` 与本地 publish pin（将目标 `revision_id` 注册为本机 `GcEngine` 存活根），确保发布期间本机在线 GC 与 `SegmentStore` 回收不会删除相关对象。
2. **差异协商与上传**：创建远端 `upload` 会话，通过 `objects:missing`（或 Merkle inventory）跳过服务端已存在的对象，将缺失对象按 `FFPK0001` 分批上传。
3. **服务端校验**：调用 `uploads/{upload_id}:commit`，服务端完成闭包完整性验证并持久化不可变 revision 记录。
4. **条件更新 Ref**：调用 `POST R/refs/{ref}:cas`，携带 `expected_generation` 与 `request_id`：
   - 成功：服务端原子推进 `generation` 并返回 `PublishReceipt`；本机持久化回执、标记 `REMOTE_PUBLISHED` 并释放本地 publish pin。
   - `409 REF_CONFLICT`：服务端返回当前最新 `RefInfo`；本机**绝不**静默覆盖远端 ref，保留本地 revision 供用户决定合并或发布到新 ref。
   - 响应丢失/超时：客户端用同一 `request_id` 重试或查 `GET R/receipts/...` 对账，不重复推进 `generation`。

### 5.2 跨机只读挂载与可写 Fork

- **只读挂载远端 Revision**：
  1. `forkfsd` 向 Revision Service 申请 `pin` 保护目标 `revision_id`，并通过 `get_object` 拉取 `FFREV001` 与 `FFTREE01` 根。
  2. 挂载期间，元数据节点与文件块按需通过 `objects:batch-get` 拉取并校验后存入本地 `ReadCache`（可配置目录/顺序块预取），定期续租 `pin`，卸载时释放 `pin`。
  3. 缓存对象不进入本机权威 `GcEngine` 域，可按缓存配额安全驱逐。
- **从远端 Revision 可写 Fork**：
  - **模式 A（元数据完整导入 + 内容按需拉取）**：在私有 staging 事务中拉取并验证目标 revision 的完整元数据树（`FFTREE01`/`FFTRNO01`/`FFINOD*`），校验通过后原子注册本地 World 根；未修改的旧文件块可按需从远端读取（依赖远端 pin），新写入落在本地 `SegmentStore`。`status` 必须明确报告“非完整离线可用”。
  - **模式 B（完整 Hydrate 离线可用）**：拉取并验证整个对象闭包（元数据 + 全部内容块）落盘到本地 `LevelStore` + `SegmentStore`，再原子注册本地 revision 与 World。此后彻底断网仍 100% 可读写与再分叉。

### 5.3 故障恢复矩阵

| 故障场景 | 必须保证的状态 |
| --- | --- |
| 上传中途崩溃 / 断网 | 远端 ref 未变；服务端 staging pin 过期后可清理半成品；本机 `publish_job` 与本地 pin 保留，可断点续传或显式取消 |
| `refs:cas` 已提交但响应丢失 | 按 `request_id` 重试返回同一 `PublishReceipt`，不产生重复推进或误报冲突 |
| 远端返回损坏/篡改对象 | 客户端 SHA-256 校验失败立即拒收，不写入 `ReadCache`，向上返回 `EIO` / `INTEGRITY_ERROR` |
| 冷读时断网或远端不可达 | 命中本地缓存的读继续工作；未命中的读返回明确 `REMOTE_UNAVAILABLE` / `EIO`，不伪造空洞或 `ENOENT` |
| 本机 `LevelStore` 处于 poisoned 状态 | 拒绝发布或导入新根，要求先重启恢复本机仓库 |

---

## 6. 安全、鉴权与多租户边界

- **逐请求鉴权**：Revision Service 校验调用者身份、目标 `repository` 与动作权限；知道 `object_id` 或 `revision_id` 不构成访问授权，`objects:batch-get` 仅允许读取调用者有权访问的 repository/revision 闭包内的对象。
- **最小权限角色**：
  - `reader`：`capabilities`、`refs` 读取、`revisions` / `inventory` / `objects:batch-get`、`pins`（只读挂载/恢复）。
  - `publisher`：`reader` + `objects:missing` + `uploads` + `refs:cas`（仅能新增不可变 revision 与推进授权 ref，**无删除与覆盖历史权限**）。
  - `maintainer`：管理 retention 策略、触发服务端 GC 与显式删除非受保护 ref（受保留锁约束，不可绕过）。
  - `admin`：仓库配额、成员/凭证管理与审计查询。
- **防滥用与不可变历史**：已完成的 revision 与对象不可原地覆盖；服务端对单个 `publisher` 施加写入速率与 staging 空间上限，避免泄露凭证通过灌入垃圾挤占配额或触发历史淘汰。
- **加密与隐私**：传输层强制 TLS；服务端静态加密与密钥管理（含可选客户端加密扩展）在服务端与独立安全设计中落地，不跨租户做盲目内容去重。

- **服务端私有云端存储与可重挂载**：`Revision Service` 自身应设计为**本地索引可重建、权威状态持久化在服务端私有云端存储后端**的服务。实例重启、节点迁移、凭证轮换或本地盘丢失后，可通过管理面安全**重新挂载（attach / remount）**既有云端存储后端并从云端自描述 catalog 完整恢复（详见 §8）。

---

## 7. 本地与远端 GC 协调

### 7.1 本机 `GcEngine` 保护规则

现有 `daemon/gc.cpp` 的在线增量 GC 通过 LevelDB MVCC 快照 + 写屏障 + `pin_manifest_locked` 保护活跃 World、命名 revision 与目录游标。引入 `RevisionService` 后新增两类本机 GC 根：
1. **持久发布根（`publish_jobs`）**：在 `LOCAL_DURABLE → REMOTE_PUBLISHED` 完成并持久化回执之前，目标 `revision_id` 必须登记在 `LevelStore` 持久根集合中；即使进程重启，在线/离线 GC 也不会回收其依赖对象。
2. **只读缓存分域**：远端只读挂载产生的 `ReadCache` 独立于本机权威 `LevelStore` 对象集，由缓存配额按 LRU 淘汰，不参与本机 mark/sweep。

### 7.2 远端服务端 GC 规则

- 首版发布阶段**关闭远端物理删除**，仅提供空间统计与 GC dry-run 报告。
- 启用远端物理 GC 时，服务端基于**权威 Retention Catalog** 执行 mark/sweep，存活根集合必须同时包含：
  1. 所有存活的已发布 refs 及其保留祖先；
  2. 所有未过期的活跃 `pins`（只读挂载、下载恢复、跨机 fork）；
  3. 所有活跃的 `uploads` staging 会话；
  4. 显式配置的 retention lock（不可被普通 `publisher` 绕过）。
- `uploads:commit` / `refs:cas` 与服务端 GC 之间必须通过服务端 epoch/fencing 串行化或屏障协调，禁止“检查对象存在后、ref 提交前被 GC 删除”的竞态。

---

## 8. 服务端云端存储挂载、重挂载与灾备恢复

> 客户端依然**永不**直连云端存储；本节能力完全属于 Revision Service 服务端与其运维管理面（`/v1/admin/storage/*`）。

Revision Service 节点可能发生重启、扩缩容迁移、凭证轮换、本地盘损毁或网络分区。服务端必须支持**从零本地状态安全挂载或重新挂载既有云端存储后端**，完整恢复所有仓库与历史 revision。

### 8.1 云端存储自描述布局（服务端私有）

云端存储后端（如 S3/GCS/OSS 或私有对象存储）保存完整权威事实，本机磁盘上的索引/缓存仅为可重建的派生加速层：

```text
<backend-root>/
  backend_manifest.json                  # backend_id、格式版本、KMS 密钥指纹、incarnation_epoch 权威锁
  catalog/checkpoints/<gen>.ffcat        # 权威控制面快照（仓库、refs+generation、receipts、tombstones、retention locks、GC epoch）
  catalog/journal/<epoch>-<seq>.fflog    # 增量控制日志（配合条件写/线性化锁保证单写者推进）
  revisions/<repo_id>/<revision_id>      # 已验证 revision 元信息与 inventory_root
  inventories/<repo_id>/<node_hash>      # 不可变 FFIN0001 Merkle inventory 节点
  objects/<repo_id>/<aa>/<object_id>     # 不可变对象或服务端封装的不可变 pack + 索引
```

- **禁止静默初始化空桶**：挂载已有云端存储时必须校验 `backend_id`、格式版本与 KMS 指纹；不匹配立即拒绝（`409 BACKEND_MISMATCH`），绝不覆盖旧数据。
- **未挂载拒绝数据面**：实例处于 `detached` / `attaching` / `recovering` 时，仓库数据面一律返回 `503 STORAGE_DETACHED` 或 `503 STORAGE_REMOUNTING`，**绝不**返回 `404 NOT_FOUND`（防止客户端误以为仓库或 ref 被删除）。

### 8.2 服务端挂载状态机与防脑裂 Fencing

```text
detached ──(attach)──> attaching ──> recovering ──> ready ──(detach/remount)──> draining ──> detached
                           │             │            │
                           └─────────────┴────────────┴──(凭据失效/校验损坏/失锁)──> degraded
```

1. **单写者 Fencing（`incarnation_epoch`）**：
   - `read_write` 模式挂载/重挂载时，新实例在云端权威锁上原子推进单调 `incarnation_epoch`（支持 `fail_if_active` 发现活跃旧主时拒绝，或 `takeover` 显式接管并使旧主失活）。
   - 旧实例后续任何 catalog 写入、ref CAS 或服务端 GC 提交都必须校验 `incarnation_epoch`；失锁即立即切入 `degraded` 并停止写入与 GC，防止双主脑裂。
2. **权威状态恢复（`recovering`）**：
   - 从云端加载最新 `catalog` checkpoint 并回放增量日志，恢复全部 `refs`、`generation`、`PublishReceipt`、`Idempotency-Key` tombstone 与 `retention_locks`；
   - 隔离/废弃上一任实例未完成的 `uploads` staging 事务，绝不暴露半成品 revision；
   - 本地派生索引在后台或按需重建，不阻塞核心元数据恢复。
3. **重挂载 GC 宽限期（`recovery_pin_grace_seconds`）**：
   - 重挂载进入 `ready` 后，在配置的宽限期（默认 900 秒）内**禁止**服务端物理 GC 回收任何对象，为在线挂载/拉取中的客户端留足时间重新 `acquire_pin` / `renew_pin`。
4. **客户端无损重连**：
   - 重挂载期间客户端收到可重试的 `503 STORAGE_REMOUNTING`（带 `Retry-After`）；
   - 恢复 `ready` 后，客户端通过 `GET R/capabilities` 识别新的 `mount_generation` / `server_incarnation`：已发布 refs 与 `PublishReceipt` 保持完整可对账；未完成 `uploads` 若过期则新建并复用已上传对象；只读挂载的 `pins` 若因切换失效（`410 PIN_EXPIRED`）则在宽限期内透明重建同一不可变 `revision_id` 的 pin。

---

## 9. 与高级能力（连续复制 / Failover）的分层关系

本文定义的 Revision Service 核心协议对应 **`revision-closure/1`** profile，只承诺不可变 revision 闭包保护、按需拉取与乐观并发 ref 发布，不隐式承诺事务级 RPO=0 或自动多主接管。

未来若需要以下高级能力，将在同一 Revision Service 入口下通过 `/capabilities` 扩展独立 profile，而不是污染核心 revision 契约：
- **`repository-replication/1`**：完整仓库 checkpoint + 连续事务日志复制（保护尚未 `fs-snapshot` 的已提交写入）；
- **`failover-control/1`**：可线性化 authority、writer lease、单调 `writer_epoch` fencing、受管单写者切换与旧主隔离。

只支持 `revision-closure/1` 的服务必须显式拒绝 failover 请求；受管模式失联时不得静默降级为离线写者。

---

## 10. 分阶段实施路线与验收门槛

| 阶段 | 范围 | 验收门槛 |
| --- | --- | --- |
| **Phase 1：本机抽象解耦** | 在 `daemon/` 引入 `RevisionService` 接口与 `LocalRevisionProvider`，接入现有 `LevelStore`（`FFLDB003`）、`SegmentStore` 与 `GcEngine`（新增持久 publish pin 根） | 现有全部 CTest 回归零退化；无行为变化；零网络依赖 |
| **Phase 2：独立 Revision Service 原型** | 实现遵循 [`REVISION_SERVICE_API.md`](REVISION_SERVICE_API.md) 的独立服务（先配服务端私有本地磁盘后端）、`FFPK0001` pack 编解码器、完整 `FFREV001`/`FFTREE01`/`FFTRNO01`/`FFINOD01`–`05` 闭包校验器、CAS ref 与 `PublishReceipt` | 端到端集成测试覆盖：多代分叉发布、409 冲突、响应丢失幂等重试、损坏对象/悬空引用/伪造魔数文件内容的拒绝、pin 续租与过期 |
| **Phase 3：客户端接入与跨机工作流** | 实现 `RemoteRevisionProvider`、`ReadCache`（singleflight + LRU 配额）及 `forkfsd` 控制命令（`fs-publish` / `fs-pull` / `fs-hydrate` / 远端只读挂载与跨机 fork） | 实测冷读/热缓存/离线失败语义（不伪造 `ENOENT`/hole）；跨机还原逐字节校验与 `FFINOD04`/`05`、hardlink、symlink、xattr、sparse allocation 全保真 |
| **Phase 4：云端存储可重挂载与生产加固** | 服务端私有云端存储后端（封装在服务端内部）、`/v1/admin/storage/*` 挂载/重挂载/卸载/校验与 `incarnation_epoch` fencing、服务端在线 GC（retention catalog + 重挂载宽限期）、TLS/mTLS 与多租户鉴权、配额/速率限制与加密/KMS | 覆盖：空机冷启动挂载云端存储完整恢复、凭证轮换/故障后 `remount`、双实例脑裂 fencing 拒绝旧主写、重挂载期间客户端不误判 404 且宽限期内无损重连、故障注入与越权/撤权压测 |
