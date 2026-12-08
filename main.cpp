// 史莱姆区块分布扫描器（多线程 + SIMD 预筛 + 逐条位图匹配）
//
// 功能：给定（或自动挑选）世界种子与一个 N×M 的目标分布模板，在指定半径内搜索
//       完全匹配的区域，输出"离原点最近"的锚点位置（并给出实际分布）。
//
// 两种搜索方式（第 5 个参数）：
//   ring（默认）：按方块环由内向外螺旋，第一次命中即最近解，找到就停。
//   line（逐条）：按 z 分行、行内沿 x 连续扫描整个区域，判定结果打包成位图，
//       模板匹配退化为位运算；扫完整个区域（或 Ctrl-C）后输出最接近的解。
//
// 两种种子模式（由输入文件第一行决定）：
//   1) 指定种子：第一行只有一个数字（世界种子），第二行是"宽 高"。
//   2) 无种子：第一行直接是"宽 高"（两个数字）。此时由第 6 个参数给出种子来源：
//        auto / random（默认）—— 随机取种子；
//        N                  —— 从种子 N 开始依次 +1 查找（直到用户中止）；
//        N:M                —— 从种子 N 到 M（含）依次查找。
//      每个种子都完整搜索一遍指定区域，程序始终保留"离原点最近的锚点"，
//      并把对应的种子一起输出；随机模式无自然终点，需 Ctrl-C 结束
//      （结束后仍会输出当前最优解）。
//
// 用法：
//   ./scanner [输入文件] [最大搜索半径] [线程数] [模式] [搜索方式] [种子来源]
//     输入文件默认为 input.txt；最大搜索半径默认为 100000；
//     线程数默认为可用 CPU 核心数减一；
//     模式为 fast（默认）或 ref（原始逐格 LCG 实现，用于对照验证）；
//     搜索方式为 ring（默认）或 line；
//     种子来源仅在"无种子模式"下有意义（见上）。
//
// 输入格式 (input.txt)：
//   [世界种子]                  <- 可选；省略则表示无种子模式
//   宽 高
//   H 行，每行 W 个 0/1/?
//     1 = 必须是史莱姆区块，0 = 必须是普通区块，? = 通配；
//     第 i 行第 j 列对应区域锚点（左上角区块）偏移 (i, j) 处的区块。
//
// 输出：命中锚点、覆盖范围、环距离、实际分布，以及用时与区块吞吐；
//       无种子模式还会输出种子与已尝试的种子数。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "cpu_info.h"
#include "h_isSlimeChunk.h"
#include "h_scan_ring.h"
#include "h_scan_strip.h"
#include "h_slime_fast.h"

static const int64_t DEFAULT_MAX_RADIUS = 100000;  // 搜索半径上限

// Ctrl-C：只置标志位，由各线程在安全点退出，保留已找到的最优解
static std::atomic<bool> g_stopRequested{false};
static void onSigInt(int) { g_stopRequested.store(true, std::memory_order_relaxed); }

static inline int64_t iabs(int64_t v) { return v < 0 ? -v : v; }

// ---------------------------------------------------------------------------
// 种子来源
// ---------------------------------------------------------------------------
struct SeedPlan {
    bool random = true;     // true: 随机种子；false: 从 start 起依次 +1
    int64_t start = 0;
    int64_t end = 0;        // 仅在 bounded 时有效
    bool bounded = false;
};

static bool parseI64(const std::string& s, int64_t& out) {
    if (s.empty()) return false;
    char* endp = nullptr;
    errno = 0;
    long long v = std::strtoll(s.c_str(), &endp, 10);
    if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
    out = static_cast<int64_t>(v);
    return true;
}

// 语法：auto | random | N | N:M
static bool parseSeedSpec(const std::string& s, SeedPlan& plan) {
    if (s == "auto" || s == "random") {
        plan = SeedPlan{};
        return true;
    }
    const size_t colon = s.find(':');
    if (colon == std::string::npos) {
        int64_t v = 0;
        if (!parseI64(s, v)) return false;
        plan.random = false;
        plan.start = v;
        plan.end = INT64_MAX;
        plan.bounded = false;
        return true;
    }
    int64_t a = 0, b = 0;
    if (!parseI64(s.substr(0, colon), a) || !parseI64(s.substr(colon + 1), b)) return false;
    if (b < a) return false;
    plan.random = false;
    plan.start = a;
    plan.end = b;
    plan.bounded = true;
    return true;
}

