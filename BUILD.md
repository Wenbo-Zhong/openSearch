# openSearch 0.7.2-dev

本地文件名搜索引擎，提供可选 wxWidgets 桌面端、命令行、常驻查询服务和 C++ 接口。保留自研分块索引、NTFS MFT/USN、OSB 快照和 SQLite。无 Qt 依赖。

**[GPL-3.0-or-later](NOTICE.md)** · [完整许可证](LICENSE) · [第三方声明](THIRD_PARTY.md)

## 使用桌面端

Windows 的[后台索引服务](docs/service.md)单独构建为 `opensearch-service.exe`。管理员安装一次后，普通权限启动 `opensearch-gui.exe` 会自动连接就绪的服务，显式入口为 `opensearch-gui.exe --all`。服务自动识别本地固定盘和可移动盘。下文的单库用法仍然可用。

Windows 桌面包解压后双击 `opensearch-gui.exe`。点击“索引文件夹”，先选文件夹，再选择位于该文件夹之外的 OSB 路径。可以复用同一文件夹的旧库。同步完成后会自动监听文件变化。点击“打开索引”则使用已有 OSB 或 SQLite 快照，不访问原文件夹做同步。每个数据库同时只能由一个进程打开。

在搜索框输入关键词，或试试 `报告 ext:pdf`、`folder:项目` 和 `size:>1MiB`。类型下拉框与搜索式叠加。Enter 或方向键 ↓ 选中结果，双击打开所在文件夹，右键或 Ctrl+C 复制完整路径。Ctrl+F 聚焦搜索，Ctrl+O 打开快照，Ctrl+N 索引文件夹。macOS 使用 Command。搜索进行中按 Esc 取消，完成后按 Esc 清空。底部毫秒数是后台查询及首 128 行取数时间，不包含绘制。

```powershell
.\opensearch-gui.exe .\demo.osb
.\opensearch-gui.exe .\demo.osb .\third_party
```

命令行参数依次为索引、可选的实时根目录、可选的 `--ntfs`。只有显式传入 `--ntfs` 才请求 Windows 卷后端。普通文件夹使用目录后端。关闭窗口时正在进行的建库或同步事务可能还需时间收尾。

## Windows 快速试用

解压 Windows 开发包，在 PowerShell 中切换到 `opensearch.exe` 所在目录。以下示例只索引随包的第三方许可证目录，在其外新建演示数据库。若该数据库名已使用，请换名。

```powershell
.\opensearch.exe --version
.\opensearch.exe --license
.\opensearch.exe build .\third_party .\demo.osb
.\opensearch.exe search .\demo.osb 'file:license'
.\opensearch.exe search .\demo.osb 'file:regex:^PCRE2.*\.md$'
.\opensearch.exe serve .\third_party .\demo.osb --watch
```

常驻服务从标准输入读取命令。输入 `stats` 查看当前代次，`sync` 立即同步，`validate` 核验结构，`quit` 退出。查找命令由 `find`、返回上限和查询表达式组成，用实际制表符分隔。每个数据库只绑定一个根目录。从其他进程执行离线查询前先正常退出服务。

默认普通目录模式无需卷管理员权限。Windows 的 `--backend=ntfs` 需要已有 USN 日志和卷读取权限。程序不自动提权或更改日志配置。请将数据库放在索引根之外，保留独立备份。

## 正则查询

`regex:` 针对原始文件名，启用 Unicode 并默认忽略大小写。普通词仍使用原来的子串和掩码过滤。下表为查询表达式本身，作为命令行参数时建议用单引号包裹整个表达式。

|查询|含义|
|---|---|
|`file:regex:^报告\d{4}\.pdf$`|报告后跟四位数字的 PDF 文件|
|`regex:"^年度 报告\d+" ext:pdf`|含空格的表达式与扩展名组合|
|`file: !regex:^(old\|backup)-`|排除以 old- 或 backup- 开头的文件|
|`folder:regex:(?-i)^Src$`|严格区分大小写的目录名|
|`path:资料 regex:^项目`|路径过滤加文件或目录名正则|

