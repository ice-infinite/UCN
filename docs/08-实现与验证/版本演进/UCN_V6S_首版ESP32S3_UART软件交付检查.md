# UCN V6S 首版 ESP32-S3 + UART 软件交付检查

2026-11-25，`v6-simplified-rust`，基线 HEAD
`322125f3ae78ece189696a2f074291685b118fe6` **加当前未提交工作树**。本记录不是 RC
标识，也不是候选发布 manifest。此次不连接、刷写、复位或采集实机，不使用生产身份、密钥或签名。

## 本轮已执行

| 检查 | 实际结果 | 能证明什么 |
|---|---|---|
| C GCC 14.2 Release FULL，Native、Dynamic、Persistence 开启；安装后运行消费者 | 外层 `v6s_install_consumer_gate` 1/1，内层 4/4（Native C/C++、Simplified C/C++）；安装目录只有一个 Native archive `libucn_native.a` | 公开 `UCN::native` 静态示例和 `UCN::simplified` 可独立链接、运行；不是动态后端 SDK 或产品绑定测试。 |
| Rust Xtensa 最小动态相关 Feature 组合 | `ucn-runtime --no-default-features --features native-routed,peer-reauth` 离线锁定检查退出 0 | 目标架构可编译，包括对应 Native、Admission、Capability、Route 和 Reauth 库依赖；没链接产品 ELF，也未运行它。 |
| ESP32-S3 UART 一跳与三节点诊断 Release ELF | 修复前 `--offline --locked` 退出 101；修复后两 ELF 均重新链接，`objdump -f` 确认为 `elf32-xtensa-le` | 现有诊断工程可用锁文件离线重建；一跳运行路径是 C1 + UART 成帧 + Adapter Token，三节点是 C1 + RouteOwner，均不是动态安全 Native 产品。 |
| ESP32-S3 六板 smoke 诊断 Release ELF | 旧锁文件解析退出 101；修复锁后因 RREQ 旧字段编译退出 101；修订测试输入字段后链接退出 0、`elf32-xtensa-le` | 修复现有目标诊断工程的构建；未采集六板或执行板上 smoke。 |
| Rust Route Codec/Owner Host 回归 | `cargo +1.97.1 test --offline --locked -p ucn-routing` 18/18（包含独立 Golden 与负例） | 确认当前 Route Codec 字节契约及 Host Owner 行为，不等价于 UART 三板测量。 |
| 实机证据校验器 | 自测退出 0；旧六板 manifest 常规检查退出 2（`HOLD`），`--expect-incomplete` 退出 0 且 `release_ready=false` | 证明不完整证据的返回语义；不能证明有当前版本的板卡证据。 |

两个独立诊断工程的 Cargo 锁文件仍引用旧本地依赖边：UART 工程的 `ucn-security`、
六板 smoke 工程的 `ucn-security` 和 `ucn-capability` 均漏记 `ucn-digest`。临时副本
由缓存离线解析，新旧差分仅包含这些边和新增本地 `ucn-digest` 条目；两处修订均与
解析结果字节相同；没有变更 crates.io 依赖版本。六板 smoke 的 RREQ 自测用字段改成当前
`minimum_frame_mtu`，仍在正文偏移 `4..6` 以大端写入 `0x1122`，原 `RREQ_GOLDEN`
九字节不变。没有变更驱动、协议或持久化格式。

三个产物均有链接器告警 `has a LOAD segment with RWX permissions`，未压制或据此宣称
产品链接安全。下列是本次
工作树的调试信息 ELF 校验值，不是板上镜像校验值，ELF 文件大小也不能当成 Flash/RAM 预算：

| 诊断 ELF | SHA-256 |
|---|---|
| `ucn-v6s-rust-esp32s3-uart-onehop` | `4176cb81706c33c9a4250378fb56e9cd912454e06a63adba5acf1a9a2671ddfb` |
| `ucn-v6s-rust-routing-three-node` | `9b0526c488fcff1d589d7d653e83ec08eee74d436a937cacba69005d194416f1` |
| `ucn-v6s-rust-esp32s3-smoke` | `f69bdee22fe99d158635c28c28f4539918b9e52f7ef392609ba5dfead522f7c7` |

