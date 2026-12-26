// SPDX-License-Identifier: GPL-3.0-or-later
#include "win.hpp"
#include "cli.hpp"
#include <windows.h>
#include <iostream>

int wmain(int argc,wchar_t** argv) {
    auto in=GetConsoleCP(), out=GetConsoleOutputCP();
    if (in) SetConsoleCP(CP_UTF8);
    if (out) SetConsoleOutputCP(CP_UTF8);
    int result=1;
    try {
        std::vector<std::string> args;
        for (int i=0;i<argc;++i) args.push_back(opens::utf8(argv[i]));
        result=opens_main(args);
    } catch (...) { std::cout << R"({"ok":false,"error":"Invalid UTF-16 arguments"})" << '\n'; }
    if (out) SetConsoleOutputCP(out);
    if (in) SetConsoleCP(in);
    return result;
}
