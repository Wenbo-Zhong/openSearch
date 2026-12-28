# openSearch

**0.7.2-dev** · [GPL-3.0-or-later](NOTICE.md) · [构建与使用](BUILD.md) · [查询语法](docs/query.md) · [桌面端与分页 API](docs/ui.md)

openSearch 是用 C++20 编写的本地文件名搜索工具。它在内存中维护分块索引，可以保存快照、跟踪文件变化，并在输入关键词时异步更新结果。你可以使用 wxWidgets 桌面端，也可以单独构建命令行和搜索核心。

## 快速开始

需要 CMake 3.22+、Ninja、支持 C++20 的编译器、C 编译器和 Python 3。Windows 使用 MinGW-w64 x64。Linux 和 macOS 还需要 SQLite3 和 ICU 开发文件。macOS 默认启用 efsw，需 CMake 3.27+。

在仓库根目录构建命令行程序并运行测试。

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 8
ctest --test-dir build --output-on-failure
```

在 Windows PowerShell 中试用。示例只索引仓库的 `src` 目录，数据库保存在索引范围之外。

```powershell
.\build\opensearch.exe build .\src .\build\demo.osb
.\build\opensearch.exe search .\build\demo.osb 'file: ext:cpp'
.\build\opensearch.exe search .\build\demo.osb 'path:desktop'
```

在 Linux 或 macOS 上用 `./build/opensearch` 执行相同命令，路径使用正斜杠。

## 桌面端

Windows 可选[后台索引服务](docs/service.md)。安装后普通用户打开桌面端即可查询已就绪的本地盘，也可以点击“全部磁盘”。每个卷有独立的快照和变更监听。结果按盘符分组，组内按名称排列。服务未安装时仍能打开单目录索引和离线快照。

按[桌面构建说明](BUILD.md#可选桌面构建)安装 wxWidgets 并开启 `OPENSEARCH_GUI`。在窗口点击“索引文件夹”，选择目录，再在目录外选择一个新的 `.osb` 文件。首次同步后自动监听变化。“打开索引”可查询已保存的离线快照。

| 搜索式 | 用途 |
|---|---|
| `报告 2026 !草稿` | 同时包含两个关键词，排除草稿 |
| `file: ext:pdf size:>1MiB` | 查找大于 1 MiB 的 PDF 文件 |
| `folder:项目` | 只匹配名称包含“项目”的目录 |
| `file:regex:^报告\d{4}\.pdf$` | 用正则表达式匹配文件名 |

桌面端按需加载分页结果，输入变化会取消过时查询。按 Ctrl+F 聚焦搜索框，按 Ctrl+C 复制所选路径，双击结果打开所在目录。

## 平台与索引

- Windows x64 已完成编译和真实窗口测试。普通目录模式无需卷管理员权限。可选 NTFS 后端使用 MFT 和已有的 USN 日志，需要相应卷读取权限。
- [Linux 与 macOS](docs/posix.md) 共享同一搜索核心，分别使用 inotify 和 efsw 监听目录。两端桌面构建与运行仍待实机验证。
- 支持 OSB 二进制快照和 SQLite。请把数据库放在索引根目录外，同一数据库同一时间只由一个进程打开。

[桌面测试与性能复测](docs/benchmarks.md)使用合成索引和临时目录，仓库不包含用户索引或预编译程序。

## 许可

openSearch 自有代码采用 [GNU GPL 第 3 版或任何后续版本](LICENSE)（`GPL-3.0-or-later`）。详见[项目声明](NOTICE.md)和[第三方组件许可](THIRD_PARTY.md)。
