# UCN .msg M6：静默重启后的邻接重新认证

2026-11-29。范围：Lite/Full 固定已绑定对端、可选 Native Dynamic、Host 软件承载和软件介质。不要求存活中继的 Adapter 报告重开。生产信任配置、备份完整性和物理承载仍需单独验证。

## 恢复顺序

1. 只恢复前代 H1 的耐久历史，不恢复可发送的 H1 Session，也不复用它的计数器。产品提供当前 Authority/Binding、固定对端、固定角色与可信 nonce 来源。H1 Session、跨中继 Origin 以及 Origin 恢复证据使用各自的持久域；Lite 不扩大原 Foundation 容量。
2. 原发起端重启时直发 Peer Reauth V2 Hello；原响应端重启时发送签名 Wake（新控制 Opcode `0x001B`），由原发起端完成其固定角色。存活端预先有独立期限的被动监听；验证触发帧后才取得本轮 nonce 并启动新一轮的绝对期限。旧 Wake 即使有效签名也不能直接围栏。
3. 存活发起端必须验证绑定其本轮 nonce 的 Challenge，存活响应端必须验证绑定其本轮 nonce 的 Response。此后才围栏准确对应的旧邻接，等待其 Adapter TX 和路由任务真正退休；不阻塞其他邻居。收敛以双方已证明的最高代际为基准，推进 Session、Origin Key 与 Hop Key；本机需要自己的持久化与回读证明。
4. 后继的认证 Capability 和发送退休均满足后才发布新 H1；Capability 和路由复用相同的新会话计数域。旧 H1 对应的精确路径及旧源域失效，新路径通过现有路由逻辑选择。原业务 Origin 恢复入口还要求正确的指定 H1 邻接；不能用健康的旁支代替，也不能提前消费证据。
5. 两端经新 H1 完成旧 Origin 耐久分叉的复核。存活端继续使用原 Native Root、Publisher、Subscription；双方按当前 Origin 重新做类型匹配后交付，旧帧和旧确认仍然拒绝。

[设计和字段](../../superpowers/specs/2026-11-29-ucn-m6-silent-restart-h1-design.md) · [C/Rust 共用合同及向量](../../../protocol/contracts/v6-shared-v1.json)

## 软件验收与复跑

独立 C 进程含 C 端点 A 和中继 B，Rust 进程是端点 C。测试先制造 Origin 耐久分叉，再分别只重建 A 或 C。C 中继提前被动监听，不接受脚本给它安装 H1；对端重启时中继的 Adapter 代际不变。原有同会话数据和 4 B 温度样本均沿实际 Native/Adapter/路由路径传输。

- C 重启：新 Hello 走真实线帧。篡改第一轮签名尾片，中继不能发 Challenge、围栏或写入新 H1；真实重试才继续。换代后把捕获的原始旧 H1 帧原样注入新 Adapter，旧 Hop 标签被拒绝。
- Rust 重启：扣留 Wake 首片后重试；确认实际 Wake 加四类签名报文、两端 H1 Witness 发布、Capability/Route 计数连续，旧物理 Hop 帧与重包的旧 Origin 帧/确认都不交付。错误指定邻居不能使用合法 H1 凭据。
- 错误证据：C 不读回一致证据就不恢复；Rust 建好新 H1 仍不能跳过证据。存活端留在安全状态。
- 普通数据头新增 **0 B**。Host 温度业务测试的实际帧仍为 **49 B**，类型匹配帧仍为 **101 B**。额外字节只在被启用的重启控制传输上：A1、16 B 签名时，两片 Wake 为 127 B 和 64 B；64 B 签名时第二片为 112 B。

从仓库根目录先构建启用 Native Dynamic 的 C `ucn_native_match_tests`，将 `UCN_MIXED_C_MESH` 指向该可执行文件绝对路径：

```powershell
cargo +1.85.0 test --offline --locked --manifest-path rust/Cargo.toml -p ucn-runtime --features native-routed --test bootstrap_runtime mixed_msg_m6_relay_cold_restart -- --ignored --nocapture
python -B tools/v6/check_origin_reauth_oracle.py
```

[跨语言验收入口](../../../rust/crates/ucn-runtime/tests/bootstrap_runtime/route_tests/native/mixed_match.rs) · [Rust 静默重启的真实 H1 流程](../../../rust/crates/ucn-runtime/tests/bootstrap_runtime/route_tests/native/cold_restart_h1.rs)

## 全量回归与自审

| 配置 | C CTest | C↔Rust 直连／中继 | Native 最坏调用链／原门限 |
| --- | ---: | ---: | ---: |
| Full Debug | 161/161 | 18/18、12/12 | 1456/3072 B |
| Full Release | 161/161 | 18/18、12/12 | 1488/3072 B |
| Lite MinSizeRel | 161/161 | 18/18、12/12 | 1512/1536 B |
| Nano MinSizeRel | 129/129 | 不启用静默重认证 | 760/768 B |
| Nano 全裁剪 | 72/72 | 不含 Native | — |

Rust 1.85 workspace 全功能 484 项通过；30 项跨语言用例由三组独立 C 程序执行。Rust 格式、涉及模块的严格 Clippy、Cortex-M4F `no_std` 的 Reauth 开/关、模块隔离和独立字节向量通过。互通快照 `host-interop.json` SHA256：`8510B4202A7C1E077A95BEF873E444AD347A4B7D65D78E0929EF3807D9E20EA1`。

分项自审后再做整体复核：限定被动 RX 只领取该邻居对应的签名控制，旧 H1 流量不被监听抢占；验证冷却和固定期限，核对共用计数域、Capability 准入上界、精确旧路由撤销、先处理真实物理/耐久任务再释放 Security 槽。Lite 测到通用 JOIN 父域查询导致栈回退后，将静默查询独立出来，未放宽门限。自审通过只覆盖这里的固定配对 Host 实现。

边界：首次 Bind/Authority 获取仍由产品提供；静默续接不是对未知设备开放的入网。无匹配身份、监听到期或耐久历史无法证明时拒绝。要求握手正文保密的产品不能启用这个签名明文控制方案。Host 夹具的签名/Tag 只用于软件互通，不进固件；未进行开发板或物理 Flash 断电验收。
