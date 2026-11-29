# M6 冷启动后的静默邻接重新认证

采用用户确认的无 Adapter 重开通知方案。复用一跳 Peer Reauth V2 的四报文及密钥方向；不把高水位记录或收到的物理元数据当成有效 H1。冷端只挂接目前真实的 Identity/Authority、Adapter 和已恢复的专用 H1 历史域；邻接历史、M6 Origin 历史和证据各自独立。Lite/Full 不扩大既有栈门限或域容量：额外 H1 历史由产品提供独立的 Foundation 域/Owner；Nano 不启用动态接入。

## 公共控制格式

只在 Peer Reauth 原固定响应方重启时发 `PeerRestartWake=0x001B`；C0/O0/H0、Control/Q2、Request、HopLimit=1，不转发、不赋予邻接或路由权限。定向 Binding/角色由已有通道配置限定。固定 80 B 大端正文：`version=1` at 0，1..3 零，Realm u32 at 4，发送/接收 Binding 分别 at 8/32（Address u32、Binding Generation u32、Principal 16 B），发送本地 Link ID u16 at 56，58..59 零，发送本地 Link Generation u32 at 60，非零新鲜 Wake nonce u64 at 64，72..79 零。外层 C0 源、目的、Realm、Binding 和 txn=nonce 必须精确对应；本地 Driver 提供的 locator 只选择已配置对端，不能授权。

签名内容为 ASCII `UCN6-PEER-RESTART-WAKE-V1` 加 80 B 正文。消息为正文、1 B 签名长度和 16–64 B 精确签名。复用 18 B Peer Reauth 分片前缀及 80 B 步长；此 Opcode 的 stage 固定为 4，count 固定 2，total 固定为 `81+配置 proof 字节`（97–145 B）。两个 Peer Reauth 方向原 stage 0..3 与四个 Opcode 不变。每个邻接只允许一个接收上下文和一次待唤起事务；错误形状、错角色、破损/冲突片、错签名及待处理已过期都不得改变邻接。独立固定限频/绝对期限，旧通知最多触发受限的探测，不能延长期限或直接引起围栏。

## 提交和交接

1. 重启的指定发起方直接签本轮 V2 Hello；重启的指定响应方先发 Wake，存活的指定发起方验证后以自己的新鲜 nonce 发 V2 Hello。角色不改、控制前置路径不依赖旧 H1。
2. 在存活端可验证 Hello/Challenge 的临时阶段，旧邻接仍可使用。存活发起方必须验证绑定到自己本轮 fresh nonce 的 Challenge；存活响应方必须验证同一轮 fresh nonce 的 Response。到达此点才允许对精确 H1 组围栏，并等待本组所有真实 Adapter/Capability/Route 任务退休。单纯收到 Wake、Hello、未认证事件、断线或超时不能授权提交。冷端无旧 ACTIVE H1 句柄；不得伪构造 handed-off JOIN。
3. 当前本机实际 Foundation 读回 + 双方当前签名 → V2 共同严格更高 Session/Origin/Hop Key high-water → 新 Provider Key 选择器 → 本机耐久证明。只有精确当前 Accept（对发起方）或实际发送退休（对响应方），以及新 H1 认证 Capability 完成，才发布邻接及全新计数器域；保留兄弟邻居和存活端应用 Root。AUTH/C0 两阶段缓存不复用 H1 计数器。No old Session publish or fallback.
4. 中继只更新新证明所覆盖的直连对端绑定、现行 Route source namespace，按精确旧 scoped 域退休历史；不全局清空路由或回滚别的 H1。原 M6 cold Origin 入口在当前 H1 发布前不得消费证据或发 V2。普通头新增 0 B；生产密钥、物理 Flash 和任意 Bearer 不由 Host 模拟认证。

存活端通过 C 的静默配置或 Rust 的 `new_live_passive` 建立有限期、对端固定的监听。只有已验证的 Wake／Hello 才调用产品 nonce 来源并启动本轮计时；新期限不得越过原监听、现行 Authority/Binding 或 Foundation 条件。超时或停止后先退休实际持有者，再由受信产品任务在仍满足绑定条件时重建监听。监听配置是静态产品信任的一部分，不能从 Driver 元数据或业务回调授予。Rust 的 Native 维护闭包与 C 的 Provider 接线属于受信产品代码，均不向应用订阅回调暴露。

验收：C/Rust 轮流重启，另一个端点和中继持续运行且不发生 LINK_REOPENED。去掉测试直接安装新 H1 的指令；真实 C0、Capability 和匹配穿过软件 Adapter。重放旧 Wake/Challenge/旧 H1 数据并注入坏签名，证明无提前围栏、无高水位写入、无业务交付；成功后原存活端句柄双向收发。
