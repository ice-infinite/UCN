# UCN .msg M6：跨中继 Reauth 耐久分叉恢复

2026-11-29；**Host 软件验证通过**。范围是已经配置、允许签名明文控制的固定对端，且双方仍在上一次使用的 Native Root 内运行。重启导致证据丢失时拒绝；本报告不是实机、掉电或生产签名 Provider 的认证。

本页记录的是原 Root 内的恢复。预先落盘了独立认证证据的单端重启，另见[冷启动恢复](UCN_V6S_MSG_M6_跨中继Reauth冷启动恢复.md)；没有该证据时仍然拒绝。

## 如何判断分叉

首轮发起端实际提交了 Session 2，但中继路径上的所有 Response 都丢失。响应端的耐久 Session 仍是 1，双方的 Native 注册也都仍是 1，已围栏的一侧不能退回旧业务。恢复不能只比较两个数字：发起端验证上一轮真实提交的 Proof 与当前耐久记录完全一致；响应端则用上一轮已经认证的 Hello/Challenge 独立计算本应收到的 Response 摘要，并确认本机读回仍为原前驱。

在原窗口到期且旧持有者全部退休后，由两端 Owner 各自批准一次新轮。它使用更大的事务号、新 nonce，并从本地批准时刻起计时；延迟调度或接收 Hello 不重置期限。双方分别签入各自的确切前驱，复核全组权限、实际排空、完成本地耐久提交，再安装同一新会话。响应端的本地存储记录是 `1→2`，发起端是 `2→3`；**两端最终网络 Session 和双向 Origin Key Generation 都是 3**。这是不同的计数域，不是把响应端的 Foundation Witness 跳两代。

原发布/订阅句柄继续归原 Root，只重新进行新代的 .msg 类型匹配。旧业务、旧匹配确认和前轮 Response 不得重新放行业务。缺少共同历史、父依赖失效、超出恢复期限，或恢复轮再次失败，都不会解开旧围栏或把恢复轮当成下一轮可信历史。响应端收到 Hello 但未认证到 Response 时仍按本地原有效状态运行；此时发起端已围栏，不会重新接受旧会话。

## 开销和实现位置

- [共同恢复合同](../../superpowers/specs/2026-11-29-ucn-msg-m6-reauth-split-design.md)与[独立字节 Oracle](../../../tools/v6/check_origin_reauth_oracle.py)：只有专用控制 Service 的 Recovery V2 正文从 144 B 增为 184 B，并换独立签名域。固定前缀、64 B 分片步长、普通业务及持久化布局不变。四字节温度普通帧仍为 **49 B，新增 0 B**，类型匹配控制帧仍为 101 B。
- [C Owner](../../../src/runtime/ucn_native_routed_reauth.c)／[C 耐久准备](../../../src/runtime/ucn_native_routed_reauth_durability.c)与 [Rust Owner](../../../rust/crates/ucn-runtime/src/native_routed/handoff/autonomous_origin.rs)：不由测试脚本提供后继，不切换 Native Root；中继仅按原有 H1/转发规则处理，不解析类型或 V2 签名正文。

## 软件复跑

从仓库根目录，先在启用 Native Dynamic 的 Full C 构建中编译 `ucn_native_match_tests`；设置 `UCN_MIXED_C_MESH` 为生成的程序绝对路径，再运行：

```powershell
cargo +1.85.0 test --offline --locked --manifest-path rust/Cargo.toml -p ucn-runtime --features native-routed --test bootstrap_runtime mixed_msg_m6_relay_autonomous_reauth_durable_split -- --ignored --nocapture
python -B tools/v6/check_origin_reauth_oracle.py
```

[联合用例](../../../rust/crates/ucn-runtime/tests/bootstrap_runtime/route_tests/native/mixed_match.rs)让两种实现互换角色；一组验证原窗口到期后的 `2 / 1 → 3 / 3`、重放完整旧 Response/业务/类型确认后不误投递，以及原句柄重新双向交付；另一组分别撤掉 C 或 Rust 响应端的上一轮认证证据，真实耐久状态保持 `2 / 1`。执行全套互通时用 `tools/v6/run_native_interop_gate.py`，构建参数见 [M6.4](UCN_V6S_MSG_M6_跨中继动态类型匹配验证.md#3-复跑)。

| 全量 Host 配置 | C CTest | C↔Rust 直连／中继 | Native 最重调用链／原门限 |
| --- | ---: | ---: | ---: |
| Full Debug | 161/161 | 18/18、8/8 | 1392/3072 B |
| Full Release | 161/161 | 18/18、8/8 | 1408/3072 B |
| Lite MinSizeRel | 161/161 | 18/18、8/8 | 1512/1536 B |
| Nano MinSizeRel | 129/129 | 不含动态恢复 | 760/768 B |
| Nano 全裁剪 | 72/72 | 不含 Native | — |

Rust workspace 全功能为 476 项通过，另有 26 项跨语言用例由上表运行；Rust 1.85 运行了定向 Native、Security 和中继测试；严格 Clippy、格式和 Cortex-M4F `no_std` 两种配置通过。互通快照 `host-interop.json` 的 SHA256：`3336E7FEF469369F38B572F7F37A2ACF91B6056E41510F8A6B8173335540E7CB`。

代码/架构自审核对了：精确区分本机持久化祖先、原 Native 围栏和共同后继；严格限制跨代入口；验证迟到证明不推进；补齐 C/Rust 固定起点、尝试耗尽时机和旧事务入槽前拒绝三个差异；新签名回调路径进入原栈门禁。未操作开发板、未提交或推送。
