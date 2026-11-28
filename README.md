# Glance

一个原生 C++ 写的轻量级代码阅读 / 编辑器（仅 Windows），常用操作与 VSCode 保持一致：语法高亮、Markdown 预览、Git、集成终端，并支持 GB 级大文件。

- 技术栈：Win32 + Direct2D/DirectWrite 自绘界面 · Scintilla/Lexilla（编辑与 100+ 语言词法）· md4c（Markdown）· libvterm + ConPTY（终端）
- 没有 WebView 和运行时依赖：单个约 3.5 MB 的 exe，使用静态 CRT
- 设计文档见 [docs/DESIGN.md](docs/DESIGN.md)。v0.1 是 Tauri 原型，保留在 git 标签 `tauri-prototype`

## 实测数据（Release，1280×820）

| 场景 | 结果 |
| --- | --- |
| 打开文件夹（365 个文件的仓库，含 Git 状态） | 私有内存约 12 MB |
| 打开 935 MB / 800 万行的日志 | 不到 1 秒可浏览并完成全部行索引；私有内存约 21 MB，工作集约 38 MB |
| 在上面这个文件里跳到第 7,999,990 行，或全文查找 | 即时 |

## 功能

| 模块 | 能力 |
| --- | --- |
| 编辑器 | 100+ 语言高亮、折叠、多光标（Ctrl+D、Ctrl+Shift+L、Ctrl+Alt+↑/↓）、查找替换（正则/大小写/全字）、行操作、注释切换、自动换行；能识别 UTF-8/UTF-16/GBK/GB18030/Big5… 等编码，也可以换一种编码重新打开或保存；CRLF/LF；文件被外部修改后自动重新加载 |
| 大文件 | 8 MB 以上的文件关闭高亮；64 MB 以上的文件改用内存映射引擎：后台建立行索引、按需解码、日志级别着色、Boyer-Moore 查找、少量编辑后保存（piece table + 撤销/重做） |
| 工作台 | 文件树（Git 状态着色、新建/重命名/删除到回收站）；标签页（预览标签、左右分屏）；命令面板；快速打开（模糊匹配）；转到行；全局搜索（正则/大小写/全字/包含/排除）；会话恢复；深浅色主题（可跟随系统）；缩放 |
| Markdown | 原生渲染的预览（标题、列表、任务列表、表格、代码块、引用、链接），可在侧边打开并跟随编辑器滚动 |
| Git | 状态、暂存/取消暂存/丢弃、提交、拉取/推送/抓取、分支切换与新建、Diff、提交历史、文件历史、Blame |
| 终端 | ConPTY 真终端、多标签、PowerShell 7 / Windows PowerShell / cmd / Git Bash / WSL、256 色与真彩色、5000 行回滚、选择复制、括号粘贴 |

快捷键与 VSCode 一致：`Ctrl+P`、`Ctrl+Shift+P`、`Ctrl+Shift+F`、`` Ctrl+` ``、`Ctrl+B`、`Ctrl+G`、`Ctrl+Shift+V`、`Ctrl+K V`、`Ctrl+\`、`Alt+Z` 等。完整列表在“键盘快捷方式”命令（`Ctrl+K Ctrl+S`）里。可以在 `glance.ini` 的 `[keys]` 节里改键，例如 `editor.toggleComment=Ctrl+Shift+7`。

## 构建

需要 Visual Studio（MSVC x64 工具集）、CMake ≥ 3.25 和 Ninja。本机的 CMake 和 Ninja 放在 `E:\DevTools`。

```powershell
.\build.cmd            # Release，输出 build\Release\glance.exe
.\build.cmd Debug
```

第三方源码都放在 `third_party/` 下并静态链接，各自的许可证文件随源码一起：Scintilla 和 Lexilla 为 HPND，md4c 和 libvterm 为 MIT。

## 使用

```powershell
glance.exe [文件夹] [文件[:行号]] ...     # 已有窗口在运行时，转交给它打开
glance.exe --new-window ...
```

- 设置保存在 exe 旁边的 `glance.ini`（便携模式）；如果该目录不可写，就改用 `%APPDATA%\Glance`
- 程序崩溃时会在同一目录写一份带符号的调用栈 `crash.log`（需要 exe 旁边有 PDB）

### 远程控制（自动化测试用）

```powershell
glance.exe --remote "state"                      # 输出当前状态（标签、光标、Git、内存…）
glance.exe --remote "open path\to\file.cpp:120"
glance.exe --remote "run workbench.showCommands"  # 执行任意命令 id
glance.exe --remote "shot E:\tmp\shot.png"        # 离屏截图
```

其余命令：`folder`、`goto`、`find`、`search`、`type`、`term`、`theme`、`side`、`split`、`size`、`tree`、`quit`。
