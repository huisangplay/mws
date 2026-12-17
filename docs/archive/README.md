# docs/archive

历史文档归档。**这里的内容不是当前行为的可靠描述** —— 只在需要追溯
「某个设计当初为什么这么定」时参考。

| 文件 | 内容 | 为什么归档 |
|---|---|---|
| `asan_ubsan_status.md` | ASan / UBSan 在本平台（Windows + MinGW 预编译第三方库）的可用性，以及编译器能力互斥的原因 | 结论仍然成立，但它是 2026-12-07 的实测快照；工具链升级后需要重新验证 |

## 已删除的过程快照

以下文档已从仓库移除。它们是历次审计/优化的过程记录，内容已全部落地
到代码里，且文中引用的行号随着代码演进早已失效（例如文中说
`mws_json.hpp:963` 有边界守卫，现在那一行是完全不同的代码）：

- `audit_redundancy_bug_consistency.md` —— 冗余 / Bug / 不一致项审计
- `cpp26_modernization_analysis.md` —— C++26 现代化分析（第一轮）
- `cpp26_modernization_round2.md` —— C++26 现代化（第二轮）
- `modernization_round4.md` —— 现代化复核（第四轮）
- `optimization_round2.md` —— 优化清单（第二轮）
- `optimization_round3.md` —— 优化清单（第三轮）

需要回溯时可以用 `git log --diff-filter=D -- "docs/*.md"` 找回。

## 当前的权威文档

- `README.md` —— API 与用法（由 `tools/check_docs.ps1` 自动校验示例可编译）
- `GAPS.md` —— 与同类库的功能缺口对比
- `COMPARISON_httplib.md` —— 与 cpp-httplib 的逐项对比
