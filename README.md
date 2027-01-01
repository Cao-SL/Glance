# Glance

一个原生 C++ 写的轻量级代码阅读 / 编辑器（仅 Windows），常用操作与 VSCode 保持一致：语法高亮、Markdown 预览、Git、集成终端，并支持 GB 级大文件。

**定位**：写代码的事越来越多地交给 Claude、ChatGPT 这类助手，但总有一部分要自己动手——看它改了什么、比较两个版本、还原一处改动、挪文件、批量替换、提交。Glance 只把这些“需要人亲手做”的操作做好，编辑器里不内置任何 AI 功能，也因此保持轻量：助手在终端或浏览器里干活，Glance 在旁边负责查看、核对和收尾。

- 技术栈：Win32 + Direct2D/DirectWrite 自绘界面 · Scintilla/Lexilla（编辑与 40 多种语言的词法）· md4c（Markdown）· libvterm + ConPTY（终端）
- 没有 WebView 和运行时依赖：单个约 20 MB 的 exe，使用静态 CRT
- 功能说明见 [docs/FEATURES.md](docs/FEATURES.md)，设计文档见 [docs/DESIGN.md](docs/DESIGN.md)。v0.1 是 Tauri 原型，保留在 git 标签 `tauri-prototype`

## 实测数据（Release，1280×820）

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

## 功能

概览如下，每一项的完整说明见 [docs/FEATURES.md](docs/FEATURES.md)。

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
| 可靠性 | 未保存的修改定期备份，崩溃或断电后恢复；内存不足时不退出、不写坏文件 |

