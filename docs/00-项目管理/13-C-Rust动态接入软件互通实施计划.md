# C/Rust 动态接入软件互通实施计划

沿用[共同合同 26](../10-理论与规划/建议方案/UCN_v6_C_Rust共用合同收口/26-C动态接入原生后端与受控热续接合同.md)，基线 `322125f`。按测试先行、逐项自审、最后回归执行。不操作实机，不暂存、提交或推送；不改变普通数据头、现有 Opcode 或认证覆盖，不放宽栈门限。

## 01｜Capability 混合接线

- [x] 将 C Capability 测试端与 Rust Capability Runtime 接到同一 Host 报文往返测试。只有测试快照可预置对端 Session；每端用各自 Foundation 回读、Security 和 Adapter 处理，控制帧只交换原始字节。
- [x] RED：原 C 接收 Rust 单帧 `ADVERTISE`（`0x0103`）返回 `UCN_ERR_UNSUPPORTED`。GREEN：C 接收单帧和双片共用正文校验及发布逻辑，不放宽角色、ACL、Replay 或原 deadline。保留 C 固定双片发端策略。
- [x] 双角色、6 组 MTU 共 12 组。分别核对 `ADVERTISE`（129 B 单帧边界）、`ACK`（136 B 单帧边界）、两侧的等价 Profile、坏 Hop Tag 后同一正确帧仍可成功、完成后原帧重放不改变 Profile。
- [x] 逐项自审：单帧仅在对应协商阶段入场，保留内层/逐跳认证、双层 ACL、重放门禁与精确 SELECT transcript 校验；有未完成分片时不切换到单帧。无新公共接口、头字段、运行时分配或生产依赖。
- [x] 只读内部复核发现：C Authority 已接纳记录后，被拒的单帧曾覆盖 SELECT 的输入。新增正式 CTest 先红后绿；候选在原工作区暂存，校验、接纳均通过后才能置换，正确 SELECT 继续完成。Rust 发起端在未知对端 MTU 时发双片，C=Authority 的单帧拒绝路径由此 CTest 直接补验。
- [x] 最终回归：Windows GCC Full Debug 和 Lite MinSizeRel 各 `145/145`；混合矩阵两套各 `12/12`；动态 Native 最坏调用链分别 `1296/3072 B`、`1512/1536 B`，不放宽门限。Rust workspace `430` 通过（混合用例独立执行），格式和该集成目标的严格 Clippy 通过。

01 的验证仅覆盖基础互通；提交 Replay 后发布遇阻、同一 Origin 用新 Hop 重发的验证见 01B。Host 测试密码与媒体不是生产实现。

### 复跑

在启用 Native、Persistence 和 `UCN_FEATURE_NATIVE_DYNAMIC` 的 Full 或 Lite Host 构建中先生成 `ucn_native_capability_tests`，再从仓库根执行：

```powershell
cmake --build 'C:/build/ucn-host' --target ucn_native_capability_tests
$env:UCN_MIXED_C_PEER = 'C:/build/ucn-host/ucn_native_capability_tests.exe'
Push-Location rust
cargo test --locked -p ucn-runtime --features native-routed --test bootstrap_runtime mixed_capability -- --ignored
Pop-Location
```

Linux 使用无 `.exe` 的 C 可执行文件。混合用例不假定本地已建 C 对端，故从常规 Rust 测试中隔离；运行上述命令才计入混合互通证据。虚拟线缆只转发原始帧，与本端 Security/Replay 和 Adapter 独立，不访问串口。

## 01B｜已认证待发布与混合重试

先保留固定槽，再经 Owner 发布；不撤销已提交的 Replay，不让对端重复发帧承担本地暂态故障，也不扩大 Wire。

- [x] C CTest：在双片完成时令 Capability Owner 忙；确认 Frame 已被接受并退休，解锁后必须等原重试间隔并且不依赖新入站帧。校验 Discovery/Capability 租期从原接受时刻计算；在协商 Deadline、stop、Session fence 时退休待发布记录且零发布。
- [x] C Native：单帧、双片共用一个固定待发布槽，复用保存候选的工作区，仅增加两个本地时间字段；保持 Origin/Hop Replay、原截止期及双层 ACL。每次 drive 最多一次重试，已确认失效退休；不明 `STATE` 不强判永久失败，但也不得越过原期限。
- [x] 混合 Host：C/Rust 两种回复端、127/160 B、Record/ACK 各丢一次，比较完整 Origin 字节、不同 Hop 序号与相同 Profile。另在 160 B 混合单帧令 C Owner 忙，屏蔽新的 Record 后仍恢复。
- [x] 逐项自审与独立内部复核：补足已入槽后围栏和重试间隔反例；Full Debug、Lite MinSizeRel 各 `149/149`，Nano Debug `127/127`，Rust workspace `430`；三个独立混合用例共 21 个场景，Full/Lite 对端各通过一遍。动态栈 Full `1376/3072 B`，Lite `1512/1536 B`。仍未做专门的短租期压力矩阵，不作实机或外部审查结论。

