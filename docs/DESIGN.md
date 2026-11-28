# Glance 设计文档

> 一个以“看代码”为主、兼顾轻度编辑的轻量级桌面编辑器。目标：启动快、内存小、操作顺手，覆盖 VSCode 日常最常用的 80% 场景。

## 1. 目标与非目标

**目标**

| 能力 | 说明 |
| --- | --- |
| 代码浏览 / 编辑 | 语法高亮（100+ 语言）、代码折叠、括号匹配、多光标、查找替换、跳转行、大纲（符号） |
| 文档 | Markdown 实时预览（同步滚动、代码块高亮），纯文本、日志、JSON 等 |
| HTML 预览 | 真实浏览器渲染，支持相对路径的 CSS/JS/图片，保存即刷新 |
| Git | 分支、变更列表、暂存/取消暂存/丢弃、提交、并排 Diff、提交历史 |
| 终端 | 内置真终端（ConPTY），多标签，PowerShell / cmd / Git Bash |
| 体验 | 命令面板、快速打开文件、全局搜索、键位贴近 VSCode、深浅色主题、会话恢复 |

**非目标（至少 v1 不做）**：插件市场、调试器、远程开发、完整 LSP 智能提示（v2 再按需接入）。

## 2. 技术选型

选择 **Tauri 2 + CodeMirror 6 + xterm.js**，前端不用框架（原生 TypeScript）。

| 方案 | 空载内存 | 安装包 | HTML 预览 | 终端 | 结论 |
| --- | --- | --- | --- | --- | --- |
| Electron + Monaco | 200–400 MB | ~100 MB | 原生 | xterm+node-pty | 太重 |
| 纯原生 (egui / Qt) | 30–60 MB | 小 | 需再嵌一个浏览器 | 要自己写终端模拟器 | 开发量巨大 |
| **Tauri 2 (WebView2)** | **60–120 MB** | **~8 MB** | 原生 | xterm.js + portable-pty | **平衡最好** |

借用的开源组件：

- **CodeMirror 6**：编辑器核心。按需加载、虚拟渲染（百万行也流畅），比 Monaco 小一个数量级。
- **Lezer**（CodeMirror 自带的增量解析器）：语法高亮、折叠、大纲都基于真实语法树，不是正则。
- **@codemirror/language-data**：100+ 语言的懒加载描述，打开某种文件时才下载对应解析器。
- **@codemirror/merge**：并排 Diff 视图。
- **xterm.js**（VSCode 同款终端前端）+ **portable-pty**（WezTerm 的 PTY 库，Windows 下走 ConPTY）。
- **ignore / grep-searcher**（ripgrep 的核心库）：文件遍历（遵守 .gitignore）与全局搜索，和 VSCode 搜索同源。
- **encoding_rs + chardetng**（Firefox 的编码库）：自动识别 UTF-8 / UTF-16 / GBK 等编码。
- **notify**：文件系统监听，外部修改（git checkout 等）自动刷新。
- **markdown-it + DOMPurify**：Markdown 渲染与消毒。
- **Git**：直接调用系统 `git` 命令（porcelain 输出），天然复用用户的凭据、hooks、配置，不引入 libgit2。

## 3. 架构

```
┌────────────────────────── WebView2 (前端, TypeScript) ──────────────────────────┐
│ ActivityBar │ SideBar(Explorer/Search/Git/Outline) │ EditorArea(Tabs + Split)    │
│             │                                      │  ├ CodeEditor (CM6)          │
│             │                                      │  ├ DiffEditor (CM6 merge)    │
│             │                                      │  ├ MarkdownPreview           │
│             │                                      │  └ HtmlPreview (iframe)      │
│             │                                      │ Panel: Terminal (xterm.js)   │
│ StatusBar  ·  CommandPalette / QuickOpen (overlay)                               │
└───────────────────────────────▲─────────────────────────▲───────────────────────┘
                     invoke (JSON IPC)            events (fs-change / pty-output)
┌───────────────────────────────┴─────────────────────────┴───────────────────────┐
│ Rust 后端 (Tauri)                                                                │
│  fs.rs      目录列举、读写文件（编码识别）、文件监听                              │
│  search.rs  快速打开文件索引、全局搜索（ripgrep 库）                              │
│  git.rs     status / diff 原文 / stage / commit / log / branch                   │
│  pty.rs     多终端会话（ConPTY），输出批量推送                                    │
│  preview    自定义协议 preview:// 映射本地文件，供 HTML 预览加载相对资源          │
└─────────────────────────────────────────────────────────────────────────────────┘
```

