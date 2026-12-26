// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <functional>
namespace opens {
// The caller participates. Completion (including failures) joins all tasks.
void parallel(std::size_t count, const std::function<void()>& work);
}
