# 构建、第三方组件和项目数据

## 构建

需要 Visual Studio（MSVC x64 工具集）、CMake ≥ 3.25 和 Ninja。CMake 和 Ninja 要在 `PATH` 里，或者放在 D 盘或 E 盘的 `DevTools\cmake` 和 `DevTools\ninja` 下。

```powershell
.\build.cmd            # Release，输出 build\Release\glance.exe 和安装包 build\Release\Glance-Setup.exe
.\build.cmd Debug
.\build.cmd Release dev  # 第二个参数：输出到 build\dev，便于同时保留多份构建
```

## 第三方组件

第三方源码都放在 `third_party/` 下并静态链接，各自的许可证文件随源码一起：Scintilla 和 Lexilla 为 HPND，md4c 和 libvterm 为 MIT。

`third_party/pdfium/` 是 PDF 引擎 PDFium 的 Windows 预编译版（来自 pdfium-binaries，未作修改，不含 JavaScript 和 XFA），BSD / Apache-2.0 许可，它和它所含各库的许可证在 `bin\licenses\`，版本、来源和校验值记在 [third_party/pdfium/README.md](../third_party/pdfium/README.md)。DLL 连同许可证压缩成一个资源嵌进 `glance.exe`（约 3 MB），第一次打开 PDF 时解压到设置目录下的 `pdfium\<版本指纹>\`，加载前核对 SHA-256；不打开 PDF 就不会加载。PDF 常来自外部，每次发布 Glance 前应换成当时最新的 PDFium。

`res/tslib/` 是 TypeScript 6.0.3 自带的语言与浏览器类型声明（`lib.*.d.ts`，ES 与 DOM 部分，未作修改），Apache-2.0 许可，`LICENSE.txt` 和 `ThirdPartyNoticeText.txt` 与文件放在一起。构建时由 `tools/packlib.cpp` 压缩成一个资源嵌进 `glance.exe`（约 0.3 MB）；TS/JS 项目自己没有安装 `typescript` 包时，第一次需要内置类型，Glance 把它们连同许可文件解压到设置目录下的 `tslib\<版本指纹>\`（文件带只读属性，避免被误改），跳转到内置类型的定义时打开的就是这里的文件。项目里装了 `typescript` 包时用项目自己的那份。

`res/typeshed/` 是 typeshed 的 Python 标准库类型声明（`stdlib/*.pyi`，未作修改，所取的提交记在 `commit.txt`），Apache-2.0 许可，`LICENSE` 与文件放在一起。同样压缩成一个资源嵌进 `glance.exe`（约 0.4 MB），第一次需要时解压到设置目录下的 `typeshed\<版本指纹>\`，以只读方式打开。

## 语言功能用到的数据

C# 里跳转到 .NET 框架或项目引用的程序集里的类型和成员时，Glance 按程序集的元数据生成一个 C# 声明文件（只有签名和文档注释，没有实现），放在设置目录下的 `metadata\source\<程序集>-<指纹>\`，用到哪个类型才生成哪个；`metadata\names\` 里是程序集的类型名表，用来避免每次打开全部程序集。两个目录都可以随时删除，会按需重新生成。这些声明文件和内置的 `lib.*.d.ts` 在编辑器里以只读方式打开。

C / C++ 的包含目录和宏定义按这个顺序取：`compile_commands.json`、`.vscode\c_cpp_properties.json`、`.vcxproj`（连同它引用的 `.props`）、`CMakeLists.txt`（直接读文件，不运行 CMake），都没有就按文件周围的目录猜。系统头文件目录是本机安装的 MSVC 和 Windows SDK 的（从注册表和 Visual Studio 的安装记录里找；设置了 `INCLUDE` 环境变量时以它为准）。整个过程不启动编译器或其他程序，工程文件改动后几秒内生效。没有扩展名的标准库头文件（`vector`、`string`）按 C++ 打开。

## 回归测试

```powershell
pwsh tools\regress\run.ps1 -exe build\Release\glance.exe
pwsh tools\regress\run.ps1 -exe build\Release\glance.exe -only search,docs   # 只跑几组
```

需要 PowerShell 7 和 git。说明见 [tools/regress/README.md](../tools/regress/README.md)，测试用的远程命令见 [REMOTE.md](REMOTE.md)。
