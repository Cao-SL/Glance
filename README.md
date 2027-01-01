# Glance

配合 Claude、ChatGPT 等助手使用的轻量代码编辑器，只支持 Windows，用原生 C++ 写成。助手负责写，Glance 负责让你**看清它改了什么，再决定留下哪些**。

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/review-dark.png">
  <img alt="变更审阅：左边列出改过的文件，中间是并排差异，其中一行写了批注，下面是终端" src="docs/images/review-light.png">
</picture>

- **核对改动**：终端里的助手或脚本改过的文件自动列出来，逐个看差异，接受或还原，不必先提交
- **轻**：单个约 20 MB 的 exe，没有 WebView 和其他运行时依赖；打开一个 365 个文件的仓库约占 12 MB 私有内存
- **快**：935 MB 的日志不到 1 秒就能浏览
- **看得懂代码**：C#、TS / JS、C / C++、Python、Go、Java、Rust 的定义、引用和重命名都是自研的，不需要语言服务器
- **编辑器里没有 AI**：没有聊天面板，也不调用模型接口。你用什么助手都行，在终端或浏览器里运行即可

[功能说明](docs/FEATURES.md) · [设计文档](docs/DESIGN.md) · [构建与第三方组件](docs/BUILDING.md)

## 用它审阅助手的改动

1. 用 Glance 打开项目文件夹，在终端（`` Ctrl+` ``）里运行你的助手。开始一轮工作前，可以在“变更审阅”（`Ctrl+Shift+R`）里点 `+` 新建一个检查点。
2. 助手改过的文件会出现在“变更审阅”里。打开第一个，按 `F7` 逐处往下看，看完一个文件再按一次就到下一个。
3. 对的就接受，不对的就还原：可以还原整个文件，也可以在编辑器里只还原光标处的一处改动（`Ctrl+K Ctrl+R`）。
4. 需要助手再改的地方，选中那几行按 `Ctrl+Alt+N` 写批注。看完后运行命令“审阅批注: 把新批注发送到终端”，所有批注连同位置和原代码一次贴进终端，检查后按 `Enter`。
5. 满意之后在源代码管理（`Ctrl+Shift+G`）里按文件、按块或按行暂存并提交。如果整轮都不想要，就还原到检查点。

助手在另一个分支、工作树或文件夹副本里干活时，用“Git: 比较当前分支与...”或“比较文件夹...”来审阅。

## 功能

每一项的完整说明见 [docs/FEATURES.md](docs/FEATURES.md)。

| 模块 | 能力 |
| --- | --- |
| 变更审阅 | 终端里的工具、脚本或其他程序改过的文件逐个看差异，接受或还原，不必先提交，二进制和大文件也不会漏掉；可以保存多个检查点，随时对比或退回（`Ctrl+Shift+R`） |
| 审阅批注 | 在差异或代码的任意几行上写批注，一次发给终端里的助手，或复制为 Markdown |
| 连续审阅 | `F7` 看完一个文件接着看下一个；比较分支时标记“已看过”，内容再变就自动取消 |
| 比较 | 并排或内联差异，语法着色、行内高亮、忽略空白、自动换行、视图内查找、转到定义；图片也能比较；两个文件、剪贴板、任意版本、两个文件夹、两个分支都能比较 |
| 本地历史 | 保存或被其他程序修改时自动留存版本，可比较、还原，也能找回删除的文件 |
| 补丁 | 直接应用助手在聊天里给出的 diff，先预览再写入；也能把更改复制为补丁 |
| 与助手配合 | 复制或发送 `@路径#行号` 引用，把选中内容、文件或目录树复制为 Markdown，把网页内容粘贴为 Markdown |
| 终端与任务 | ConPTY 真终端，多标签，可查找，支持鼠标和程序标记的链接，响铃或任务结束时提醒；运行项目里的脚本和构建任务，错误自动列进问题列表 |
| 命令行 | `glance --wait` 可作为 git、Claude Code、Codex 的编辑器，`glance --diff A B` 打开比较 |
| 代码导航 | 40 多种语言高亮；C#、TS / JS、C / C++、Python、Go、Java、Rust 有自研的语义解析：定义、引用、实现、层次、重命名，不需要语言服务器 |
| 大文件与数据 | GB 级日志即时浏览、跟随和筛选；CSV / JSONL 表格；十六进制查看与编辑；PDF |
| Markdown | 原生渲染的预览，支持数学公式和 Mermaid 图；粘贴图片、编辑表格、导出 HTML |
| Git | 状态、按块或按行暂存、提交、历史图、搜索提交、储藏、合并冲突、子模块、工作树、整理未推送的提交、Blame |
| 搜索与替换 | 全局搜索，跨文件替换逐条预览、写入前核对，保留编码和行尾 |
| 检查更新 | 安装版每天最多向 GitHub 查询一次最新版本，有新版本时只在状态栏提示；确认后下载、校验、安装，再恢复原来的窗口。可以在设置里关掉 |
| 可靠性 | 未保存的修改定期备份，崩溃或断电后恢复；内存不足时不退出、不写坏文件 |

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/markdown-dark.png">
  <img alt="Markdown 编辑器和侧边预览：流程图、数学公式、表格和代码块" src="docs/images/markdown-light.png">
