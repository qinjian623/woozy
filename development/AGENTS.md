# 实现 agent 工作说明

本文件适用于 Woozy 编译器开发。仓库主开发线已切换为 Wz 自举编译器（`selfhost/`）、标准库（`stdlib/`）和原生运行时（`runtime/`）；支持范围以当前源码、语言文档及实际检查结果为准，阶段文档保留当时的状态。

## 编译器主线与 C++ 冻结边界（Stage-0 策略）

- **唯一主开发线**：`selfhost/`、`stdlib/`、`runtime/`、`contracts/`、`tests/`、`tools/`、`docs/`。
- **冻结目录（只读参考）**：`src/` 与 `include/` 中的 C++ 编译器已冻结（状态见 `contracts/stage0.lock.json`）。**禁止**在 `src/` 或 `include/` 中新增语言特性、`SystemOperation`、`AstKind`/`TypeKind`、诊断或后端优化；仅在阻断过渡构建或历史审计时做最小修复。
- **单一真源**：`selfhost/src/wzcc/system/system.wz`、`selfhost/src/wzcc/system/access.wz`、`selfhost/src/wzcc/model/model.wz`、`selfhost/src/wzcc/model/types.wz` 及 `contracts/diagnostic_codes.json` 为权威定义，由 `tools/validate_package.py` 校验内部一致性，不再要求回写 C++ 头文件。
- **Stage-0 种子与日常验证**：使用 `contracts/stage0.lock.json` 钉死的自举发布版（`tools/fetch_stage0.py` 或 `WOOZY_STAGE0`）编译 `selfhost/lang.toml`；CMake 运行时与端到端测试优先使用 `-DLANG_BUILD_CPP_COMPILER=OFF -DLANG_WOOZY_COMPILER=<selfhost-woozyc>`。

## 开始任务

1. 阅读 `development/DEVELOPMENT.md`、`docs/SEMANTICS.md`、`contracts/tasks.json`。
2. 领取一个依赖已满足的任务 ID，确认允许修改的目录和共享契约版本。
3. 阅读任务关联文档和基线样例；先写出准备支持和明确拒绝的能力。
4. 用实际提交、构建日志或测试结果确认依赖完成，不能只依据其他 agent 的一句“已完成”。

## 实现约束

- 按现有语言规则实现。不要新增关键字、改用逐调用 `?`、自动擦除错误或把未知类型变成 `Any`。
- 前端不依赖 LLVM，不导入或执行 Python 依赖；LSP 与 CLI 共享前端。
- 使用统一 SourceSpan、TypeId、SymbolId 和诊断结构；共享接口仅有一个定义。
- `Result` 数据、源语言 `throws`、编译器自身错误返回是三个不同机制。
- 后端不支持某能力时发出明确诊断。不能静默切换后端，不能把执行 Python 说成原生编译。
- 不给未知别名添加 `noalias`，不默认启用 fast-math，不把回绕整数标成 `nsw/nuw`。
- 不改历史基线来迎合新实现；若发现基线缺陷，给出独立案例和修订记录。
- 常规实现、局部修复和验证按任务自主完成。规范矛盾影响多个模块时，记录最小问题并由集成负责人统一契约，不让多个 agent 各自选一种语义。

## 并行工作

主实现角色和备份角色写在 `contracts/tasks.json`。角色不绑定某个模型或运行实例；备份接手必须读取最后一次交接，继续使用同一任务与分支。

共享类型、清单与 schema 由 integrator 协调；后端 agent 不在自己的目录重新定义一套 AST/HIR。任务依赖未满足时可以编写基于已发布契约的测试和局部实现，不能用临时 mock 冒充集成完成。

如果外部环境提供 agent bridge，使用它传递下列任务和结果结构；本包不假设 bridge 的 API 名字，不另造通信协议。一次领取由调度方确认 owner，避免主备同时改同一目录。

## 完成报告

```text
任务：Txx
契约版本：compiler-dev/1
变更：文件与关键行为
已支持：具体功能
拒绝或未支持：具体功能及诊断
验证：命令、环境、实际结果、失败/未执行项
接口变化：无，或列出共同更新的契约
依赖交接：给下一个角色的输入与路径
剩余问题：具体复现、原因判断和下一步
```

测试结果按验收规范区分 `passed`、`failed`、`skipped`、`not_run`、`unsupported`；任务状态使用 `planned`、`in_progress`、`blocked`、`done`。缺环境的测试记录为 not_run 并写明原因，所依赖的任务可以标记 blocked。提交可编译代码、通过相关测试和符合验收表后才能把任务标记为完成；文档写好或代码生成了均不能替代运行证据。
