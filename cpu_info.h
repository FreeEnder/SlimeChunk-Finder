#ifndef CPU_INFO_H
#define CPU_INFO_H

// 查询当前可用的 CPU 核心数（硬件线程数）。
// 无法确定时返回 0，调用方应做兜底处理。
unsigned int getAvailableCpuCores();

#endif
