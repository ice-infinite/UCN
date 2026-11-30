# UCN v6 源码参考

当前可机械核对的入口：

- [公共函数签名索引](../源码阅读指南/06-公共函数签名索引.md)
- [调用关系入口](../calltree/README.md)
- [简化版公共入口](../../include/ucn/ucn_simplified.h)与[配置](../../include/ucn/ucn_config.h)
- [简化版基础运行时](../../src/runtime/ucn_node.c)
- [简化版编译清单合同测试](../../tests/simplified/test_manifest_contract.c)

旧 `include/ucn/v6/`、`src/v6/`、`tests/v6/` 位于 `v6-full-reference`，仅供历史对照。

旧 v5 生成表和架构图已移入 `docs/archive/v5-user-facing-20260905/reference/`。当前语义先看
[官方文档](../official/README.md)，精确签名和条件编译以公共头为最终依据。
