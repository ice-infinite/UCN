# M6 跨中继自主 Origin Reauth：实施合同与计划

> 状态：首版控制通道策略经用户确认；固定对端 Host 主场景已验证，见[结果报告](../../08-实现与验证/版本演进/UCN_V6S_MSG_M6_跨中继自主Reauth.md)。不作为生产或实机放行。

**目标：** 已入网、身份已绑定的两个端点，经既有 H1 中继自行换代；重新使用原 Native Root、原 Pub/Sub 句柄。产品仍提供身份密钥、可信时间/新鲜 nonce、密钥装配与耐久 Provider。测试只配置起始环境、推进时间/承载、注入丢包，不安装后继。

**选择：** 沿用一跳 C0 Reauth 会把邻居 Link/Hop 代际混入独立 Origin；借旧业务密钥传握手会在业务围栏后失效；独立保密维护会话需要新的密钥装配与持久化域。首版使用显式允许的 **C1/Control/O0/H1** 私有控制 Service：身份签名提供端到端完整性，中继可见正文，邻接 H1 只提供逐跳保护。产品没有显式允许、或要求握手正文保密时，拒绝配置；不自动改用明文。O1/O2 业务保护、普通帧和直接邻接控制均不变。

## 首版控制合同

- 只允许 Realm 中配置的精确已绑定对端、同一持久化 Origin 谱系、一条明确允许的专用控制 Service；该 Service 不得与 Raw/Typed/M6/路由控制重叠。固定角色由产品装配，只有发起方可起事务；双开或错角色拒绝。只允许 `C1 / Q2 / BestEffort / Control / O0 / H1`；Request 对应 Hello/Response，Result 对应 Challenge/Accept。使用未占用的 Security Opcode 候选 `0x0017..0x001A`，依次对应以上四个阶段；不占用 Service 固定数值。只在明确配置的路径与专用控制匹配才允许该窄分支；通用 C1 不得接受额外 O0 业务。
- 身份签名域 `UCN6-ORIGIN-REAUTH-V1`（ASCII，无终止 NUL）。每阶段签 `domain || record144`；未签的 fragment header 只作限额选择，整条记录与外层 Service、方向、精确地址、phase/transaction 一一复核后才改变身份或会话状态。发起端签 Hello 和 Response，响应端签 Challenge 和 Accept。首版双方使用产品配置冻结的精确签名长度（16～64 内），不在握手中选择身份算法。定向 `key_id` 由现有产品配置分配，不从网络申请。Origin 新密钥必须由产品 Provider 按已认证的上下文准备，不从公共签名文直接导出。新老编号不同但实际密钥相同不成立，也不能证明旧数据无法复活。
- Record144 内所有整数大端。0/1/2/3 为 `version=1,stage=0..3,address_width=1..4,origin_suite=1..3`；4=`realm:u32`；8=`private_service:u16`；10/12=`origin_key_i_to_r:u16`/`origin_key_r_to_i:u16`；14=`reserved:u16=0`；16/40 为 initiator/responder Binding 各 24 B（`address:u32 + binding_generation:u32 + principal:[u8;16]`）；64=`previous_session:u32`；68=`previous_origin_key_generation:u32`；72=`previous_transcript_digest:[u8;32]`；104=`next_session:u32`；108=`next_origin_key_generation:u32`；112/120/128=`transaction:u64`/`initiator_nonce:u64`/`responder_nonce:u64`；136=`session_max_duration_us:u64`。Binding、realm、service 和 key selectors 用现有分配规则；双方地址及 Principal 不能相同；两方向 Key ID 非零、不同、非保留值。前驱摘要非零；后继两代际都严格 checked `previous+1`。Hello 的 responder nonce 必为零，其他阶段必须非零；其余字段除 stage 和 responder nonce 外在同一事务冻结。有效 duration 为 `1..INT64_MAX`，不续 Identity/Authority 租。Record 的签名版本不得被一跳 Reauth 冒用。
- 两端只用 `SHA-256(signature_domain || canonical Record144(stage=Response))` 生成新的共同 Transcript Digest；其首 16 B 作为 Origin Fingerprint。不能把本机时间、签名编码、物理 Link、Accept 或本地 Foundation 事务号纳入共同摘要。后继仍是独立 Origin Session（H0、无 Hop selector）；物理邻居各自的 H1 和相应高水位不变。
- Logical 为 `record144 || proof_len:u8 || signature[16..64]`，总长 161..209。Control Payload 为 `opcode:u16be || fragment`；从现有一跳格式借用 18 B 几何，独立 Origin 版本为 `version=1,stage,index,count,total:u16,offset:u16,chunk_stride=64,reserved=0,transaction:u64,exact_chunk`。需要 3～4 片；第 i 片 offset `64*i`、长度 `min(64,total-offset)`。整个 C1 Frame 最大 `9+2*W+2+18+64+16`（A1=113 B，A3=117 B）；路径不足则原限额内重新发现或拒绝，不变通分片协议。[独立字节向量](../../../protocol/contracts/v6-origin-reauth-v1.candidate.json)覆盖签名域和两档分片边界。
- H1 验证及 Replay 先于最终处理或转发；检查精确专用 Service、非零 Opcode 与角色，不信中继推导的 Principal、段内容或远端时间。转发只检查头/Opcode，保持正文不变，建立自己的下一跳 H1 Tag，不能获取或安装终端 Origin 上下文。产品只分配一个固定组、一个重组槽、一个待发送逻辑消息、一个实际 TX Holder；限制接收/密码调用预算，满即拒绝。Origin 序列计数由维护面独立持有，不借用/重置业务计数；物理重试照常使用同一真实 Hop 计数 Owner 的新计数。相同的分片允许跨重传填洞；冲突片不覆盖已占槽、不续首期限。只有完整签名通过才改变逻辑阶段；若不重新验签，已认证终态缓存至少逐字节比较原 Response 含 proof 的完整逻辑正文。