### 前端模块

| 文件 | 职责 |
| --- | --- |
| `src/main.ts` | 启动、布局、全局快捷键、会话恢复 |
| `src/core/bus.ts` | 极简事件总线 |
| `src/core/commands.ts` | 命令注册表（命令面板、快捷键共用） |
| `src/core/workspace.ts` | 当前工作区、最近打开 |
| `src/editor/editors.ts` | 标签页管理、打开/保存/关闭、脏状态 |
| `src/editor/codeEditor.ts` | CodeMirror 配置、语言懒加载、主题 |
| `src/editor/diffEditor.ts` | Git Diff |
| `src/preview/markdown.ts` / `html.ts` | 预览 |
| `src/views/explorer.ts` | 文件树（懒加载） |
| `src/views/search.ts` | 全局搜索 |
| `src/views/git.ts` | 源代码管理面板 |
| `src/views/outline.ts` | 基于语法树的大纲 |
| `src/views/terminal.ts` | 终端面板 |
| `src/views/palette.ts` | 命令面板 / 快速打开 / 跳转行 |

## 4. 性能与内存策略

1. **不用框架**：DOM 直接操作，首屏 JS < 300 KB（gzip 后更小），语言解析器全部懒加载。
2. **文件树懒加载**：只列展开的目录；默认隐藏 `.git`，`node_modules` 等可展开但不预扫。
3. **非活动标签不保留视图**：只保存 `EditorState`（文本 + 撤销历史 + 选区），切回时复用；DOM 只有一个编辑器实例。
4. **大文件**：> 5 MB 关闭部分扩展（折叠、括号高亮），> 50 MB 只读打开；二进制文件给出提示而不是硬读。
5. **终端输出节流**：Rust 侧把 PTY 输出按 ~8ms 聚合后再推送，避免 IPC 风暴。
6. **搜索在 Rust 端**：使用 ripgrep 库并限制结果条数，前端只渲染可见结果。
7. **WebView2 调优**：关闭不需要的浏览器特性，单窗口。

## 5. 快捷键（与 VSCode 保持一致）

| 键 | 功能 |
| --- | --- |
| Ctrl+P | 快速打开文件 |
| Ctrl+Shift+P / F1 | 命令面板 |
| Ctrl+Shift+F | 全局搜索 |
| Ctrl+Shift+E / G | 资源管理器 / 源代码管理 |
| Ctrl+` | 切换终端 |
| Ctrl+S / Ctrl+W | 保存 / 关闭标签 |
| Ctrl+Tab | 切换标签 |
| Ctrl+G | 跳转到行 |
| Ctrl+Shift+V / Ctrl+K V | Markdown/HTML 预览（当前 / 侧边） |
| Ctrl+B | 切换侧边栏 |
| Ctrl+Shift+O | 大纲 / 跳转符号 |
| Ctrl+F / Ctrl+H | 查找 / 替换 |

## 6. 路线图

- **v0.1（当前）**：上面的全部基础能力。
- **v0.2**：LSP 客户端（按语言可选启用，rust-analyzer / tsserver / pyright…）、Mermaid、图片查看、设置界面。
- **v0.3**：多窗口、Git blame / 图形历史、终端拆分。
