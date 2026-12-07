#ifndef H_SCAN_RING_H
#define H_SCAN_RING_H

#include <atomic>
#include <cstdint>
#include <vector>

#include "h_slime_fast.h"

// ===========================================================================
// 环形（ring）搜索：从 (0,0) 出发按方块环由内向外螺旋，
// 第一次命中即为"离原点最近"的解，找到即停。
// ===========================================================================

struct RingOptions {
    int64_t maxRadius = 100000;    // 搜索 |x|,|z| <= maxRadius 的锚点
    int threads = 1;               // 批内并行线程数
    bool useRefPredicate = false;   // true: 用原始 LCG 逐点实现（对照验证用）
    bool verbose = true;            // 输出进度与各线程命中信息
};

struct RingResult {
    bool found = false;
    int64_t x = 0, z = 0;      // 命中的锚点（最近解）
    uint64_t cellsEvaluated = 0;   // 判定的区块数（含 SIMD 预筛）
    bool aborted = false;          // 是否被用户中断
};

// pattern[i][j]：1 = 必须为史莱姆，0 = 必须为非史莱姆，-1 = 通配（对应 (x+i, z+j)）
// stopFlag 置位后会在批边界安全退出。
RingResult scanByRings(const SlimeCtx& ctx, int64_t worldSeed,
                       const std::vector<std::vector<int>>& pattern, const RingOptions& opt,
                       const std::atomic<bool>& stopFlag);

#endif