// ---------------------------------------------------------------------------
// 统一的搜索结果（两种引擎共用）
// ---------------------------------------------------------------------------
struct Outcome {
    bool found = false;
    int64_t x = 0, z = 0;
    uint64_t cellsEvaluated = 0;
    uint64_t matches = 0;
    uint64_t rowsScanned = 0;  // 仅 line 模式
    bool aborted = false;
};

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

    unsigned int cores = getAvailableCpuCores();
    int T = (cores > 1) ? static_cast<int>(cores) - 1 : 1;
    const bool threadsDefaulted = (argc <= 3);
    if (argc > 3) T = std::atoi(argv[3]);
    if (T <= 0) T = 1;
    if (T > 512) T = 512;

    bool useFast = true;  // fast（默认）或 ref
    if (argc > 4) {
        const std::string mode = argv[4];
        if (mode == "ref") useFast = false;
        else if (mode == "fast") useFast = true;
        else {
            std::cerr << "模式应为 fast 或 ref" << std::endl;
            return 1;
        }
    }

    bool useLine = false;  // ring（默认）或 line
    if (argc > 5) {
        const std::string s = argv[5];
        if (s == "line") useLine = true;
        else if (s == "ring") useLine = false;
        else {
            std::cerr << "搜索方式应为 ring 或 line" << std::endl;
            return 1;
        }
    }

    SeedPlan seedPlan;  // 默认：随机
    if (argc > 6) {
        if (!parseSeedSpec(argv[6], seedPlan)) {
            std::cerr << "种子来源格式错误，应为 auto | random | N | N:M" << std::endl;
            return 1;
        }
    }

    std::signal(SIGINT, onSigInt);

    // ---------- 读取输入 ----------
    std::ifstream in(inputFile);
    if (!in) {
        std::cerr << "无法打开输入文件: " << inputFile << std::endl;
        return 1;
    }

    // 第一行：1 个数字 = 世界种子；2 个数字 = 无种子模式（宽 高）
    std::string firstLine;
    if (!std::getline(in, firstLine)) {
        std::cerr << "输入文件为空" << std::endl;
        return 1;
    }
    std::vector<std::string> first;
    {
        std::istringstream ls(firstLine);
        std::string tok;
        while (ls >> tok) first.push_back(tok);
    }

    bool seedGiven = false;
    int64_t worldSeed = 0;
    int W = 0, H = 0;  // W = 宽（z 方向跨度）, H = 高（x 方向跨度）
    if (first.size() == 1) {
        if (!parseI64(first[0], worldSeed)) {
            std::cerr << "第一行应为世界种子（int64）或「宽 高」" << std::endl;
            return 1;
        }
        seedGiven = true;
        if (!(in >> W >> H) || W <= 0 || H <= 0) {
            std::cerr << "第二行应为目标区域大小（宽 高），例如: 3 3" << std::endl;
            return 1;
        }
    } else if (first.size() == 2) {
        int64_t w64 = 0, h64 = 0;
        if (!parseI64(first[0], w64) || !parseI64(first[1], h64) || w64 <= 0 || h64 <= 0 ||
            w64 > 4096 || h64 > 4096) {
            std::cerr << "第一行的两个数字应为目标区域大小（宽 高）" << std::endl;
            return 1;
        }
        W = static_cast<int>(w64);
        H = static_cast<int>(h64);
    } else {
        std::cerr << "第一行应为「世界种子」或「宽 高」，实际有 " << first.size() << " 个字段"
                  << std::endl;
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
            if (tok == "?") pattern[i][j] = -1;
            else if (tok == "0" || tok == "1") pattern[i][j] = tok[0] - '0';
            else {
                std::cerr << "分布数据非法（应为 0、1 或 ?）: " << tok << std::endl;
                return 1;
            }
        }
    }

    if (seedGiven && argc > 6) {
        std::cerr << "提示: 输入文件已指定世界种子，忽略第 6 个参数（种子来源）" << std::endl;
    }

    // ---------- 公共设置 ----------
    const bool verbose = true;
    std::cout << "检测到可用 CPU 核心数: " << cores << "，使用线程数: " << T;
    if (threadsDefaulted) std::cout << "（默认预留一个逻辑处理器给系统）";
    std::cout << "\n判定实现: " << (useFast ? "fast" : "ref");
    if (useFast) std::cout << "（向量指令: " << slimeImplName() << "）";
    std::cout << "\n搜索方式: "
              << (useLine ? "line（z 分行、行内沿 x 连续扫描 + 位图匹配）"
                          : "ring（按方块环由内向外）")
              << "\n";
    std::cout << "目标区域: " << W << " x " << H << "（宽 x 高），搜索半径 " << maxRadius << "\n";

    // 单次搜索（一个种子）：线程内并行度由 subThreads 决定
    auto searchOne = [&](int64_t seed, int subThreads, bool showProgress) -> Outcome {
        const SlimeCtx ctx = makeSlimeCtx(seed);
        Outcome o;
        if (useLine) {
            StripOptions opt;
            opt.maxRadius = maxRadius;
            opt.threads = subThreads;
            opt.useRefPredicate = !useFast;
            opt.verbose = showProgress;
            StripResult r = scanByStrips(ctx, seed, pattern, opt, g_stopRequested);
            o.found = r.found;
            o.x = r.x;
            o.z = r.z;
            o.cellsEvaluated = r.cellsEvaluated;
            o.matches = r.matches;
            o.rowsScanned = r.rowsScanned;
            o.aborted = r.aborted;
        } else {
            RingOptions opt;
            opt.maxRadius = maxRadius;
            opt.threads = subThreads;
            opt.useRefPredicate = !useFast;
            opt.verbose = showProgress;
            RingResult r = scanByRings(ctx, seed, pattern, opt, g_stopRequested);
            o.found = r.found;
            o.x = r.x;
            o.z = r.z;
            o.cellsEvaluated = r.cellsEvaluated;
            o.aborted = r.aborted;
        }
        return o;
    };

    // 打印命中详情（含实际分布）
    auto printHit = [&](int64_t seed, const Outcome& o) {
        const SlimeCtx ctx = makeSlimeCtx(seed);
        std::cout << "\n世界种子: " << seed << "\n";
        std::cout << "目标区域: " << W << " x " << H << "\n";
        std::cout << "匹配区域锚点（左上角区块）: x = " << o.x << ", z = " << o.z << "\n";
        std::cout << "覆盖区块范围: x = [" << o.x << ", " << o.x + W - 1 << "], z = [" << o.z
                  << ", " << o.z + H - 1 << "]\n";
        std::cout << "环距离 max(|x|,|z|) = " << (iabs(o.x) > iabs(o.z) ? iabs(o.x) : iabs(o.z))
                  << "\n";
        // 行 = z（向下）、列 = x（向右）：与地图视角、模板文件布局一致
        std::cout << "实际分布（行 = z 向下、列 = x 向右）:\n";
        for (int i = 0; i < H; ++i) {
            for (int j = 0; j < W; ++j)
                std::cout << (slimeAtInline(ctx, static_cast<int32_t>(o.x + j),
                                            static_cast<int32_t>(o.z + i))
                                  ? "1 "
                                  : "0 ");
            std::cout << "\n";
        }
    };

    // ================= 指定种子：单次搜索 =================
    if (seedGiven) {
        auto t0 = std::chrono::steady_clock::now();
        const Outcome o = searchOne(worldSeed, T, verbose);
        auto t1 = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();

        if (o.found) {
            printHit(worldSeed, o);
        } else {
            std::cout << "\n在半径 " << maxRadius << " 内未找到匹配的分布区域";
            if (o.aborted) std::cout << "（扫描被用户中断）";
            std::cout << "\n";
        }
        if (useLine) {
            std::cout << "\n命中锚点总数: " << o.matches << std::endl;
            std::cout << "扫描锚点行数: " << o.rowsScanned << " / " << (2 * maxRadius + 1)
                      << std::endl;
        }
        const uint64_t perSec =
            sec > 0.0 ? static_cast<uint64_t>(o.cellsEvaluated / sec) : 0;
        std::cout << "\n查找用时: " << std::fixed << std::setprecision(4) << sec << " 秒"
                  << std::endl;
        std::cout << "评估区块数: " << o.cellsEvaluated << std::endl;
        std::cout << "平均每秒评估区块数: " << perSec << std::endl;
        return o.found ? 0 : 1;
    }

    // ================= 无种子：多种子搜索 =================
    // 每个种子完整搜索一遍区域；线程级并行放在"种子"这一层（各线程独立处理不同种子），
    // 因此单种子内部只用 1 个线程。
    if (seedPlan.random) {
        std::cout << "种子来源: 随机（Ctrl-C 结束，保留当前最优解）\n";
    } else if (seedPlan.bounded) {
        std::cout << "种子来源: " << seedPlan.start << " : " << seedPlan.end << "（依次 +1）\n";
    } else {
        std::cout << "种子来源: 从 " << seedPlan.start << " 起依次 +1（Ctrl-C 结束，保留当前最优解）\n";
    }

    std::mt19937_64 rng(std::random_device{}() ^ static_cast<uint64_t>(
                            std::chrono::steady_clock::now().time_since_epoch().count()));

    std::mutex seedMutex, bestMutex;
    int64_t nextSeed = seedPlan.start;   // 顺序模式下的下一个种子（受 seedMutex 保护）
    uint64_t seedsTried = 0, seedsHit = 0, totalCells = 0;
    bool haveBest = false;
    int64_t bestSeed = 0;
    Outcome best;

    bool seedExhausted = false;  // 顺序模式：种子已取完（受 seedMutex 保护）
    auto takeSeed = [&](int64_t& seed) -> bool {
        std::lock_guard<std::mutex> lk(seedMutex);
        if (g_stopRequested.load(std::memory_order_relaxed)) return false;
        if (seedPlan.random) {
            seed = static_cast<int64_t>(rng());
            return true;
        }
        if (seedExhausted) return false;
        if (seedPlan.bounded && nextSeed > seedPlan.end) {
            seedExhausted = true;
            return false;
        }
        seed = nextSeed;
        if (nextSeed == INT64_MAX) seedExhausted = true;  // 已到 int64 上界
        else ++nextSeed;
        return true;
    };

    std::mutex doneMutex;
    std::condition_variable doneCv;
    int finished = 0;  // 已完成的工作线程数（受 doneMutex 保护）
    auto worker = [&]() {
        for (;;) {
            int64_t seed = 0;
            if (!takeSeed(seed)) break;
            const Outcome o = searchOne(seed, 1, false);
            std::lock_guard<std::mutex> lk(bestMutex);
            ++seedsTried;
            totalCells += o.cellsEvaluated;
            if (o.found) ++seedsHit;   // ring 引擎不统计命中数，用 found 判断
            const bool better =
                o.found && (!haveBest || stripRingDist(o.x, o.z) < stripRingDist(best.x, best.z) ||
                            (stripRingDist(o.x, o.z) == stripRingDist(best.x, best.z) &&
                             stripRingIndex(o.x, o.z) < stripRingIndex(best.x, best.z)));
            if (better) {
                haveBest = true;
                best = o;
                bestSeed = seed;
                std::cout << "[新最优] 种子 " << seed << " -> 锚点 (x=" << o.x << ", z=" << o.z
                          << ")，环距离 " << stripRingDist(o.x, o.z) << "，已尝试种子 "
                          << seedsTried << "\n";
                std::cout.flush();
            }
        }
        {
            std::lock_guard<std::mutex> lk(doneMutex);
            ++finished;
        }
        doneCv.notify_all();
    };

    std::vector<std::thread> workers;
    workers.reserve(T);
    for (int t = 0; t < T; ++t) workers.emplace_back(worker);

    auto tStart = std::chrono::steady_clock::now();
    // 主线程：进度显示（条件变量等待，短任务不会引入额外延迟）
    if (verbose) {
        std::unique_lock<std::mutex> lk(doneMutex);
        while (finished < T) {
            if (doneCv.wait_for(lk, std::chrono::milliseconds(1000)) == std::cv_status::no_timeout)
                continue;
            uint64_t tried = 0, hit = 0;
            {
                std::lock_guard<std::mutex> blk(bestMutex);
                tried = seedsTried;
                hit = seedsHit;
            }
            const double sec =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
            std::cerr << "已尝试种子 " << tried << " 个（其中命中 " << hit << " 个），用时 "
                      << std::fixed << std::setprecision(1) << sec << " 秒" << std::endl;
        }
    }
    for (auto& th : workers) th.join();
    auto tEnd = std::chrono::steady_clock::now();
    const double sec = std::chrono::duration<double>(tEnd - tStart).count();

    if (haveBest) {
        std::cout << "\n=== 最终结果（最接近原点）===";
        printHit(bestSeed, best);
    } else {
        std::cout << "\n在半径 " << maxRadius << " 内未找到匹配的分布区域";
        if (g_stopRequested.load(std::memory_order_relaxed)) std::cout << "（扫描被用户中断）";
        std::cout << "\n";
    }
    const uint64_t perSec = sec > 0.0 ? static_cast<uint64_t>(totalCells / sec) : 0;
    std::cout << "\n已尝试种子数: " << seedsTried << "（其中命中 " << seedsHit << " 个）"
              << std::endl;
    std::cout << "查找用时: " << std::fixed << std::setprecision(4) << sec << " 秒" << std::endl;
    std::cout << "评估区块数: " << totalCells << std::endl;
    std::cout << "平均每秒评估区块数: " << perSec << std::endl;
    return haveBest ? 0 : 1;
}
