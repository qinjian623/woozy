# 对比原生标准库的公开声明

在仓库根目录用支持 `doc --format json` 的 Woozy 自举编译器运行检查。

```sh
python3 -B tools/stdlib_api.py --compiler "$(command -v woozyc)"
python3 -B tests/tools/test_stdlib_api.py --compiler "$(command -v woozyc)" -v
```

第一条命令将当前 `stdlib/` 与 [tools/stdlib_api.json](../../tools/stdlib_api.json) 对比。无变化时不输出，退出码为 0。每项差异输出一行 `removed`、`changed` 或 `added`，退出码为 1。增加声明也要复查。编译器失败、语法错误、读取遗漏或重名会返回 2。第二条命令运行完整清单对比和小项目测试，适合放进 CI。

## 清单记录什么

[脚本](../../tools/stdlib_api.py) 将 `.wz` 源码复制到临时项目，去除注释，使用编译器生成的 JSON 读取声明。它检查每个文件的解析结果。清单按模块导入路径和名称排序，成员用 `类型.成员` 标识。

- 记录公开函数的参数名、类型、泛型约束、返回类型、`async` 和 `throws`，以及公开常量的声明类型。
- 记录公开结构体及其公开字段、公开枚举及其成员、公开 trait 及其方法。对于本模块的公开 trait，另记录目标为基本类型或本模块公开类型的简单实现头，例如 `impl Hash for string`。
- 签名中的导入别名按声明所在文件还原为导入路径。比如 `import "std/os" as sys` 后的 `sys.Error` 记为 `std/os.Error`。清单中的这一写法用于对比。
- 不记录文件名、行号、注释、声明顺序、私有字段和函数体。模块内移动文件、更改导入别名、调整逗号和括号附近的空格不会引起差异。

第一版在当前原生标准库的 69 个模块、116 个源文件中记录了 2,149 项，包括 26 个实现头。检查只比较声明文本。常量值、字段和枚举成员顺序、跨模块或泛型实现、实现块中的独立方法、二进制布局、运行行为不在检查范围内。它不做完整的类型推导或兼容性判定，仍需编译和运行使用这些接口的程序。

## 更新清单

先检查每项变化及其调用方。确认需要保留变更后生成新文件。`--write` 拒绝覆盖已有文件，`--stdlib` 和 `--baseline` 可分别指定其他源码目录和清单。

```sh
python3 -B tools/stdlib_api.py --write tools/stdlib_api.next.json
diff -u tools/stdlib_api.json tools/stdlib_api.next.json
```

复查差异后再替换清单，重新运行测试。提交时将清单更新与相应的标准库改动一起提交。

```sh
mv tools/stdlib_api.next.json tools/stdlib_api.json
python3 -B tests/tools/test_stdlib_api.py -v
```
