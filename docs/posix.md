# Linux 和 macOS 的目录索引

首次运行可在工作区根目录执行下列命令。构建需要支持 C++20 的编译器与标准库、SQLite 及 ICU 的开发文件。测试使用 Python 3 标准库。

~~~sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
python3 tests/posix_test.py build/opensearch
~~~

`build`、`sync`、`serve` 默认选用目录后端，`--backend=auto` 也选用目录后端。显式指定 `--backend=ntfs` 会报错。下例把数据库放在索引树旁边。

~~~sh
demo=$(mktemp -d)
mkdir "$demo/files"
printf 'hello\n' > "$demo/files/Café.txt"
build/opensearch build "$demo/files" "$demo/index.db"
build/opensearch search "$demo/index.db" 'cafe ext:txt'
build/opensearch serve "$demo/files" "$demo/index.db" --watch
~~~

服务从标准输入读取命令，输入 `quit` 退出。单独执行 `search` 读取最后一次提交的快照，不访问原目录。请先退出占用同一数据库的服务。

## 目录范围

- 根目录必须存在且可读。初始化时将它转换为绝对规范路径，拒绝根目录本身是符号链接的情况。扫描结果不含根目录本身。
- 数据库的父目录必须存在。解析父目录中的符号链接后，逐层比较各祖先与索引根目录的文件系统身份。数据库不能位于根目录内，最终文件不能是符号链接。将整个 `/` 设为根会使本地数据库无处可放。
- 逐层使用 `openat` 和 `O_NOFOLLOW` 打开子目录，用 `fstatat` 和 `AT_SYMLINK_NOFOLLOW` 获取条目元数据。只收录普通文件和目录，跳过符号链接、设备、FIFO 和套接字。硬链接按各自路径分别索引。普通子挂载点也会遍历，请选取没有循环绑定挂载的目录树。
- 路径分隔符是 `/`，反斜线可作为文件名的一部分。名称及路径按 UTF-8 保留文件系统返回的原始拼法，匹配键另行规范化。含非法 UTF-8 名称的批次无法提交，原有已提交索引仍可查询。详见[查询语法](query.md)。

## 大小、时间与更新

普通文件的 `size` 为 `st_size` 字节，即逻辑长度，目录大小记为 0。`mtime` 记录自 Unix 纪元起的纳秒数，按 64 位取模。Linux 使用 `st_mtim`，macOS 使用 `st_mtimespec`。SQLite 以有符号整数保存相同的位模式。时间精度取决于底层文件系统。单纯权限改变或内容变化后还原原大小和修改时间，可能不会改变索引代次。

[Linux 事件源](../src/platform/posix/events.cpp)在初始建库前递归注册 inotify，使用已打开目录的 /proc/self/fd 引用，只按可靠文件提示核对分支。新增目录先补挂监听。目录移出、溢出或身份失效将重新布防与核对。监听配额不足、缺少 procfs 等情况保留每秒一次的轮询回退。

[macOS 事件源](../src/platform/posix/efsw_feed.hpp)默认使用 efsw 1.7.5。构建需要 CMake 3.27 及 macOS SDK，`-DOPENSEARCH_EFSW=OFF` 可使用轮询。回调队列上限 512 条，事件丢失、删除、无法确认的路径或硬链接会触发全树核对。

两个原生监听路径均保留 30 秒周期的安全核对。通知用于在线唤醒，不持久化事件游标。离线变更仍在启动时核对，手动执行 `sync` 可立即扫描。Windows 上的交叉编译验证只覆盖目标文件，没有运行 Linux 或 macOS 系统服务。

一次扫描持有根目录的打开描述符，提交前核对目录的设备号和 inode。遇到根目录不可用、扫描中途替换根目录或读取错误时，服务保留已发布的索引，报告 `stale` 和 `warning`，随后重试。一次成功的重新扫描可以接管原路径下的新目录。多次目录读取之间文件系统仍可能变化，后续轮询会继续核对。
