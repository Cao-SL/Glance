# Glance 设计文档（v0.2 · 原生 C++）

> v0.1 是 Tauri + WebView 原型，已保存在 git 标签 `tauri-prototype`。
> v0.2 按需求改为**纯原生 C++ / Win32**，只支持 Windows，不使用任何网页技术。

## 1. 目标

| 目标 | 指标 |
| --- | --- |
| 轻量 | 单个 exe（静态链接，无运行时依赖），体积 < 6 MB |
| 省内存 | 空窗口 < 25 MB；打开中型仓库 + 若干文件 < 60 MB |
| 快 | 冷启动 < 200 ms；打开 10 GB 文件 < 1 s 可浏览 |
| 看代码 | 100+ 语言高亮、折叠、查找替换、多光标、编码识别 |
| 大文件 | GB 级文件可浏览、搜索、跳转，支持少量编辑后保存 |
| 文档 | Markdown 原生渲染预览（不使用 WebView） |
| Git | 状态、暂存、提交、分支、拉取/推送、Diff、历史 |
| 终端 | ConPTY 真终端，多标签，pwsh / PowerShell / cmd / Git Bash |

非目标（本阶段）：跨平台、HTML 页面预览、插件系统、LSP（后续考虑）。

## 2. 调研与选型

| 方案 | 结论 |
| --- | --- |
| Fork Notepad++（Win32 + Scintilla, GPL） | 成熟，但代码陈旧庞大、终端/Git/预览都要另做，大文件同样受 Scintilla 限制 |
| Kate（Qt + KDE Frameworks） | 功能接近，但依赖重、Windows 构建复杂 |
| NotepadNext / Exorcist（Qt） | Qt 运行库 30–50 MB，内存 60 MB+ |
| **自研：Win32 + Direct2D + Scintilla** | **最小体积/内存；只需自己写 UI 外壳** ✅ |

借用的开源组件（全部源码内置于 `third_party/`，静态链接）：

| 组件 | 用途 | 许可 |
| --- | --- | --- |
| Scintilla 5.6.9 | 代码编辑控件（Notepad++、SciTE 同款） | HPND (MIT-like) |
| Lexilla 5.5.5 | 120+ 种语言词法高亮 | HPND |
| libvterm 0.3.3 | VT220/xterm 终端仿真（Neovim、Qt Creator 同款） | MIT |
| md4c 0.5.3 | CommonMark + GFM 解析 | MIT |
| Codicons 字体 | 界面图标 | CC BY 4.0 |
| Windows ConPTY / Direct2D / DirectWrite / WIC | 系统 API | — |
| git CLI | Git 操作（解析 porcelain v2） | — |

## 3. 架构

```
┌──────────────────────── MainWindow (Win32, 布局 + 分隔条 + 快捷键) ───────────────────────┐
│ ActivityBar │ Sidebar: Explorer / Search / Git │ EditorGroup ×2                             │
│  (D2D)      │  (D2D 虚拟列表 + 原生 EDIT)       │  TabBar (D2D)                               │
│             │                                  │  ├─ Scintilla      普通文件（< 64 MB）     │
│             │                                  │  ├─ HugeView       大文件（mmap 引擎）     │
│             │                                  │  ├─ MarkdownView   原生 Markdown 渲染      │
│             │                                  │  └─ Scintilla+diff Git Diff                │
│             │                                  ├─ Panel: TerminalView (ConPTY + libvterm)  │
│ StatusBar (D2D)                                                                             │
└─────────────────────────────────────────────────────────────────────────────────────────────┘
   后台线程：文件索引 · 全局搜索 · 大文件行索引 · git 命令 · 终端读取 · 目录监听
   线程 → UI：RunOnUI(lambda)（队列 + PostMessage）
```

