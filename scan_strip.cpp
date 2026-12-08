#include "h_scan_strip.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

#include "h_isSlimeChunk.h"

namespace {

// 从一个位图里取出从 pos 开始的 64 位（pos 任意）
static inline uint64_t extract64(const uint64_t* bits, int64_t pos) {
    const uint64_t w = static_cast<uint64_t>(pos) >> 6;
    const int s = static_cast<int>(pos & 63);
    if (s == 0) return bits[w];
    return (bits[w] >> s) | (bits[w + 1] << (64 - s));
}

// 单个候选的"接近程度"比较：先比环距离，再比环内序号（与环形搜索顺序一致）
static inline bool closer(int64_t x, int64_t z, int64_t bx, int64_t bz, bool hasBest) {
    if (!hasBest) return true;
    const int64_t d = stripRingDist(x, z), bd = stripRingDist(bx, bz);
    if (d != bd) return d < bd;
    return stripRingIndex(x, z) < stripRingIndex(bx, bz);
}

// 位图某一行（固定 z）中的一个必需单元格：该 z 偏移上的 x 偏移与所需状态
struct CellReq {
    int xOff;  // x 偏移
    int need;  // 1 / 0
};

}  // namespace

int64_t stripRingDist(int64_t x, int64_t z) { return std::max(x < 0 ? -x : x, z < 0 ? -z : z); }

int64_t stripRingIndex(int64_t x, int64_t z) {
    const int64_t r = stripRingDist(x, z);
    if (r == 0) return 0;
    if (z == -r) return x + r;       // 顶边：x 递增
    if (x == r) return 3 * r + z;    // 右边：z 递增
    if (z == r) return 5 * r - x;    // 底边：x 递减
    return 7 * r - z;                // 左边：z 递减
}

