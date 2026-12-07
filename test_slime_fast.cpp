// 正确性验证：快速实现 vs 原始 Java 语义参考实现（isSlimeChunk）
//
// 覆盖：
//   1. 小坐标范围内逐点穷举（多组种子，含负数与 int64 极值）
//   2. 随机 int32 坐标（含 int32 边界值）
//   3. 批量接口 slimeRowZ / slimeRowX 的逐元素结果、不同长度与尾部
//
// 全部通过则返回 0，否则返回 1 并打印前若干个不一致样例。
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "h_isSlimeChunk.h"
#include "h_ring.h"
#include "h_slime_fast.h"

static uint64_t g_checks = 0;
static uint64_t g_bad = 0;

static void expect(bool got, bool want, const char* what, int64_t seed, int32_t x, int32_t z) {
    ++g_checks;
    if (got != want) {
        ++g_bad;
        if (g_bad <= 20) {
            std::printf("不一致 [%s]: seed=%lld x=%d z=%d 参考=%d 快速=%d\n", what,
                        (long long)seed, x, z, (int)want, (int)got);
        }
    }
}

// ---------- 环分解自检：连续段坐标映射必须与 ringCell 完全一致 ----------
static uint64_t g_bad_ring = 0;
static void checkRingDecomposition() {
    for (int64_t r = 0; r <= 300; ++r) {
        if (ringSize(r) != (r == 0 ? 1 : 8 * r)) { ++g_bad_ring; }
        for (int64_t idx = 0; idx < ringSize(r); ++idx) {
            int64_t eEnd = ringEdgeEnd(r, idx);
            if (idx >= eEnd || ringEdgeOf(r, idx) != ringEdgeOf(r, eEnd - 1)) ++g_bad_ring;
            if (eEnd > ringSize(r)) ++g_bad_ring;
            // 边内连续段（长度 1..16，且不跨出本边）
            for (int len = 1; len <= 16; ++len) {
                if (idx + len > eEnd) break;
                RingRun run = ringRunInfo(r, idx, len);
                for (int lane = 0; lane < len; ++lane) {
                    int off = ringRunLaneToOffset(run, len, lane);
                    auto [x, z] = ringCell(r, idx + off);
                    int64_t cx = run.axisX ? run.runStart + lane : run.otherFixed;
                    int64_t cz = run.axisX ? run.otherFixed : run.runStart + lane;
                    if (x != cx || z != cz) ++g_bad_ring;
                }
            }
        }
    }
}