</picture>

## 安装

系统要求：64 位 Windows 10 或 11。安装包在 [Releases](https://github.com/Cao-SL/Glance/releases/latest) 页面下载；便携版需要自己[编译](#构建)。

两种用法，功能相同：

- **安装包** `Glance-Setup.exe`：只为当前用户安装（默认 `%LOCALAPPDATA%\Programs\Glance`），不需要管理员权限。可选：资源管理器右键菜单“用 Glance 打开”（文件、文件夹、文件夹空白处）、开始菜单 / 桌面快捷方式、把安装目录加入 PATH；同时把 Glance 加入“打开方式”列表，并登记到“设置 > 应用”里以便卸载。再次运行即升级，设置和历史记录保留；0.10.0 之后的版本会在状态栏提示有新版本，可以直接更新。安装包没有代码签名，Windows 可能提示“未知发布者”。卸载时默认保留设置，可勾选一并删除；只删除 Glance 自己的文件，不会整个删掉所在文件夹。
- **便携版** `glance.exe`：直接运行，不写注册表。

Windows 11 的右键菜单第一层只接受带签名包的扩展，所以“用 Glance 打开”在“显示更多选项”（`Shift+F10` 或按住 Shift 右键）里；Windows 10 直接显示。

安装包也可以不带界面运行：

```powershell
Glance-Setup.exe /S                      # 静默安装（升级时沿用上次的选择）
Glance-Setup.exe /S /D=D:\Tools\Glance /MENU=1 /STARTMENU=1 /DESKTOP=0 /PATH=0
& "$env:LOCALAPPDATA\Programs\Glance\uninstall.exe" /uninstall /S          # 静默卸载；加 /PURGE 同时删除设置和数据
```

退出码：0 完成，1 失败，2 Glance 正在运行（先关闭再试）。安装包是一个原生小程序（`installer/setup.cpp`），不依赖第三方打包工具；`glance.exe` 用系统自带的压缩 API 压缩后附在它后面。

## 使用

```powershell
glance.exe [文件夹] [文件[:行号]] ...     # 已有窗口在运行时，转交给合适的窗口打开
glance.exe --new-window ...              # 总是开一个新窗口
```

- 多窗口：文件交给“文件夹包含它”的窗口（没有就交给最近用过的窗口）；文件夹交给已经打开它的窗口，否则开一个新窗口，不会顶掉别的窗口正在用的文件夹。`Ctrl+Shift+N` 或右键任务栏图标选“新建窗口”新建空窗口，命令面板里还有“在新窗口中打开文件夹...”

- `Ctrl+,` 打开设置列表：常用开关（主题、自动换行、保存时整理空白、备份、变更审阅、Markdown 粘贴图片的保存位置等）回车即切换并立即生效，其余项在设置文件里改
- 设置保存在 exe 旁边的 `glance.ini`（便携模式）；如果该目录不可写，就改用 `%APPDATA%\Glance`
- 程序崩溃时会在同一目录写一份带符号的调用栈 `crash.log`（需要 exe 旁边有 PDB）

### 常用快捷键

大多与 VSCode 一致，完整列表在“键盘快捷方式”（`Ctrl+K Ctrl+S`）里。

| 用途 | 快捷键 |
| --- | --- |
| 转到文件 / 显示所有命令 | `Ctrl+P` / `Ctrl+Shift+P` |
| 变更审阅 / 源代码管理 / 文件树 / 大纲 | `Ctrl+Shift+R` / `Ctrl+Shift+G` / `Ctrl+Shift+E` / `Shift+Alt+O` |
| 差异里的下一处 / 上一处更改 | `F7` / `Shift+F7` |
| 接受或标记为已看过，并转到下一个文件 | `Ctrl+Alt+Y` |
| 编辑器里的下一处更改 / 还原光标处的更改 | `Alt+F3` / `Ctrl+K Ctrl+R` |
| 写批注 | `Ctrl+Alt+N` |
| 复制文件引用 / 发送到终端 | `Ctrl+Alt+C` / `Ctrl+Alt+K` |
| 转到定义 / 查找所有引用 / 重命名 | `F12` / `Shift+F12` / `F2` |
| 在文件中查找 / 替换 | `Ctrl+Shift+F` / `Ctrl+Shift+H` |
| 终端 / 在终端中查找 | `` Ctrl+` `` / `Ctrl+Alt+F` |
| 下一个问题 / 问题列表 | `F8` / `Ctrl+Shift+M` |
| Markdown 侧边预览 | `Ctrl+K V` |

Markdown 编辑器里另有 `Ctrl+B` 粗体、`Ctrl+I` 斜体、`Ctrl+E` 行内代码、`Alt+S` 删除线、`Alt+L` 插入链接（编辑器有焦点时才生效，否则 `Ctrl+B` 仍是切换侧栏）。打印（“文件: 打印...”，命令 `file.print`）默认没有快捷键。键盘宏：`Ctrl+Alt+R` 开始 / 停止录制，`Ctrl+Alt+P` 回放上一个宏。可以在 `glance.ini` 的 `[keys]` 节里改键，例如 `editor.toggleComment=Ctrl+Shift+7`。

### 命令行

```powershell
glance.exe --wait 文件 ...                    # 打开文件，直到这些标签都关闭才返回（-w）
glance.exe --diff 左 右 [--label 左名 --label 右名]   # 并排比较（-d）；两个文件夹时比较文件夹
glance.exe --merge 远端 本地 基础 结果          # 在冲突编辑器里打开“结果”（-m），参数顺序与 VS Code 相同
git diff | glance.exe -                        # 打开管道输入
glance.exe --help                              # 用法（-h、/?）
```

`--wait` 可以和 `--diff`、`--merge`、`-` 一起用。退出码：0 完成；1 合并结果里还有冲突标记；2 参数错误或文件打不开；3 Glance 在文件关闭之前退出了（被结束或崩溃，等待的一方不会一直挂着）。已有窗口时请求交给同一个 exe 的窗口，没有就开一个新窗口；同一个文件已经打开时不会重复打开，关闭那个标签就返回。

作为 git 的编辑器和比较 / 合并工具：在命令面板运行“设置 Glance 为 Git 的编辑器和比较工具...”，或者手动（Git Bash 写法，路径换成自己的）：

```bash
git config --global core.editor "'C:/Tools/Glance/glance.exe' --wait"
git config --global diff.tool glance
git config --global difftool.glance.cmd "'C:/Tools/Glance/glance.exe' --wait --diff \"\$LOCAL\" \"\$REMOTE\" --label \"\$MERGED\""
git config --global merge.tool glance
git config --global mergetool.glance.cmd "'C:/Tools/Glance/glance.exe' --wait --merge \"\$REMOTE\" \"\$LOCAL\" \"\$BASE\" \"\$MERGED\""
git config --global mergetool.glance.trustExitCode true
```

之后 `git commit`、`git rebase -i`、`git difftool`（含 `-d` 比较整个目录）、`git mergetool` 都会在 Glance 里打开，关闭标签后 git 继续。

作为 `EDITOR`（Claude Code 的 `Ctrl+G`、Codex 等）：

```powershell
$env:EDITOR = '"C:\Tools\Glance\glance.exe" --wait'      # PowerShell
set EDITOR="C:\Tools\Glance\glance.exe" --wait           # cmd
export EDITOR="'C:/Tools/Glance/glance.exe' --wait"      # Git Bash
```

注意：

- 在 cmd / PowerShell 提示符下直接运行图形程序时，终端本身不会等待（git、Claude Code、Codex 等会等）。要在提示符下等待：`glance -w 文件 | Out-Null`（PowerShell）或 `start /wait glance -w 文件`（cmd）。`--help` 的输出也会出现在提示符之后。
- Windows PowerShell 5.1 默认把管道里的非 ASCII 字符变成 `?`，管道给 `glance -` 之前先设 `$OutputEncoding = [Text.UTF8Encoding]::new($false)`；cmd、Git Bash、PowerShell 7 不需要。
- 管道输入超过 64 MB 时只保留前 64 MB（在最后一个完整行处截断，状态栏会提示），写入端会收到“管道已关闭”。

### 远程控制

`glance.exe --remote` 可以从命令行控制正在运行的窗口并读取状态，供自动化测试使用，见 [docs/REMOTE.md](docs/REMOTE.md)。

## 实测数据

Release 构建，窗口 1280×820。

| 场景 | 结果 |
| --- | --- |
| 打开文件夹（365 个文件的仓库，含 Git 状态） | 私有内存约 12 MB |
| 打开 935 MB / 800 万行的日志 | 不到 1 秒可浏览并完成全部行索引；私有内存约 21 MB，工作集约 38 MB |
| 以表格查看 100 万行 / 114 MB 的 CSV | 后台解析约 0.3 秒；按数值列排序约 0.4 秒，按文本列约 0.6 秒，筛选约 0.2 秒；私有内存约 43 MB |
| 以表格查看 100 万条记录 / 271 MB 的 JSONL（大文件模式） | 后台解析并逐条校验约 0.4 秒；按数值列（含嵌套路径列）排序约 0.6 秒，按文本列约 0.6 秒，全字段筛选约 0.4 秒，按列筛选约 0.45 秒；解析、排序、筛选时界面照常响应；私有内存约 35 MB（排序后约 50 MB） |
| 在上面这个文件里跳到第 7,999,990 行，或全文查找 | 即时 |
| 预览 5.2 MB / 6 万行的 Markdown（2.6 万块，含代码、表格、图片、Mermaid） | 首屏约 0.1 秒，全文解析约 0.17 秒，期间界面照常响应；跳到末尾、锚点跳转、编辑器同步滚动都在 20 ms 内；全选复制 410 万字符约 17 ms；预览占私有内存约 45 MB（以前卡死约 5 秒、约 800 MB） |
| 预览 21 MB / 24 万行的 Markdown（10 万块） | 全文解析约 0.4 秒，界面照常响应；编辑后刷新、改变窗口大小不卡顿；预览占私有内存约 150–180 MB |
| 在 4.8 MB 的 Markdown 预览里查找（8.7 万块、276 万字） | 普通查找 1–9 毫秒（含回到界面约 5–27 毫秒），19 万处匹配也一样；正则约 0.13 秒，在后台进行；跳到末尾的匹配即时且准确落点 |

## 构建

需要 Visual Studio（MSVC x64 工具集）、CMake ≥ 3.25 和 Ninja。CMake 和 Ninja 要在 `PATH` 里，或者放在 D 盘或 E 盘的 `DevTools\cmake` 和 `DevTools\ninja` 下。

```powershell
.\build.cmd              # Release，输出 build\Release\glance.exe 和安装包 build\Release\Glance-Setup.exe
.\build.cmd Release dev  # 第二个参数：输出到 build\dev，便于同时保留多份构建
```

改完代码后跑回归测试（需要 PowerShell 7 和 git）：

```powershell
pwsh tools\regress\run.ps1 -exe build\Release\glance.exe
```

参与开发前请看 [AGENTS.md](AGENTS.md)（开发要求）和 [docs/DESIGN.md](docs/DESIGN.md)。v0.1 是 Tauri 原型，保留在 git 标签 `tauri-prototype`。

## 许可证

Glance 自己的代码以 [Apache License 2.0](LICENSE) 发布，Copyright 2026-2027 Glance contributors。第三方内容仍按各自的许可证，许可证文件与源码放在一起：

| 组件 | 用途 | 许可证 |
| --- | --- | --- |
| [Scintilla / Lexilla](third_party/scintilla) | 编辑区，40 多种语言的词法 | HPND |
| [md4c](third_party/md4c) | Markdown 解析 | MIT |
| [libvterm](third_party/libvterm) | 终端仿真 | MIT |
| [PDFium](third_party/pdfium) | PDF 查看 | BSD / Apache-2.0 |
| [TypeScript 类型声明](res/tslib) | TS / JS 的内置类型 | Apache-2.0 |
| [typeshed](res/typeshed) | Python 标准库的类型 | Apache-2.0 |

版本、来源和它们在程序里的用法见 [docs/BUILDING.md](docs/BUILDING.md)。