## 02｜真实混合首次 JOIN 与双向业务

- [x] `mixed-join` 对端用空设备 Binding/Session 域启动；只预配可信 Authority 初始代际 1/lease sequence 1，旧 C 单语言夹具仍保留代际 3/序列 6。虚拟线缆仅传原始报文、测试时钟和观测状态，不传 Security Record 或句柄。
- [x] C 和 Rust 互换设备/Authority，覆盖 127/127、127/160、160/127、160/160 B。完整走 HELLO/Cookie 和五种认证事件；两端直接查询实际 Security Owner，证明未回读前不可用；各自 Binding/Session Record 和 Witness 推进后才交接。
- [x] 同一个 JOIN Session 交接 Capability，双方比较等价 Profile 后，使用实际 Security、Replay 与原子 Adapter 双向交付 C1/O1/H1 业务样本；双方坏 Hop Tag 和原帧重放均不交付。4 B 样本各为 49 B 完整 UCN 帧，无新增字段。
- [x] 逐项自审与只读内部复核：新鲜度挑战在 HELLO 前捕获，Authority 信任来自本地预配而非收到的 transcript。双向业务使用指定测试数据档，并未验证产品从 Profile 自动选档、Native Pub/Sub 根交接或独立的 Origin Replay 路径。无真实 Flash、生产密码 Provider、上板或外部签字。
- [x] 最终软件回归：Windows GCC Full Debug、Lite MinSizeRel 各 `149/149`；Rust workspace `430`，格式和该目标严格 Clippy 通过；四个混合用例合计 29 个场景，Full/Lite 对端各通过一遍（含本段新增 8 场景）。动态调用链仍为 Full `1376/3072 B`、Lite `1512/1536 B`，原门限不变。

## 03｜真实跨语言 Reauth 与耐久分歧恢复

- [x] **旧会话排空与真实 Reauth。** 继承 02 的实际 JOIN 和已交付业务。旧 Capability 停止并真实退休 Adapter 义务，随后围栏旧 Session。Rust 只读借用实际 JOIN 交给 Identity Owner 的设备 Binding；Authority Binding 单独预配并经各自 Foundation 发布。双方用不同语言的实际 Runtime 交换并验证 Reauth V2 四报文，不预置后继 Session。设备/Authority 角色互换，MTU 127/160 对调，共 4 个正常场景。
- [x] **后继 Capability 与隔离。** 本端 Session 回读前不可从 Reauth 对外取用，发起方还需要耐久 ACCEPT。新 ACL 显式绑定待发布 Session，不复用旧授权。双方独立完成后继 Capability 协商；验证失败的旧 49 B C1 业务帧不会交付，正确新帧仍双向交付，坏标签和重放不交付。普通 C1 Data 头仍 13 B，四字节样本整帧仍 49 B；Wire、Opcode 及认证覆盖不变。
- [x] **耐久分歧与再次恢复。** C 或 Rust 作为发起端，各连续丢弃两轮已提交后的 RESPONSE。每轮两端分别停留在 `(2,1)`、`(3,1)`，不会发布共同 Profile。停机、排空并释放围栏槽后，从各自原媒体重新构建 Foundation；新事务和 nonce 严格派生 `max(history)+1`，最后收敛到 Session 4，Origin/Hop 密钥代际分别为 7/5。Foundation Record 计数各自只增加一次（领先端 4、落后端 2），不与协议 Session 代际强行对齐。
- [x] **分项自审与整体回归。** 重复中断回归先复现 Rust 已围栏 Session 槽未退休、第三轮 `NoSpace`，修正为仅在真实物理与耐久义务清理后退休精确句柄。Full Debug、Full Release、Lite MinSizeRel 各 `149/149`，Nano Debug `127/127`，Nano Feature-OFF MinSizeRel `70/70`；Rust workspace `430`，Reauth Feature-OFF 定向 `31`，格式和严格 Clippy 通过。三个 Full/Lite 构建各跑 6 个跨语言测试，含 03 的 6 个场景（累计 35 个场景）。动态 Native 栈分别为 `1376/3072 B`、`1408/3072 B`、`1512/1536 B`，未放宽门限。