int main() {
    checkRingDecomposition();
    std::printf("环分解自检（r<=300，含 1..16 长度的连续段）: %s\n",
                g_bad_ring == 0 ? "通过 ✓" : "失败 ✗");
    if (g_bad_ring != 0) return 1;

    std::printf("快速实现: %s\n", slimeImplName());

    std::mt19937_64 rng(20240521);

    std::vector<int64_t> seeds = {0, 1, -1, 42, 12345, -12345,
                                  INT64_MIN, INT64_MAX, INT64_MIN + 1,
                                  (int64_t)1 << 47, -((int64_t)1 << 47),
                                  (int64_t)1 << 32, -((int64_t)1 << 32)};
    for (int i = 0; i < 6; ++i)
        seeds.push_back((int64_t)rng());

    const int32_t kBoundary[] = {INT32_MIN, INT32_MIN + 1, INT32_MIN + 2, -1000000,
                                 -65537, -65536, -1, 0, 1, 65535, 65536, 1000000,
                                 INT32_MAX - 2, INT32_MAX - 1, INT32_MAX};

    // ---------- 1. 小范围穷举 ----------
    const int R = 300;
    for (size_t si = 0; si < seeds.size(); ++si) {
        int64_t seed = seeds[si];
        SlimeCtx ctx = makeSlimeCtx(seed);
        int lim = (si < 4) ? R : 60;  // 前几组种子做更大的范围
        for (int32_t x = -lim; x <= lim; ++x) {
            for (int32_t z = -lim; z <= lim; ++z) {
                bool want = isSlimeChunk(seed, x, z);
                expect(slimeAt(ctx, x, z), want, "slimeAt", seed, x, z);
            }
        }
        std::printf("种子 %-22lld 穷举 [-%d,%d]^2 完成，累计 %llu 点，不一致 %llu\n",
                    (long long)seed, lim, lim, (unsigned long long)g_checks,
                    (unsigned long long)g_bad);
    }

    // ---------- 2. 随机与边界坐标 ----------
    for (size_t si = 0; si < seeds.size(); ++si) {
        int64_t seed = seeds[si];
        SlimeCtx ctx = makeSlimeCtx(seed);
        for (int i = 0; i < 200000; ++i) {
            int32_t x = (int32_t)rng();
            int32_t z = (int32_t)rng();
            expect(slimeAt(ctx, x, z), isSlimeChunk(seed, x, z), "slimeAt-rnd", seed, x, z);
        }
        for (int32_t x : kBoundary) {
            for (int32_t z : kBoundary) {
                expect(slimeAt(ctx, x, z), isSlimeChunk(seed, x, z), "slimeAt-bnd", seed, x, z);
            }
        }
    }

    // ---------- 3. 批量接口 ----------
    std::vector<uint8_t> buf;
    for (size_t si = 0; si < seeds.size(); ++si) {
        int64_t seed = seeds[si];
        SlimeCtx ctx = makeSlimeCtx(seed);
        for (int n = 1; n <= 40; ++n) {
            buf.assign(n + 16, 0xAA);
            // 沿 z 的三类起点：普通、边界附近（不越界）、随机
            const int32_t zStarts[] = {0, -37, 12345, INT32_MAX - n, INT32_MIN};
            for (int32_t z0 : zStarts) {
                const int32_t x = (int32_t)(rng() % 2000001) - 1000000;
                slimeRowZ(ctx, x, z0, n, buf.data());
                for (int i = 0; i < n; ++i) {
                    int32_t z = (int32_t)((int64_t)z0 + i);
                    expect(buf[i] != 0, isSlimeChunk(seed, x, z), "slimeRowZ", seed, x, z);
                }
                for (int i = n; i < n + 16; ++i)
                    if (buf[i] != 0xAA) { ++g_bad; std::printf("越界写入! rowZ n=%d i=%d\n", n, i); }
            }
            buf.assign(n + 16, 0xAA);
            const int32_t xStarts[] = {0, -37, 999, INT32_MAX - n, INT32_MIN};
            for (int32_t x0 : xStarts) {
                const int32_t z = (int32_t)(rng() % 2000001) - 1000000;
                slimeRowX(ctx, x0, z, n, buf.data());
                for (int i = 0; i < n; ++i) {
                    int32_t x = (int32_t)((int64_t)x0 + i);
                    expect(buf[i] != 0, isSlimeChunk(seed, x, z), "slimeRowX", seed, x, z);
                }
                for (int i = n; i < n + 16; ++i)
                    if (buf[i] != 0xAA) { ++g_bad; std::printf("越界写入! rowX n=%d i=%d\n", n, i); }
            }
        }
        // 较长的行（覆盖多处 8 元素块与尾部）
        for (int len : {8, 9, 15, 16, 17, 127, 128, 129, 1000}) {
            std::vector<uint8_t> big((size_t)len);
            const int32_t x = (int32_t)(rng() % 100000) - 50000;
            const int32_t z0 = (int32_t)(rng() % 100000) - 50000;
            slimeRowZ(ctx, x, z0, len, big.data());
            for (int i = 0; i < len; ++i)
                expect(big[i] != 0, isSlimeChunk(seed, x, z0 + i), "slimeRowZ-long", seed, x, z0 + i);
            const int32_t x0 = (int32_t)(rng() % 100000) - 50000;
            const int32_t z = (int32_t)(rng() % 100000) - 50000;
            slimeRowX(ctx, x0, z, len, big.data());
            for (int i = 0; i < len; ++i)
                expect(big[i] != 0, isSlimeChunk(seed, x0 + i, z), "slimeRowX-long", seed, x0 + i, z);
        }
    }

    // ---------- 4. 预筛掩码接口（含 FromBase 变体） ----------
    for (size_t si = 0; si < seeds.size(); ++si) {
        int64_t seed = seeds[si];
        SlimeCtx ctx = makeSlimeCtx(seed);
        for (int trial = 0; trial < 400; ++trial) {
            const int32_t x0 = (int32_t)(rng() % 200001) - 100000;
            const int32_t z0 = (int32_t)(rng() % 200001) - 100000;
            const int n = 1 + (int)(rng() % 16);
            const int want = (int)(rng() % 2);
            uint32_t mx = slimeMask16X(ctx, x0, z0, n, want);
            uint32_t mxb = slimeMask16XFromBase(slimeFixedAxisBase(ctx, z0, false), x0, n, want);
            uint32_t mz = slimeMask16Z(ctx, x0, z0, n, want);
            uint32_t mzb = slimeMask16ZFromBase(slimeFixedAxisBase(ctx, x0, true), z0, n, want);
            for (int t = 0; t < n; ++t) {
                bool sx = isSlimeChunk(seed, x0 + t, z0);
                bool sz = isSlimeChunk(seed, x0, z0 + t);
                int bx = (int)((mx >> t) & 1), bxb = (int)((mxb >> t) & 1);
                int bz = (int)((mz >> t) & 1), bzb = (int)((mzb >> t) & 1);
                int ex = (sx == (want != 0)) ? 1 : 0;
                int ez = (sz == (want != 0)) ? 1 : 0;
                if (bx != ex || bxb != ex || bz != ez || bzb != ez) {
                    ++g_bad;
                    if (g_bad <= 20)
                        std::printf("掩码不一致: seed=%lld x0=%d z0=%d n=%d t=%d\n",
                                    (long long)seed, x0, z0, n, t);
                }
                ++g_checks;
            }
            // 高位必须为 0（不得污染 n 以上的位）
            if ((mx >> n) != 0 || (mz >> n) != 0 || (mxb >> n) != 0 || (mzb >> n) != 0) {
                ++g_bad;
                std::printf("掩码高位非 0: n=%d\n", n);
            }
        }
    }

    std::printf("\n合计验证 %llu 个点，不一致 %llu 个\n", (unsigned long long)g_checks,
                (unsigned long long)g_bad);
    std::printf("%s\n", g_bad == 0 ? "结论: 快速实现与参考实现逐位一致 ✓" : "结论: 存在不一致 ✗");
    return g_bad == 0 ? 0 : 1;
}
