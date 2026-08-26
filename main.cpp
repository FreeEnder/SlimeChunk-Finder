// 史莱姆区块分布扫描器（多线程版）
//
// 功能：给定世界种子与一个 N×M 的目标分布模板，从区块坐标 (0,0) 出发，
//       按方块环（max(|x|,|z|) 递增）向外螺旋搜索，找到离起点最近的、
//       分布完全匹配的区域并输出其位置。
//
// 多线程策略：把"按环向外螺旋"的格子序列（环优先、环内顺时针）展平为一个
//       有序序列，切成若干"批"逐批搜索。每批内再把格子等分为 T 段交给 T 个
//       线程并行搜索（每批结束后 join 线程即完成同步，无需自旋栅栏，避免
//       同步竞态）。各线程独立输出自身段内找到的结果，批结束后取全局序号
//       最小（即离起点最近）的命中。批大小自适应增大，兼顾短搜索的低延迟
//       与长搜索的吞吐。
//
// 用法：
//   ./scanner [输入文件] [最大搜索半径] [线程数]
//     输入文件默认为 input.txt；最大搜索半径默认为 100000；
//     线程数默认为可用 CPU 核心数减一（预留一个逻辑处理器给系统）。
//
// 输入格式 (input.txt)：
//   第一行：世界种子（int64，可为负）
//   第二行：目标区域大小（宽 高）
//   之后 H 行：每行 W 个 0/1/?，表示区域内各区块的史莱姆状态要求
//     （1 = 必须是史莱姆区块，0 = 必须是普通区块，? = 通配，均可接受）
//
// 输出：各线程自身的命中结果、匹配区域锚点、覆盖范围、实际分布，
//       以及查找用时和平均每秒搜索区块数。

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "cpu_info.h"
#include "h_isSlimeChunk.h"

static const int64_t DEFAULT_MAX_RADIUS = 100000; // 搜索半径上限，防止无匹配时无限循环

static inline int64_t iabs(int64_t v) { return v < 0 ? -v : v; }

// 第 r 环上的格子总数：r=0 时只有 (0,0) 一个，r>0 时恰为 8r 个。
static inline int64_t ringSize(int64_t r) { return r == 0 ? 1 : 8 * r; }

// 第 r 环上第 idx 个格子的区块坐标，按顺时针顺序：
// 顶行(从左到右) → 右列(从上到下) → 底行(从右到左) → 左列(从下到上)。
// idx ∈ [0, ringSize(r))。
static inline std::pair<int64_t, int64_t> ringCell(int64_t r, int64_t idx) {
    if (r == 0) return {0, 0};
    int64_t side = 2 * r + 1; // 顶行格数
    if (idx < side) return {-r + idx, -r};
    idx -= side;
    if (idx < 2 * r) return {r, -r + 1 + idx};
    idx -= 2 * r;
    if (idx < 2 * r) return {r - 1 - idx, r};
    idx -= 2 * r;
    return {-r, r - 1 - idx};
}