反斜杠按 PCRE2 语义保留。无效模式和超出资源限制的匹配会返回错误。每个查询最多 16 个模式，单个模式最多 4,096 个 UTF-8 字节，括号嵌套上限 64。每次匹配的 match limit 为 50,000，深度上限 256，堆限制 1,024 KiB。这些是单次匹配的限制，不能保证整次查询的响应时间。

## 从源码构建

从 Git 仓库根目录构建，或将 Windows 开发包所附的同版源码 ZIP 解压后进入含 `CMakeLists.txt` 的目录。使用 CMake 3.22 或更高版本、Ninja、支持 C++20 的编译器及 Python 3。默认正则构建还需要 C 编译器。Windows 使用 MinGW-w64 x64，Linux 与 macOS 需要 SQLite3 和 ICU 开发文件。macOS 默认启用 efsw，需要 CMake 3.27 或更高版本及 macOS SDK。

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 8
ctest --test-dir build --output-on-failure
```

- 增加 `-DOPENSEARCH_REGEX=OFF` 可关闭 PCRE2。此时使用正则会收到明确错误。普通查询、监听和持久化仍可使用。
- Linux 尝试 inotify 递归监听。macOS 默认使用 efsw，可通过 `-DOPENSEARCH_EFSW=OFF` 禁用。注册失败时回到定期扫描。POSIX 的在线通知无法取代重启时的目录同步。
- 默认测试不读取 NTFS 卷日志。需要获得授权并满足 Windows 实卷测试条件时才显式启用 `OPENSEARCH_TEST_LIVE_NTFS`。
- Windows 上运行 `python tools/package.py` 将从独立源码清单构建并测试后生成开发包。输出位于 `build-gpl/packages`。开发版不附带历史分析资料或第三方搜索程序。

### 可选桌面构建

使用 wxWidgets 3.2 或更高版本的 Unicode core 和 base 组件。默认关闭桌面构建，核心和命令行独立可用。Windows 采用同一套 x64 MinGW-w64 工具链。以下命令在含 `CMakeLists.txt` 的目录执行。桌面源码包包含固定的 wxWidgets 3.4.0 源码归档，可离线构建。工作区缺失该包时，脚本会从上游下载并验证 SHA-256。

```powershell
pwsh -File .\tools\build-wx.ps1
cmake -S . -B build-desktop -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPENSEARCH_GUI=ON -DwxWidgets_USE_STATIC=ON "-DCMAKE_PREFIX_PATH=$PWD/build-wx-deps/install"
cmake --build build-desktop --parallel 8
ctest --test-dir build-desktop --output-on-failure -j4
.\build-desktop\opensearch-gui.exe
```

配置时追加 `-DOPENSEARCH_TEST_GUI=ON` 可在交互式 Windows 桌面上运行真实窗口集成测试。需启用默认的 BUILD_TESTING。执行 `python tools/package.py --desktop` 会从源码包独立重建并测试，输出在 `build-desktop/packages`。打包前须使用前述脚本准备好对应的静态 wxWidgets。

在上述窗口测试配置中再加 `-DOPENSEARCH_DESKTOP_BENCH=ON` 和 `"-DOPENSEARCH_TEST_DESKTOP_INDEX=$PWD/build-desktop-data/million.osb"` 可启用 `startup_windows` 专项。此路径须指向 `desktop_fixture` 生成的既有百万合成快照。专项检查正式窗口、两个启动计时入口及首屏数据，耗时不作为通过条件。详见[首屏复测方法](docs/benchmarks.md)。

Ubuntu 可安装 `libwxgtk3.2-dev libicu-dev libsqlite3-dev` 及 C++20 工具链。macOS 可用带 Cocoa 的 wxWidgets、ICU 和 SQLite，必要时用 `CMAKE_PREFIX_PATH` 指定安装前缀。两端都可运行以下命令。系统 wxWidgets 没有 CMake 配置时通过 `wx-config` 探测。

```sh
cmake -S . -B build-desktop -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPENSEARCH_GUI=ON
cmake --build build-desktop --parallel 8
```

桌面目标为 `opensearch-gui`。macOS 生成应用程序包。当前实际编译、窗口测试和性能测量平台为 Windows x64。
