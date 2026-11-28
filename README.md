# Glance

轻量级代码阅读 / 编辑器，体验对齐 VSCode 的常用部分：语法高亮、Markdown / HTML 预览、Git、集成终端。

- 技术栈：Tauri 2（Rust + 系统 WebView2）· CodeMirror 6 · xterm.js · ripgrep 核心库
- 设计文档：[docs/DESIGN.md](docs/DESIGN.md)

## 功能

| 模块 | 能力 |
| --- | --- |
| 编辑器 | 100+ 语言高亮（懒加载）、折叠、多光标、查找替换、括号匹配、自动缩进检测、编码识别（UTF-8/UTF-16/GBK…）、CRLF/LF、外部修改自动刷新、大文件降级 |
| 工作台 | 文件树、标签页（预览标签 / 拖拽排序 / 左右分屏）、命令面板、快速打开（模糊匹配）、全局搜索（正则/大小写/全字/包含/排除）、大纲、会话恢复、深浅色主题 |
| 预览 | Markdown 实时预览（同步滚动、代码块高亮、任务列表、相对图片）；HTML 实时预览（相对 CSS/JS/图片可用，保存即刷新）；图片查看 |
| Git | 分支切换/创建、暂存/取消暂存/丢弃、提交（含 amend）、拉取/推送/抓取、并排或内联 Diff、提交历史、资源管理器状态着色 |
| 终端 | ConPTY 真终端、多标签、PowerShell 7 / Windows PowerShell / cmd / Git Bash、WebGL 渲染、Ctrl+C/V 复制粘贴 |

常用快捷键与 VSCode 一致：`Ctrl+P`、`Ctrl+Shift+P`、`Ctrl+Shift+F`、`` Ctrl+` ``、`Ctrl+B`、`Ctrl+G`、`Ctrl+Shift+O`、`Ctrl+Shift+V`、`Ctrl+K V`、`Ctrl+\`、`Alt+Z`……完整列表见命令面板。

## 开发

需要：Node.js 20+、Rust（MSVC 工具链）、Visual Studio C++ 生成工具、WebView2（Win11 自带）。

本机 Rust 安装在 E 盘（不占用 C 盘）：

```powershell
$env:RUSTUP_HOME = 'E:\DevTools\rust\rustup'
$env:CARGO_HOME  = 'E:\DevTools\rust\cargo'
$env:Path = "E:\DevTools\rust\cargo\bin;$env:Path"
```

（这三个变量已写入用户环境变量，新开的终端会自动生效。）

```powershell
npm install
npm run app:dev      # 开发模式（热更新）
npm run app:build    # 打包安装程序 → src-tauri/target/release/bundle/nsis/
```

命令行打开：`glance.exe D:\some\repo` 或 `glance.exe file.md`。

## 目录

```
src/                前端（TypeScript，无框架）
  core/             事件总线、命令/快捷键、设置、工作区、Git 状态
  editor/           标签页与编辑组、CodeMirror 配置、语言、主题、Diff
  preview/          Markdown / HTML 预览
  views/            资源管理器、搜索、源代码管理、大纲、终端、命令面板、状态栏
  ui/               快速选择框、菜单、对话框、通知、文件图标
src-tauri/src/      Rust 后端
  files.rs          文件读写（编码识别）、回收站删除
  search.rs         文件索引、全局搜索（ignore + grep-searcher）
  git.rs            git CLI 封装（porcelain v2）
  pty.rs            终端（portable-pty / ConPTY）
  watch.rs          文件系统监听（notify）
  preview.rs        preview:// 协议，为预览提供本地文件
```

## 致谢

CodeMirror、Lezer、xterm.js、Tauri、WezTerm portable-pty、ripgrep (ignore / grep-searcher)、encoding_rs、chardetng、notify、markdown-it、DOMPurify、[Codicons](https://github.com/microsoft/vscode-codicons)（CC BY 4.0）。
