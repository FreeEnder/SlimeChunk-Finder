#ifndef H_SCAN_STRIP_H
#define H_SCAN_STRIP_H

#include <atomic>
#include <cstdint>
#include <vector>

#include "h_slime_fast.h"

// ===========================================================================
// 逐条（strip / 行优先）扫描
// ---------------------------------------------------------------------------
// 与环形搜索不同，这里按 z 分行、行内沿 x 连续扫描整个半径区域：
//
//   for z in [-R, R]:
//       for x in [-R, R]:   判断锚点 (x, z) 处 H×W 区域是否与模板一致
//
// 这样做的好处（也是它的全部意义）：
//   * 一整条线上的区块只沿 x 变化，F(x) 与 z 无关 → 整条线只算一次；
//   * 判定的结果可以直接打包成比特位图，模板匹配退化成几十个 移位/与 指令，
//     逐格比对与提前退出完全不需要了；
//   * 每条线的区块只判定一次，没有环形搜索里的重复候选检查开销。
//
// 由于不再走"由内向外"的顺序，无法保证第一次命中就是最近的；因此这里扫描完
// 整个区域（或用户中断），并保留"最接近 (0,0)"（按环距离，同距离时按环内序号，
// 与环形搜索的顺序完全一致）的那个结果。
// ===========================================================================

struct StripOptions {
    int64_t maxRadius = 100000;  // 扫描 |x| <= R, |z| <= R 的锚点区域
    int threads = 1;
    bool useRefPredicate = false;  // true: 用原始 LCG 实现填位图（仅用于对照验证）
    bool verbose = true;
};

struct StripResult {
    bool found = false;
    int64_t x = 0, z = 0;   // 最接近的命中锚点
    uint64_t matches = 0;       // 命中的锚点总数
    uint64_t cellsEvaluated = 0;  // 判定的区块数（每格只判一次）
    uint64_t rowsScanned = 0;
    bool aborted = false;       // 是否被用户中断
};

// pattern[i][j]：1 = 必须为史莱姆，0 = 必须为非史莱姆，-1 = 通配
// stopFlag 置位后各线程会在行边界安全退出（用于 Ctrl-C）。
StripResult scanByStrips(const SlimeCtx& ctx, int64_t worldSeed,
                         const std::vector<std::vector<int>>& pattern,
                         const StripOptions& opt, const std::atomic<bool>& stopFlag);

// 环距离与环内序号（与环形搜索的遍历顺序一致，用于比较"谁更近"）
int64_t stripRingDist(int64_t x, int64_t z);
int64_t stripRingIndex(int64_t x, int64_t z);

#endif
