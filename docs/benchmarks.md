# Windows 桌面测试与性能复测

按[构建说明](../BUILD.md)准备 MinGW-w64 与 wxWidgets 静态库。在仓库根目录运行以下 PowerShell 命令，保持交互式桌面可见。输出需使用新路径。默认测试不会读取实卷 USN 日志。

```powershell
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPENSEARCH_GUI=ON -DOPENSEARCH_DESKTOP_BENCH=ON -DOPENSEARCH_TEST_GUI=ON -DwxWidgets_USE_STATIC=ON "-DCMAKE_PREFIX_PATH=$PWD/build-wx-deps/install"
cmake --build build-bench --parallel 8
.\build-bench\desktop_fixture.exe create .\build-bench\million.osb
.\build-bench\desktop_fixture.exe verify .\build-bench\million.osb
cmake -S . -B build-bench "-DOPENSEARCH_TEST_DESKTOP_INDEX=$PWD/build-bench/million.osb"
ctest --test-dir build-bench --output-on-failure -j3
python -X utf8 bench/desktop_run.py build-bench build-bench/million.osb build-bench/desktop --runs 5
python -X utf8 bench/refresh_run.py build-bench build-bench/million.osb build-bench/refresh --rounds 2
```

[生成器](../bench/desktop_fixture.cpp)在 OSB 中写入 1,000,000 条文件记录与 1,110 个目录，只在磁盘建立临时空根目录。验证会将分页结果与同一引擎的全量查询逐行比对。实时刷新测试另用少量临时文件。数据反映合成索引的性能，不能推算实盘 MFT 建库或 USN 重放时间。

## 启动对照

准备两个或三个含 `startup_probe.exe` 的独立构建。以下命令假定另一构建在 `build-base`。两个版本必须使用同一合成库和相同探针，且探针显示窗口和打开索引的顺序应与相应版本入口一致。

```powershell
python -X utf8 bench/startup_run.py build-bench/million.osb build-bench/ready old=build-base new=build-bench --rounds 20 --mode ready
python -X utf8 bench/startup_run.py build-bench/million.osb build-bench/launch old=build-base new=build-bench --rounds 20 --mode launch
```

[脚本](../bench/startup_run.py)交替安排进程顺序，每次启动独立可见窗口，测试前后检查文件指纹。文件缓存已预热。`ready` 从窗口就绪后打开快照计时，关注 `open_us`。`launch` 模拟带索引参数启动，关注从创建进程前到控件刷新完成的 `total_us`。工作线程与界面可重叠，阶段分位数不能直接相加。

[探针](../bench/startup_probe.cpp)在原生列表首次绘制数据后核对可见行。测量不包括显示器呈现。原始样本写入 `trials.csv`，最近秩 P50、P95 和配对差值写入 `summary.json`。