* **UI 外壳**：每个区域是一个子窗口，自绘（Direct2D + DirectWrite），统一主题色；文本输入框用原生 EDIT（自定义配色）。图标来自内嵌的 Codicons 字体（DirectWrite 内存字体集）。暗色菜单/滚动条使用系统暗色主题。
* **编辑器**：每个编辑组一个 Scintilla 窗口，标签切换用 `SCI_SETDOCPOINTER` 换文档（每个文件保留自己的撤销历史，不重复创建窗口）。高亮颜色按 Lexilla 的 *lexical class 标签*（comment / keyword / literal string …）统一映射，所有语言自动适配深浅主题。
* **编码**：BOM → UTF-8 校验 → 系统代码页（中文系统为 GBK）；内部统一 UTF-8，保存时按原编码写回；可在状态栏切换编码重新打开/保存。

## 4. 大文件引擎（HugeDoc）

文件 ≥ 64 MB（可配置）时不进入 Scintilla，改用专用引擎：

1. **内存映射**：`CreateFileMapping` 只读映射整个文件（64 位地址空间），共享读写打开，不锁文件（日志可继续写入）。
2. **稀疏行索引**：后台线程用 `memchr` 扫描换行，每 64 行记录一次偏移（1 亿行 ≈ 12 MB 索引）；扫描期间即可浏览，行数逐步更新。超长行（无换行的压缩 JSON 等）每 16 KB 软折断，避免单行撑爆渲染。
3. **按需渲染**：只解码、排版可见的几十行（DirectWrite），滚动/跳转与文件大小无关。
4. **少量编辑**：行级补丁表（原文件行区间 → 新文本行），支持输入、删除、换行、粘贴、撤销；保存时流式写出到临时文件再原子替换。
5. **搜索**：后台流式扫描（Boyer-Moore-Horspool / 大小写不敏感 / 正则），可取消，带进度；查找下一个从光标处开始。
6. 日志友好：ERROR / WARN / INFO 等级着色。

## 5. 其他模块

| 模块 | 实现要点 |
| --- | --- |
| 资源管理器 | 懒加载目录树，扁平化虚拟列表；Git 状态着色；新建/重命名/删除（回收站）/在资源管理器中显示；`ReadDirectoryChangesW` 监听刷新 |
| 快速打开 / 命令面板 | 文件列表来自 `git ls-files -co --exclude-standard`（非仓库则遍历并跳过 node_modules 等），模糊匹配打分；`>` 命令、`:` 跳行 |
| 全局搜索 | 后台线程逐文件扫描（跳过二进制），字面量/全字/大小写/正则，包含/排除通配，结果按文件分组 |
| Git | 后台调用 git CLI（无窗口），porcelain v2 解析；暂存/取消/丢弃/提交/amend/分支/拉取/推送；Diff 用 Scintilla diff 词法器展示 |
| 终端 | ConPTY 管道 + 读取线程 → libvterm 屏幕模型 → D2D 按单元格批量绘制；滚动回看、选择复制、粘贴、宽字符 |
| Markdown 预览 | md4c 解析为块（标题/段落/列表/引用/代码/表格/分隔线/任务列表）→ DirectWrite 富文本排版；编辑时实时刷新；相对 .md 链接跳转 |
| 单实例 | 第二次启动通过 `WM_COPYDATA` 把要打开的文件交给已运行的窗口 |
| 设置/会话 | INI 文件（exe 旁的 `glance.ini` 优先，便携模式；否则 `%APPDATA%\Glance`） |

## 6. 性能策略

* 静态链接 + `/O2` + LTCG；无脚本引擎、无浏览器内核。
* 所有 IO（目录、搜索、git、行索引）在后台线程；UI 线程只做排版与绘制。
* 一个编辑组只有一个 Scintilla 窗口；未激活的标签只是一个文档对象。
* 大文件全部惰性：映射不读入、只排版可见行。
* 列表（文件树、搜索结果、Git 列表）全部虚拟化，只绘制可见行。

## 7. 路线图

* v0.2（本版）：上述全部基础功能。
* v0.3：并排 Diff、提交历史图、大纲/符号跳转、Markdown 图片、设置界面。
* v0.4：LSP（跳转定义/悬停）、多窗口。