StripResult scanByStrips(const SlimeCtx& ctx, int64_t worldSeed,
                         const std::vector<std::vector<int>>& pattern,
                         const StripOptions& opt, const std::atomic<bool>& stopFlag) {
    // 模板约定：pattern[i][j] 对应区块 (x + j, z + i)
    //   i = 行号 = z 偏移（模板的"高"），j = 列号 = x 偏移（模板的"宽"）——
    //   与地图视图一致（x 向右、z 向下），所以模板文件里的图就是世界里看到的图。
    const int zExtent = static_cast<int>(pattern.size());       // 高：模板在 z 方向覆盖
    const int xExtent = static_cast<int>(pattern[0].size());    // 宽：模板在 x 方向覆盖
    const int64_t R = opt.maxRadius;
    const int T = std::max(1, opt.threads);

    // 位图行（固定 z = 锚点 z + i）上需要的单元格：x 偏移 j 与所需状态
    std::vector<std::vector<CellReq>> req(zExtent);
    bool anyReq = false;
    for (int i = 0; i < zExtent; ++i)
        for (int j = 0; j < xExtent; ++j)
            if (pattern[i][j] >= 0) {
                req[i].push_back(CellReq{j, pattern[i][j]});
                anyReq = true;
            }

    StripResult total;
    if (!anyReq) {
        // 模板全是通配：任何锚点都匹配，(0,0) 就是最近的解
        total.found = true;
        total.x = total.z = 0;
        total.matches = (2 * R + 1) * (2 * R + 1);
        return total;
    }

    const int64_t anchorWidth = 2 * R + 1;  // 锚点 x 区间 [-R, R] 的长度

    std::vector<uint64_t> localMatches(T, 0), localCells(T, 0), localRows(T, 0);
    // 进度显示用：各线程已完成行数（原子，避免与主线程竞争）
    std::vector<std::atomic<uint64_t>> progressRows(T);
    for (auto& a : progressRows) a.store(0, std::memory_order_relaxed);
    std::vector<int64_t> localBestX(T, 0), localBestZ(T, 0);
    std::vector<char> localFound(T, 0);
    std::mutex doneMutex;
    std::condition_variable doneCv;
    int finished = 0;  // 已完成的工作线程数（由 doneMutex 保护）
    auto markFinished = [&] {
        {
            std::lock_guard<std::mutex> lk(doneMutex);
            ++finished;
        }
        doneCv.notify_all();
    };

    auto worker = [&](int tid) {
        const int64_t aLo = -R + anchorWidth * tid / T;
        const int64_t aHi = -R + anchorWidth * (tid + 1) / T - 1;
        if (aLo > aHi) {
            markFinished();
            return;
        }
        // 本线程负责的单元格 x 范围：锚点范围右扩 H-1（模板在 x 方向覆盖 H 个区块）
        const int64_t cellLo = aLo;
        const int64_t lenCells = (aHi + xExtent - 1) - cellLo + 1;
        const int words = static_cast<int>((lenCells >> 6) + 2);
        const int64_t anchorsInSlice = aHi - aLo + 1;
        const int anchorWords = static_cast<int>((anchorsInSlice + 63) / 64);

        // ---- 预计算 F 项：整条线（沿 x）只算一次 ----
        std::vector<uint64_t> fx(static_cast<size_t>(lenCells) + 16, 0);
        slimeFillFx(ctx, static_cast<int32_t>(cellLo), static_cast<int>(lenCells), fx.data());

        // ---- 位图缓冲：W 行滚动窗口（行 z 放在槽 (z mod W)）----
        std::vector<uint64_t> rows(static_cast<size_t>(zExtent) * words, 0);
        auto rowSlot = [&](int64_t zrow) {
            return &rows[static_cast<size_t>(((zrow % zExtent) + zExtent) % zExtent) * words];
        };

        auto fillRowBit = [&](int64_t zrow) {
            uint64_t* out = rowSlot(zrow);
            if (opt.useRefPredicate) {
                for (int wd = 0; wd < words; ++wd) out[wd] = 0;
                for (int64_t i = 0; i < lenCells; ++i) {
                    bool s = isSlimeChunk(worldSeed, static_cast<int32_t>(cellLo + i),
                                          static_cast<int32_t>(zrow));
                    if (s) out[i >> 6] |= 1ULL << (i & 63);
                }
            } else {
                // gz = G(z)（不含 seed，seed 已在 fx 里）
                slimeBitsFromFx(fx.data(), slimeContribZ(static_cast<int32_t>(zrow)),
                                static_cast<int>(lenCells), out);
            }
        };

        // 模板高度（z 方向）通常很小；为避免每次匹配都分配，这里预取一次指针
        std::vector<const uint64_t*> rowPtr(static_cast<size_t>(zExtent));
        bool hasBest = false;
        int64_t bestX = 0, bestZ = 0;
        uint64_t matches = 0, rowsScanned = 0;

        auto takeCandidate = [&](int64_t x, int64_t z) {
            ++matches;
            // 模板覆盖范围越界（int32）视为不匹配，与逐点实现保持一致
            if (x < INT32_MIN || x + xExtent - 1 > INT32_MAX || z < INT32_MIN ||
                z + zExtent - 1 > INT32_MAX)
                return;
            if (closer(x, z, bestX, bestZ, hasBest)) {
                hasBest = true;
                bestX = x;
                bestZ = z;
            }
        };

        // 锚点行 z：64 个锚点一组，用移位/与运算完成整块模板匹配
        auto matchRow = [&](int64_t z) {
            for (int i = 0; i < zExtent; ++i) rowPtr[i] = rowSlot(z + i);
            for (int w = 0; w < anchorWords; ++w) {
                const int64_t base = static_cast<int64_t>(w) * 64;
                uint64_t m = ~0ULL;
                for (int i = 0; i < zExtent && m; ++i) {
                    const uint64_t* B = rowPtr[i];
                    for (const CellReq& c : req[i]) {
                        const uint64_t bits = extract64(B, base + c.xOff);
                        m &= c.need ? bits : ~bits;
                    }
                }
                const int64_t remaining = anchorsInSlice - base;
                if (remaining < 64) m &= (1ULL << remaining) - 1;
                while (m) {
                    const int b = __builtin_ctzll(m);
                    m &= m - 1;
                    takeCandidate(aLo + base + b, z);
                }
            }
        };

        // ---- 两趟扫描：先 z ∈ [0, R]（近处优先），再 z ∈ [-R, -1] ----
        const int64_t passLo[2] = {0, -R};
        const int64_t passHi[2] = {R, -1};
        for (int pass = 0; pass < 2; ++pass) {
            const int64_t zLo = passLo[pass], zHi = passHi[pass];
            if (zLo > zHi) continue;
            for (int64_t i = 0; i < zExtent; ++i) fillRowBit(zLo + i);
            for (int64_t z = zLo; z <= zHi; ++z) {
                if ((z & 127) == 0 && stopFlag.load(std::memory_order_relaxed)) break;
                matchRow(z);
                ++rowsScanned;
                if ((rowsScanned & 255) == 0)
                    progressRows[tid].store(rowsScanned, std::memory_order_relaxed);
                if (z < zHi) fillRowBit(z + zExtent);
            }
            if (stopFlag.load(std::memory_order_relaxed)) break;
        }

        localFound[tid] = hasBest ? 1 : 0;
        localBestX[tid] = bestX;
        localBestZ[tid] = bestZ;
        localMatches[tid] = matches;
        localRows[tid] = rowsScanned;
        localCells[tid] = static_cast<uint64_t>(lenCells) * rowsScanned;
        progressRows[tid].store(rowsScanned, std::memory_order_relaxed);
        markFinished();
    };

    std::vector<std::thread> threads;
    if (T == 1) {
        worker(0);  // 单线程直接在本线程执行，避免每次调用都创建线程（多种子模式常用）
    } else {
        threads.reserve(T);
        for (int t = 0; t < T; ++t) threads.emplace_back(worker, t);
    }

    // 主线程兼做进度显示（条件变量等待，扫描很快时不会引入额外延迟）
    if (opt.verbose) {
        const int64_t totalRows = 2 * R + 1;
        auto t0 = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lk(doneMutex);
        bool printed = false;
        while (finished < T) {
            if (doneCv.wait_for(lk, std::chrono::milliseconds(500)) == std::cv_status::no_timeout)
                continue;
            uint64_t rows = 0;
            for (int t = 0; t < T; ++t)
                rows = std::max(rows, progressRows[t].load(std::memory_order_relaxed));
            const double sec =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::fprintf(stderr, "扫描进度: %5.1f%%  已扫 %llu 行  用时 %.1f 秒",
                         totalRows > 0
                             ? 100.0 * static_cast<double>(rows) / static_cast<double>(totalRows)
                             : 100.0,
                         (unsigned long long)rows, sec);
            std::fputc('\n', stderr);
            std::fflush(stderr);
            printed = true;
        }
        lk.unlock();
        if (printed) std::fflush(stderr);
    }
    for (auto& th : threads) th.join();

    // ---- 汇总 ----
    bool hasBest = false;
    int64_t bestX = 0, bestZ = 0;
    for (int t = 0; t < T; ++t) {
        total.matches += localMatches[t];
        total.cellsEvaluated += localCells[t];
        total.rowsScanned = std::max(total.rowsScanned, localRows[t]);
        if (localFound[t] && closer(localBestX[t], localBestZ[t], bestX, bestZ, hasBest)) {
            hasBest = true;
            bestX = localBestX[t];
            bestZ = localBestZ[t];
        }
    }
    total.found = hasBest;
    total.x = bestX;
    total.z = bestZ;
    total.aborted = stopFlag.load(std::memory_order_relaxed);
    return total;
}