## 离线复跑

在仓库根目录执行（PowerShell 7.4+，C 构建使用 PATH 上的 MinGW GCC、Ninja）。ESP 段
需本机已有缓存及名为 `esp` 的 Xtensa Rust 工具链；先在
当前 PowerShell 加载已安装 ESP 工具链的环境脚本。本次 ESP Cargo 为
`1.97.0-nightly (c980f4866 2026-06-30)`。每条命令失败即停止，不把局部通过当作总门禁通过。

```powershell
$ErrorActionPreference = "Stop"
$PSNativeCommandUseErrorActionPreference = $true
$ucnInstallBuild = "rust/target/first-edition-readiness-c-gcc"
cmake -S . -B $ucnInstallBuild -G Ninja -DCMAKE_BUILD_TYPE=Release -DUCN_PROFILE=FULL -DUCN_FEATURE_NATIVE=ON -DUCN_FEATURE_NATIVE_DYNAMIC=ON -DUCN_FEATURE_PERSISTENCE=ON -DUCN_BUILD_TESTS=ON
cmake --build $ucnInstallBuild --parallel 6
ctest --test-dir $ucnInstallBuild --output-on-failure -R '^v6s_install_consumer_gate$'

$env:CARGO_NET_OFFLINE = "true"
$env:CARGO_INCREMENTAL = "0"
Push-Location rust
cargo +esp check --offline --locked -Zbuild-std=core -p ucn-runtime --no-default-features --features native-routed,peer-reauth --target xtensa-esp32s3-none-elf
cargo +1.97.1 test --offline --locked -p ucn-routing
Pop-Location
Push-Location hardware/rust/esp32s3-uart-onehop
cargo +esp build --offline --locked --release --bin ucn-v6s-rust-esp32s3-uart-onehop --bin ucn-v6s-rust-routing-three-node
Pop-Location
Push-Location hardware/rust/esp32s3-smoke
cargo +esp build --offline --locked --release
Pop-Location

python tools/v6/test_validate_v6_evidence.py --validator tools/v6/validate_v6_evidence.py
python tools/v6/validate_v6_evidence.py 'docs/08-实现与验证/实机证据/V6/2026-09-15-rust-esp32s3-six-board-smoke/manifest.json' --expect-incomplete
```

Rust 目标 check 和三份诊断 ELF 构建复跑前后，当前 Git 跟踪及未忽略的 151 个 Rust 输入（两个诊断工程与
`rust/` Workspace 的 `src/`、`.cargo/`、Cargo 配置、锁和 `build.rs`）
聚合 SHA-256 一致：
`bfac968706b133b0e5f1a823daeb3a739df5bd395e7b58a36b2f1676e28fba08`。
聚合输入是按路径排序的 `小写文件sha256<两个空格>相对路径<LF>` UTF-8 文本。
此值绑定本次检查观察到的文件，不把 dirty 工作树错误归入 HEAD 的已提交内容。

## 交付缺口

