# openSearch 桌面端与分页查询

0.7.2-dev 采用 **wxWidgets（C++）**。Windows、macOS 和 Ubuntu 共用同一套窗口与控制器。自研核心 `opens_core` 保持独立，`opens_desktop` 只使用 C++ 标准库和核心接口，`opens_ui` 负责 wxWidgets 控件。命令行程序不需要 wxWidgets，桌面端不依赖 Qt。构建、参数、使用方法与快捷键见[构建说明](../BUILD.md)。

| 目标系统 | 实现 | 验证状态 |
|---|---|---|
| Windows x64 | wxMSW，MinGW-w64，wxWidgets 3.4.0 静态构建 | 已编译，已测真实窗口、目录变化与合成百万级结果 |
| macOS | wxOSX / Cocoa，CMake 应用程序包 | 未在 macOS 编译运行。需核对 Command 快捷键、中文输入、Finder 和 Retina |
| Ubuntu | wxGTK，系统 wxWidgets 3.2+ | 未在 Ubuntu 编译运行。需核对 GTK 样式、中文输入、Wayland 和 X11 |

[wxWidgets 官方平台说明](https://github.com/wxWidgets/wxWidgets/blob/3.2/README.md)和 [Ubuntu 开发包](https://packages.ubuntu.com/noble/libwxgtk3.2-dev)供部署参考。wxWidgets 使用[附带二进制分发例外的许可](https://wxwidgets.org/about/licence/)。openSearch 仍采用 [GPL-3.0-or-later](../NOTICE.md)，分发时保留对应源码和[第三方声明](../THIRD_PARTY.md)。

## 核心接口

```cpp
#include "engine.hpp"
#include <stop_token>

// e 已打开索引。在后台线程执行，调用方保留 stop_source。
opens::Result read_page(const opens::Engine& e, std::stop_token token) {
    auto session = e.search("ext:txt", token);
    return e.page(session, 50000, 128, token);
}
```

- [Engine::search](../src/engine.hpp) 返回可复制会话，保存索引身份、代次和命中总数。偏移从 0 起。超出总数或页长为 0 会返回空页，仍带总数与代次。分页结果的 `info` 与 `paths` 一一对应，包含字节大小与目录标志。原有 `find` 及 CLI 协议保留，只返回路径，`info` 为空。
- 空表达式复用分块索引已有的计数树。非空条件复用原并行过滤器，每个 512 槽的名称块保存 8 个 64 位命中位图与累计命中数。读取深页时按累计数二分跳块，定位块内置位，仅物化所需行。会话不保存记录指针，两次取页之间不持有索引读锁。
- 扫描在块内每 64 条记录检查一次停止请求，取页每 64 条命中检查一次。带停止令牌的锁等待会定期检查取消。取消抛出 `opens::SearchCancelled`。这是协作式取消，单个正则匹配仍受自身的资源上限约束。
- 提交后代次变化或使用其他引擎读取会话时抛出 `opens::StaleSearch`。调用方重新查询，并丢弃旧缓存，不能用上次的偏移直接拼接不同代次的路径。
- `Engine::position(session, full_path, token)` 接受分页返回的完整 UTF-8 路径，逐层查找精确名称，再按有序块位置及位图累计命中数得到零基行号。路径缺失或不符合条件时返回空值。代次检查和取消规则与分页一致。

## 交互与刷新

Windows 端的“全部磁盘”使用[索引服务](service.md)，结果按盘符分组，同一组按名称排序，目录列包含盘符。无参启动时检测到服务会自动连接。服务未安装或未运行时，仍可使用本地单库模式。多磁盘模式使用独立通知连接，界面显示的查询耗时包含管道往返和状态摘要。

传入索引路径时，[启动入口](../src/desktop/main.cpp)先让工作线程打开索引，再显示窗口。两步可以重叠，界面仍在主线程处理回复。直接启动空窗口和点击“打开索引”的路径保持原样。[首屏交错测试](benchmarks.md)分别测量带参数启动和窗口已就绪后打开快照，避免把两个起点的耗时混用。

[控制器](../src/desktop/controller.cpp)由单独工作线程拥有引擎、监听器和搜索会话。输入变化立即请求停止，待处理的表达式只保留最新一条。界面使用请求编号过滤已经进入事件队列的旧回复。切换索引时先关闭旧监听器。按 Esc 取消的是查询，正在执行的建库或同步仍然会完成。

实时模式在初次同步前布置监听。监听线程完成刷新、重连或遇到错误后通知控制器，连续通知可以合并。只有索引代次改变才重新查询。查询期间保留旧视图，等新代次的可见页到达后整体替换。刷新按完整路径恢复选择，文件改名、删除或不再匹配时清除选择。同一路径上的替换文件仍视为同一路径，不能据此判断文件身份。

快速滚动产生的连续缺页绘制请求由 wx 事件循环合并。处理回调时读取当时可见的行区间，优先覆盖屏幕下边缘可能只显示一部分的行。复制路径、定位选中项等主动操作可直接请求对应页。

[虚拟列表](../src/desktop/results.cpp)采用 `wxLC_REPORT | wxLC_VIRTUAL`，每页 128 条，按最近使用顺序保留最多 12 页，共 1,536 行。缓存缺页和列表预取提示只提交异步请求，队列上限 8 页。绘制回调不打开文件、不查询整个索引。目录列显示相对根目录的路径，复制时使用完整路径。双击打开所在目录，不执行文件。当前只提供名称索引顺序，不提供按大小或路径排序。

## 验证与复测

快速滚动和监听回归独立于首屏基准。按[复测方法](benchmarks.md)准备合成库，输出目录需为新路径。脚本会实际显示窗口，在结果目录内创建一组小型临时文件，退出后清理本次创建的文件。

```powershell
python -X utf8 bench/refresh_run.py build-bench build-bench/million.osb build-bench/recheck
```

开启 `OPENSEARCH_GUI` 和 `OPENSEARCH_DESKTOP_BENCH` 后编译。以下命令从源码根运行，文件和结果目录需使用新名称。保持 5 轮测试窗口可见。

```powershell
.\build-desktop\desktop_fixture.exe create .\build-desktop\demo-million.osb
python -X utf8 bench/desktop_run.py build-desktop build-desktop/demo-million.osb build-desktop/measurements --runs 5
```

[合成数据生成器](../bench/desktop_fixture.cpp)写入 100 万条文件记录和 1,110 个目录。它只建立一个临时空根目录，不在磁盘创建百万文件。验证阶段用旧接口生成全路径对照，性能阶段独立启动，避免把全量对照内存算进列表。[可见窗口测试](../bench/desktop_probe.cpp)操作正式 Frame 和列表，核对条数、跳转行、末页、回调、缓存以及快速改词后的最新命中，输出微秒和进程内存字节。测量截止于 wx 控件刷新，不包括显示器呈现。真实目录的创建、改名、删除和重启由 [Windows GUI 集成测试](../tests/gui_windows.py)单独覆盖。
