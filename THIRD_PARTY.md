# openSearch 第三方组件

项目自有部分的授权见 [NOTICE.md](NOTICE.md) 和 [LICENSE](LICENSE)。随附第三方代码保留上游的版权和许可。PCRE2、efsw 和桌面源码包中的 wxWidgets 均保留上游归档，在构建时校验 SHA-256。

## 源码依赖

|组件|采用范围|来源与许可|
|---|---|---|
|PCRE2 10.50|启用正则时静态链接 8 位 Unicode 库，未启用 JIT|[官方源码包](https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.50/pcre2-10.50.tar.gz) · [BSD-3-Clause WITH PCRE2-exception 及其他上游说明](third_party/PCRE2-LICENCE.md)|
|efsw 1.7.5|仅 macOS 开启 OPENSEARCH_EFSW 时使用|[提交 28c417b](https://github.com/SpartanJ/efsw/tree/28c417b3ae451558b57a7edb5a6cb323468bf314) · [MIT](third_party/EFSW-LICENSE.txt)|
|wxWidgets 3.4.0|仅桌面端。Windows 开发包静态链接 core 和 base|[官方源码](https://github.com/wxWidgets/wxWidgets/releases/tag/v3.4.0) · [wxWindows Library Licence 3.1](third_party/wx/wxWidgets-LICENCE.txt) · [LGPL](third_party/wx/wxWidgets-LGPL.txt)|
|wxWidgets 附带组件|Windows 静态构建使用上游附带的 PNG、压缩与 SVG 支持|[libpng](third_party/wx/libpng-LICENSE.txt) · [zlib](third_party/wx/zlib-LICENSE.txt) · [NanoSVG](third_party/wx/NanoSVG-LICENSE.txt)|

```text
6b82c13aec938cc8187e31d067277160ebd2262524c3ecd2dbf392511d623e4d  pcre2-10.50.tar.gz
750bc7405a040c2df426e1c63bfa504f49ecfc8d7663ae5ff30deabcf892514c  efsw-1.7.5.tar.gz
374190ddb662baaa8dfd186bff75b9d484641f307f9b8da72872cf50f5a4a433  wxWidgets-3.4.0.7z
```

## 平台和编译工具链

- Windows 使用系统提供的 winsqlite3.dll、Normaliz.dll 和操作系统 API。包内不分发这些 DLL。Linux 和 macOS 使用构建环境的 [SQLite](https://sqlite.org/copyright.html) 和 [ICU](https://github.com/unicode-org/icu/blob/main/LICENSE)，重分发这些组件时按所选版本保留声明。
- 本次 Windows x64 构建使用 MinGW-w64 GCC 16.2.0，静态链接相应运行库。见 [GCC Runtime Library Exception 3.1](third_party/GCC-RUNTIME-EXCEPTION.txt)、[MinGW-w64 COPYING](third_party/MINGW-COPYING.txt) 和 [winpthreads 声明](third_party/WINPTHREADS-LICENSE.txt)。GCC 运行库例外只适用于受该例外覆盖的组件。
- 核心和 CLI 无需 GUI 框架。全部目标均不需要 Everything 或 Qt。开发工作区的独立对照脚本、研究资料和旧发行物不属于此发行包。