范围：这是实际 C/Rust 状态机在 Host 虚拟线缆上的互通，不是两端原子提交。测试断点模拟的是可排空的中断与 Session Foundation 重建；保留独立存活的 Identity 父域，不证明全设备掉电后自动恢复租约。04 独立验证 Rust 原 Native Pub/Sub Root；两项证据不能合称“已用混合 Native Root 完成三节点互通”。未操作实机、未提交推送、未进行外部签字。

## 04｜原 Native Root 与发布订阅句柄热续接

沿用共同合同 19/26 的当前父域、唯一编排、围栏、排空及原槽替换。只改本地运行时接线与软件夹具，不升级 Wire。

- [x] **原 Root 接线。** 仅产品 Coordinator 可在 Native 步进/应用回调之间围栏精确邻居；LifecycleStorage 主动退休旧 Scope 与待发目标，不全局清队列。错 Root、未启动、无 LifecycleStorage、倒退时间、停机后维护等均拒绝。原 Publisher、Subscription 不重新注册。
- [x] **真实后继与物理持有者。** 相同父 Binding、物理 Link 及 discriminator；复验后继 Session、ACL、新认证 Capability、确认 Profile 与消息上限。新缓存保留接收时形成的绝对租期；后继更新内部 Route/Endpoint/Scope，不继承旧路由、缓存或独立 Origin 计数。采用固定一条 Reauth lane：其 RX 与其他 Peer 分开，真正停止并退休该叶或移交之前，Native stop 拒绝且不修改应用停止状态。失败不发布后继，已围栏旧域不会被恢复。
- [x] **定向回归与整体审查。** 三个 Rust Native Root 在虚拟线缆完成 AB 更新。围栏前与握手期间 B↔C 均有业务交付；交接后原句柄仍可用，旧排队目标、旧 Scope 和线上的旧帧隔离；A→C 独立 Origin 序号 `1→2`，AB 新上下文从 `1` 开始。首个 Capability ACK 丢失的反例验证响应端不能提前卸载回复缓存；另一反例验证真实迟到 TX completion 前不能释放控制叶或宣称静止。三字节 C1/O1/H1 帧保持 48 B，普通数据头增加 0 B。
- [x] **全量软件回归。** C GCC Full Debug、Full Release、Lite MinSizeRel 各 149/149，Nano Debug 127/127，Nano Feature-OFF MinSizeRel 70/70。原 C 栈门限不变，动态链分别为 1376/3072、1408/3072、1512/1536 B。Rust workspace 436 项；严格 Clippy、格式与 Rust Native Reauth Feature-OFF 定向通过。03 混合互通 6 个测试仍在三个 C 构建档各通过一遍。

**04 当时的边界：** 原 Rust Root 只证明 Host 受控交接，响应方需同进程提供 ACK 回执；该限制由下一节 05 接替。每个待续接 Session 至多一个共享 Origin 的 Service；多 Service 原子批量更换仍为后续软件项。

## 05｜跨设备自主续接与原 Native 句柄互通

- [x] **Rust 自主交接。** 先复现 04 响应方没有同进程回执会拒绝切换；删除该回执。产品 start 前预留一槽 `NativeRetryStorage`，移交时延续真实确认回复所有权，用原 Adapter 只接精确邻居旧 SELECT 的认证重试。不给新 SELECT 授权，不延长协商截止或租期，不分配新 C0 事务 ID；重试保持原 Origin、使用共享 Hop 计数。分别覆盖截止、停止、再次围栏，未知/未取消的 TX 保留到实际 completion，不能阻塞其他健康路径或让当前邻居假报排空。跨语言遇到已建立会话的迟到半包 ACCEPT，只有后继控制帧通过认证后才移除这个无物理持有的旧重组。
- [x] **两侧原句柄验收。** C 子进程与 Rust Native Root 独立实际 JOIN、各自耐久回读及协商；同一 Publisher/Subscription 各自验证换代前后双向业务。互换发起/响应角色、160/160 与设备/权威端 127/160 四组；丢第一份后继 ACK（分片时丢最后一片），先在一方已切换、另一方尚未切换后观测实际 SELECT 重试，再看到补发 ACK。两向均将**从未投递**的旧代 C1 留到换代后才输入，不触发应用订阅；后继用原句柄收发，4 B 样本保持 49 B，普通数据头增加 0 B。
- [x] **分项和整体验证。** Rust workspace 439、严格 Clippy/格式，关闭 Reauth 的 Bootstrap 定向 31；C GCC Full Debug、Full Release、Lite MinSizeRel 各 149/149，Nano Debug 127/127，Nano Feature-OFF MinSizeRel 70/70。三个 C 构建档各运行 7 项真实混合测试，每档覆盖本轮的 4 个情境。C 动态链分别为 1376/3072、1408/3072、1512/1536 B。只读整体审查定位的调度早退和假排空均有反例回归。

