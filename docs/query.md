# 文件查询

## 正则搜索

默认构建启用 PCRE2。使用 `file:regex:^报告\d{4}\.pdf$` 搜索“报告”加四位数字的 PDF 文件。匹配对象是原始名称，区分重音，默认忽略大小写。`(?-i)` 恢复大小写区分。模式中需要空格时加双引号。正则中的反斜杠原样保留，字节级的 `\C` 被禁止。可以与 `folder:`、`!`、`path:`、`ext:` 和大小条件组合。路径本身不使用正则。

每个正则条件在解析查询时只编译一次。普通条件优先筛选，正则引擎使用线程独立的匹配工作区，最后才构造路径。超过限制时整个查询报错，否定条件不会把错误当作匹配。只拥有折叠键的 C++ 调用方应使用带原始名称的 `matches_name` 四参数重载，或使用 `matches`。详情及上限见[构建与使用](../BUILD.md)。本页底部的独立编译示例没有链接 PCRE2，仅覆盖基础模式。完整测试请使用 CMake。

## 基础搜索

查询表达式使用 UTF-8。`opens::Query(expression)` 默认按 Windows 路径解释，Linux 和 macOS 使用 `opens::Query(expression, '/')`。入库时保存 `opens::fold(name)`，调用 `matches` 时传入原名、该匹配键、包含文件名的完整路径、是否目录、以字节计的大小。`needs_path()` 为假时可传空路径。多个原名可以共享同一匹配键，记录还需分别保留原名和身份信息。

|示例|含义|
|---|---|
|报告 2026 !旧|名称同时含前两个词且不含“旧”，次序不限|
|"release notes" !".bak"|双引号保留空格，! 排除一个完整条件。引号内开头的 ! 是字面量|
|file:*.txt|仅文件，按整个名称匹配。* 匹配零个或多个字符，? 匹配一个折叠后的 Unicode 码点|
|folder:备份 或 dir:备份|目录名包含“备份”。单独用 file: 或 folder: 仅限制类型|
|ext:txt;md|文件的最后一个扩展名为 txt 或 md。也可用逗号分隔，可带 . 或 *. 前缀。ext: 单独选择没有扩展名的文件，.env 算无扩展名|
|size:>=1.5MiB size:<8M|只选文件，比较字节数。支持 =、!=、>、>=、<、<=，省略运算符时精确相等|
|size:1K..2M|闭区间。K、KB 和 KiB 均按 1024，依次支持到 E。数字最多六位小数，向下取整到字节。数值与单位之间没有空格|
|path:"我的 文档" ext:pdf|在完整路径含指定片段的文件中筛选扩展名|
|src/query|含正斜线的词自动比较完整路径。带通配符时匹配整个路径，星号可以跨目录|

Windows 模式下 `src/query` 与 `src\query` 等价，均匹配含反斜线的完整路径。POSIX 模式下只有 `/` 是分隔符，`src\query` 匹配含字面反斜线的文件名。`path:src\query` 在 POSIX 模式下匹配含字面反斜线的完整路径。传入其他分隔符会抛出 `std::invalid_argument`。

普通词按子串匹配，空表达式选中全部。多条件按 AND 合并，! 紧接要取反的项。引号只负责分组，不会将 * 和 ? 转为字面量。无效大小、未闭合引号、空 path: 和孤立 ! 会抛出 std::invalid_argument。支持可选的文件名正则，不支持任意布尔表达式。

只含 ASCII 与 U+4E00 至 U+9FFF 汉字的名称走快速路径，按八字节批量转换 ASCII 大写，汉字保持原样。出现其他字符时整串回退。其余文本在 Windows 使用系统 NLS，在 Linux 和 macOS 使用 ICU。先规范分解，去掉 U+0300–036F、1AB0–1AFF、1DC0–1DFF、FE20–FE2F 的组合标记，重新组合并用不变区域小写，希腊末尾 sigma 统一为 σ。因此 café、Cafe 及分解写法可互相匹配。这种规则未定义所有语言的等价关系，例如不会把 ß 扩展成 ss。不同版本系统的 Unicode 表可能影响新字符的匹配结果。

通配匹配不递归，多线程可共享只读 Query。普通名称、扩展名、大小查询在 matches 内不构造新字符串。路径条件排在最后，先筛名称和属性，每条候选最多折叠一次完整路径。

MinGW 在目标文件之后链接 -lnormaliz。示例从工作区根运行。

~~~powershell
g++ -std=c++20 -O2 -static -Isrc src/query.cpp src/platform/windows/unicode.cpp tests/query_test.cpp -lnormaliz -o query_test.exe
.\query_test.exe
~~~

Linux 和 macOS 需要 ICU 的开发头文件和 `icu-uc`。示例使用能定位该库的 `pkg-config`。

~~~sh
c++ -std=c++20 -O2 -pthread -Isrc src/query.cpp src/platform/posix/unicode.cpp tests/query_test.cpp $(pkg-config --cflags --libs icu-uc) -o query_test
./query_test
~~~
