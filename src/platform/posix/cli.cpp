// SPDX-License-Identifier: GPL-3.0-or-later
#include "cli.hpp"
int main(int argc,char** argv) {
    return opens_main(std::vector<std::string>(argv,argv+argc));
}
