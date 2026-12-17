# Glance

一个原生 C++ 写的轻量级代码阅读 / 编辑器（仅 Windows），常用操作与 VSCode 保持一致：语法高亮、Markdown 预览、Git、集成终端，并支持 GB 级大文件。

**定位**：写代码的事越来越多地交给 Claude、ChatGPT 这类助手，但总有一部分要自己动手——看它改了什么、比较两个版本、还原一处改动、挪文件、批量替换、提交。Glance 只把这些“需要人亲手做”的操作做好，编辑器里不内置任何 AI 功能，也因此保持轻量：助手在终端或浏览器里干活，Glance 在旁边负责查看、核对和收尾。

- 技术栈：Win32 + Direct2D/DirectWrite 自绘界面 · Scintilla/Lexilla（编辑与 100+ 语言词法）· md4c（Markdown）· libvterm + ConPTY（终端）
- 没有 WebView 和运行时依赖：单个约 7.5 MB 的 exe，使用静态 CRT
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
| 编辑器 | 100+ 语言高亮、折叠、转到定义 / 查找引用 / 重命名符号（不需要语言服务器）、多光标（Ctrl+D、Ctrl+Shift+L、Ctrl+Alt+↑/↓）、查找替换（正则/大小写/全字）、行操作、注释切换、自动换行；能识别 UTF-8/UTF-16，以及按内容判断的 GBK / GB18030 / Big5 / Shift-JIS / EUC-JP / EUC-KR（不依赖系统语言：英文系统上的 GBK 文件、中文系统上的 Big5 或日文文件都能直接读对），也可以换一种编码重新打开或保存；CRLF/LF；文件被外部修改后自动重新加载 |
| 大文件 | 8 MB 以上的文件关闭高亮；64 MB 以上的文件改用内存映射引擎：后台建立行索引、按需解码、日志级别着色、Boyer-Moore 查找、少量编辑后保存（piece table + 撤销/重做） |
| 工作台 | 标签页（预览标签、左右分屏）；命令面板；快速打开（模糊匹配）；转到行；会话恢复；深浅色主题（可跟随系统）；缩放；图片查看 |
| 文件树 | Git 状态着色；多选（Ctrl / Shift 点击）；复制 / 剪切 / 粘贴（与 Windows 资源管理器互通）、复制一份、拖放移动（按住 Ctrl 为复制）、从资源管理器拖入（拖到编辑区则是打开）；重命名；删除到回收站（Shift+Delete 永久删除）；已打开的文件跟随移动和重命名；右键“选择以进行比较”或直接比较选中的两个文件 |
| 搜索与替换 | 全局搜索（正则/大小写/全字/包含/排除）；跨文件替换（`Ctrl+Shift+H`）：逐条预览替换前后，可以单条、单文件或全部替换，写入前逐条重新核对，保留原编码、BOM 和行尾 |
| 比较 | 并排差异视图（可切换为内联）：语法着色（与编辑器同一套配色）、行内差异高亮、改动总览、视图内查找（`Ctrl+F`、`F3` / `Shift+F3`，支持大小写、全字、正则）、`F7` / `Shift+F7` 逐处跳转、双击打开对应行；比较两个文件、与剪贴板比较（`Ctrl+K C`）、与已保存的内容比较（`Ctrl+K D`）、与某个分支 / 标签 / 提交中的版本比较（文件改过名也能找到）；磁盘或缓冲区变化后自动刷新 |
| 变更审阅 | 终端里的命令行工具、脚本或其他程序改过的文件会列在“变更审阅”视图（`Ctrl+Shift+R`）：逐个查看差异，接受或还原，不必先提交；被删除的文件（包括从未提交过的）也能按原内容恢复；编辑器里 `Alt+F3` 逐处跳转，可还原光标处的单处改动 |
| 与助手配合 | 复制文件引用 `@路径#行号`（`Ctrl+Alt+C`，文件树里对所选文件生效）；把选区或整个文件复制为带路径的 Markdown 代码块（`Ctrl+Alt+M`）；把引用或选区发送到终端（`Ctrl+Alt+K`）；终端输出里的 `路径:行号` 可以 Ctrl+点击打开；文件树右键“复制内容为 Markdown (给助手)”：把选中的文件 / 文件夹（遵循 .gitignore，跳过二进制和过大的文件，总量上限 1 MB）一次复制成带路径的代码块，并给出大致的 token 数，内容多时先确认；“复制目录结构 (树形文本)”：把文件夹结构复制成树形文本 |
| 命令行 | `glance --wait 文件` 打开文件，等这些标签都关闭后才返回，可以作为 git（`core.editor`）、Claude Code（`Ctrl+G`）、Codex 等命令行工具的编辑器；`glance --diff A B`（两个文件夹时比较文件夹）和 `glance --merge 远端 本地 基础 结果` 可作为 `git difftool` / `git mergetool`，合并时保存后不再有冲突标记才算成功（退出码 0，否则 1）；`命令 \| glance -` 把管道输入（最多 64 MB，自动识别 UTF-8 / UTF-16 / GBK 等编码和 diff、JSON、XML 等格式）打开为一个未命名标签；`glance --help` 在终端里显示中文用法，写错参数会说明原因。等待期间状态栏显示“关闭此标签后返回 git / 终端”，点它就关闭标签；关闭时照常询问是否保存，关闭后焦点回到终端。命令面板“设置 Glance 为 Git 的编辑器和比较工具...”先列出要改的 `git config --global` 项和当前值，确认后才写入；再次运行可恢复为原来的值。不改注册表和 PATH |
| 防丢失 | 未保存的修改每隔几秒备份一次；崩溃、断电或被强制结束后，下次打开同一文件夹时自动恢复为未保存状态 |
| 自动保存 | 与 VS Code 的 `files.autoSave` 相同的四种方式：关（默认）、延迟后（停止输入 `autoSaveDelay` 毫秒后，默认 1000）、焦点改变时（编辑器失去焦点、切换标签或窗口）、窗口切换时。设置列表（`Ctrl+,`）里回车切换，命令“文件: 切换自动保存”在关和延迟后之间切换，“文件: 自动保存方式...”直接选。只保存磁盘上的普通文本文件（不含未命名、只读、二进制、大文件模式），保持原编码、BOM 和换行符；自动保存从不格式化，“延迟后”也不做保存时的空白整理（光标和撤销记录不受影响），只有 `Ctrl+S` 会。文件被其他程序改过时绝不覆盖，照常询问是否重新加载；选择保留编辑器的内容后自动保存暂停（状态栏显示“自动保存已暂停”），直到 `Ctrl+S` 或重新加载。写不进去（只读、被占用、编码无法表示的字符）时状态栏只提示一次，下次编辑后再试。开启后关闭标签或窗口时直接保存，不再询问；本地历史对连续的自动保存每 30 秒最多记一个版本 |
| 粘性滚动 | 向下滚动时，包住视图顶部那一行的作用域的开头行（命名空间、类、函数、if / for / try 等代码块，Markdown 的各级标题，Python 等缩进语言的块）固定在编辑器顶部，最多 5 行，像 VS Code 一样。固定行与编辑器的渲染完全相同（字体、缩放、DPI、语法和语义颜色、行号、水平滚动），`} else {`、`} catch {` 之后显示 else / catch 那一行。单击固定行跳到该行（光标放在行首缩进后），滚轮照常滚动编辑器。设置“粘性滚动”或命令“切换粘性滚动”开关，`[editor] stickyScroll`、`stickyScrollMaxLines`（1–10，默认 5）可调；大文件、拆分编辑器、自动换行、折叠都能用 |
| 日志 | 跟随文件末尾（像 `tail -f`）：`.log` 文件光标在最后一行时自动跟随，也可用命令“日志: 跟随文件末尾”或标签页右键菜单开关；只在后台读新追加的字节，保持原编码（UTF-8 / UTF-16 / GBK 等，写到一半的行和被截断的多字节字符都能接上），不弹“文件已更改”、不触发自动保存，追加的内容不进撤销历史；向上滚动或把光标移开最后一行就暂停（状态栏“跟随 (已暂停)”），Ctrl+End 或滚回底部继续，点状态栏的“跟随”停止；文件被截断或轮转（改名后新建）时自动整份重读并继续跟随；有未保存的编辑时不动文档，仍按原来的方式询问；大文件模式（≥ 64 MB）同样可以跟随。筛选行（Ctrl+K Ctrl+L）：文本 / 正则 / 区分大小写 / 反向（只留不匹配的行），结果放在旁边一个只读标签页里，每行前面是原文件的行号，Enter、双击或点行号跳回原文件对应位置；200 MB 的文件也在后台筛选，状态栏显示进度，点它取消；原文件在跟随时，新追加的匹配行会自动出现在筛选结果里。日志着色：ERROR / FATAL / 异常堆栈标红，WARN 标黄，DEBUG / TRACE 变淡，时间戳和 INFO 轻微着色，只处理可见的行，明暗主题都适配 |
| 十六进制查看 | 二进制文件直接以十六进制打开（偏移量、每行 16 个字节分两组、文本列，窗口太窄时每行 8 个），不读入整个文件，按需分块读取，几 GB 的文件也能立刻打开；4 GB 以上的文件偏移量自动加宽。单击 / Shift+单击 / 拖动选择字节，方向键、PageUp/PageDown、Home/End、Ctrl+Home/End 移动；状态栏显示偏移量（十六进制和十进制）、选中的字节数、光标处字节的值；`Ctrl+G` 转到偏移量（`0x1F40`、`1F40h`、带字母的 `1f40` 按十六进制，纯数字 `8000` 按十进制）；`Ctrl+C` 把选中的字节复制为十六进制文本，右键还可“复制为文本”。任何文件都可以从命令面板“以十六进制打开”或在标签右键菜单里打开。文件在磁盘上变化后自动重新读取，位置不变。字体、缩放、深浅色跟随编辑器 |
| 标签右键菜单 | 新增“查看本地历史”（直接打开该文件的时间线）和“以十六进制打开” |
| Markdown | 原生渲染的预览（标题、列表、任务列表、表格、代码块、引用、链接），可在侧边打开并跟随编辑器滚动 |
| Git | 状态、暂存/取消暂存/丢弃、提交、拉取/推送/抓取、分支切换/新建/合并/删除、储藏（储藏、弹出、应用、删除）、撤销上次提交、并排 Diff、提交历史图（分支线、合并、分支 / 远程分支 / 标签徽标、待推送 ↑ 与待拉取 ↓ 的提交；可切换为显示所有分支）及每个提交的改动文件、文件历史（跟随重命名，回车并排查看该提交对此文件的更改）；支持子目录里的多个仓库 |
| 远程分支与标签 | 同样在提交的右键菜单里：把标签推送到远程 / 从远程删除标签、推送（发布）非当前的本地分支并设置上游、删除远程分支；“…”菜单和命令面板里有“抓取并清理已删除的远程分支 (fetch --prune)”和“推送所有标签”。删除远程分支默认按钮是“取消”，远程的默认分支和当前分支的上游不能删；推送被拒（远程有本地没有的提交）时用白话说明，不会顺手强推；强制推送是单独的菜单项，只在分支与上游分叉时出现，默认“否”，用带具体提交的 `--force-with-lease`（上次抓取之后别人又推了就拒绝），main / master 另有警告。多个远程时用分支自己的远程，其次 origin，否则让你选；认证失败、连不上远程等都有可读的说明 |
| 暂存选中的行 | 在差异视图里选中几行（不选则取光标所在行）：“暂存选中的行”只把选中的新增 / 删除放进暂存区，没选中的留在工作区；在已暂存的比较里“取消暂存选中的行”；“丢弃选中的行...”只还原这几行（需确认）。一次选择可以跨多个更改块；悬停在更改块上时，按钮会变成作用于选中行。编辑器里也有“暂存选中的行 / 暂存光标处的更改 / 还原选中的行”（右键菜单）。保持原来的换行符、BOM 和末尾换行；如果文件或暂存区在此期间变了，拒绝操作并刷新，不会写入过时的内容 |
| 问题列表 | 任务运行时就解析它的输出：GCC / Clang / Go / ESLint / mypy、MSVC / MSBuild / C# / tsc、rustc、Python 回溯、pytest、Jest / Vitest 的错误和警告。Ctrl+Shift+M 按文件列出问题，F8 / Shift+F8 逐个跳到文件的行和列（状态栏显示“第 2/7 个问题”）。状态栏显示错误和警告数，任务结束的提示里也带上数量；重新运行时替换为新结果。最多列出 2000 个。编辑器里在对应位置画波浪线（错误红色、警告黄色、信息蓝色虚线），行号旁有图标，悬停显示消息和来自哪个任务；编辑时标记跟着文字移动，直到下次运行。可以在设置里关闭 |
| 格式化文档 | Shift+Alt+F 用项目自己配置的格式化工具：prettier / biome（JS、TS、CSS、HTML、JSON、Markdown、YAML）、clang-format（C / C++ / C# / Java，也会找 VS 自带的）、ruff / black（优先 .venv）、gofmt、rustfmt；也可以在 `.glance/format.json` 或 glance.ini 的 `[formatters]` 里指定命令。只改动有变化的部分，光标、标记位置保留，一次撤销即可还原；格式化期间继续输入则丢弃结果。Ctrl+K Ctrl+F 格式化选定内容（工具支持范围时）。可选“保存时格式化”（默认关闭，3 秒内没完成就照常保存）。格式化失败时状态栏显示原因，点击查看完整输出 |
| 文本工具 | 不用外部工具、不联网的常用文本转换，都在命令面板里（“JSON:” / “文本:” 开头），编辑器右键菜单的“转换”子菜单里也有。**JSON**：格式化 / 压缩 / 检查语法，作用于选中的内容，没有选中就作用于整个文档；自带解析器，键的顺序、数字的原文（大整数、`1e400`、`-0`）、字符串里的转义都原样保留；缩进跟随文档的缩进设置；`.jsonc`、`tsconfig.json`、VS Code 设置等文件里的注释和尾随逗号会保留（压缩会删掉注释，所以有注释时拒绝压缩）；每行一个值的 JSON Lines 也能处理（格式化后逐个排列，压缩后每行一个）。语法错误时不改动文本，状态栏说明“行 X，列 Y：应为什么、遇到了什么”（还会指出没有闭合的括号），光标跳到出错的位置。几 MB 以上的文本在后台处理，超过 0.2 秒时状态栏显示进度，单击可取消；处理期间继续编辑就丢弃结果并提示。**行**：删除重复行（保留第一次出现的位置）、删除空行、反转行顺序、按自然顺序排序（file2 在 file10 之前）。**编码 / 解码**（作用于每个选区，矩形选区和多光标也可以）：Base64（UTF-8；解码时忽略空白，也认 URL 安全字母表，结果不是文本时拒绝）、URL 百分号编码、JSON 字符串转义 / 反转义（含代理对）、HTML 实体（常用命名实体和数字实体）。**插入**：在每个光标处插入 UUID（v4）、当前日期时间（`2026-12-16 14:32:05`，或带时区的 ISO 8601）。每个转换都是一步撤销，保持文件的换行符、编码和末尾换行；只读文档里不可用 |
| 大纲 | 活动栏的“大纲”（Shift+Alt+O）按层级列出当前文件的符号：命名空间、类、方法、字段；Markdown 标题；JSON / YAML 的键。跟随光标高亮所在的符号，单击跳转（Alt+Left 可返回），可筛选、按位置 / 名称 / 类型排序、全部折叠 |
| 面包屑 | 标签下方显示“文件夹 › 文件 › 类 › 方法”，随光标更新（Markdown 显示标题层级）。点击文件夹段列出该目录，可筛选并打开同级文件；点击符号段列出同级符号并跳转。窗口太窄时从左边省略。可在设置里关闭 |
| 书签 | Ctrl+K Ctrl+K 切换书签，Ctrl+Alt+L / Ctrl+Alt+J 在所有文件的书签之间前后跳转（循环）；“书签: 列出所有书签”可筛选、跳转、删除。书签随编辑移动，按工作区保存，关闭文件、重启、崩溃恢复后都还在；不保存就关闭时回到文件中原来的行，文件在外部被修改时按行差异跟随 |
| 本地历史 | 保存、或其他程序（如助手）修改/创建/删除工作区里的文件时自动记下各个版本；还原、放弃更改、撤销审阅、跨文件替换（“替换前”）、比较文件夹里的复制覆盖（“覆盖前”）之前也先存一份。“本地历史: 显示文件时间线”（或资源管理器右键“查看本地历史”）按时间列出版本和增删行数，可与当前或上一版本比较，一步还原到编辑器（Ctrl+Z 可撤销，保持编码和换行符）；“本地历史: 恢复已删除的文件”找回被删的文件，不覆盖已有文件。跳过二进制和大文件，可在设置里关闭 |
| 子模块 | 子模块作为独立仓库列在父仓库下方（可以各自暂存、提交、推送），分离的 HEAD 显示为“分离的 HEAD (a1b2c3d)”。父仓库里子模块的变化显示为一行：“2 个新提交”“指向了较旧的提交”“含有未提交的更改”；打开后列出新旧提交和中间的提交列表。可以暂存指针、丢弃指针更改（确认后签出记录的提交，子模块有未提交的更改时拒绝）。命令：初始化并更新子模块、更新子模块、同步子模块 URL（后台运行，状态栏显示进度，可取消，失败时清理克隆了一半的子模块）。拉取后如果子模块指针变了，会询问是否更新 |
| 提交选项 | 提交按钮右侧的下拉箭头（或在提交框里按 Ctrl+Shift+Enter）：提交并推送、修改上次提交（Amend，提交框为空时先带出上次的消息供修改）、修改上次提交但不改消息；勾选项“添加 Signed-off-by”“跳过提交钩子 (--no-verify)”会记住。上次提交已推送时先警告需要强制推送。提交被 pre-commit / commit-msg 钩子拒绝时，显示是哪个钩子和它的输出，提交消息保留。提交消息按原样提交（以 # 开头的行不会被删掉）|
| 运行任务 | “任务: 运行任务...”列出文件夹里能运行的东西：`package.json` 的 scripts（按锁文件选 npm / pnpm / yarn / bun）、Makefile 目标、justfile、Taskfile、根目录的 `.cmd` / `.bat` / `.ps1` / `.sh`、Cargo / Go / pytest / dotnet / CMake 的常用命令、`.vscode/tasks.json` 和自己写的 `.glance/tasks.json`。每个任务在自己的终端标签页里运行，结束时显示成功或失败、退出代码和用时，输出里的 `文件:行:列` 可以 Ctrl+单击打开（相对路径按任务的目录解析）。Ctrl+Shift+B 重新运行上一个任务（还没运行过时运行生成任务）；同一个任务仍在运行时再次运行会先询问；终止任务会结束整个进程树，关闭窗口时也不会留下进程。运行中的任务显示在状态栏 |
| 比较文件夹 | “比较文件夹...”（命令面板；第一个文件夹默认是打开的文件夹），或在文件树里右键文件夹“选择以进行比较”，再右键另一个文件夹“与已选文件夹比较”（也有“与其他文件夹比较...”、选中两个文件夹时“比较所选的两个文件夹”）。侧边栏列出仅在左侧 / 仅在右侧 / 不同 / 相同的文件（相同的默认隐藏），每类有计数和开关，可按路径筛选，树形或列表。点开不同的文件是并排差异，只在一侧的文件直接打开；“复制到右侧 / 左侧”（单个文件或整个文件夹，需确认）会先把被覆盖的内容存进本地历史（二进制和大文件移到回收站），有未保存修改的文件跳过。可选忽略行尾差异（CRLF / LF）、忽略行首行尾空白、始终比较内容、包含 .git / node_modules 等目录。在后台扫描，可随时取消；任一侧文件夹里的文件被修改、新建或删除时（包括工作区以外的文件夹，例如助手在副本里改了文件），约半秒后自动在后台重新比较，保留选中项、滚动位置和折叠状态；连续大量改动会合并成一次，复制进行中或确认框打开时推迟；被排除的目录（如 node_modules）里的改动不触发。比较期间活动栏会出现“比较文件夹”图标，关闭比较后消失。 不跟随链接和目录联接，不会陷入循环。适合核对助手在项目副本或另一个工作树里做的修改 |
| 比较分支 | “Git: 比较当前分支与...”（源代码管理“…”菜单、带分支标签的提交右键菜单里也有）：选一个分支或标签（远程默认分支排在最前，带领先 / 落后计数），在源代码管理里出现一个“与 main 比较”分组，列出从两者共同祖先到工作区的全部更改（包括未提交、已暂存和未跟踪的文件；可以切换成“仅已提交”），每个文件的增删行数、领先 / 落后几个提交。点开是并排差异，左边是合并基础的版本，右边是可编辑的工作区文件。适合在合并之前从头审查助手在一个分支上做的全部工作。只读，随仓库变化自动刷新 |
| 工作树 | “Git: 工作树...”：列出仓库的所有工作树（分支、当前窗口、主工作树、已锁定、可清理、未提交更改数），在此窗口或新窗口打开、在终端或资源管理器中打开、锁定 / 解锁、删除；“新建工作树...”为新分支、已有分支或远程分支建一个文件夹，方便同时让多个助手各做一个任务。删除时说明会丢失多少未提交 / 未跟踪的文件并二次确认，不删除分支；拒绝删除主工作树和当前窗口打开的工作树；清理文件夹已不存在的记录。窗口在链接工作树里时状态栏有“工作树”标记 |
| 整理未推送的提交 | 提交右键菜单里的“整理提交”：修改任意一个提交的消息、把提交合并到上一个提交（消息可选上一个的、这一个的或两者合并，也可以自己改）、上移 / 下移（与相邻提交交换顺序）、拆分提交、丢弃提交。只对还没有推送到任何远程的提交开放，已推送的置灰并说明原因。改消息和合并只重写提交对象，不碰工作区和暂存区，有未提交的更改时也能做，不会产生冲突；之后的提交保留原来的作者、提交者和时间。上移 / 下移时，如果两个提交的更改互不重叠，只重建提交对象、不改动工作区；否则通过变基完成。拆分提交会回到那个提交并把它的更改放回工作区（原消息放进提交框），分几次暂存并提交后点“继续”，随时可以“中止”恢复原状。丢弃通过变基实现，需要干净的工作区，遇到冲突时由“继续 / 中止”横幅接手。确认框会说明有多少个后续提交将换哈希、哪些其他分支和标签仍指向旧提交；旧提交可以通过 reflog 找回 |
| 历史提交的操作 | 在提交历史里右键某个提交：签出分支 / 把远程分支签出为本地分支 / 签出该提交（分离 HEAD）、从此提交新建分支或标签、拣选 (cherry-pick)、还原 (revert)、把当前分支重置到此提交（软 / 混合 / 硬）、合并或删除它上面的分支、删除标签。每个会改动仓库的操作都先说明后果再确认：重置会列出将离开分支的提交数和其中未推送的个数，硬重置默认按钮是“否”并列出将丢失改动的文件数。拣选 / 还原 / 合并 / 变基因冲突停下时（包括在命令行里开始的），提交按钮下方出现横幅“正在拣选 · N 个冲突”，带“继续”和“中止”；提交消息已按 git 准备好的填入 |
| Blame | “Git: 显示/隐藏逐行作者 (Blame)”：行号左侧显示每段代码最后一次修改的提交、日期和作者，按新旧着色；未保存的修改也算在内（显示“未提交”），编辑、保存、提交、切换分支后自动更新；悬停看提交说明，单击打开该提交对此文件的更改（跟随重命名）。另有只看当前行的“Git: 查看当前行的作者 (Blame)” |
| 按块暂存 | 在工作区差异里，每个更改块旁有“暂存”和“丢弃”按钮（暂存区差异里是“取消暂存”），也在右键菜单和命令面板里；只提交审过的那部分改动。丢弃前会确认，文件有未保存的修改或在显示差异之后被别的程序改过时拒绝执行；行尾（CRLF / `core.autocrlf`）、BOM、文件编码保持不变 |
| 补丁 | “补丁: 应用剪贴板中的补丁”：把助手在聊天里给出的 diff 直接应用到工作区，统一 diff 和 OpenAI 的 `*** Begin Patch` 格式都认（后者没有行号，按上下文在当前文件里定位；定位不到或有歧义就说明是哪一处、什么都不改）——整段回答连同 ``` 围栏一起复制也行，hunk 头里写错的行数、丢了前导空格的空行、缺少 `a/` `b/` 前缀、相对子目录的路径都会自动处理；应用前列出要改的文件和增删行数，补丁对不上或涉及的文件有未保存修改时什么都不改；原本是 CRLF 的文件保持 CRLF。“补丁: 把更改复制为补丁”：把未暂存 / 已暂存 / 全部更改（含未跟踪的新文件）复制成一份 diff，贴给助手审阅 |
| 合并冲突 | 打开有冲突的文件，当前更改和传入更改各有底色，冲突上方直接点“采用当前更改 / 采用传入更改 / 保留双方更改 / 比较更改”；`Alt+F7` / `Shift+Alt+F7` 在冲突间跳转，状态栏显示剩余冲突数，可一次全部采用某一方（一步撤销）。暂存仍带冲突标记或未保存的冲突文件前会先确认 |
| 终端 | ConPTY 真终端、多标签、PowerShell 7 / Windows PowerShell / cmd / Git Bash / WSL、256 色与真彩色、5000 行回滚、选择复制、括号粘贴 |

快捷键与 VSCode 一致：`Ctrl+P`、`Ctrl+Shift+P`、`Ctrl+Shift+F`、`` Ctrl+` ``、`Ctrl+B`、`Ctrl+G`、`Ctrl+Shift+V`、`Ctrl+K V`、`Ctrl+\`、`Alt+Z` 等。完整列表在“键盘快捷方式”命令（`Ctrl+K Ctrl+S`）里。可以在 `glance.ini` 的 `[keys]` 节里改键，例如 `editor.toggleComment=Ctrl+Shift+7`。

## 构建

需要 Visual Studio（MSVC x64 工具集）、CMake ≥ 3.25 和 Ninja。本机的 CMake 和 Ninja 放在 `E:\DevTools`。

```powershell
.\build.cmd            # Release，输出 build\Release\glance.exe
.\build.cmd Debug
.\build.cmd Release dev  # 第二个参数：输出到 build\dev，便于同时保留多份构建
```

第三方源码都放在 `third_party/` 下并静态链接，各自的许可证文件随源码一起：Scintilla 和 Lexilla 为 HPND，md4c 和 libvterm 为 MIT。

## 使用

```powershell
glance.exe [文件夹] [文件[:行号]] ...     # 已有窗口在运行时，转交给合适的窗口打开
glance.exe --new-window ...              # 总是开一个新窗口
```

- 多窗口：文件交给“文件夹包含它”的窗口（没有就交给最近用过的窗口）；文件夹交给已经打开它的窗口，否则开一个新窗口，不会顶掉别的窗口正在用的文件夹。`Ctrl+Shift+N` 新建空窗口，命令面板里还有“在新窗口中打开文件夹...”

- `Ctrl+,` 打开设置列表：常用开关（主题、自动换行、保存时整理空白、备份、变更审阅等）回车即切换并立即生效，其余项在设置文件里改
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

其余命令：`folder`、`goto`、`find`、`search`、`quick`、`type`、`input`、`key`、`drop 路径`（模拟把文件拖到编辑区）、`patch 文件`（把文件里的补丁文本当作剪贴板内容来应用）、`patchdiff 0|1|2 文件`（把“复制为补丁”会复制的内容写到文件）、`patchconv 输入|输出`（把补丁文本读成的统一 diff 写到文件）、`encof 代码页 文件`（假设系统代码页是它时，这个文件会按哪个代码页读）、`view scm compare 分支|state|mode worktree|committed|open 行|off`（分支比较）、`task list|run 名称|rerun|state|kill 名称|text 名称|problems|nextproblem|parse 文件`（任务和问题）、`bookmark toggle|next|prev|list|state`（书签）、`history state|list 路径|show 路径|compare n|restore n|deleted|restoreDeleted 路径|prune`（本地历史）、`autosave state|mode off|afterDelay|onFocusChange|onWindowChange|delay 毫秒|window|focus|flush`（自动保存：状态、切换方式、模拟窗口失去焦点等）、`view editor hex.state|status|goto 偏移|select 起 止|key 键|row 行号|copytext|click X Y [shift]|prompt [文本]|reload`（十六进制查看；`copytext` 返回 `Ctrl+C` 会复制的文本，不碰剪贴板）、`foldercmp start 左|右[|eol ws all content]|state|list|open 行 [pin]|copy 行 left|right [yes]|refresh|cancel|filter 文本|opt eol|ws|all|content 0|1|kind 0-3 0|1|tree 0|1|swap|toggle 行|menu 行|select 行|close`（比较文件夹）、`foldercmp watch`（两侧是否在监视、监视的路径，以及 `autoRuns`（自动重新比较的次数）、`autoDue`、`quiet`、`scanning`）；`foldercmp state` 增加 `watch=左右 autoRuns autoDue quiet modal`（比较文件夹的自动刷新）、`text 命令名`（执行 `text.<命令名>`，返回结果标记和状态栏消息，如 `text jsonFormat`、`text base64Decode`）、`text state`（`busy=0|1 progress=已处理/总字节 last=结果标记 | 消息`）、`text cancel`、`text items`（状态栏上的进度项）、`text menu`（列出“转换”子菜单及哪些项置灰）、`text select 锚点 光标` / `addsel 锚点 光标` / `rect 锚点 光标` / `sels`（设置、读取选区，位置按字节）、`text view`（行、列、选区、版本号、能否撤销、只读…）、`text dump 文件`、`text undo` / `redo`、`text readonly 0|1`（把当前文档标为只读，测试用）（文本工具）、`view editor crumbs|crumbclick 段`（面包屑）、`view scm submodules|submodule init|update|sync 路径`（子模块）、`format which|doc|sel|state`（格式化）、`view outline state|open 行|sort 方式|filter 文本`（大纲）、`view scm commitmenu|commitwith 方式|commitopt 选项`（提交选项）、`view editor diag|diaghover 行 [列]`（编辑器里的问题）、`view editor diff.select L|R 起 止` / `diff.stagelines|unstagelines|discardlines`（行级暂存）、`worktree list|add 分支|路径|addnew 新分支|路径|remove 路径|prune|open 路径|status`（工作树）、`view explorer ctx.md 文件` / `ctx.tree 文件` / `ctx.status`（把“复制为助手上下文”的结果写到文件而不是剪贴板）、`hover X Y` / `tip` / `hover off`（悬停到窗口内某点并读出此时的提示文字，提示不会真的弹到屏幕上）、`term`、`termlink`、`theme`、`side`、`split`、`size`、`tree`、`compare 文件A|文件B`、`review`、`view explorer|search|scm|editor <操作>`（各视图的测试钩子，例如 `view scm stage <行>`、`view editor diff.hunk stage`、`view editor diff.find 文本`、`view scm graph`、`view scm menu 行`（列出某个提交的右键菜单）、`view scm commit 行 动作 [参数]`（执行其中一项，如 `cherry-pick`、`reset hard`、`branch 名字`）、`view scm remotes`、`view scm fetchprune`、`view scm op` / `continue` / `abort`、`view editor blame.info` / `blame.line N` / `blame.click N`、`view editor conflict.accept current`）、`view editor sticky`（粘性滚动状态：`on mode n top lines hover`）、`stickytext`（各固定行的文本）、`stickyrow 行号`（视图顶部为某行时会固定哪些行，不滚动）、`stickyline 行号`（把编辑器滚到该行在顶部）、`stickyclick 序号`、`stickyhover 序号|-1`、`stickywheel 序号 [delta]`、`stickyinfo`（容器和每个固定视图的位置、行高、缩放、边距、字体是否与编辑器同步）、`stickybench [步长]`（逐行测量计算耗时 p50/p99/max，并用 Scintilla 的折叠信息校验结果，返回 `violations=0` 表示全部正确）（粘性滚动）、`log state|follow 1|0|filter 标志|- 文本|filterstate|viewtext [行数]|jump [行号]|enter|cancel|bar [文本]|bartext|barkey|barstate|deco|classify 文本|verify|scroll top|end|up N|caret up|end|top|menu|menupick|note`（日志跟随与筛选：`verify` 比较文档和磁盘内容，`filter` 的标志 c 区分大小写、r 正则、v 反向）、`quit`。

`cli state`（当前的等待：`waits=N`，每项 `类型 from=git|- docs=标签;`，以及活动标签、语言、状态栏提示和文本开头）、`cli help`（`--help` 的文字）、`cli setup values`（设置命令将写入的 git 配置值）、`cli setup read`（当前的 git 全局配置，遵循 `GIT_CONFIG_GLOBAL`）。`tools\gl.ps1` / `tools\dlg.ps1` 现在从所有同路径的 glance 进程里挑有窗口的那个（`--wait` 的启动进程与实例同一个 exe 但没有窗口）。

`tools\gl.ps1` 把一串远程命令发给指定的测试实例（环境变量 `GL_EXE` 选择 exe），`tools\dlg.ps1` 用来应答该实例弹出的对话框，`tools\menu.ps1` 打开并读取、选择它的右键菜单（按命令 id 选择），三者都只向测试实例发窗口消息，不需要真实的键盘鼠标输入。启动参数 `--test-dpi=144` 让自绘界面按指定 DPI 布局，用来在普通屏幕上检查高分屏下的排版（Scintilla 编辑区仍按真实 DPI）。