快捷键与 VSCode 一致：`Ctrl+P`、`Ctrl+Shift+P`、`Ctrl+Shift+F`、`` Ctrl+` ``、`Ctrl+B`、`Ctrl+G`、`Ctrl+Shift+V`、`Ctrl+K V`、`Ctrl+\`、`Alt+Z` 等。Markdown 编辑器里另有 `Ctrl+B` 粗体、`Ctrl+I` 斜体、`Ctrl+E` 行内代码、`Alt+S` 删除线、`Alt+L` 插入链接（编辑器有焦点时才生效，否则 `Ctrl+B` 仍是切换侧栏）。完整列表在“键盘快捷方式”命令（`Ctrl+K Ctrl+S`）里。打印（“文件: 打印...”，命令 `file.print`）默认没有快捷键。键盘宏：`Ctrl+Alt+R` 开始 / 停止录制，`Ctrl+Alt+P` 回放上一个宏。可以在 `glance.ini` 的 `[keys]` 节里改键，例如 `editor.toggleComment=Ctrl+Shift+7`。

## 构建

需要 Visual Studio（MSVC x64 工具集）、CMake ≥ 3.25 和 Ninja。CMake 和 Ninja 要在 `PATH` 里，或者放在 D 盘或 E 盘的 `DevTools\cmake` 和 `DevTools\ninja` 下。

```powershell
.\build.cmd            # Release，输出 build\Release\glance.exe 和安装包 build\Release\Glance-Setup.exe
.\build.cmd Debug
.\build.cmd Release dev  # 第二个参数：输出到 build\dev，便于同时保留多份构建
```

第三方源码都放在 `third_party/` 下并静态链接，各自的许可证文件随源码一起：Scintilla 和 Lexilla 为 HPND，md4c 和 libvterm 为 MIT。

`third_party/pdfium/` 是 PDF 引擎 PDFium 的 Windows 预编译版（来自 pdfium-binaries，未作修改，不含 JavaScript 和 XFA），BSD / Apache-2.0 许可，它和它所含各库的许可证在 `bin\licenses\`，版本、来源和校验值记在 `README.md`。DLL 连同许可证压缩成一个资源嵌进 `glance.exe`（约 3 MB），第一次打开 PDF 时解压到设置目录下的 `pdfium\<版本指纹>\`，加载前核对 SHA-256；不打开 PDF 就不会加载。PDF 常来自外部，每次发布 Glance 前应换成当时最新的 PDFium。

`res/tslib/` 是 TypeScript 6.0.3 自带的语言与浏览器类型声明（`lib.*.d.ts`，ES 与 DOM 部分，未作修改），Apache-2.0 许可，`LICENSE.txt` 和 `ThirdPartyNoticeText.txt` 与文件放在一起。构建时由 `tools/packlib.cpp` 压缩成一个资源嵌进 `glance.exe`（约 0.3 MB）；TS/JS 项目自己没有安装 `typescript` 包时，第一次需要内置类型，Glance 把它们连同许可文件解压到设置目录下的 `tslib\<版本指纹>\`（文件带只读属性，避免被误改），跳转到内置类型的定义时打开的就是这里的文件。项目里装了 `typescript` 包时用项目自己的那份。

`res/typeshed/` 是 typeshed 的 Python 标准库类型声明（`stdlib/*.pyi`，未作修改，所取的提交记在 `commit.txt`），Apache-2.0 许可，`LICENSE` 与文件放在一起。同样压缩成一个资源嵌进 `glance.exe`（约 0.4 MB），第一次需要时解压到设置目录下的 `typeshed\<版本指纹>\`，以只读方式打开。

C# 里跳转到 .NET 框架或项目引用的程序集里的类型和成员时，Glance 按程序集的元数据生成一个 C# 声明文件（只有签名和文档注释，没有实现），放在设置目录下的 `metadata\source\<程序集>-<指纹>\`，用到哪个类型才生成哪个；`metadata\names\` 里是程序集的类型名表，用来避免每次打开全部程序集。两个目录都可以随时删除，会按需重新生成。这些声明文件和内置的 `lib.*.d.ts` 在编辑器里以只读方式打开。

C / C++ 的包含目录和宏定义按这个顺序取：`compile_commands.json`、`.vscode\c_cpp_properties.json`、`.vcxproj`（连同它引用的 `.props`）、`CMakeLists.txt`（直接读文件，不运行 CMake），都没有就按文件周围的目录猜。系统头文件目录是本机安装的 MSVC 和 Windows SDK 的（从注册表和 Visual Studio 的安装记录里找；设置了 `INCLUDE` 环境变量时以它为准）。整个过程不启动编译器或其他程序，工程文件改动后几秒内生效。没有扩展名的标准库头文件（`vector`、`string`）按 C++ 打开。

## 安装

两种用法，功能相同：

- **安装包** `Glance-<版本>-setup.exe`：只为当前用户安装（默认 `%LOCALAPPDATA%\Programs\Glance`），不需要管理员权限。可选：资源管理器右键菜单“用 Glance 打开”（文件、文件夹、文件夹空白处）、开始菜单 / 桌面快捷方式、把安装目录加入 PATH；同时把 Glance 加入“打开方式”列表，并登记到“设置 > 应用”里以便卸载。再次运行即升级，设置和历史记录保留。卸载时默认保留设置，可勾选一并删除；只删除 Glance 自己的文件，不会整个删掉所在文件夹。
- **便携版** `glance.exe`：直接运行，不写注册表。

Windows 11 的右键菜单第一层只接受带签名包的扩展，所以“用 Glance 打开”在“显示更多选项”（`Shift+F10` 或按住 Shift 右键）里；Windows 10 直接显示。

安装包也可以不带界面运行：

```powershell
Glance-0.9.0-setup.exe /S                      # 静默安装（升级时沿用上次的选择）
Glance-0.9.0-setup.exe /S /D=D:\Tools\Glance /MENU=1 /STARTMENU=1 /DESKTOP=0 /PATH=0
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

### 远程控制（自动化测试用）

```powershell
glance.exe --remote "state"                      # 输出当前状态（标签、光标、Git、内存…）
glance.exe --remote "open path\to\file.cpp:120"
glance.exe --remote "run workbench.showCommands"  # 执行任意命令 id
glance.exe --remote "shot E:\tmp\shot.png"        # 离屏截图
```

`state` 里侧边预览的标签带 `side=follows`（跟随编辑器）或 `side=locked`（已锁定）。

其余命令：`folder`、`goto`、`find`、`search`、`quick`、`deftip at`（在光标处显示悬停提示，如同鼠标停在那里）、`deftip`（上次显示的悬停提示文字）、`suggest`（补全列表是否弹出，以及上次显示的列表：`members …` 来自语义解析，`words …` 来自文档单词和索引）、`pick state|rows [n]|enter 文本`（已打开的快速打开面板：状态、前 n 行、按当前文字回车）、`index state|verify|dump 文件|load 文件|rebuild`（文件索引：`state` 给出文件数和跳过的嵌套工作副本数，`verify` 与一次全量重建的结果比较）、`view search state|digest`（搜索结果：`state` 含 `skippedLarge`，`digest` 是整个结果列表的指纹）、`lang frontends|check 文件|dump 文件 > 输出 [bodies]|bench 目录 [bodies]|benchresult`（语言前端：解析并校验一个文件、把解析结果写成可读清单、批量测速）、`lang index state|wait [毫秒]|verify|verifyresult|exact 名字|prefix 前缀|fuzzy 文字|files 标识符|compact|recheck`（磁盘符号索引：`state` 给出文件数、声明数、段数、占用字节和跳过的文件，`verify` 把索引和逐个文件重新解析的结果比较）、`lang ws open 目录|def|typedef|hover|refs|members|impl|base 文件:行:列|defs 文件 > 输出`（在一个内存工作区上直接调用语义解析，行列从 1 起，列按字节）、`type`、`input`、`key`、`drop 路径`（模拟把文件拖到编辑区）、`patch 文件`（把文件里的补丁文本当作剪贴板内容来应用）、`patchdiff 0|1|2 文件`（把“复制为补丁”会复制的内容写到文件）、`patchconv 输入|输出`（把补丁文本读成的统一 diff 写到文件）、`encof 代码页 文件`（假设系统代码页是它时，这个文件会按哪个代码页读）、`view scm compare 分支|state|mode worktree|committed|open 行|off`（分支比较）、`task list|run 名称|rerun|state|kill 名称|text 名称|problems|nextproblem|parse 文件`（任务和问题）、`bookmark toggle|next|prev|list|state`（书签）、`history state|list 路径|show 路径|compare n|restore n|deleted|restoreDeleted 路径|prune`（本地历史）、`autosave state|mode off|afterDelay|onFocusChange|onWindowChange|delay 毫秒|window|focus|flush`（自动保存：状态、切换方式、模拟窗口失去焦点等）、`view editor hex.state|status|goto 偏移|select 起 止|key 键|row 行号|copytext|click X Y [shift]|prompt [文本]|reload|col hex|text|type 字符|undo|redo|value 偏移`（十六进制查看与编辑：`type` 把每个字符当作键入，如十六进制列 `type 4142`；`key` 支持 `tab`、`ctrl+z`、`ctrl+y`；`value` 返回字节的值，改过未保存的带 ` edited`；`copytext` 返回 `Ctrl+C` 会复制的文本，不碰剪贴板）、`foldercmp start 左|右[|eol ws all content]|state|list|open 行 [pin]|copy 行 left|right [yes]|refresh|cancel|filter 文本|opt eol|ws|all|content 0|1|kind 0-3 0|1|tree 0|1|swap|toggle 行|menu 行|select 行|close`（比较文件夹）、`foldercmp watch`（两侧是否在监视、监视的路径，以及 `autoRuns`（自动重新比较的次数）、`autoDue`、`quiet`、`scanning`）；`foldercmp state` 增加 `watch=左右 autoRuns autoDue quiet modal`（比较文件夹的自动刷新）、`text 命令名`（执行 `text.<命令名>`，返回结果标记和状态栏消息，如 `text jsonFormat`、`text base64Decode`）、`text state`（`busy=0|1 progress=已处理/总字节 last=结果标记 | 消息`）、`text cancel`、`text items`（状态栏上的进度项）、`text menu`（列出“转换”子菜单及哪些项置灰）、`text select 锚点 光标` / `addsel 锚点 光标` / `rect 锚点 光标` / `sels`（设置、读取选区，位置按字节）、`text view`（行、列、选区、版本号、能否撤销、只读…）、`text dump 文件`、`text undo` / `redo`、`text readonly 0|1`（把当前文档标为只读，测试用）（文本工具）、`view editor crumbs|crumbclick 段`（面包屑）、`view scm submodules|submodule init|update|sync 路径`（子模块）、`format which|doc|sel|state`（格式化）、`view outline state|open 行|click 行|sort 方式|filter 文本`（大纲；`state` 第一行末尾是 `source=editor|preview`，跟随预览时还有 `top=预览顶部所在标题的行号`）、`view scm commitmenu|commitwith 方式|commitopt 选项`（提交选项）、`view editor diag|diaghover 行 [列]`（编辑器里的问题）、`view editor diff.select L|R 起 止` / `diff.stagelines|unstagelines|discardlines`（行级暂存）、`worktree list|add 分支|路径|addnew 新分支|路径|remove 路径|prune|open 路径|status`（工作树）、`view explorer ctx.md 文件` / `ctx.tree 文件` / `ctx.status`（把“复制为助手上下文”的结果写到文件而不是剪贴板）、`hover X Y` / `tip` / `hover off`（悬停到窗口内某点并读出此时的提示文字，提示不会真的弹到屏幕上）、`term`、`termlink`、`theme`、`side`、`split`、`size`、`tree`、`compare 文件A|文件B`、`review`、`view explorer|search|scm|editor <操作>`（各视图的测试钩子，例如 `view scm stage <行>`、`view editor diff.hunk stage`、`view editor diff.find 文本`、`view scm graph`、`view scm menu 行`（列出某个提交的右键菜单）、`view scm commit 行 动作 [参数]`（执行其中一项，如 `cherry-pick`、`reset hard`、`branch 名字`）、`view scm remotes`、`view scm fetchprune`、`view scm op` / `continue` / `abort`、`view editor blame.info` / `blame.line N` / `blame.click N`、`view editor conflict.accept current`）、`view editor sticky`（粘性滚动状态：`on mode n top lines hover`）、`stickytext`（各固定行的文本）、`stickyrow 行号`（视图顶部为某行时会固定哪些行，不滚动）、`stickyline 行号`（把编辑器滚到该行在顶部）、`stickyclick 序号`、`stickyhover 序号|-1`、`stickywheel 序号 [delta]`、`stickyinfo`（容器和每个固定视图的位置、行高、缩放、边距、字体是否与编辑器同步）、`stickybench [步长]`（逐行测量计算耗时 p50/p99/max，并用 Scintilla 的折叠信息校验结果，返回 `violations=0` 表示全部正确）（粘性滚动）、`log state|follow 1|0|filter 标志|- 文本|filterstate|viewtext [行数]|jump [行号]|enter|cancel|bar [文本]|bartext|barkey|barstate|deco|classify 文本|verify|scroll top|end|up N|caret up|end|top|menu|menupick|note`（日志跟随与筛选：`verify` 比较文档和磁盘内容，`filter` 的标志 c 区分大小写、r 正则、v 反向）、`macro state|start|stop|play|playn 次数|playeof|cancel|dump 文件|set 文件|save 名称|run 名称|delete 名称|list|file`（键盘宏：`state` 返回 `rec=0|1 play=0|1 events=录制中的操作数 last=上一个宏的操作数 name=名称 done=已回放次数 | 结果标记 | 状态栏消息`；`play` / `playn` / `playeof` 返回结果标记和耗时 `ms=`，如 `done runs=1100000 end=eof`（`end=eof|stuck|find|cap`）；回放期间仍可用 `state`、`cancel`；`dump` / `set` 按 glance-macros.txt 的格式写出 / 读入上一个宏；`save` / `delete` 不弹确认框）、`macro type 文字`（按键盘输入发送字符，`\n` 是 Enter）、`macro key 键名`、`macro sci 消息号 [wParam]`（Scintilla 键盘命令，如 `macro sci 2300` 是下移一行，按录制时的按键处理）、`macro stroke 组合键`（经命令分派的按键，如 `Ctrl+/`）、`macro autocshow 前缀长度 词1 词2…`（弹出自动补全列表）、`text seq 参数`（插入序号，如 `text seq 1 1 3`）、`text align 分隔符`（按字符对齐选定行）、`quit`。

`view csv <op> [arg]`（CSV 表格，作用于当前组的表格，源文档相关的作用于当前 CSV 文档）：`open [side]`：把当前 CSV 文档以表格打开（`side` 在侧边）；`viewas`：当前文档按 CSV 查看；`editor`：编辑器状态栏的列文字，以及光标行的样式和已着色位置；`delim auto|comma|tab|semicolon|pipe|<字符>`、`header 0|1`；`state`（解析 / 排序 / 筛选 / 选择 / 滚动 / 列宽等全部状态）、`status`（状态栏文字）、`info`（工具栏信息）；`scroll <行数>`、`top <行>`、`hscroll <DIP>`、`goto <行>`、`prompt [文字]`（打开“转到行”并填入）；`select <r1> <c1> [<r2> <c2>]`、`cell <r> <c>`、`row <r>`、`head`、`copy`（Ctrl+C 会复制的 TSV，不写剪贴板）；`sort <列> asc|desc|none`、`clicksort <列>`、`filter <文字>`（`-` 清除）、`filtercol <列|-1>`、`focusfilter`；`key [ctrl+][shift+]<键>`（left right up down pageup pagedown home end escape enter tab a f g）；`click <x> <y> [shift]`、`dblclick <x> <y>`、`drag <x1> <y1> <x2> <y2>`、`hover <x> <y>`、`tip`；`widths`、`fit <列>`、`resize <列> <DIP>`、`jump`（跳到源文本）、`srcpos <r> <c>`（源文本行、列、长度）、`refresh`。JSONL 表格另有：`viewjsonl`（当前文档按 JSONL 查看并打开表格）；`statusbar`（编辑器状态栏里 JSONL 的“记录 N”文字和提示）、`clickrecord`（点击该项）；`columns`（每列的名称、路径，`[user]` 为手动添加）、`addcol <路径>`、`delcol <列>`、`rowerror <行>`（无效记录的行、列和原因）、`kinds <行>`（各单元格的值类型）；`detailpane [on|off|toggle|right|bottom|size <DIP>]`（详情面板状态或设置）、`splitdrag <DIP>`（拖动分隔条）；记录详情：`detail [行数]`（当前记录的树，每行一个节点）、`dsel <i>`、`dtoggle <i>`、`dexpand [i]` / `dcollapse [i]`（i 及其下全部，省略为整棵树）、`dcopy <i> value|path`（复制值 / 复制路径会复制的文字，不写剪贴板）、`dcol <i>`（添加为列）、`djump <i>`（在源文本中定位）、`dfocus`、`dkey [ctrl+][shift+]<键>`（left right up down pageup pagedown home end escape enter space f6 multiply）、`dclick <x> <y>`、`ddbl <x> <y>`、`dhover <x> <y>`、`dscroll <滚动量>`（同滚轮，正数向下）。`key f6` 把焦点从表格移到详情。

`view editor pdf.<op> [arg]`（当前组里的 PDF）：`state`（`busy=0` 表示可见的页面都已画好）、`page 页`、`zoom in|out|auto|width|page|百分比`、`scroll 像素`、`text 页`、`links 页`、`link 页 序号`（如同单击）、`marks`（目录）、`select 页 起 页 止`、`selectall`、`word|line 页 位置`、`drag x y x y`、`seltext`、`testclip 1` 后 `copy` / `copied`、`find 文字 [case] [word] [regex]`、`findnext`、`findprev`、`findstate`、`findclose`、`password 密码`、`ink`（可见页面中非白色像素的百分比）。

`view markdown <op> [arg]`（Markdown 预览，作用于当前组的预览；当前组没有预览时用侧边那个）：`state`（块数、文本单元数、滚动位置、内容高度、视图大小、缩放、已排版块数 `live`、高度为实测的块数 `measured`、`parsing` 是否在后台解析、`partial` 是否只解析了开头、`small` 是否小文档模式、字符数）；`top`（第一个可见块的序号、源码行、视图顶端在块内的偏移）；`estimate [起始块] [块数]`（这些块的估算高度与实测高度之和及最大偏差，会临时排版它们）；`blocks`（每块的类型、位置、高度，代码块的语言、所用词法分析器、前 8 个记号及颜色 `记号=#RRGGBB[b][i]`、着色段数，标题的锚点，居中标记，表格的对齐）；`images`（每张图片的路径、状态 ready / loading / missing / error / remote、显示尺寸、位置、原始尺寸、占位文字；所在块尚未排版的标 `(not laid out)`，状态可能未更新）、`imgcache`（全局图片缓存）；`testclip 1|0`（复制改为写到测试缓冲而不是剪贴板）、`clip`（读出测试缓冲）；`copybtn <块>`（代码块“复制”按钮的位置）、`copy <块>`（点击它，需先 `testclip 1`）；`mmdbtn <块>`（已画好的 Mermaid 图上“复制图片”和“⋯”按钮的位置）；`mmd <块> copyimage|copysrc [倍数]` 或 `mmd <块> savepng|savesvg <路径> [倍数]`（执行对应的按钮或菜单项，不弹对话框；复制前需先 `testclip 1`）；`menu <x> <y>`（列出在该点右键时菜单的各项，包括 id、文字和是否禁用，菜单本身不弹出）；`down|move|up|click|dbl <x> <y>`（鼠标，坐标为预览内的 DIP）、`select <x1> <y1> <x2> <y2>`（拖选并返回选中的文字）、`key ctrl+c|ctrl+a|esc|pgdn|end|home`、`selectall`、`seltext`、`selrange`、`at <x> <y>`（该点对应的文本位置）；`link <x> <y>`（该点的链接及其解析结果）、`follow <链接>`（按单击处理，网址不会真的打开）；`scrollto <y>`；`math`（每个公式的位置 `块.偏移`、inline / display / block、ok / error 及第一条错误、显示尺寸、基线、缩放比例和 TeX 开头）、`math build <TeX>`（排版一个公式，给出尺寸、字形数、错误和耗时）、`math fuzz [次数] [种子]`（随机变形公式做压力测试：崩溃、死循环、NaN、超过 50 ms 的次数）、`math bench [次数]`、`math font`（数学字体与 MATH 表常量、伸缩字形）、`math cache`（公式缓存）；`find <文字> [case] [word] [regex]`（打开查找栏并查找，末尾的 `case` / `word` / `regex` 是选项）、`findnext`、`findprev`（同 Enter / Shift+Enter）、`findopts [case] [word] [regex]`（只改选项）、`findclose`（关闭，返回当前匹配变成的选区 `sel=[…]`）、`findstate`（查找栏是否打开 `open`、是否在查找 `on`、查找内容与选项、正则是否无效 `bad`、是否在后台查找中 `busy`、总数 `total`、当前序号 `cur`、是否超过上限 `capped`、查找耗时 `ms` 和含回到界面的耗时 `wall`、滚动位置；有当前匹配时还有它的文本单元、块、源码行、起止偏移、在视图中的纵坐标和高度、是否完全可见 `shown`、匹配到的文字）、`findhits [起始] [个数]`（总数和从第几处起的若干处匹配 `单元:起-止`，默认 50 处）。除 `findhits` 外都返回 `findstate` 的内容。`blocks` 里独立公式的类型为 `math`。
放大查看：`zoom <块>`（打开该块的 Mermaid 图，块里没有图时打开块里第一张已载入的图片）、`zoom img <序号>`（按 `images` 的序号打开图片）；`zoomstate`（`open=0`，或 `open=1 kind=diagram|image block=块 scale=缩放 fit=是否适应窗口 offset=平移x,y rect=绘制位置和大小 nat=100% 时的尺寸 view=视图大小 dpi= hint=是否显示操作提示`，图表另有 `diagram=第几个/共几个 pending= code=源码长度 note=[错误]`，图片另有 `hires=原图解码后的像素尺寸 decoding= path=`，最后是 `title=[…]`）；`zoomop in|out|fit|actual|set <缩放>|pan <dx> <dy>|wheel <格数> <x> <y>|drag <x1> <y1> <x2> <y2>|dbl <x> <y>|key esc|plus|minus|0|1|left|right|up|down|ctrl+c|btn close|more|copy|actual|fit|in|percent|out|close`（模拟操作后返回 `zoomstate`；`btn more` / `btn percent` 列出弹出菜单的各项而不弹出；复制前需先 `testclip 1`）；`zoombuttons`（工具栏各按钮的名字和位置）；`zoombtn <块>`（图上“放大”按钮的位置）、`zoomimgbtn <序号>`（鼠标在图片上时右上角放大按钮的位置）、`zoomimgat <x> <y>`（该点的图片序号和位置）；`topheading`（预览顶部所在标题的源码行，从 0 开始，没有时为 -1）、`toheading <行>`（按大纲单击的方式滚到该行的标题）。查看器打开时 `menu <x> <y>` 列出查看器自己的右键菜单。
预览的复制为富文本与导出（测试用）：`view markdown testclip 1` 之后，`view markdown copyrich`（复制为富文本：有选区时复制选区，否则全文，写到测试缓冲，返回状态栏消息）、`view markdown richclip [路径]`（读出测试缓冲：HTML 字节数和纯文本；给出路径时把 CF_HTML 原样写到文件）、`view markdown selmd`（当前选区对应的 Markdown，即复制为富文本时转换的内容）、`view markdown exporthtml <路径>`（导出为 HTML，不弹对话框）。转到后台进行时 `copyrich` / `exporthtml` 返回 `pending`，用 `mdhtml state`（`busy copy|export drawn 已画/总数 maths 已画/总数 diagrams`，或 `idle <最后一条状态栏消息>`）查看进度、`mdhtml cancel` 取消。转换器（测试用）：`mdhtml <输入.md> | <输出.html> [| clip]`（把 Markdown 文件转成导出的网页；`clip` 时写出复制为富文本会放到剪贴板的 CF_HTML；返回耗时、图片数（嵌入 / 链接）、图表数、公式数和标题，及纯文本）；`htmlmd <输入.html> | <输出.md> [| 来源网址]`（把 HTML 或 CF_HTML 文件转成 Markdown，CF_HTML 里的片段位置和 SourceURL 会被采用；返回字节数、耗时、省略的图片数）、`htmlmd fuzz [次数] [种子]`（随机拼接的残缺 HTML 和超深嵌套做压力测试，返回耗时和最大输出）。编辑器：`view editor testhtml <文件>|off`（让“粘贴为 Markdown”读这个文件当作剪贴板里的 HTML，不读真正的剪贴板）、`view editor pastemd`（执行粘贴为 Markdown，需先 `testhtml`；返回插入的字节数和省略的图片数）。Markdown 写作辅助：`view editor md testimg <文件.png|文件.bmp>|files <a>|<b>|off`（把 PNG 文件、或 BMP 文件去掉文件头后的 DIB、或一组文件当作剪贴板里的图片；设置后不再读真正的剪贴板）、`view editor md testurl <网址>|off`（插入链接时当作剪贴板里的文字）、`view editor md pasteimg`（执行粘贴图片，返回 `ok <插入的链接>`、`none`、`cancelled`、`pending`（写入超过 150 毫秒，转到后台，结果用 `lastpaste` 查看）或 `error: …`）、`view editor md lastpaste`、`view editor md folder`（图片会保存到的文件夹）、`view editor md setfolder auto|docname|same|<路径>`、`view editor md table`（格式化光标所在的表格：`ok changed` / `ok unchanged` / `none`）、`view editor md tables`（`ok tables=N changed=M`）、`view editor md bold|italic|strike|code|link`、`view editor md key enter|tab|stab|ctrlv`（编辑器的按键处理：返回 `handled` 或 `passed`，没处理的 Enter / Tab 交给 Scintilla，`ctrlv` 没处理时不做普通粘贴）、`view editor md stroke <按键>`（按命令分派一个按键，如 `Ctrl+B`，返回 `handled` / `passed` 和是否切换了侧栏，切换的侧栏随即还原）、`view editor md words`（字数、中日韩文字数、单词数、字符数、不含空格的字符数、行数、状态栏文字、是否已缓存、后台统计次数和耗时）、`view editor md wordtip`（状态栏文字和悬停提示）、`view editor md sel <锚点>:<光标>[,…]`、`view editor md caret`、`view editor md undo|redo`、`view editor md focus`、`view editor md dump <文件>`（把编辑器里的内容原样写到文件，用于逐字节比较）。

Mermaid（测试用）：`mermaid check <文件>`：构建 `.mmd`（或 `.md` 里第一个 mermaid 块）并检查几何（类图、状态图、ER 图与流程图相同；饼图、甘特图、思维导图、时间线、旅程图、Git 图只查节点重叠、文字重叠和文字超出画布）：节点重叠、文字重叠、连线穿过无关节点、连线文字压在节点上、子图成员越界、同级子图重叠、非成员落在子图里、文字超出画布；没问题返回 `ok`，否则列出问题；不支持 / 语法错误时返回对应的中文信息。；`mermaid dump <文件>`：输出图的类型（flowchart / sequence / class / state / er / pie / gantt / mindmap / timeline / journey / gitgraph）、尺寸、层数，排版统计（层、交叉数、扫描遍数、两次网络单纯形的迭代数、耗时），每个节点的位置、尺寸、层和序号，每个子图 / 块的框和成员，每条连线的点列和文字框。；`mermaid time <文件>`：只输出构建耗时和排版统计。；`mermaid fuzz <文件> [次数] [种子]`：对文件内容做随机变异（删除 / 复制 / 插入 Mermaid 语法片段、随机字节、截断、换行等），逐个构建，报告成功绘制数、各类错误数及示例、非有限坐标数、最慢一次的耗时、绘制结果中几何检查不通过的个数。；`mermaid blocks`：列出当前打开的 Mermaid 块（`pending`，或 `ok 宽x高 scale 缩放比 height 显示高度`，或错误信息）和缓存项数。；`mermaid export <文件> <输出.png|.svg> [倍数] [dark]`：按“另存为”的方式把 `.mmd`（或 `.md` 里第一个 mermaid 块）画成 PNG 或 SVG 文件。参数也可以用 `|` 分隔，方便路径带空格。返回保存信息（含像素尺寸），或“图太大”、语法错误等信息。；`mermaid copyimage <文件> [倍数] [dark]`：按“复制图片”的方式生成剪贴板内容，需先执行 `mermaid testclip 1`，让复制写到测试缓冲而不是剪贴板。`mermaid clip` 读出测试缓冲：位图尺寸、PNG 大小、PNG 签名是否正确、倍数、左上角颜色、非背景采样点数；如果复制的是文字，就读出文字。

`net state|delay 毫秒`：网络读写的进行中计数；`delay` 是测试用的钩子，让网络路径上的读写在工作线程里先等待指定时间，模拟慢速网络。

`mem state|fail n [次数|all]|ui n [次数|all]|over 字节|off`：测试用的钩子，模拟内存不足。`fail` 从第 n 次分配起拒绝后台线程，`ui` 同样针对界面线程，`over` 拒绝不小于该大小的分配，`off` 关闭；`state` 显示被拒绝的分配次数、失败的任务数和运行中的线程数。

`dlgdpi DPI`：给当前打开的提示对话框发送 WM_DPICHANGED，模拟拖到另一 DPI 的显示器。

`cli state`（当前的等待：`waits=N`，每项 `类型 from=git|- docs=标签;`，以及活动标签、语言、状态栏提示和文本开头）、`cli help`（`--help` 的文字）、`cli setup values`（设置命令将写入的 git 配置值）、`cli setup read`（当前的 git 全局配置，遵循 `GIT_CONFIG_GLOBAL`）。`tools\gl.ps1` / `tools\dlg.ps1` 现在从所有同路径的 glance 进程里挑有窗口的那个（`--wait` 的启动进程与实例同一个 exe 但没有窗口）。

语言功能的测试接口：

- `view editor diff.caret L|R 行 列`（把光标放到旧 / 新一侧的位置，从 1 开始，UTF-16）、`diff.point`（同上，并给出坐标）、`diff.where`（光标所在的侧、行列、名称和选区）、`diff.link`（带下划线的名称）、`diff.tip [at]`（悬停提示的文本，`at` 先请求光标处的提示），`diff.click … ctrl`、`diff.move … ctrl` 是按住 Ctrl 的单击和移动
- `view editor tones 行号|state`（某行各标识符的颜色类别，如 `load:function*`，带 `*` 的来自语义解析，不带的只按名字判断）、`view editor sig [show|up|down|esc|off]`（参数提示；不带参数时返回当前内容、`pending` 或 `closed`）
- `view refs state`（引用与层次面板的全部行；标记 D 声明、W 写入、L 已改动、C 候选、V 经基类型、R 递归、F 函数外的代码、N 仅引用），`mode refs|calls|types`、`show n`、`open|preview|toggle|select|dismiss|tip 行`、`click|dblclick|chevron|close 行`、`menu 行 decl|site|refs|calls|types`、`key 键`、`refresh`、`collapse`、`next`、`prev`、`history`、`clear`、`focus`、`focused`、`diff`
- `view search rename start 新名`（对光标处的符号重命名，不弹输入框）、`rename last`（最近一次的结果：`looking|asking|preview|writing|done|partly|held|refused|invalid|stale|cancelled…`）、`rename state`（预览的全部内容：每个文件、每处位置、是否勾选、`sure|unsure|text`、改前 => 改后、警告）、`rename toggle 文件[.位置]`、`rename texts 0|1`、`rename move 0|1`、`rename apply|cancel|refresh|collapse`、`rename key 键码 [修饰键]`、`rename click|dblclick X Y`、`rename rows`（末尾的 `at=` 是键盘焦点所在项）；都以 `view search` 开头。`held`：有文件不能修改，未改动任何文件
- `dpi <96..480>`：模拟窗口移到该 DPI 的显示器
- `view editor git.reload [stagelines|stagechange|revertlines|revert|next|prev] [edit|move]`（重新读取暂存区版本，并在同一时刻执行该操作；`edit` 随后修改文档，`move` 随后移动光标）、`git.basedelay 毫秒`（让读取变慢）、`git.markers`（带更改标记的行）、`diff.labels`（两侧的标签）、`view search openrow 行`（打开该行的匹配）
- `lang ws def|typedef|hover` 的位置也可以落在 Rust 的运算符、`?`、`.await`、`[` 上；`def|typedef|hover|refs|members|impl` 也可以落在宏定义和宏调用的括号里，包括函数体内调用的宏和函数内定义的宏

发布前的回归测试：`pwsh tools\regress\run.ps1 -exe <glance.exe>`（需要 PowerShell 7 和 git，空闲机器上约一分钟）。`-only 组` 只跑一组，`-accept` 接受新的输出（提交前请先看 diff）。发布用的 exe 必须在空的构建目录里重新编译。详见 `tools\regress\README.md`。

`tools\gl.ps1` 把一串远程命令发给指定的测试实例（环境变量 `GL_EXE` 选择 exe），`tools\dlg.ps1` 用来应答该实例弹出的对话框，`tools\menu.ps1` 打开并读取、选择它的右键菜单（按命令 id 选择），三者都只向测试实例发窗口消息，不需要真实的键盘鼠标输入。启动参数 `--test-dpi=144` 让自绘界面按指定 DPI 布局，用来在普通屏幕上检查高分屏下的排版（Scintilla 编辑区仍按真实 DPI）。

## 许可证

Glance 自己的代码以 [Apache License 2.0](LICENSE) 发布，Copyright 2026-2027 Glance contributors。`third_party/`、`res/tslib/` 和 `res/typeshed/` 里的第三方内容仍按各自的许可证，见上面“构建”一节。
