# UCN .msg M6：认证动态匹配与续接验证

2026-11-29。范围：现有 C/Rust Authenticated Native 的直连 O1/H1 软件试点。未连接或烧录开发板，不作为生产密码 Provider 或物理承载的外审签字。

## 实施边界

- 采用确认过的[共同合同](../../10-理论与规划/建议方案/UCN_v6_msg_M6_认证动态类型匹配共同合同.md)。产品配置一个独立控制 Service，每个 Peer 多占一个 Endpoint。控制由 Coordinator 收发，不注册为应用 Channel；不会修改普通 C1、Core Codec 或底层路由协议。
- Codec 校验版本、长度及字段；匹配状态只在已通过现有 Origin/ACL/Replay 的输入后更新，并从本机实际端点和 durable Session 取得当前上下文。指纹为生成的完整 SHA-256；业务 ACL 仍单独决定权限。
- 在 Native 排队之前和认证后端发出／接收／回调之前检查匹配。尚未匹配的发布返回 Access，不保留数据等确认。真实 Driver 尚未受理的请求不接受 CONFIRM；新逻辑重发与底层原 Holder 的物理重试分开计数。旧会话退休时作废匹配，不重新创建发布订阅句柄。
- 生成器输出 C 初始化宏和 Rust 关联常量；产品引用这些值。生成器没有成为 Core/固件运行依赖。[认证匹配配置合同](../../10-理论与规划/建议方案/UCN_v6_msg_M6_认证动态类型匹配共同合同.md)。

## 跨语言回归

测试从两个独立端的空介质状态经实际 JOIN、持久化和 Capability 建立 Session，软件 UART 承载只转发 Driver 产生的原始帧，测试密码 Provider 不绕过实际 Security Owner。

| 用例 | 独立断言 |
| --- | --- |
| 相同类型及确认丢失 | 两个方向首条确认都扣留；重试正文相同、Origin Sequence 新鲜。随后双方正常发布和收到对端 Payload，控制不进入业务回调。 |
| 等长异定义 | 同 Service、Schema ID、Revision、4 B 正文，只更换完整指纹；两向均 REJECT 且后续发布被拒绝。额外注入能被当前 Session 认证的 4 B 业务也不交付。 |
| 后继会话 | 两端完成 generation 2 的耐久 Reauth/Capability，用原句柄重新匹配。将首次保存、未投递的旧业务和旧确认分别在换代后注入；用当前合法认证封装重新包住旧确认正文也不能开门。新匹配建立后再次注入旧业务仍不交付。 |
| 单向 ACL | 控制 Service 双向；只授权 C 业务 Outbound、Rust 业务 Inbound，C→Rust 成功，不要求反向业务 ACL。 |
| MTU 足、正文上限不足 | 双边 MTU 160 B，但实际协商 T32；两端都在启用前拒绝 56 B 匹配控制。 |

带 A1 地址的温度普通 C1 Driver 帧仍为 **49 B = 13 + 4 + 32**，与未启用 M6 的认证 Native 基线相同。M6 独立控制帧为 **101 B = 13 + 56 + 32**；只在建立或续接的有界匹配流程中出现。这两个长度均不含 SLIP/CRC 等承载封装。这里的“零开销”指普通帧增量，不代表没有额外的端点、状态、握手或本地检查。

## 软件复跑

在仓库根目录准备三份 CMake/Ninja 构建目录：`full-debug`（FULL Debug）、`full-release`（FULL Release）、`lite-minsizerel`（LITE MinSizeRel）。均启用 `UCN_BUILD_TESTS`、`UCN_FEATURE_NATIVE`、`UCN_FEATURE_NATIVE_DYNAMIC` 和 `UCN_FEATURE_PERSISTENCE`。用现有跨语言门禁重新构建实际 C peer 并运行包括 M6 在内的全部混合用例：

```powershell
python -B tools/v6/run_native_interop_gate.py --build-root <上述三个目录的父目录> --output <不存在的仓库外证据目录>
```

也可只运行 M6。先构建 C 的 `ucn_native_capability_tests`，设置 `UCN_MIXED_C_PEER` 为该可执行文件的绝对路径，再执行：

```powershell
cargo test --manifest-path rust/Cargo.toml --locked --offline -p ucn-runtime --features native-routed --test bootstrap_runtime mixed_capability::mixed_join::native_test::mixed_msg_m6 -- --ignored
```

预期真实互通测试 4/4；不设置 C peer 只跑 Rust 默认测试不能替代此证据。Nano 不启用 Native Dynamic，仍应通过原有静态 Native 和禁用符号门禁。跨中继证据单列在[跨中继验证报告](UCN_V6S_MSG_M6_跨中继动态类型匹配验证.md)；实机、生产密码 Provider 和真实 Flash 的验收仍独立。

## 本轮结果与自审

- 真实 C↔Rust 软件承载：Full Debug／Full Release／Lite MinSizeRel 各 **18/18**（含 M6 四项），源文件快照在矩阵前后一致。C CTest 三个配置各 **160/160**，Nano MinSizeRel **129/129**。Rust 全功能 workspace **458 通过、0 失败、18 跳过**；上述跨进程矩阵另外执行这 18 项。
- 静态 Native 调用链在 Nano H0／H1 分别 **752／760 B**，门限仍 **768 B**。带 M6 的动态调用链在 Full Debug／Release、Lite MinSizeRel 分别为 **1376／1408／1512 B**，门限仍为 **3072／3072／1536 B**。这些数字不含产品回调栈或硬件水位。
- M1/M2 生成器 **13/13**、固定包 **11/11**、M3/M4 实际交付和 M5 六组离线资源门禁通过；文档、可选模块边界、库符号和栈配置检查通过。
- 复核补住了 Driver 未受理时的早确认、相同业务长度但指纹不同、控制帧能放进 MTU 而业务不能、实际零长度误作“不校验”、错误长度占用业务队列，以及普通通道被误清理的路径。没有增加线上字段、放宽栈门限或绕过原 Security/Driver Owner；不作为外部签字。