当前是一端先切换、另一端依靠有界重试收敛，不是两端原子提交；两端未都完成期间不承诺业务零丢失。一个固定控制重试槽占用期间不启动第二条 Reauth lane。05 只验证单 Service；同 Session 多 Service 由下一节 06 接续。没有真实 Flash、生产密码 Provider、物理链路或 MCU 栈实测；不操作实机，不暂存、提交或推送。

## 06｜同 Session 多 Service 的本地原子热续接

- [x] **生命周期隔离自审。** Native 旧目标和样本按 `Service + 精确端点 scope` 退休，保留不属于该 Session 的目标。Rust 批量预检和提交使用固定槽，拒绝不会消耗该批待发项。C 在原子边界记录队列水位；即使两条 Service 命令在围栏后、提交前进入队列，也不会被新 Session 发送；换代后用原句柄提交的新命令正常收发。
- [x] **整组发布自审。** 两端只枚举精确旧 Security Owner/Session 的 Endpoint，逐 Service 验证原方向上的 Origin/Hop 新 ACL、Profile、消息上限、有效 MTU 与槽代际，然后由唯一 Owner 在无回调提交区更新整组。第二个 Service 缺授权或超出后继消息等级时，首个 Service 不会提前发布；已启用动态路由控制时，后继控制 MTU `126 B` 也会整组拒绝（门限 `127 B`）。旧域不会重新授权，已准备的耐久记录不回滚。
- [x] **真实进程互通自审。** C 与 Rust 各用同一个已 JOIN 的 Session 承载两个 Service。角色互换及 `160/160`、`127/160` 各档共四个正向情境；每端两个 Publisher、两个 Subscription 的原句柄在换代前后都可用。双向拒绝各 Service 从未交付的迟到旧帧，后继共享 Origin 序号从 `1,2` 起步。两个角色各注入 C 拒绝第二 Service、Rust 拒绝第二 Service 的出向 Hop ACL，共四个反例；失败端仍为旧代且两个 Service 都保持围栏。4 B 样本整帧仍是 `49 B`，普通数据头增加 `0 B`。
- [x] **整体审查与全量回归。** 审查复现并关闭 C 围栏期间排队跨代及 126 B 路由 MTU 两个边界。C GCC Full Debug、Full Release、Lite MinSizeRel 各 `150/150`，Nano Debug `127/127`，Nano Feature-OFF MinSizeRel `70/70`；动态调用链分别 `1376/3072`、`1408/3072`、`1512/1536 B`，未放宽门限。Rust workspace Debug、Release 各 `440`，关闭 Reauth 定向 `31`，格式和严格 Clippy 通过。三个 Full/Lite 构建档各跑 `9/9` 项实际 C↔Rust 混合测试，含本段八个情境。

范围：保证的是每台设备内同一 Session 的 Service 一起切换，不是分布式原子提交，也不保证切换期间 BestEffort 零丢失。普通 Wire、Opcode、持久布局和公开 Pub/Sub 签名不变。未操作实机，未暂存、提交或推送；未授予实机、生产或外审 GO。

## 07｜多 Service 校验失败后的整组恢复