| 范围 | 源码边界 | 仍需交付 |
|---|---|---|
| C 首版 Native 产品装配 | [CMake](../../../CMakeLists.txt) 的 `UCN::native` 只导出公开门面；Session、Routed、JOIN、Capability、Reauth 为私有构建目标。本轮基线的旧 ESP32-S3 C reference（`v6-full-reference:src/v6/reference/esp32s3/ucn_v6_esp32s3.c`）只校验描述符并生成旧 v6 UART link config，不接 [简化版 Native Dynamic Root](../../../src/internal/ucn_native_dynamic.h)。 | 先在仓库内完成 ESP32-S3/UART 的受控产品绑定并构建目标 ELF；应用仍只见公开门面。不要单纯为消除链接错误把私有 Runtime/Owner 头与档案公开安装。 |
| Rust 首版 Native 产品装配 | [UART 诊断 Cargo.toml](../../../hardware/rust/esp32s3-uart-onehop/Cargo.toml) 不依赖 `ucn-runtime`/`ucn-native`；[Native Routed Backend](../../../rust/crates/ucn-runtime/src/native_routed.rs) 需要真实 RoutedNode、受控 I/O 资源、Endpoint 和同一批生命周期义务。 | 独立于诊断包的产品 Cargo 入口及锁文件。连通身份/Bootstrap、Session/Capability、UART Route、Native Pub/Sub、Reauth 恢复，不用探针的手设路由/明文绕过作为默认实现。 |
| UART、持久化与安全适配软件 | [Adapter](../../../rust/crates/ucn-adapter/src/lib.rs) 收发 Token 与 [PersistenceProvider](../../../rust/crates/ucn-persistence/src/provider.rs) continuation 有明确契约；[CryptoProvider](../../../rust/crates/ucn-security/src/crypto.rs)、[IdentityVerifier](../../../rust/crates/ucn-identity/src/model.rs) 明确分离协议和产品信任。 | 非阻塞 UART 驱动及唯一 RX 入口（成帧、背压、完成/取消/退休）；Flash 实现与槽/Witness 掉电协议；真实产品认证/密码 Provider 代码、密钥引用和失败关闭；拒绝 diagnostic fake 接入正式 Profile。先以 Host 故障注入自测，再用目标工具链链接同一个产品装配。 |
| 候选验证与产品运营 | Host Native 互通、安装包、诊断 ELF 与目标静态检查均是独立证据。 | **软件**：按选定的首版 Profile 补齐自动恢复/资源边界矩阵，锁定产品 ELF、镜像与加载段资源报告，审查链接告警。**运营/实机**：实际受控身份、根密钥及密钥注入；UART 多板、Flash 掉电、故障复归、长稳、目标峰值资源和功耗；独立安全评审及签发。 |

首版边界是 ESP32-S3 + UART 的安全接入、路由、Native Pub/Sub 和故障恢复，不等于
全部 [IMPL-09 / RUST-SW](../../00-项目管理/00-任务表.md) 已完成。其他 Transport/RPC/Time、
Group、Cluster 和完整组合互操作的软件工作仍按原任务归档；不得因未纳入此轮验证而标为
完成或已获准永久排除。当前没有同一份候选产品 ELF 配套的生产、独立评审及实机证据，
生产放行仍为 **HOLD**。

## 后续：共同 UART 载体与 ESP32-S3 端口链接

[C/Rust UART 端口](../../../hardware/c/esp32s3-native-uart/README.md)已增加同一固定容量载体：SLIP
定界/转义及 CRC16 检错，解码后字节仍由原 Adapter 和 Security Owner 消费。Host 混合门禁现在真实
跨进程传递载体；Full Debug、Full Release、Lite MinSizeRel 各 `14/14`。它验证 JOIN、Capability、路由、
原句柄交付与恢复，不模拟寄存器或证明物理收发。新增真实 Adapter Token 测试覆盖背压、取消不确定、
分段进度、精确退休和 CRC 正确但超实际 MTU 后仍可处理下一帧。独立复核修正了从 FIFO **写入**
错误起算的假完成窗口，以及 RX 故障后仍可能启动零进度 TX的问题；原调用链栈门限不改。

| 目标链接探针 | `PT_LOAD` 文件字节 | 带写标志的 `PT_LOAD` 声明内存字节（未扣保留空洞） | RWX 段 | ELF SHA-256 |
| --- | ---: | ---: | ---: | --- |
| C ESP-IDF 5.5.4，`ucn_esp32s3_uart_port_link_check` | 235901 | 482120 | 1 | `4247e7d609acd0e31580c24d2ae4cf317c43daaf6ea447887fc3a1eea5a47a46` |
| Rust ESP HAL 1.2.1，`uart-port-link-check` | 80795 | 411951 | 1 | `1a821856fbb2b7241781ddcb41a9d1bdd3549d1ca8366ec4cd86b4a669da810d` |

