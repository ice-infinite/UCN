# UniLink / UCN v6

**UniLink** 是协议品牌名，**UCN（Unified Communication Network）** 是代码与架构名称。当前
`v6-simplified-rust` 是维护分支，只构建、安装 v6 简化版的 C 实现，并维护同协议的 Rust 实现。
简化前的完整 V6 只在 `v6-full-reference` 供对照；原始快照仍可通过
`v6-full-before-simplification-20260912` 找到。v5 的最后实验快照位于 `v5-final-experimental`。

UCN v6 是面向 MCU 的 C99 有界通信协议实现。它把身份、Wire、安全、消息语义、路由、QoS、
可靠传输和物理接口分层；Realtime 与 Cluster 是互不依赖的可选模块。运行时不用堆分配，
Nano/Lite/Full 只改变容量和可发送上限，不改变解析同一 v6 Wire 的能力。

## 从原生接口开始

面向MCU业务的接口从[可运行原生示例](examples/native/README.md)开始：保留最小`ucn_send`，
默认不构建的`UCN::native`提供静态发布订阅，C++/Rust提供typed薄外观。示例三节点真实软件
回环，16 B健康正文+11 B普通头，头新增0 B；没有操作真实硬件。

安装包中的静态后端仅用于显式可信的网络；不可用的认证、加密、可靠和 RPC 要求会拒绝，不静默降级。
C Lite/Full 与 Rust 的认证后端已在仓库 Host 测试中接通动态入网、Capability、原句柄续接；
C 动态装配目前是仓库内私有入口，不是可安装的动态 SDK。按[跨语言软件门禁](docs/00-项目管理/13-C-Rust动态接入软件互通实施计划.md)
复跑互通，按[首版交付检查](docs/08-实现与验证/版本演进/UCN_V6S_首版ESP32S3_UART软件交付检查.md)核对目标端边界。

## 仓库中的协议模块

以下包括模型和独立 Owner，不表示它们全部已接入公开 Native API 或目标固件。

- 简化版 Wire：A0～A3 地址宽度、C0 控制和 C1 数据；C2～C5 另有格式合同与不同程度的实现，不能视为均已接通；
- Device Principal、Realm Address Binding Generation、Bootstrap 与 Peer Reauth；
- Q0～Q3、Delivery Guarantee、Interaction Role、64-bit Operation ID 与 durable Journal；
- 认证 Capability、Path Frame MTU 与精确 Payload Budget；
- Binding-aware RouteSet、原子 Candidate 激活、多路径和动态 Metric；
- 有界 QoS、公平调度、每源/每流配额与不可提权的 Hop Budget；
- 32 B～8 KiB Message Class、Selective Repeat、SACK、Credit 和多 Path Pipeline；
- 可选 Realtime：时间域、uncertainty、Deadline 双门禁；
- 可选 Cluster：单一 Target FSM、Joint Config、Backup、Takeover、Handover、Recovery、Rekey；
- Event→Ring→Protocol Owner Adapter，以及 UART、ESP-NOW/Wi-Fi、CAN、USB、FreeRTOS 和
  ESP32-S3 参考绑定。

## 快速构建

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug `
  -DUCN_BUILD_TESTS=ON -DUCN_PROFILE=FULL
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

裁剪示例：

```powershell
cmake -S . -B build-nano -G Ninja `
  -DUCN_PROFILE=NANO `
  -DUCN_FEATURE_REALTIME=OFF `
  -DUCN_FEATURE_CLUSTER=OFF `
  -DUCN_FEATURE_ADAPTER=OFF
cmake --build build-nano --parallel
```

安装并在外部工程消费。若此前构建或安装过完整 V6，请使用全新的构建目录和安装前缀；
CMake 不会自动清除旧头文件和库。

```powershell
cmake --install build --prefix install
# 外部工程：find_package(UCN 6 CONFIG REQUIRED)
#            target_link_libraries(app PRIVATE UCN::simplified)
# 静态发布订阅：配置 -DUCN_FEATURE_NATIVE=ON，消费者链接 UCN::native
```

公共入口为 `#include <ucn/ucn.h>` 或 `#include <ucn/ucn_simplified.h>`，两者都只包含简化版 API。
安装包提供 `UCN::simplified`，按配置另提供 `UCN::native` 和 `UCN::persistence`；不再导出旧 `UCN::ucn`。

## Profile 与 Feature

| Profile | 定位 | 最大可发送 Message Class | 说明 |
|---|---|---:|---|
| Nano | 极低资源端点/简单中继 | 256 B | 表项最少，仍解析 A0～A3 和所有 v6 合法帧 |
| Lite | 常规 MCU 节点 | 2 KiB | 中等 Route、QoS、Transfer 与邻居容量 |
| Full | 网关、簇头、高容量节点 | 8 KiB | 完整默认容量，不代表必须同时实例化全部 Owner |

Realtime、Group、Cluster 通过 CMake Feature 开关选择独立的简化版模块，不通过
`<ucn/ucn.h>` 暴露私有 Owner API。Adapter 是简化版基础收发的一部分；`UCN_FEATURE_ADAPTER`
控制的是组合模型中的该能力，不用于从基础收发库移除 Adapter。

## 重要成熟度边界

当前有可运行的 Host 路径和 ESP32-S3 诊断固件；首版完整动态安全 Native 固件和发布面尚未收口，不是 UCN 1.0 RC：

- ESP32-S3、多 Bearer、CAN/CAN-FD、USB、ISR/DMA、真实 Flash 掉电尚需同一候选提交实测；
- Realtime 的硬件 timestamp、asymmetry 与 uncertainty 上界尚需测量；
- P99/P999 延迟、吞吐、CPU、RAM/栈、功耗和 24 小时长稳尚未形成 v6 发布证据；
- MSVC 已完成当前软件矩阵；可运行的 TSan 环境仍需补验；
- 安全 API 和状态机不等于已内置生产密钥系统或经过密码学产品认证。

因此仓库当前状态是 **v6 单一协议开发基线 / 软件自审中**。不得把测试绿色等同于硬件、
掉电、安全或发布放行。

## 文档入口

- [官方文档](docs/official/README.md)
- [用户手册](docs/用户手册/README.md)
- [源码阅读指南](docs/源码阅读指南/README.md)
- [任务表](docs/00-项目管理/00-任务表.md)
- [项目操作记录](docs/00-项目管理/01-项目操作记录.md)
- [V6 架构 RFC](docs/10-理论与规划/建议方案/UCN_v6_最终协议架构与破坏性重构_RFC.md)
- [V6-14 验证报告](docs/08-实现与验证/版本演进/UCN_V6_14_全量验证与资源门禁报告.md)
- [V6-15 单一发布面与多轮自审](docs/08-实现与验证/版本演进/UCN_V6_15_单一协议发布面与多轮自审报告.md)
- [V6X-A01～A11 外审整改与跨模块自审](docs/08-实现与验证/版本演进/UCN_V6_外审V6X_A01_A11整改与跨模块自审报告.md)

源码以 `include/ucn/`、`src/` 和 `rust/crates/` 为当前事实；旧文档只用于解释历史决策。
