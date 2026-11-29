# UCN .msg M6：跨中继独立 Origin 原位热续接

日期：2026-11-29。工作区：`v6-simplified-rust@811267a` 加本轮修改。这里验证的是产品已授权的**本地耐久后继交接**，不实现或宣称跨中继自主发起 Reauth。

## 实现

完整交接组由当前实际前驱 Session 推导：业务和 M6 私有控制端点都是组成员，产品不能传一个“只替换这个 Service”的集合。只含 Raw 服务的会话、已经拆开的同 Peer 登记及邻居同身份的 Hop 组不进入此入口。若同一 M6 组内也包含 Raw 服务，这些端点一起交接，但不改变 Raw 不协商类型的合同。后继不改变原 Principal、地址 Binding、Origin 上下文绑定的本地 Link stamp、策略／保护等级；会话代际和双向 Origin Key Generation 提升。Provider 必须让新密钥代际实际绑定到新密钥；仅换编号不是密钥轮换。

1. 对前驱和 Native 的全部相关作用域建立围栏，注销类型匹配，取消旧发布队列项及未交付的旧事件。真实 Driver Holder 不因本地标记被删除。已在执行的物理发送无法撤回，对端按当前上下文拒绝旧帧。
2. 用原 Native Root 继续推进，直到旧作用域的 Adapter、Backend、M6 和应用工作均退休。Rust 的受信产品阶段只能在此前置成立后通过已附着的 Security Owner 准备/激活后继；C 的产品侧可以先得到已被 Security 激活的耐久后继，但提交接口仍要经同一排空检查。
3. 验证后继已由真实 Security Owner 耐久激活；逐一校验端点作用域、精确事实、方向 ACL 与 Payload 上限。任一不符不改任何端点，保持整组围栏。耐久提交一旦成功不回滚；对仍合法的后继重试本地提交，或提供更高合法后继。
4. 全部检查通过后，退休前驱并在串行 Owner 内一次更新所有端点代际。保留应用发布订阅句柄，不更改中继、路由或 Hop；新的 M6 验证成功前继续禁止业务入队／交付。

C 产品内部入口：[`ucn_i_native_routed_handoff_origin`](../../../src/internal/ucn_native_match.h)。Rust 产品入口：[`RoutedOriginControl`／`RoutedOriginHandoff`](../../../rust/crates/ucn-runtime/src/native_routed/handoff/origin.rs)，由现有 `NativeRoot::maintain` 串行调用，不出现在应用 `CommandPort`。C Match 侧车记录换代前的 Native command cutoff；Rust 复用 Native 作用域退休台账和 Routed job holder。都不扩大普通帧。

## 软件验证

- [跨进程同 Root 用例](../../../rust/crates/ucn-runtime/tests/bootstrap_runtime/route_tests/native/mixed_match.rs)：先用 generation 1 的 C/Rust Root 匹配和双向交付，再用相同 Rust Native Root、相同 C 进程和 Native Root、相同句柄切到 generation 2。软件中继一直保持原 Hop 会话。两端用真实 Persistence Foundation 及测试介质先后提交前驱、后继，使用既有 Security 激活接口；测试密码 Provider 不是生产密钥实现。
- 在旧 Rust 应用队列中留下入站样本与发送项，围栏后验证不交付。单独在 C Driver 中保留未完成 token，实际排空前拒绝提交，不把物理故障当作 Origin 换代。Rust 另有真实已提交 M6 Holder 从保留到完成再退休的回归。
- C 将同 Session 下第三个普通 Service 的 ACL 故意配错；Rust 把后继 M6 控制 Outbound ACL 配错。两者都验证通过前面端点的预检不足以发布任何端点。Rust 用后续合法耐久候选重试；跨语言正例保留原会话 Root 和原业务句柄。
- C 围栏立即由 Native 锁内退休台账拒绝发布，未由维护操作写并发生产者会读的发布快照；该快照只由正常 step 更新。在旧组已经围栏、后继尚未安装时再排一个 Raw sibling 命令，确认不能借新密钥发到线上；同一个 Raw 句柄在换代后新排的命令可传输。故意移除命令 cutoff 后，此回归确定失败。
- 换代后，以当前 Hop 包裹未投递的旧 Origin 业务和旧确认，另发由当前 Origin 认证、却声明旧代际且事务号正确的迟到确认。暂扣真实后继确认，证明业务门仍关；放行真实后继确认后才用原句柄重新双向交付。
- 受保护 A1 温度业务四字节，帧仍为 **49 B**（原头 13 B + 正文 4 B + 已有 Tag/计数 32 B）；控制帧仍为 **101 B**（原头 13 B + 控制 56 B + 已有 Tag/计数 32 B）。普通帧增量 **0 B**。不包含承载封装。

跨语言矩阵命令见[跨中继回归入口](UCN_V6S_MSG_M6_跨中继动态类型匹配验证.md#3-复跑)。单跑原位续接，把该命令的筛选词换成 `mixed_msg_m6_relay_hot_handoff`。默认 Rust 测试不启动外部 C peer；必须另跑矩阵。

## 回归与架构自审

| 纯软件配置 | C CTest | C↔Rust 直连／跨中继 | Native 最重调用链／原门限 |
| --- | ---: | ---: | ---: |
| Full Debug | 160/160 | 18/18、5/5 | 1376/3072 B |
| Full Release | 160/160 | 18/18、5/5 | 1408/3072 B |
| Lite MinSizeRel | 160/160 | 18/18、5/5 | 1512/1536 B |
| Nano MinSizeRel | 129/129 | 不含该可选后端 | 760/768 B |

Rust workspace 全功能 464 项通过、23 项标为需要显式运行；后者由上表的 18 项直连和 5 项中继单独覆盖。格式、Clippy `-D warnings`、Rust 1.85 定向门禁和 Cortex-M4F `no_std` 交叉编译均通过。所有栈门限未放宽；这里的栈数据来自构建门禁，不是硬件任务栈水位。

自审关注三个边界：对整个 Session 推导完整 Service 集，预检中不能写任一端点；以真实 Driver 持有状态和 Native 台账作为跨代门禁，不能只看队列是否为空；路由转发、Hop 鉴权和应用公共 API 都不依赖类型匹配。修正并复验了 C 围栏的快照写入位置、Raw 同组命令跨代截断，以及 Rust 的 Raw-only 入口与最低工具链兼容性。

未操作开发板。真实 Flash 掉电、生产密码 Provider、自主跨中继 Reauth 信令和实机并非本轮验收项。