- [x] **保留可恢复状态并自审。** 仅后继 Data ACL 校验明确拒绝时记下首个失败 Service；保留原围栏及已耐久、已协商的后继，不重启旧 Session，不发布部分业务。C 将短锁返回的 `ACCESS` 与真实规则拒绝分开；Rust 仅记录逐 Service 的授权拒绝。已有 Reauth 物理发送尚未退休时，仍须先等终态并退休，不能借修正跳过排空。
- [x] **受限配置修正并自审。** 可信本地 Coordinator 只对该确切后继追加失败 Service 的 Data ACL。拒绝改变旧前缀、控制权限、串用 Service、重复规则、超期或已经切换后的修正。独立审查找到并整改 C 回调重入检查顺序及修正后借用表的输出重叠；定向验证这些查询拒绝且表字节不变。修正本身不发布，正常提交必须重新通过全组预检。
- [x] **跨进程恢复并自审。** C、Rust 各作为失败方，分别互换发起与响应角色。先观测远端已换至 Session 2、本端两个 Service 仍围栏，才修正并再次提交；旧 Session 两方向首次迟到帧均不交付，两个 Service 在两端的原发布订阅句柄继续双向收发。保持耐久高水位 `2` 及后继共享 Origin 序号 `1,2`；4 B 样本仍为 `49 B`，普通头新增 `0 B`。另外验证过期的 Rust 后继即使收到正确配置也不得恢复，C 对应本端到期用例独立回归。
- [x] **最终回归和整体审查。** GCC Full Debug/Release、Lite MinSizeRel 各 `151/151`，Nano Debug `127/127`，Nano Feature-OFF MinSizeRel `70/70`；动态调用链分别 `1376/3072`、`1408/3072`、`1512/1536 B`，未放宽门限。Rust workspace Debug/Release 各 `441`；格式、严格 Clippy 与关闭 Reauth 定向通过。三个 C 构建各 `12/12` 项真实混合进程用例（本轮新增四个修正恢复情境和一个过期拒绝情境）。独立审查复核 C 借用表保护闭环；公开 Pub/Sub、普通 Wire 和持久格式不变。

范围：支持原有效期内修正未发布后继的 Data ACL。已过期、身份父域或协商档位需要变更时不复用该后继；不承诺停机/掉电恢复或期间业务零丢失。未操作实机、未暂存、提交或推送。

## 08｜错过修正窗口后的新 Reauth 整组恢复

- [x] **过期候选退役并自审。** 到期前拒绝；旧组不解围栏，先停止确切后继，等物理/耐久义务真实终态和退休后才释放槽。C 定向用例独立覆盖原期限和先到的缓存发现租期，证实已提交的旧 TX 未实际退休前不会清空候选。C 保留精确已撤销能力替换引用，不复用第 1 代缓存。
- [x] **同一 Root 新事务并自审。** 已发布端关闭上一轮回复职责并围栏采用的第 2 代；失败端仍保留第 1 代原组围栏。双方从独立持久化记录中的 Session 2 发起事务 `102`、使用新 nonce；真实签名 Reauth 及 Capability 协商产生 Session 3、Origin/Hop Key 代际 `6/4`，不重建 Pub/Sub。
- [x] **跨进程验收并自审。** C、Rust 各作为错过修正窗口的一端，再互换发起/响应角色，共四个情境。两端 Witness `2→3`；两个 Service 的原句柄恢复双向收发，首次迟到的 Gen1/Gen2 C1 不交付，4 B 样本仍为 `49 B`、普通头新增 `0 B`。整体审查补齐 Rust 排空期普通维护入口阻断及 Driver Unknown 后只清理精确旧 RX 的路径；回归确认另一 Peer 的 RX 保留、迟到真实 completion 前不释放 Token，Link 围栏不被解除。
- [x] **最终回归和整体审查。** C GCC Full Debug/Release、Lite MinSizeRel 各 `153/153`，Nano Debug `127/127`，Nano Feature-OFF MinSizeRel `70/70`；动态调用链分别 `1376/3072`、`1408/3072`、`1512/1536 B`，未放宽门限。Rust workspace Debug/Release 各 `442`，严格 Clippy、格式和关闭 Reauth 定向 `31/31` 通过。三个 Full/Lite C 构建分别 `13/13` 项混合测试。独立复核确认两处 Rust 退役边界闭环；普通 Wire、公开 Pub/Sub 头、持久格式不变。

范围：当前身份父域、物理 Link 及持久化 Owner 仍可使用。未知物理义务继续围栏，不通过新事务绕过，不承诺掉电或重新开链自动恢复。未操作实机，未暂存、提交或推送。

## 09｜Link 重开后在同一 Native Root 恢复（Host）

