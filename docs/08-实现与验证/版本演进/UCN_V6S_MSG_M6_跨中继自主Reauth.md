# UCN .msg M6：跨中继自主 Origin Reauth

2026-11-29；**Host 软件范围通过**，不涉及实机。基线 `v6-simplified-rust@811267a` 加本轮工作区变更。适用于已配置身份、明确允许签名明文握手的固定对端；[共用候选合同和字节向量](../../superpowers/plans/2026-11-29-ucn-msg-m6-routed-reauth.md)是本轮实现依据。

## 如何工作

产品在两端配置同一有序 Binding 对、专用控制 Service 和各自的身份、现行前驱、Provider 和持久化域。发起方启动一次事务，之后两端按 Owner 调度推进；应用不交付后继句柄或认证结果。C 在常规 Native step 后推进[专用协调器](../../../src/runtime/ucn_native_routed_reauth.c)；Rust 在同一个 Root 的 `maintain` 中使用 [`DriveRoutedOriginReauth`](../../../rust/crates/ucn-runtime/src/native_routed/handoff/autonomous_origin.rs)。产品循环持续推进真实持有者的退休，不能在首次报错后丢弃维护工作区。中继只用自己的现行 H1 会话检查转发许可、更新 Hop Limit 和 Hop Tag，无需端到端密钥，也不安装 Origin 或解析 `.msg` 类型。

```text
发起端                         已授权中继                      响应端
Hello（身份签名）  ──────────  普通 C1 路由  ──────────>   核对，不围栏
捕获本轮证明       <──────────  逐跳 H1      ──────────   签 Challenge
旧组围栏、真实排空；
预检、耐久读回      ──────────  签 Response   ──────────>   核对、围栏、排空、读回
整组安装后继       <──────────  签 Accept     ──────────   整轮实际发送后本机安装
原句柄先重做当前代 M6 匹配，再恢复双向业务
```

这里不宣称两台设备能原子切换：首轮 Accept 丢片时，响应端可已安装，发起端仍维持围栏，直到收到并验证当前事务的完整 Accept。响应端保留原签名回复，复发不再写持久化、不重签、不延长截止期。安装时分别复验完整本地组，不拿对端回执代替本地耐久 Proof 或逐 Service 授权。

## 开销与安全边界

- 首版仅启用用户确认的签名明文控制：`C1 / Control / O0 / H1`。中继能看见握手正文，业务仍使用原有 O1 或 O2；要求握手正文保密时拒绝启用，不自动降级。旧一跳 Reauth 继续不转发。
- A1 四字节温度业务帧仍为 **49 B，新增 0 B**；M6 类型匹配控制帧仍为 101 B。新增 Reauth 只在维护时发送，A1 单控制片最大 113 B，不计承载封装。
- 本轮原始 V1 验收不覆盖超出原重试窗口的耐久分叉；同一 Root 内的后续 V2 验收见[耐久分叉恢复](UCN_V6S_MSG_M6_跨中继Reauth耐久分叉恢复.md)。冷启动后接管未完事务、真实 Flash 掉电、生产密钥 Provider 或物理时序仍未在此放行。Identity/Authority 与现有业务密钥授权不因 Reauth 延长；未证明前驱或超过预算时不得恢复旧业务。

## 软件验证与复跑

[跨进程测试](../../../rust/crates/ucn-runtime/tests/bootstrap_runtime/route_tests/native/mixed_match.rs)使用原 C 和 Rust 发布订阅 Root；测试管道只运送真实 Driver 发送的帧并丢弃选定分片。两端都轮换担任发起方；对每个阶段丢一片，核对重发保留原签名正文并使用新的 Hop 序号。首轮 Accept 最后一片丢失后实际观察到响应端已安装、发起端未安装，随后两端耐久记录均推进到第 2 代。把未交付的旧业务帧和旧确认重新用当前 Hop 包裹再投递，不产生旧业务交付；有效当前代匹配后，原句柄恢复双向收发。互签、后继准备、耐久提交、读回和安装均由端点自身完成。软件介质与测试签名 Provider 不是物理耐久证明或生产密钥实现。

| 软件配置 | C CTest | 跨进程直连／中继 | Native 最重调用链／原门限 |
| --- | ---: | ---: | ---: |
| Full Debug | 161/161 | 18/18、6/6 | 1392/3072 B |
| Full Release | 161/161 | 18/18、6/6 | 1408/3072 B |
| Lite MinSizeRel | 161/161 | 18/18、6/6 | 1512/1536 B |
| Nano MinSizeRel | 129/129 | 不含动态 Reauth | 760/768 B |
| Nano 全裁剪、Native OFF | 72/72 | 不含 Native | — |

Rust workspace 全功能 471 项通过、24 项另跑；上表直连/中继矩阵显式执行这 24 项。Rust 1.85 的三节点定向回归、格式和严格 Clippy，以及 Cortex-M4F `no_std` 的启用／裁剪构建通过。稳定快照互通证据 SHA256：`B881B00BFB0DDFA6292F8B8150A7E04CBD3BAD151DADBD013CFCA490CA220E90`。

自审核对了实际前驱与耐久正文的精确绑定、完整组预检、发送前复核 Identity/Authority、过期后迟到 Proof 不授权安装，以及 C Relay 按有序 Binding/Service/Opcode 匹配。独立 Rust 回归还验证同代但不同持久化正文拒绝，以及真实耐久请求未退休时不能先停掉维护流程。C Lite 曾测到 1544 B 超出 1536 B；将 Reauth 入队与实际逐跳加签分阶段后回到 1512 B，未改预算。

复跑使用 `tools/v6/run_native_interop_gate.py`，仍复用 [M6.4 的构建参数和命令](UCN_V6S_MSG_M6_跨中继动态类型匹配验证.md#3-复跑)。单跑新增用例把 Rust 过滤词设为 `mixed_msg_m6_relay_autonomous_reauth_after_lost_fragments`；需要实际 C 程序，不属于默认运行的 Rust workspace 单测。

未操作开发板，未提交或推送。
