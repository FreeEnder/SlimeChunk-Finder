#ifndef H_RING_H
#define H_RING_H

#include <cstdint>
#include <utility>

// ===========================================================================
// 方块环（按 max(|x|,|z|) 分层）上的坐标分解
// ---------------------------------------------------------------------------
// 第 r 环包含所有 max(|x|,|z|) == r 的锚点，共 8r 个（r=0 时 1 个）。
// 环内按顺时针顺序编号 idx ∈ [0, ringSize(r))：
//   边 0（顶）：x 从左到右递增，z = -r
//   边 1（右）：z 从上到下递增，x = r
//   边 2（底）：x 从右到左递减，z = r
//   边 3（左）：z 从下到上递减，x = -r
// 四条边各自是一段“坐标沿单轴线性变化”的连续段，便于向量化。
// ===========================================================================

// 第 r 环上的格子总数
static inline int64_t ringSize(int64_t r) { return r == 0 ? 1 : 8 * r; }

// 第 r 环上第 idx 个格子的坐标
static inline std::pair<int64_t, int64_t> ringCell(int64_t r, int64_t idx) {
    if (r == 0) return {0, 0};
    int64_t side = 2 * r + 1;  // 顶行格数
    if (idx < side) return {-r + idx, -r};
    idx -= side;
    if (idx < 2 * r) return {r, -r + 1 + idx};
    idx -= 2 * r;
    if (idx < 2 * r) return {r - 1 - idx, r};
    idx -= 2 * r;
    return {-r, r - 1 - idx};
}

// idx 所在边的编号（0..3）。各边 idx 区间：
//   边 0: [0, 2r+1)    边 1: [2r+1, 4r+1)
//   边 2: [4r+1, 6r+1) 边 3: [6r+1, 8r)
static inline int ringEdgeOf(int64_t r, int64_t idx) {
    if (r == 0) return 0;
    if (idx < 2 * r + 1) return 0;
    if (idx < 4 * r + 1) return 1;
    if (idx < 6 * r + 1) return 2;
    return 3;
}

// 包含 idx 的那条边的 idx 上界（开区间）
static inline int64_t ringEdgeEnd(int64_t r, int64_t idx) {
    if (r == 0) return 1;
    switch (ringEdgeOf(r, idx)) {
        case 0: return 2 * r + 1;
        case 1: return 4 * r + 1;
        case 2: return 6 * r + 1;
        default: return 8 * r;
    }
}

// 一段连续锚点（同一环、同一条边、共 len 个，起点 idx）的几何描述：
//   * 变化轴：axisX = true 表示 x 随 idx 变化（z 固定），否则 z 随 idx 变化
//   * 方向：inc = true 表示随 idx 递增，否则递减
//   * runStart：变化轴上的起点坐标（总是按“递增”方向给出，便于向量化）
//   * otherFixed：另一轴的固定坐标
//   * 递减段中，runStart + lane 对应的锚点 idx 为 idx + (len-1-lane)
struct RingRun {
    bool axisX;
    bool inc;
    int64_t runStart;
    int64_t otherFixed;
};

static inline RingRun ringRunInfo(int64_t r, int64_t idx, int len) {
    RingRun out{};
    switch (ringEdgeOf(r, idx)) {
        case 0:  // 顶：x = -r + idx，z = -r，x 递增
            out.axisX = true;
            out.inc = true;
            out.runStart = -r + idx;
            out.otherFixed = -r;
            break;
        case 1:  // 右：z = idx - 3r，x = r，z 递增
            out.axisX = false;
            out.inc = true;
            out.runStart = idx - 3 * r;
            out.otherFixed = r;
            break;
        case 2:  // 底：x = 5r - idx，z = r，x 递减（按递增序求值时从段尾开始）
            out.axisX = true;
            out.inc = false;
            out.runStart = 5 * r - idx - len + 1;
            out.otherFixed = r;
            break;
        default:  // 左：z = 7r - idx，x = -r，z 递减
            out.axisX = false;
            out.inc = false;
            out.runStart = 7 * r - idx - len + 1;
            out.otherFixed = -r;
            break;
    }
    return out;
}

// 16 位掩码的位反转表（编译期生成）：用于把"递减边按递增序求值"的结果
// 还原成环内序号顺序。
struct RingRevBits16 {
    uint16_t t[1 << 16];
    constexpr RingRevBits16() : t() {
        for (int i = 0; i < (1 << 16); ++i) {
            int r = 0;
            for (int b = 0; b < 16; ++b)
                if (i >> b & 1) r |= 1 << (15 - b);
            t[i] = static_cast<uint16_t>(r);
        }
    }
    constexpr uint16_t operator[](uint32_t i) const { return t[i & 0xFFFF]; }
};
static constexpr RingRevBits16 REVERSE_BITS_16{};

// 一段连续锚点中，第 lane 个（递增序）坐标对应的锚点 idx 偏移
static inline int ringRunLaneToOffset(const RingRun& run, int len, int lane) {
    return run.inc ? lane : (len - 1 - lane);
}

#endif
