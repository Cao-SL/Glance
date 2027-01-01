# Glance 开发要求

给参与开发的人和 AI 助手看。这里只写长期有效的要求；细节以 [docs/DESIGN.md](docs/DESIGN.md)（设计）、[README.md](README.md)（功能、构建、远程控制）和 [tools/regress/README.md](tools/regress/README.md)（回归测试）为准。动手前先读 DESIGN.md 第 0、1 节和与改动有关的部分。

## 产品定位

Glance 是配合 Claude、ChatGPT 等助手使用的轻量编辑器，只支持 Windows，用原生 C++20 / Win32 / Direct2D / Scintilla 写成。核心是**看代码、核对改动**，写代码的辅助排在后面。

判断一个功能要不要做：如果是“助手干完活之后，人必然要亲手做的事”，就做，而且做好；如果只是“让编辑器更全”，不做。

不做的事：
- 编辑器里不内置任何 AI 功能（聊天面板、调用模型接口、启动助手的按钮都不要）。
- 不接外部语言服务器（LSP），也不捆绑第三方的。语言智能全部自研，放在 `src/lang/`，不启动外部进程。
- 不做插件系统，不跨平台，不用 WebView。

## 质量要求

- **快**：启动和打开文件要感觉不到等待。大文件、大仓库不能卡住界面。
- **省内存**：加功能时要考虑内存，没用到的功能不占内存，缓存要有上限，用完要归还。指标见 DESIGN.md 第 1 节。
- **体验完整**：不能有明显的 bug。鼠标和键盘都能操作，深色、浅色主题和高 DPI 都要正常，窗口变窄时也不能乱。
- **界面文字用中文**，用词和现有界面一致。
- **不丢用户数据**：写文件先写临时文件再替换，写之前确认文件没有被别的程序改过。会丢失内容的操作要先问用户。

## 代码约定

- 界面线程不等磁盘、网络、git 或解析。耗时的事放到后台，结果回到界面线程后，先确认文档、版本和视图都没变，再使用。
- 后台线程用 `job.h` 里的 `StartJob`、`RunSoon`、`job::Thread`、`job::Crew` 启动，不直接用 `std::thread`；要写明内存不足时怎么办。完整规则见 DESIGN.md 的“并发约定”。
- 新功能尽量放进新文件（`src/*.cpp` 会自动加入构建）。`editor.cpp`、`workbench.cpp` 等公用文件只做必要的小改动。
- 不顺手重排格式，不改无关的代码。
- 代码注释和提交信息用英文，写清楚为什么这样做。
- 加第三方组件要先商量：许可证要和 Apache-2.0 兼容，许可证文件要一起放进来，并在 README.md 里写明。能静态链接就静态链接，发布的仍是单个 exe。

## 构建

需要 Visual Studio（MSVC x64）、CMake ≥ 3.25 和 Ninja。

```powershell
.\build.cmd               # Release，输出到 build\Release
.\build.cmd Release dev   # 输出到 build\dev，几份构建可以并存
```

`build/` 和 `dist/` 不提交。用完的构建目录和临时文件要删掉。

## 测试

- 在真实的程序里试过才算完成，只编译通过不算。改了界面，要看深色和浅色主题下的截图。
- 提交前跑回归（需要 PowerShell 7 和 git）：

  ```powershell
  pwsh tools\regress\run.ps1 -exe build\Release\glance.exe
  pwsh tools\regress\run.ps1 -exe build\Release\glance.exe -only search,docs   # 只跑几组
  ```

- 新功能和修过的 bug 要在 `tools\regress\groups\` 里补上检查。检查不能依赖屏幕缩放、像素尺寸、耗时或某台机器的设置。
- 用 `-accept` 接受新结果之前，逐行看过差异。答案错了要改程序，不是改期望值。
- 手动测试时，用 `--new-window` 另开测试窗口，再用 `tools\gl.ps1` 控制（环境变量 `GL_EXE` 指向要测的 exe）。不要操作或关闭用户自己开着的 Glance，不要改用户的设置和剪贴板。
- 汇报时如实说明：测了什么、结果如何、什么没测。

## 文档

功能有变化，就同时更新 README.md 的功能表；设计或取舍有变化，更新 docs/DESIGN.md。

## 提交和推送

- 只在用户要求时提交、推送、打标签或发布。工作区里可能有别人没提交的改动，只提交自己的部分。
- **这个仓库是公开的，推上去就收不回来。** 推送前检查作者信息和全部改动，不能包含：
  - 个人邮箱、真实姓名、密码、密钥
  - 内网地址、带用户名的本机路径
  - 其他项目的名字或内容
- 提交邮箱用 GitHub 的 noreply 地址，时间用 UTC（提交时设 `TZ=UTC`）。
- 测试样例只用自己编的内容，不用真实文件。

## 发布

1. 更新版本号：`res/version.h`、`res/glance.manifest`、`installer/setup.manifest`，以及 README.md 里的安装包文件名。
2. 把 `third_party/pdfium` 换成当时最新的版本。PDF 常来自外部，旧版本可能有安全漏洞。步骤见 [third_party/pdfium/README.md](third_party/pdfium/README.md)。
3. **在空目录里**重新编译 Release。0.7.0 混进了旧的中间文件，发布后一比较分支就崩溃。
4. 用这个 exe 跑全部回归，必须全部通过。
5. 确认 exe 里没有本机路径。链接时会写入 PDB 的完整路径，可以加链接选项 `/PDBALTPATH:glance.pdb` 去掉。
6. 写好 `docs/releases/<标签>.md`（更新内容，程序里会显示），推送标签，然后在 GitHub 的 Actions 里手动运行 `release`：它从标签编译、跑检查，生成带安装包的草稿。下载草稿里的安装包核对过再公开；公开之后，已安装的 Glance 就会提示更新。
