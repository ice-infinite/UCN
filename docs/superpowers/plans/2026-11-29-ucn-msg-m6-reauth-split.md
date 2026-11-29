# M6 耐久分叉恢复实施计划

> C/Rust 独立实现并自审；以真正的跨进程 Root、软件介质和中继做联合验收。不提交、不操作开发板。

**目标：** 原首轮真正造成 `2 / 1` 耐久分叉，过期后在原 Root 互签恢复到 Session 3。

**架构：** 保留固定一份 V1 历史，根据原轮冻结记录与本机读回复验后，允许一个新鲜 Recovery V2 事务。使用原 H1 路由、Provider、Foundation 和 Native 原位围栏；不在普通 Wire 或本机持久化记录添加字段。

**合同：** [版本、精确证明与失败边界](../specs/2026-11-29-ucn-msg-m6-reauth-split-design.md)。C99、Rust MSRV 1.85、固定存储大小可追踪，原 Lite/Nano 栈门不放宽。

- [x] A｜`ucn_routed_reauth_codec.c` / `ucn-security::origin_reauth`：独立双语 Record184，原 V1 仍 144。复用 20 B 控制分片前缀和 64 B stride；按模式、配置 proof 长度限制 `total`，再验证签名域、角色和严格相邻历史。独立大端向量、错长、错代、旧域和输出不写回测试通过。
- [x] B｜`ucn_native_routed_reauth{,_durability}.c` 与 Rust `native_routed/handoff/autonomous_origin.rs`：rearm 只在原期限后且旧工作均退休；高端读回真实提交的新前驱，低端读回旧记录并重算上一轮唯一后继摘要。任一历史不确切拒绝。由原产品 Owner 的定向动作发起／监听恢复；不要求测试提供 Candidate 或声明历史已验。自审核对了期间不重新起算。
- [x] C｜Security 与 Native：只允许确切已认证的 V2 低端业务代际跳一格，通用静态保持 `+1`。原 Native Session 句柄留作围栏／Handoff，真实本机耐久快照另持有；新代分两端真实提交，过期后的候选不可放行。保留 Adapter 全部义务、Auth/Policy 绑定、再预检及重试限制。自审核对了 Root、Proof、ACL、旧摘要和入槽前校验；补了延迟调度及发送预算负向门禁。
- [x] D｜`mixed_match.rs` / C 软件中继 fixture：分别让 C、Rust 高端，在第一轮丢掉所有实际 Response，实测耐久 `2/1` 与两端 Native 仍旧，等超过原窗口再互签收敛。双方 Session/Key 3，各写一次新记录，原句柄重新匹配并双向交付。两种角色均拒绝旧确认/旧业务和缺证据分支。Full/Lite/Nano/裁剪、各配置互通、Rust 全量/MSRV/Cortex 通过，业务帧仍是 49 B，原栈门限通过。

[最终证据与复跑](../../08-实现与验证/版本演进/UCN_V6S_MSG_M6_跨中继Reauth耐久分叉恢复.md)。