- [x] **Link 退休与重开自审。** 只接受同一 Adapter 槽、同一配置 Peer 和严格更新的实际代际。原组围栏后，旧 TX 必须先有真实完成、再退休；待处理 RX、旧句柄、同槽的其他活跃 Peer、错 locator、未来或重复代际均不能替代这些事实。
- [x] **签名 Reauth 与整组发布自审。** 仍有效的耐久身份和双方独立历史继续有效；新 Link 上重新认证并协商 Capability。复核修正了初次 Visit 过早占续接槽、MTU 不足、C 放行非原策略/Capability、回调后未复查 Link 的边界。只有原组的所有 Service 预检通过才发布，不重建 Native Root 或应用句柄。
- [x] **跨进程与资源自审。** C 分别是 Device 和 Authority，分别由 C 或 Rust 在上一轮拒绝第二个 Service；四个情境在两端实际更新 Adapter 句柄后用新 Reauth 恢复。原组继续双向发布订阅，首次迟到的 Gen1/Gen2 认证帧不交付，Witness `2→3`，普通头增量 `0 B`。三档 C 构建各 `14/14` 项混合回归；动态栈 Full Debug/Release 为 `1376/3072`、`1408/3072 B`，Lite MinSizeRel 为 `1528/1536 B`。门限没有放宽；Lite 剩余 `8 B`，后续调用链变化要复测。
- [x] **最终全量与整体审查。** C GCC Full Debug/Release、Lite MinSizeRel 各 `154/154`，Nano Debug `127/127`、Nano Feature-OFF `70/70`。Rust Debug/Release 各 `447`，关闭 Reauth 定向 `31/31`，格式与严格 Clippy 通过；Cortex-M soft/hard-float 的同组 no-std 运行库目标检查通过。交叉复核区分 Driver 事实、Root 的短时配置和 Provider 的耐久历史，无新数据头字段或跨 Owner 旁路。

这是同槽、同 Peer、仍有有效父身份时的有序恢复，不能解释为任意介质切换、身份丢失、突然重启或拔插时延已验收。

## 10｜首版基础版软件收口（Host）

- [x] 核对首版共同支持范围和 C/C++ 安装消费者；公开 C 包的静态 Pub/Sub 不被当作动态后端 SDK。修复 Rust 诊断锁文件及六板 smoke 的旧字段编译错误，离线重建三个 Xtensa 诊断 ELF；动态 Rust 运行库通过 Xtensa 检查。见[首版软件交付检查](../08-实现与验证/版本演进/UCN_V6S_首版ESP32S3_UART软件交付检查.md)。
- [x] 增加独立 Host 互通入口 `tools/v6/run_native_interop_gate.py`：校验三个 C 构建的源码根/Profile/Feature，重建真实 C 对端，执行固定 14 项跨进程测试，记录工作区与对端二进制的哈希；没有候选提交时不产生可签字的 RC 证据。
- [x] **UART 端口子项**：两端共同载体和真实 Adapter 发送生命周期，ESP32-S3 有界 FIFO pump、UART 故障关闭及旧 TX 退休；独立进程的 JOIN/Capability、路由、业务和恢复都经过共同载体。见[UART 端口](../../hardware/c/esp32s3-native-uart/README.md)。
- [x] **启动门禁子项**：启动只允许从已恢复的必需域及精确、空闲的 Bootstrap Link 进入；Authority 角色须核对仍有效的预置 Authority 与本机耐久来源。失效 Witness、错域、过期 Authority 或错 Link 时保持 RX 关闭。C↔Rust 双角色的混合 JOIN 走同一个受验的启动边；成功只放 JOIN，Native 仍须 Session 与 Capability。现有产品适配器负责提供真实的恢复及身份事实，门禁不代替其实现。
- [ ] **仍可在软件完成：** C/Rust 首版真实固件装配与可消费入口；真实 UART、持久化和安全适配的离线故障注入及目标链接；对同一候选产物审查链接段和静态资源。高阶 Flow/Transfer/RPC、Realtime、Group、Cluster、额外 Bearer 不因基础版回归通过而标记完成。
- [ ] **只能后续验收：** 真实 Flash/Witness 掉电、量产身份/密钥、物理链路、MCU 栈水位与时延/功耗/长稳、独立签字。本轮不操作实机、不写 Git。

Host 互通复跑：准备同一工作区的 `full-debug`、`full-release`、`lite-minsizerel` CMake 目录，
分别使用 Full Debug、Full Release、Lite MinSizeRel，且打开 `UCN_BUILD_TESTS`、
`UCN_FEATURE_NATIVE`、`UCN_FEATURE_NATIVE_DYNAMIC`、`UCN_FEATURE_PERSISTENCE`。使用工作区之外的新输出目录：

```powershell
python tools/v6/run_native_interop_gate.py --build-root <三个构建的父目录> --output <新证据目录>
```