int main(int argc, char* argv[]) {
    std::string inputFile = (argc > 1) ? argv[1] : "input.txt";
    int64_t maxRadius = DEFAULT_MAX_RADIUS;
    if (argc > 2) {
        maxRadius = std::atoll(argv[2]);
        if (maxRadius <= 0) {
            std::cerr << "最大搜索半径必须为正整数" << std::endl;
            return 1;
        }
    }

    // 线程数：默认取可用 CPU 核心数减一（预留一个逻辑处理器给系统/主线程）
    unsigned int cores = getAvailableCpuCores();
    int T = (cores > 1) ? static_cast<int>(cores) - 1 : 1;
    if (argc > 3) {
        T = std::atoi(argv[3]);
    }
    if (T <= 0) T = 1;
    if (T > 512) T = 512;

    // ---------- 读取输入 ----------
    std::ifstream in(inputFile);
    if (!in) {
        std::cerr << "无法打开输入文件: " << inputFile << std::endl;
        return 1;
    }

    int64_t worldSeed = 0;
    int W = 0, H = 0; // W = 宽, H = 高
    if (!(in >> worldSeed)) {
        std::cerr << "无法读取第一行世界种子" << std::endl;
        return 1;
    }
    if (!(in >> W >> H) || W <= 0 || H <= 0) {
        std::cerr << "第二行应为目标区域大小（宽 高），例如: 3 3" << std::endl;
        return 1;
    }

    std::vector<std::vector<int>> pattern(H, std::vector<int>(W));
    // 模板值：1 = 必须为史莱姆，0 = 必须为非史莱姆，-1 = '?' 通配
    for (int i = 0; i < H; ++i) {
        for (int j = 0; j < W; ++j) {
            std::string tok;
            if (!(in >> tok)) {
                std::cerr << "分布数据不完整" << std::endl;
                return 1;
            }
            if (tok == "?") {
                pattern[i][j] = -1;
            } else if (tok == "0" || tok == "1") {
                pattern[i][j] = tok[0] - '0';
            } else {
                std::cerr << "分布数据非法（应为 0、1 或 ?）: " << tok << std::endl;
                return 1;
            }
        }
    }

    // ---------- 匹配检查：锚点 (x, z) 处 H×W 区域是否与模板一致 ----------
    // 模板 (i, j) 对应区块 (x+i, z+j)，锚点即区域左上角。
    // 模板值 -1 表示 '?' 通配：该处为史莱姆与否均接受。
    // counter 为调用线程的累计搜索区块计数。
    auto matches = [&](int64_t x, int64_t z, uint64_t& counter) -> bool {
        for (int i = 0; i < H; ++i) {
            for (int j = 0; j < W; ++j) {
                if (pattern[i][j] < 0) continue; // 通配，跳过
                int64_t cx = x + i, cz = z + j;
                if (cx < INT32_MIN || cx > INT32_MAX || cz < INT32_MIN || cz > INT32_MAX)
                    return false;
                ++counter;
                bool slime = isSlimeChunk(worldSeed, static_cast<int32_t>(cx),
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
    int64_t chunkCells = std::max<int64_t>(1 << 16, 8 * T64); // 批大小（格数），自适应增大

    std::cout << "检测到可用 CPU 核心数: " << cores << "，使用线程数: " << T;
    if (argc <= 3) std::cout << "（默认预留一个逻辑处理器给系统）";
    std::cout << "\n";

    // 栅栏：T 个工作线程 + 主线程，共 T+1 个参与者
    std::barrier sync(T + 1);
    std::atomic<bool> shutdown{false};

    // 每个线程的累计搜索区块计数，按 64 字节对齐独占缓存行，避免伪共享
    struct alignas(64) AlignedCounter { uint64_t n = 0; };
    int64_t shRLo = 0, shBatchCells = 0;
    std::vector<int64_t> shRingStart;
    std::vector<BatchResult> results(T);
    std::vector<AlignedCounter> threadChecks(T);

    auto worker = [&](int tid) {
        for (;;) {
            // 栅栏 A：等待主线程布置好本批（或发出关闭信号）
            sync.arrive_and_wait();
            if (shutdown.load(std::memory_order_acquire)) return;

            // 读取本批状态，计算本线程负责的段 [b, e)
            int64_t b = shBatchCells * tid / T64, e = shBatchCells * (tid + 1) / T64;
            results[tid] = {};
            int64_t ri = static_cast<int64_t>(
                std::upper_bound(shRingStart.begin(), shRingStart.end(), b) - shRingStart.begin()) - 1;
            for (int64_t g = b; g < e; ++g) {
                while (ri + 1 < static_cast<int64_t>(shRingStart.size()) && g >= shRingStart[ri + 1])
                    ++ri;
                int64_t r = shRLo + ri;
                int64_t idx = g - shRingStart[ri];
                auto [x, z] = ringCell(r, idx);
                if (matches(x, z, threadChecks[tid].n)) {
                    results[tid] = {true, g, r, idx, x, z};
                    std::lock_guard<std::mutex> lock(outMutex);
                    std::cout << "[线程 " << tid << "] 环 " << r << ", 段 ["
                              << b << ", " << e << "): 找到匹配 锚点 (x="
                              << x << ", z=" << z << ")\n";
                    break;
                }
            }

            // 栅栏 B：本批完成
            sync.arrive_and_wait();
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(T);
    for (int t = 0; t < T; ++t) threads.emplace_back(worker, t);

    auto tStart = std::chrono::steady_clock::now(); // 计时开始
    bool found = false;
    int64_t foundX = 0, foundZ = 0;
    int64_t rLo = 0;
    int64_t lastReported = -1;

    while (rLo <= maxRadius && !found) {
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
            if (rLo > 0) std::cerr << "已搜索到环 r = " << rLo << " ..." << std::endl;
        }

        // 布置本批共享状态
        shRLo = rLo;
        shRingStart.clear();
        shRingStart.reserve(static_cast<size_t>(rHi - rLo) + 1);
        shRingStart.push_back(0);
        for (int64_t r = rLo; r < rHi; ++r)
            shRingStart.push_back(shRingStart.back() + ringSize(r));
        shBatchCells = shRingStart.back();

        // 栅栏 A：释放工作线程搜索本批；栅栏 B：等待其完成
        sync.arrive_and_wait();
        sync.arrive_and_wait();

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
    shutdown.store(true, std::memory_order_release);
    sync.arrive_and_wait();
    for (auto& th : threads) th.join();

    uint64_t totalChecks = 0;
    for (int t = 0; t < T; ++t) totalChecks += threadChecks[t].n;

    auto tEnd = std::chrono::steady_clock::now(); // 计时结束
    double elapsedSec = std::chrono::duration<double>(tEnd - tStart).count();

    // ---------- 输出最终结果 ----------
    if (found) {
        std::cout << "\n世界种子: " << worldSeed << "\n";
        std::cout << "目标区域: " << W << " x " << H << "\n";
        std::cout << "匹配区域锚点（左上角区块）: x = " << foundX << ", z = " << foundZ << "\n";
        std::cout << "覆盖区块范围: x = [" << foundX << ", " << foundX + W - 1
                  << "], z = [" << foundZ << ", " << foundZ + H - 1 << "]\n";
        std::cout << "环距离 max(|x|,|z|) = "
                  << (iabs(foundX) > iabs(foundZ) ? iabs(foundX) : iabs(foundZ)) << "\n";

        std::cout << "实际分布:\n";
        for (int i = 0; i < H; ++i) {
            for (int j = 0; j < W; ++j) {
                bool s = isSlimeChunk(worldSeed, static_cast<int32_t>(foundX + i),
                                      static_cast<int32_t>(foundZ + j));
                std::cout << (s ? "1 " : "0 ");
            }
            std::cout << "\n";
        }
    } else {
        std::cout << "\n在环半径 " << maxRadius << " 内未找到匹配的分布区域\n";
    }

    // ---------- 统计信息（查找用时 / 平均每秒搜索区块数） ----------
    uint64_t perSec = (elapsedSec > 0.0)
                          ? static_cast<uint64_t>(totalChecks / elapsedSec)
                          : 0;
    std::cout << "\n查找用时: " << std::fixed << std::setprecision(3) << elapsedSec
              << " 秒" << std::endl;
    std::cout << "搜索区块数（isSlimeChunk 调用次数）: " << totalChecks << std::endl;
    std::cout << "平均每秒搜索区块数: " << perSec << std::endl;

    return found ? 0 : 1;
}
