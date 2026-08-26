#include "cpu_info.h"
#include <thread>

// 查询当前可用的 CPU 核心数。
// 使用 std::thread::hardware_concurrency()，返回操作系统上报的硬件线程数；
// 无法确定时返回 0。
unsigned int getAvailableCpuCores() {
    return std::thread::hardware_concurrency();
}
