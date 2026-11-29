# M6：跨中继 Reauth 冷启动证据与恢复

选择用户确认的独立固定记录；不扩大 192 B Session 正文、普通 Wire 或 M6 类型匹配帧。只为启用该能力的固定对端增加一个预配置的 Foundation 域。另一选择是扩大 Session 正文使两者原子提交，本轮不采用。沿用原有签名明文控制的授权和 Recovery V2 Wire；中继不加解释。

## 固定存储合同

独立域使用 Product Config 类、schema ID `0x0608`、版本 1、Foundation replace PUT（operation kind `0x0608`）；Domain ID 独立于 Session，由产品清单静态配对，不接受报文提供的 Domain ID。Body 368 B，大端，所有保留字段/签名尾垫必须为零。Lite/Full 需要另留一个域，Nano 不提供此能力；新邻接和当前 Authority 亦需产品另行配备，不能占用不存在的 Lite 配额。

| 偏移 | 字节数 | 字段 |
| ---: | ---: | --- |
| 0 | 4 | ASCII `ORC1` |
| 4 | 1 | version=1 |
| 5 | 1 | 1=PREPARED，2=CONSUMED |
| 6 | 1 | 双方同长度的 Proof，16..64 B |
| 7 | 1 | 0 |
| 8 | 8 | 本机 Session Domain ID |
| 16 | 8 | 精确目标 Session Record Generation |
| 24 | 8 | 精确目标 Session Foundation Transaction ID |
| 32 | 16 | 精确目标 Session Foundation Body Digest |
| 48 | 16 | 前一条 Session Foundation Body Digest |
| 64 | 16 | Address Authority Principal |
| 80 | 4 | Address Authority Generation |
| 84 | 4 | 0 |
| 88 | 8 | 消费时的 Recovery Transaction；初始 0，CONSUMED 必须严格大于 V1 事务 |
| 96 | 144 | 冻结的 V1 canonical Response 记录；必须是 stage=2 |
| 240 | 64 | 发起端 V1 Hello 签名，剩余补零 |
| 304 | 64 | 响应端 V1 Challenge 签名，剩余补零 |

先计算预计写入的 Session 完整 canonical 正文和 Foundation Digest，再请求写证据域。该域必须 READY、当前 Proof 已取得并核对、证据本身复读精确一致，才能提交 Session 域。两域不假装原子：只有证据无 Session、只有 Session 无证据、摘要/代际/事务不一致、不可证的 Witness、错误地址域或签名，皆不得恢复。如果还在旧 Session，不能靠证据预写暗示已提交；不得复用介质里保存的易失时钟、会话计数器或旧 Proof 句柄。

两个域分别用受信的产品 Manifest、schema、域绑定和各自 Fence/Witness 恢复；读取和消费都必须校验实际 READY、无未决写入，并在这次启动内锁定对应的 Foundation 域实例。Foundation 的运行时 `domain_generation` 只用于拒绝本次启动内的过时引用，不是耐久 epoch，证据也不声称能识别产品复用 Domain ID 的存储替换。产品配置必须为配对的 Session/证据分别给出不可重用的 Domain ID 和独立可信 Witness 命名空间；重装、搬迁或域更新不得复用旧 ID/Witness 作为新配对。偏移 48 记录证据封存时精确读回的前驱，此时与 Session Foundation 原基线复核；启动时该字段用于上下文，不仅凭它证明不可读的旧槽存在。冷启动的实际授权来自现行目标 Record、Witness、新鲜身份和认证过的完整 V1 双签链。

## 启动边界

重启端首版是原 V1 发起端/耐久高端；先借现行身份、Authority 与新鲜 H1 建立维护承载，仅配置静态服务模板；旧 Origin 不加载为 ACTIVE、不恢复其序列/计数，不交付业务。逐项对照可信 Foundation 读回与两份旧签名（从 canonical Response 重建 V1 Hello/Challenge），以及新的产品时钟和新鲜 nonce。证据域只参加一次恢复，状态为 Factory Empty → PREPARED（记录/事务 1/1）→ CONSUMED（2/2）；第一次恢复发出任何 V2 Hello 前必须完成并读回 CONSUMED，绑定严格更新的恢复事务。若再次重启，不论是否已发 Hello 或本地 G3 是否已提交，均不得重用该证据或加载旧业务路径。另一轮生命周期需独立的产品准入/域重新配置，不能隐式重置 Witness。可验证的现行高端按自己的一次新 Foundation 提交到 `3`；在完整 V2 Accept 和新本地 Proof 之后才装配新的业务对象。重启端可重新取得本机句柄，不需要恢复重启前句柄。

存活的 V1 响应端沿用原有同 Root 的 V2 规则，不因为收到 Hello 就提交或围栏；需要它仍保有准确历史，以及这轮在其现有恢复窗口内进入。保留原 Root/注册句柄和 H1/路由计数，确认真实排空才换 Session。恢复轮的密钥必须新取、旧 Origin 帧与类型确认不能重新打开门禁。两端最终 Session/Key Generation 3，高端本地 Foundation 3，低端本地 Foundation 2。禁止把这里的域依赖扩散到普通数据或静态 Security。

冷端不声称能从本机重建原来的绝对单调时刻。启动产品必须给出当前单调时钟、当下有效的 Authority/Binding、fresh nonce 和严格更大的事务；存活端仍执行自己的旧窗口与新 Challenge 门禁。软件测试可重新配置启动端与中继之间的已认证 H1 通道，但不能为同一 Key/Nonce 域重置发送计数或接收重放窗口；未实现物理邻接重新认证不得归入本功能的实机结论。

验收：真实软件介质、真实两端 Native 与中间路由，交换 C/Rust 高侧角色，在首轮 Session 已落盘、Response 全丢后清空高侧进程/Owner 的全部易失状态，只提供持久化介质和静态产品配置；另测证据未落盘、与 Session 不一致、重放前轮控制/业务，验证 Witness 与业务计数未异常推进。新路径使用原栈门限；不把软件模拟声称为物理掉电或生产 Provider 验收。
