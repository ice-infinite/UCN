# ESP32-S3 Native 首版 UART 端口

这里是首版产品可复用的 **UART 载体及驱动**，不是带量产身份、Flash Provider 和应用的可发布固件。
对应的 Rust 端口在 [`hardware/rust/esp32s3-native-uart`](../../rust/esp32s3-native-uart)。

## 两端共同边界

- 加码前的 UCN 帧完整保留，`1..160 B`。UART 字节流在起止 `C0` 之间携带该帧及大端
  CRC-16/CCITT-FALSE（初值 `FFFF`、多项式 `1021`、不反射、无输出 XOR）。内部 `C0 → DB DC`、
  `DB → DB DD`。CRC 只检错，不认证设备；**普通 UCN 头增量 0 B**，UART 自身的载体有额外字节。
- 原帧 `61 C0 DB 01` 的独立 Golden 是 `C0 61 DB DC DB DD 01 54 AD C0`。
  最坏载体固定容量 `326 B`。无完整闭合、转义非法、超长或 CRC 错误均不向 Adapter 发布半帧。
- 发送副本固定一槽，不调用阻塞等待；一次 pump 最多读、写各 `32 B`。提交、FIFO 进度、真实物理终态、
  Adapter 消费确认分别处理。ESP32-S3 的 10 µs settle 从**首次观察 FIFO 为空**开始，之后还要复查
  FIFO 和移位器；超时、只见 FIFO 有空间或从最后写入计时都不证明完成。
- 已写入 FIFO 的发送不能被当成取消成功。RX 物理故障关闭新提交、丢弃未完成的 RX；首次故障不再启动
  零进度 TX，已实际开始的旧 TX 能正常完成时仍发布精确终态。若 TX 本身无法证明终态，保留义务并围栏。
- C 由产品配置专用的二进制透明 `8N1` UART1/2（不能与 IDF 缓冲驱动、DMA、别的 ISR 争用）；
  Rust 用类型约束持有独占的 ESP HAL UART1，只允许产品传入引脚和速率。旧泵的物理输入固定属于旧
  Link 实例，不能靠替换句柄把旧 FIFO 字节改标为新实例。**这里不负责**硬件复位、排空旧 FIFO/shifter
  再装配新泵的完整恢复事务；已验证的 Native Root 重开合同不等于物理恢复已接好。

## 离线复跑

C 在已准备的 ESP-IDF 5.5 工具链中执行 `idf.py -B <仓库外构建目录> -D IDF_TARGET=esp32s3 -D
SDKCONFIG=<构建目录>/sdkconfig build`。Rust 在对应目录用已安装的 ESP 工具链执行
`cargo +esp build --offline --locked --release -Zbuild-std=core --target xtensa-esp32s3-none-elf --bin uart-port-link-check`。
二者都只是目标链接检查，入口不配置或启用 UART；不运行、不烧录。Host 回归入口是
`tools/v6/run_native_interop_gate.py`；它在独立 C/Rust 进程间传递 UART 载体，不执行实际 MMIO pump。
`tools/v6/check_uart_image_resources.py` 只统计已链接 ELF 的段，预算需显式传入，不能据此签字量产。
