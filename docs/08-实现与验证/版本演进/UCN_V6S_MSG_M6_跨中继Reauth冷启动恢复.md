# UCN .msg M6：跨中继 Reauth 冷启动恢复

2026-11-29；**Host 软件验证通过**，仅软件承载与软件介质。配套 [C/Rust 共用合同](../../superpowers/specs/2026-11-29-ucn-msg-m6-reauth-cold-design.md) 和[字节向量](../../../protocol/contracts/v6-origin-reauth-cold-v1.candidate.json)。

本页保留当时仅验证 Origin 层的证据。当前不再由测试预置后继 H1 的三节点验收，见[静默重启邻接重认证](UCN_V6S_MSG_M6_静默重启邻接重认证.md)。

## 工作顺序和资源

启用该能力的发起端先把双方 V1 签名及目标 Session 写入信息放进独立的 368 B 证据记录；真实持久化并精确读回以后才允许提交原握手的新 Session。重启后重新打开 Foundation，核对同一 Domain 中的实际 Session 与记录中声明的代际、事务和正文摘要，再复核上轮签名与现行 Authority/Binding。只有证据但没提交 Session、只有 Session 但没有证据、两者不一致，均不开始恢复。

旧 Origin 从来不装回可用状态。重启端使用当前经认证的 H1 维护承载，先持久化并读回 CONSUMED，再发送第一片 Recovery V2 Hello；原 2 代会话没有业务注册，也不恢复其计数器。恢复轮由高端先证明新 Session 已耐久，然后经 V2 Response 让存活端核对和提交。收到本轮有效 Accept、新 Session 有可核对的本地 Proof 后，重启端才装配新业务对象；存活端在原 Native Root 内重新匹配，保留原发布/订阅句柄。两端最终网络 Session/密钥均为 3，本地 Foundation Session 记录分别为 3 与 2。

普通业务帧 **新增 0 B**（四字节温度样例 49 B），类型匹配帧仍是 101 B，Recovery V2 控制格式和原 192 B Session 正文都不改。证据只进入启用功能的独立耐久域；Lite/Full 需要为它预留一个有 Witness 的域和两个存储槽。Nano 不启用。本次不会改写普通业务的密钥策略，也不会让中继解析证据。

## 软件复跑

从仓库根目录构建启用 Native Dynamic 的 `ucn_native_match_tests`；将 `UCN_MIXED_C_MESH` 设为该程序绝对路径，再执行：

```powershell
cargo +1.85.0 test --offline --locked --manifest-path rust/Cargo.toml -p ucn-runtime --features native-routed --test bootstrap_runtime mixed_msg_m6_relay_cold_restart -- --ignored --nocapture
python -B tools/v6/check_origin_reauth_oracle.py
```

[联合测试](../../../rust/crates/ucn-runtime/tests/bootstrap_runtime/route_tests/native/mixed_match.rs)交换 C、Rust 的重启角色，首轮丢掉所有 Response 并读出真实 `2 / 1`，随后只重建高端；存活端和中继连续运行。H1 新代通过产品夹具单独供给，并更新重启端的精确路由域；软件测试不声称验证了冷启动后的生产身份/邻接自动准入。检查完整旧签名控制重放，以及在现行 Hop 下重包旧 Origin 数据和旧类型确认，不出现旧业务交付。

| Host 配置 | C CTest | C↔Rust 直连／中继 | Native 最大调用链／既有门限 |
| --- | ---: | ---: | ---: |
| Full Debug | 161/161 | 18/18、12/12 | 1392/3072 B |
| Full Release | 161/161 | 18/18、12/12 | 1408/3072 B |
| Lite MinSizeRel | 161/161 | 18/18、12/12 | 1512/1536 B |
| Nano MinSizeRel | 129/129 | 不启用冷启动恢复 | 760/768 B |
| Nano 全裁剪 | 72/72 | 不含 Native | — |

Rust workspace 全功能 480 项通过；30 项真实跨语言用例由上表独立执行。Rust 1.85 定向联合与反例回归、格式、严格 Clippy、Cortex-M4F `no_std` 开关两种配置均通过。互通快照 `host-interop.json` 的 SHA256：`31E359C3D03E280C593A39AE19BD84D15A926BDD7F81E39ABD78102A77175E29`。

自审核对了双域挂载与精确证据、冷端待本地 Proof 与 Accept 才激活、同一证据只消费一次。C/Rust 缺证据反例通过；C 另外复算一个格式和本地完整性正确的证据槽但指向错误 Session 摘要，启动仍拒绝。Rust 另跑真实介质的错误代际、事务、摘要、Authority、已消费和旧 nonce 六个反例，拒绝前后两个相关域不变。复审后统一了 nonce 判定及句柄仅交出一次；文档明确区分易失域代际和产品隔离用的持久 Witness 命名空间。

边界：存活端须保留对应 V1 历史，并仍能在既有本地恢复窗口内进入；证据已消费后再次重启不重放同一轮。生产 Trust/Key Provider、物理 Flash 原子性与实机重启未验收。
