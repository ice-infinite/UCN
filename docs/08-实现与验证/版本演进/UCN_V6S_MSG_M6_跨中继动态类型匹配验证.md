# UCN .msg M6：跨中继动态类型匹配

2026-11-29。本文记录上一轮基线 `v6-simplified-rust@811267a` 加当时工作树的证据：Host 双向转发、换路及后继隔离已通过，尚未覆盖原位交接。后续的同 Root 证据见[独立 Origin 原位热续接](UCN_V6S_MSG_M6_独立Origin原位热续接.md)。沿用 [M6 共用合同](../../10-理论与规划/建议方案/UCN_v6_msg_M6_认证动态类型匹配共同合同.md)和[原有直连续接](UCN_V6S_MSG_M6_动态类型匹配与续接验证.md)。没有操作开发板。

## 1. 端到端协商，普通逐跳转发

C 节点 A 与 Rust 节点 C 各持有对端的独立 Origin Session；A-B、B-C、A-D、D-B 各持有本跳的 H1 上下文。C 测试进程中的 B/D 是不同的实际 Route、Security、Adapter Owner；两者只配置 Hop 转发，不安装业务或类型控制 Endpoint，不持有 A↔C Origin 上下文。Rust 测试进程从 C0 寻路获得动态路由；C 存在静态 Route 时使用既有 Route Owner 解析。用例只替换承载和密码 Provider，没有伪造 Native 交付或手工赋值认证结果。

匹配只绑定本机两个认证 Endpoint 和独立 Origin，不把当前下一跳写进匹配状态。路径上仍按原 ACL、MTU、Hop 认证／重放检查。**中继不解析指纹**不等于 O1 保密；O1 正文仍可见。跨语言用的是 O1/H1，不能代替生产 O2 Provider 的验收。

## 2. 对抗与通过条件

| 软件用例 | 验收 |
| --- | --- |
| 异语言双向匹配及换路 | A↔B↔C 先各交付一次；再把 C 端 Route Owner 原路径撤下，经 A↔D↔B↔C 连同反向，一对原发布／订阅句柄再各交付一次。D 只转发两条业务帧，控制计数不增加；A→C 到达跳限从 7 变为 6，Origin Sequence 连续向前。Rust 末段仍连接 B，不据此宣称 Rust 端自己换物理口。 |
| 指纹错配 | Service、Schema、Revision 和 4 B 长度相同，只改 32 B 指纹。收到经中继返回的 REJECT；双向发布拒绝，业务 Driver 帧和交付均为 0。 |
| 旧 Origin 和迟到确认 | 先保存上一代正常业务和确认，再启动已装配后继会话的端点。Rust 通过真实测试介质写入前驱／后继，再按后继装配 Root；C 使用 Security 测试耐久证明装配后继。待真实新请求已到 Driver，先经 C 中继注入保留旧 Origin 封装并打新 Hop Tag；再注入当前 Origin 认证、事务号和描述正确但声明旧代际的确认。真实后继确认被暂扣；旧业务不交付、发布门不打开。只在放回有效后继确认后双向收发。 |
| 容量 | C 初始缓存路径 MTU 100 B，不够 101 B 的控制。先不发送控制，走既有有界 C0 发现；有合格路径才建立匹配。Rust 共用控制 Endpoint 的 4 B/64 B 两个关系按各自持有者算预算，不让后者把前者的路径要求从 101 B 提到 109 B。 |

线上长度包含每一段已有的升降 Hop 处理和 Tag，不含承载：A1 温度业务仍 **49 B = 13 + 4 + 32**；私有匹配控制帧 **101 B = 13 + 56 + 32**。普通业务和协议头新增均为 **0 B**，不引入逐样本控制帧。

## 3. 复跑

共用回归脚本 [run_native_interop_gate.py](../../../tools/v6/run_native_interop_gate.py) 分别运行直连 UART 软件封装组和中继字节管道组。准备 `full-debug`、`full-release`、`lite-minsizerel` 三组 CMake/Ninja 构建（启用测试、Native、Native Dynamic、Persistence），在仓库根运行：

```powershell
python -B tools/v6/run_native_interop_gate.py --build-root <三组目录的父路径> --output <不存在的仓库外目录>
```

只跑跨中继组：

```powershell
cmake --build <Full或Lite构建目录> --target ucn_native_match_tests
$env:UCN_MIXED_C_MESH = '<该目录中 ucn_native_match_tests.exe 的绝对路径>'
cargo test --manifest-path rust/Cargo.toml --offline --locked -p ucn-runtime --features native-routed --test bootstrap_runtime mixed_msg_m6_relay -- --ignored
```

## 4. 验证与剩余工作

- C Full Debug、Full Release、Lite MinSizeRel 各 **160/160**，Nano MinSizeRel **129/129**。三个有动态模块的配置分别执行跨语言直连 **18/18**、中继 **4/4**，固定源码与 C 二进制摘要。Rust 全功能 workspace **461 通过、0 失败、22 跳过**；22 项跨进程用例来自上述专用矩阵，不以默认跳过充数。受影响包通过 Clippy `-D warnings` 与格式检查。
- 原栈门限未放宽：动态 Native 最大调用链 Full Debug／Full Release／Lite 分别 **1376／1408／1512 B**，门限 **3072／3072／1536 B**；Nano 静态 H0/H1 **752／760 B**，门限 **768 B**。这些不是 RTOS 水位。
- M1/M2 生成器 **13/13**、M4 打包 **11/11**、M5 资源自检 **8/8**；M3/M4 实际 15 B 普通帧对照与 M5 六组 Cortex-M4 离线构建复跑通过。
- 逐项自审及独立代码复核发现 C 窄路径不重新发现、Rust 共用控制 Service 误用最大业务预算，均已整改，并补 Rust 父期限只能缩短的检查；C 与 Rust 都在缺少 Native 退休存储时拒绝启动受类型门控的 Root。本文的后继已装配用例不作为原 Root 排空及热续接证据；那一项由后续专项用例验证。
- 其他非验收范围：跨中继自主 Reauth 信令、实机、生产密码 Provider、真实 Flash 掉电、所有拓扑／承载。不提交、不推送。