通过符号表核对：C 保留启动、pump、submit/cancel；Rust 保留具体化的 pump 和 Driver
submit/cancel/定向 submit，不能用零大小函数项冒充链接。C Xtensa GCC 的 pump 单栈帧为 `112 B`，
其 TX 子函数 `80 B`，不是最坏总调用链或板上栈水位。两份探针都不配置/启动业务 UART，不含量产启动、
Flash 或身份材料。文件字节不是完整镜像空间，带写标志的段长不是实际 RAM 用量，不应直接比较两种
语言的产品资源。`tools/v6/check_uart_image_resources.py` 在演练预算 `1048576/327680` 下均返回 `2`：
RWX 未获解释，而且声明段内存总量超过演练界线。没有改链接权限、放宽门禁或写入实机。

首版软件仍缺三项闭环：产品启动与配置把 UART、身份、Flash/Witness 和 Native Root 接成同一镜像；
真实物理重开时围栏并退役旧 FIFO 后再绑定；以完整产品镜像复查目标段布局、静态资源和掉电故障入口。
不把测试身份、内存 Fake、端口探针或 Host 恢复替代这些软件工作。状态仍为 **HOLD**。

## 后续：启动恢复到首次 JOIN 的门禁

[C 私有启动入口](../../../hardware/c/esp32s3-native-uart/ucn_product_boot.c) 与
[Rust 启动门禁](../../../rust/crates/ucn-runtime/src/product_boot.rs) 都只负责放行 Bootstrap，
不会发布路由、Session、Capability 或 Native 服务。启动 Coordinator 使用实际 Foundation
Owner 检查 Runtime/Owner、配置的精确域与 schema、READY 且无未完成事务；失败保持 UART
的协议 RX 关闭。恢复成功的空 Device Binding/Session 允许首次入网，不表示已有授权。

- C 核对预置的 Authority **地址绑定**，比较恢复记录代际、Witness、事务号及绑定到域的
  摘要；JOIN Owner 另复查产品给出的当前 Authority 证明和有效期。启动目标仍为仓库私有；
  未向已安装 SDK 导出新的 C 接口。
- Rust 的 Authority 端核对同一个 Foundation 消费者作用域和 Authority Epoch 恢复正文，
  再比较有效的 Identity Owner Authority 与配置 Realm。Device 端允许 Authority 域处于
  已恢复的空状态，后续 JOIN 仍须认证；未打开、围栏或 MTU 不足的配置 Link 不会启用 RX。
- 混合 Host 夹具在真实 JOIN 前调用相应门禁，使用测试身份和内存 Provider。它不证明重新上电
  后可以从板载材料独立重新激活 Authority。当前 Xtensa 检查编译的是 C 私有启动 archive 和
  Rust 运行库，不是包含完整启动路径的产品 ELF；C 单栈帧也不是整条链的栈水位。

GCC Full Debug、Full Release、Lite MinSizeRel 各通过 `157/157` 项；
Nano Debug `127/127`、Nano Feature-OFF MinSizeRel `70/70`。三个 Full/Lite 的混合互通
各 `14/14`。Rust Debug/Release 各 `452` 项，严格 Clippy 与格式检查通过。Lite 动态
Native 原验证路径 `1528/1536 B`，门限不变；另测的 ESP32-S3
Lite Xtensa GCC 启动入口/Authority 核对/域查询单栈帧分别为 `144/224/64 B`，未将产品
密码或 Flash Provider 的栈计入。

下一项先做板载持久化适配的设备映射及离线故障注入：每个域的双槽、独立 Witness、
标记发布、重读和失效模式都要从实际介质合同获得。绝不把一次 Flash 写调用默认视为掉电原子。
硬件身份/密码、完整镜像、物理重开和实机签字的状态不变，普通数据头新增 `0 B`。
