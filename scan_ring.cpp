#include "h_scan_ring.h"

#include <algorithm>
#include <barrier>
#include <chrono>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

#include "h_isSlimeChunk.h"
#include "h_ring.h"

// 环形搜索：按"环 → 边 → 连续段"遍历，用 SIMD 预筛模板探针格，
// 只对命中的候选做完整比对；批内按线程切分，批间用栅栏同步。
RingResult scanByRings(const SlimeCtx& ctx, int64_t worldSeed,
                       const std::vector<std::vector<int>>& pattern, const RingOptions& opt,
                       const std::atomic<bool>& stopFlag) {
    // 模板约定：pattern[i][j] 对应区块 (x + j, z + i)
    //   i = 行 = z 偏移（高），j = 列 = x 偏移（宽）
    const int H = static_cast<int>(pattern.size());       // z 方向跨度
    const int W = static_cast<int>(pattern[0].size());    // x 方向跨度
    const int T = std::max(1, opt.threads);
    const bool useFast = !opt.useRefPredicate;
    const int64_t maxRadius = opt.maxRadius;

    // ---------- 预筛探针：模板中最多两个"必需格" ----------
    // 只有它们都匹配的锚点才可能整体匹配，故可用它们做单格预筛：
    // 预筛为假必然意味着整体不匹配（不会漏掉任何结果）。
    // 优先选 need==1 的格（史莱姆占比约 10%，过滤力最强）。
    struct Probe {
        int di = 0, dj = 0, need = 1;
    };
    constexpr int MAX_PROBES = 2;
    Probe probes[MAX_PROBES];
    int nProbes = 0;
    for (int want = 1; want >= 0 && nProbes < MAX_PROBES; --want)
        for (int i = 0; i < H && nProbes < MAX_PROBES; ++i)      // i = z 偏移
            for (int j = 0; j < W && nProbes < MAX_PROBES; ++j)  // j = x 偏移
                if (pattern[i][j] == want) {
                    probes[nProbes++] = Probe{j, i, want};       // {x 偏移, z 偏移}
                }

    // ---------- 匹配检查：锚点 (x, z) 处 H×W 区域是否与模板一致 ----------
    // 模板 (i, j) 对应区块 (x+j, z+i)，锚点即区域左上角（地图视角）。
    // 模板值 -1 表示 '?' 通配：该处为史莱姆与否均接受。
    // counter 为调用线程的累计搜索区块计数。
    // skipProbes > 0: 前 skipProbes 个探针格已由预筛确认匹配，无需重复判定
    auto matches = [&](int64_t x, int64_t z, uint64_t& counter, int skipProbes) -> bool {
        for (int i = 0; i < H; ++i) {
            for (int j = 0; j < W; ++j) {
                if (pattern[i][j] < 0) continue; // 通配，跳过
                bool isProbe = false;
                for (int k = 0; k < skipProbes; ++k)
                    if (probes[k].di == j && probes[k].dj == i) isProbe = true;
                if (isProbe) continue;
                int64_t cx = x + j, cz = z + i;   // i = z 偏移、j = x 偏移
                if (cx < INT32_MIN || cx > INT32_MAX || cz < INT32_MIN || cz > INT32_MAX)
                    return false;
                ++counter;
                bool slime = useFast ? slimeAtInline(ctx, static_cast<int32_t>(cx),
                                                     static_cast<int32_t>(cz))
                                     : isSlimeChunk(worldSeed, static_cast<int32_t>(cx),
                                                    static_cast<int32_t>(cz));
                if (slime != (pattern[i][j] == 1))
                    return false; // 第一个不匹配即可提前退出
            }
        }
        return true;
    };

    // ---------- 多线程批搜索：从 (0,0) 按方块环向外螺旋搜索 ----------
    // 展平后的格子序列按（环号，环内序号）排序，全局序号越小离起点越近。
    // 每个批包含若干环，批内格子等分为 T 段交给 T 个常驻线程；批间用两个
    // std::barrier 栅栏同步（线程只创建一次，避免反复创建线程的开销）。
    struct BatchResult {
        bool found = false;
        int64_t g = 0;   // 批内全局序号
        int64_t r = 0, idx = 0, x = 0, z = 0;
    };

    std::mutex outMutex; // 串行化各线程的输出
    const int64_t T64 = T;
    int64_t chunkCells = std::max<int64_t>(1 << 16, 8 * T64);  // 批大小（格数），自适应增大

    // 栅栏：T 个工作线程 + 主线程，共 T+1 个参与者
    std::barrier sync(T + 1);
    std::atomic<bool> shutdown{false};

    // 每个线程的累计搜索区块计数，按 64 字节对齐独占缓存行，避免伪共享
    struct alignas(64) AlignedCounter { uint64_t n = 0; };
    int64_t shRLo = 0, shBatchCells = 0;
    std::vector<int64_t> shRingStart;
    std::vector<BatchResult> results(T);
    std::vector<AlignedCounter> threadChecks(T);

    // 单个线程处理"本批中 tid 负责的那一段"（不含栅栏）
    auto runSegment = [&](int tid) {
        {
            // 读取本批状态，计算本线程负责的段 [b, e)
            int64_t b = shBatchCells * tid / T64, e = shBatchCells * (tid + 1) / T64;
            results[tid] = {};
            uint64_t& counter = threadChecks[tid].n;
            int64_t ri = static_cast<int64_t>(
                std::upper_bound(shRingStart.begin(), shRingStart.end(), b) - shRingStart.begin()) - 1;
            int64_t g = b;
            bool foundThis = false;

            while (g < e && !foundThis) {
                const int64_t r = shRLo + ri;
                const int64_t ringStart = shRingStart[ri];
                const int64_t segEnd = std::min(e, ringStart + ringSize(r));

                while (g < segEnd && !foundThis) {
                    int64_t idx = g - ringStart;
                    int64_t posEnd = std::min(segEnd - ringStart, ringEdgeEnd(r, idx));
                    // 本边这一段（同一环、同一条边、坐标沿单轴线性变化）的几何信息只算一次
                    const RingRun run = ringRunInfo(r, idx, 1);
                    // runCur = 当前 idx 对应锚点在变化轴上的坐标（递减边时随 idx 减小）
                    int64_t runCur = run.runStart;
                    // 探针格的“固定轴”坐标在整条边上是常量，故其贡献只需算一次
                    const int skipProbes = (useFast && nProbes > 0) ? nProbes : 0;
                    uint64_t probeBase[2] = {0, 0};
                    for (int k = 0; k < skipProbes; ++k) {
                        const int64_t otherFixed = run.otherFixed + (run.axisX ? probes[k].dj
                                                                              : probes[k].di);
                        // axisX：变化轴是 x，固定轴是 z，故固定轴贡献为 G(z)
                        probeBase[k] = slimeFixedAxisBase(ctx, static_cast<int32_t>(otherFixed),
                                                          !run.axisX);
                    }

                    while (idx < posEnd && !foundThis) {
                        const int len = static_cast<int>(std::min<int64_t>(16, posEnd - idx));
                        // 递减边按“递增序”求值，故段起点取本段在变化轴上的最小坐标
                        const int64_t incStart = run.inc ? runCur : (runCur - len + 1);

                        // 预筛：一次算出 len 个锚点“探针格”的状态，与已有候选掩码相与
                        uint32_t bits = (1u << len) - 1u;
                        for (int k = 0; k < skipProbes; ++k) {
                            // 变化轴上的起点（含探针偏移）
                            const int32_t runArg = static_cast<int32_t>(
                                incStart + (run.axisX ? probes[k].di : probes[k].dj));
                            uint32_t m = run.axisX
                                             ? slimeMask16XFromBase(probeBase[k], runArg, len,
                                                                    probes[k].need)
                                             : slimeMask16ZFromBase(probeBase[k], runArg, len,
                                                                    probes[k].need);
                            counter += len;
                            if (!run.inc) m = REVERSE_BITS_16[m] >> (16 - len);
                            bits &= m;
                            if (!bits) break;
                        }

                        // 按环内序号递增的顺序检查候选（只对预筛命中的极少数锚点做完整比对）
                        while (bits) {
                            const int t = __builtin_ctz(bits);
                            bits &= bits - 1;
                            const int64_t c = run.inc ? runCur + t : runCur - t;
                            const int64_t x = run.axisX ? c : run.otherFixed;
                            const int64_t z = run.axisX ? run.otherFixed : c;
                            bool outOfRange = false;
                            for (int k = 0; k < skipProbes && !outOfRange; ++k) {
                                // 探针格越界则该锚点必然不匹配（原实现同样会返回 false）
                                const int64_t px = x + probes[k].di, pz = z + probes[k].dj;
                                outOfRange = (px < INT32_MIN || px > INT32_MAX ||
                                              pz < INT32_MIN || pz > INT32_MAX);
                            }
                            if (outOfRange) continue;
                            if (matches(x, z, counter, skipProbes)) {
                                results[tid] = {true, ringStart + idx + t, r, idx + t, x, z};
                                foundThis = true;
                                break;
                            }
                        }
                        idx += len;
                        runCur += run.inc ? len : -len;  // 递减段按递增序求值，段起点反向移动
                    }
                    g = ringStart + idx;
                }
                ++ri;
            }

            if (foundThis && opt.verbose) {
                std::lock_guard<std::mutex> lock(outMutex);
                std::cout << "[线程 " << tid << "] 环 " << results[tid].r
                          << ", 段 [" << b << ", " << e << "): 找到匹配 锚点 (x="
                          << results[tid].x << ", z=" << results[tid].z << ")\n";
            }
        }
    };

    // 线程池外壳（多线程时才用栅栏同步）
    auto worker = [&](int tid) {
        for (;;) {
            sync.arrive_and_wait();                                  // 栅栏 A
            if (shutdown.load(std::memory_order_acquire)) return;
            runSegment(tid);
            sync.arrive_and_wait();                                  // 栅栏 B
        }
    };

    std::vector<std::thread> threads;
    if (T > 1) {
        threads.reserve(T);
        for (int t = 0; t < T; ++t) threads.emplace_back(worker, t);
    }

    bool found = false;
    int64_t foundX = 0, foundZ = 0;
    int64_t rLo = 0;
    int64_t lastReported = -1;

    while (rLo <= maxRadius && !found && !stopFlag.load(std::memory_order_relaxed)) {
        // 确定本批的环范围 [rLo, rHi)，累计格子数不超过 chunkCells（至少一个环）
        int64_t cells = 0;
        int64_t rHi = rLo;
        while (rHi <= maxRadius) {
            int64_t s = ringSize(rHi);
            if (cells > 0 && cells + s > chunkCells) break;
            cells += s;
            ++rHi;
        }

        // 每跨过 10000 环报告一次进度
        if (rLo / 10000 > lastReported) {
            lastReported = rLo / 10000;
            if (rLo > 0 && opt.verbose) std::cerr << "已搜索到环 r = " << rLo << " ..." << std::endl;
        }

        // 布置本批共享状态
        shRLo = rLo;
        shRingStart.clear();
        shRingStart.reserve(static_cast<size_t>(rHi - rLo) + 1);
        shRingStart.push_back(0);
        for (int64_t r = rLo; r < rHi; ++r)
            shRingStart.push_back(shRingStart.back() + ringSize(r));
        shBatchCells = shRingStart.back();

        if (T == 1) {
            runSegment(0);  // 单线程：直接在本线程执行，省掉栅栏与线程创建
        } else {
            // 栅栏 A：释放工作线程搜索本批；栅栏 B：等待其完成
            sync.arrive_and_wait();
            sync.arrive_and_wait();
        }

        // 合并本批结果：全局序号最小（即离起点最近）的命中
        int64_t bestG = -1;
        for (int t = 0; t < T; ++t) {
            if (results[t].found && (bestG < 0 || results[t].g < bestG)) {
                bestG = results[t].g;
                found = true;
                foundX = results[t].x;
                foundZ = results[t].z;
            }
        }
        if (found) break;

        rLo = rHi;
        if (chunkCells < (1 << 26)) chunkCells <<= 1; // 批大小自适应增大，上限 64M 格
    }

    // 关闭工作线程
    if (T > 1) {
        shutdown.store(true, std::memory_order_release);
        sync.arrive_and_wait();
        for (auto& th : threads) th.join();
    }

    uint64_t totalChecks = 0;
    for (int t = 0; t < T; ++t) totalChecks += threadChecks[t].n;

    RingResult out;
    out.found = found;
    out.x = foundX;
    out.z = foundZ;
    out.cellsEvaluated = totalChecks;
    out.aborted = stopFlag.load(std::memory_order_relaxed);
    return out;
}