## 状态与验收

1. 配置须持有精确已部署 Binding、Authority 与持久化域；启动读取/验证两边持久化前驱，本机精确绑定现场注册的同一 H0 谱系、旧代际、Transcript、定向 selectors、Policy；按 Principal 不得与现行 Hop 或其他 Origin 共用。收到 Hello 不许围栏业务；响应端以本地可信 fresh nonce 发 Challenge。收到匹配、签名通过的 Challenge 后，发起端围栏并等真实排空；先在本地签好 Response 作为证据，整组预检后耐久发布、读回，之后才实际发送 Response。
2. 响应端只有验证绑定了本轮本地 nonce、两端当前身份和精确前驱的 Response 才围栏并排空；整组预检成功后才能耐久发布、读回并生成 Accept。Accept 表示响应端已持久化且整组具备发布资格，不表示两端已经同步安装。发起端只在验证完 Accept 后安装；响应端仅在本机后继已生效且一整轮 Accept 的每片都获实际 Driver 提交证据后安装。仅入队、NOT_SUBMITTED 或 UNKNOWN 均不能算；持有者仍按实际结果退休。切换前重查组和父域。维护通道不随业务围栏或安装关闭，重复 Response 可在原预算内重放冻结的 Accept；两端各自从同一个 Owner 取真实 Proof，正向不允许测试注入。
3. 按上一阶段的整组原位交接，不重新建 Root、应用句柄或 H1/路由；应用等待各自当前代 M6。配置必须让 M6 的期限与尝试预算覆盖最迟允许的 Reauth 重试、排空及正常 M6 交付余量，余量不足则不启用，不能让先切换端提前耗尽重匹配。Deadline 固定（本地单调半开区间），分片入调度尝试、重组和签名受同一事务级预算限制，推进阶段不会补发预算。耗尽后停止新握手动作并保持围栏（若已经围栏），仍必须收尾真实 Foundation／Adapter 义务。晚到 Proof 只记录耐久事实，不发 Accept、不解围栏。首版仅接受相等、有完整证据的前驱；原重试窗口耗尽后的不等高水位对账及真实掉电恢复单独验收，不得回滚为旧 Session 继续用。

### 分项门禁

- [x] A：C/Rust 独立 Record/fragment Codec，大端字节向量、长度及保留值拒绝、同代/溢出拒绝、零写入。先用失败测试钉住十六进制向量，再加实现；保持旧一跳 Codec 与 Registry 行为。
- [x] B：专用 H1 路由通道；窄授权不放宽普通 Data。以结构/授权负例、既有路径回归和跨进程控制转发分别核验。
- [x] C：两端分别把互签事务接到固定 Owner、真实耐久 Proof、排空和整组原位安装；测试从产品只启动事务，后续由 step 推进。严格复验持久化域/Schema/Binding/Transition 与实际激活，禁止任何 test-only active 声明进入产品入口。
- [x] D：同两进程、同一个中继，C/Rust 互换角色，四阶段丢片后恢复；旧帧/旧确认、原句柄双向交付和普通 49 B 帧有跨进程证据；本地检查实际前驱分歧和持久化退休。完整 Host、Feature OFF、栈以及 Rust MSRV/`no_std` 门禁；不操作开发板或提交推送。
- [ ] 生产前补跨进程故障注入矩阵（所有拥有真实 Holder 的阶段撤权、两端持久化错误和预算耗尽、部分 ACL 失败），并另验两端耐久高水位已分叉且超过首次重试窗口后的恢复。不要用 M6.5 的本地回归替代这组跨进程门禁。
