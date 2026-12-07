// 史莱姆区块分布扫描器（多线程 + SIMD 预筛）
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
// 判定加速（见 slime_fast.cpp）：区块判定改用"按轴预计算贡献 + 单次 LCG 步进"
//       的等价形式，并在扫描时按"环 → 边 → 连续段"分块，对每段连续 16 个
//       锚点用 AVX-512 一次算出模板"首个必需格"的状态做预筛，只有通过预筛的
//       极少候选才做完整的模板比对。这样既保留了原有的逐格提前退出语义，
//       又把绝大多数锚点的判定成本摊到一个 SIMD 批次里。
//
// 两种搜索方式：
//   ring（默认）：按环由内向外，第一次命中即最近解，找到就停。
//   line（逐条）：按 z 分行、行内沿 x 连续扫描整个半径区域，判定结果打包成位图，
//       模板匹配退化为位运算。不保证命中顺序，因此扫完整个区域（或 Ctrl-C 中止）
//       后输出"最接近 (0,0)"的结果（就近程度按环距离 + 环内序号，与环形搜索一致）。
//
// 用法：
//   ./scanner [输入文件] [最大搜索半径] [线程数] [模式] [搜索方式]
//     输入文件默认为 input.txt；最大搜索半径默认为 100000；
//     线程数默认为可用 CPU 核心数减一（预留一个逻辑处理器给系统）；
//     模式为 fast（默认，快速实现）或 ref（原始逐格 LCG 实现，用于对照验证）；
//     搜索方式为 ring（默认）或 line。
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
#include <csignal>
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
#include "h_ring.h"
#include "h_scan_strip.h"
#include "h_slime_fast.h"

static const int64_t DEFAULT_MAX_RADIUS = 100000; // 搜索半径上限，防止无匹配时无限循环

// Ctrl-C：只置标志位，由各线程在安全点退出（逐条模式会保留已找到的最优解）
static std::atomic<bool> g_stopRequested{false};
static void onSigInt(int) { g_stopRequested.store(true, std::memory_order_relaxed); }

static inline int64_t iabs(int64_t v) { return v < 0 ? -v : v; }

// 16 位掩码的位反转表（编译期生成，用于把递减段的递增序结果还原成环内序号顺序）
struct RevBits16 {
    uint16_t t[1 << 16];
    constexpr RevBits16() : t() {
        for (int i = 0; i < (1 << 16); ++i) {
            int r = 0;
            for (int b = 0; b < 16; ++b)
                if (i >> b & 1) r |= 1 << (15 - b);
            t[i] = static_cast<uint16_t>(r);
        }
    }
    constexpr uint16_t operator[](uint32_t i) const { return t[i & 0xFFFF]; }
};
static constexpr RevBits16 REVERSE_BITS_16{};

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

    // 判定实现：fast（默认）或 ref（原始实现，仅用于对照）
    bool useFast = true;
    if (argc > 4) {
        std::string mode = argv[4];
        if (mode == "ref") useFast = false;
        else if (mode == "fast") useFast = true;
        else {
            std::cerr << "模式应为 fast 或 ref" << std::endl;
            return 1;
        }
    }

    // 搜索方式：ring（环形，默认）或 line（逐条）
    bool useLine = false;
    if (argc > 5) {
        std::string s = argv[5];
        if (s == "line") useLine = true;
        else if (s == "ring") useLine = false;
        else {
            std::cerr << "搜索方式应为 ring 或 line" << std::endl;
            return 1;
        }
    }

    std::signal(SIGINT, onSigInt);  // Ctrl-C：置位后由各线程在安全点退出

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

    const SlimeCtx ctx = makeSlimeCtx(worldSeed);

    // ================= 逐条（strip）扫描模式 =================
    if (useLine) {
        StripOptions opt;
        opt.maxRadius = maxRadius;
        opt.threads = T;
        opt.useRefPredicate = !useFast;
        opt.verbose = true;

        const int64_t anchors = (2 * maxRadius + 1) * (2 * maxRadius + 1);
        std::cout << "检测到可用 CPU 核心数: " << cores << "，使用线程数: " << T;
        if (argc <= 3) std::cout << "（默认预留一个逻辑处理器给系统）";
        std::cout << "\n判定实现: " << (useFast ? "fast" : "ref");
        std::cout << "（向量指令: " << slimeImplName() << "）";
        std::cout << "\n搜索方式: line（z 分行、行内沿 x 连续扫描 + 位图匹配）\n";
        std::cout << "扫描区域: x ∈ [" << -maxRadius << ", " << maxRadius << "], z ∈ ["
                  << -maxRadius << ", " << maxRadius << "]，锚点 " << anchors
                  << " 个（Ctrl-C 可提前结束，保留已找到的最优解）\n";

        auto t0 = std::chrono::steady_clock::now();
        StripResult res = scanByStrips(ctx, worldSeed, pattern, opt, g_stopRequested);
        auto t1 = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();

        if (res.found) {
            std::cout << "\n世界种子: " << worldSeed << "\n";
            std::cout << "目标区域: " << W << " x " << H << "\n";
            std::cout << "匹配区域锚点（左上角区块）: x = " << res.x << ", z = " << res.z << "\n";
            std::cout << "覆盖区块范围: x = [" << res.x << ", " << res.x + W - 1 << "], z = ["
                      << res.z << ", " << res.z + H - 1 << "]\n";
            std::cout << "环距离 max(|x|,|z|) = "
                      << (iabs(res.x) > iabs(res.z) ? iabs(res.x) : iabs(res.z)) << "\n";
            std::cout << "实际分布:\n";
            for (int i = 0; i < H; ++i) {
                for (int j = 0; j < W; ++j)
                    std::cout << (slimeAtInline(ctx, static_cast<int32_t>(res.x + i),
                                                static_cast<int32_t>(res.z + j))
                                      ? "1 "
                                      : "0 ");
                std::cout << "\n";
            }
        } else {
            std::cout << "\n在半径 " << maxRadius << " 内未找到匹配的分布区域";
            if (res.aborted) std::cout << "（扫描被用户中断）";
            std::cout << "\n";
        }
        const uint64_t perSec =
            sec > 0.0 ? static_cast<uint64_t>(res.cellsEvaluated / sec) : 0;
        std::cout << "\n命中锚点总数: " << res.matches << std::endl;
        std::cout << "扫描锚点行数: " << res.rowsScanned << " / " << (2 * maxRadius + 1)
                  << std::endl;
        std::cout << "\n查找用时: " << std::fixed << std::setprecision(4) << sec << " 秒"
                  << std::endl;
        std::cout << "评估区块数（每格只判定一次）: " << res.cellsEvaluated << std::endl;
        std::cout << "平均每秒评估区块数: " << perSec << std::endl;
        return res.found ? 0 : 1;
    }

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
        for (int i = 0; i < H && nProbes < MAX_PROBES; ++i)
            for (int j = 0; j < W && nProbes < MAX_PROBES; ++j)
                if (pattern[i][j] == want) {
                    probes[nProbes++] = Probe{i, j, want};
                }

    // ---------- 匹配检查：锚点 (x, z) 处 H×W 区域是否与模板一致 ----------
    // 模板 (i, j) 对应区块 (x+i, z+j)，锚点即区域左上角。
    // 模板值 -1 表示 '?' 通配：该处为史莱姆与否均接受。
    // counter 为调用线程的累计搜索区块计数。
    // skipProbes > 0: 前 skipProbes 个探针格已由预筛确认匹配，无需重复判定
    auto matches = [&](int64_t x, int64_t z, uint64_t& counter, int skipProbes) -> bool {
        for (int i = 0; i < H; ++i) {
            for (int j = 0; j < W; ++j) {
                if (pattern[i][j] < 0) continue; // 通配，跳过
                bool isProbe = false;
                for (int k = 0; k < skipProbes; ++k)
                    if (probes[k].di == i && probes[k].dj == j) isProbe = true;
                if (isProbe) continue;
                int64_t cx = x + i, cz = z + j;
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
    int64_t chunkCells = std::max<int64_t>(1 << 16, 8 * T64); // 批大小（格数），自适应增大

    std::cout << "检测到可用 CPU 核心数: " << cores << "，使用线程数: " << T;
    if (argc <= 3) std::cout << "（默认预留一个逻辑处理器给系统）";
    std::cout << "\n判定实现: " << (useFast ? "fast" : "ref");
    if (useFast) std::cout << "（向量指令: " << slimeImplName() << "）";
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

            if (foundThis) {
                std::lock_guard<std::mutex> lock(outMutex);
                std::cout << "[线程 " << tid << "] 环 " << results[tid].r
                          << ", 段 [" << b << ", " << e << "): 找到匹配 锚点 (x="
                          << results[tid].x << ", z=" << results[tid].z << ")\n";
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

    while (rLo <= maxRadius && !found && !g_stopRequested.load(std::memory_order_relaxed)) {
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
                bool s = slimeAtInline(ctx, static_cast<int32_t>(foundX + i),
                                       static_cast<int32_t>(foundZ + j));
                std::cout << (s ? "1 " : "0 ");
            }
            std::cout << "\n";
        }
    } else {
        std::cout << "\n在环半径 " << maxRadius << " 内未找到匹配的分布区域";
        if (g_stopRequested.load(std::memory_order_relaxed)) std::cout << "（扫描被用户中断）";
        std::cout << "\n";
    }

    // ---------- 统计信息（查找用时 / 平均每秒搜索区块数） ----------
    uint64_t perSec = (elapsedSec > 0.0)
                          ? static_cast<uint64_t>(totalChecks / elapsedSec)
                          : 0;
    std::cout << "\n查找用时: " << std::fixed << std::setprecision(4) << elapsedSec
              << " 秒" << std::endl;
    std::cout << "评估区块数（判定调用次数，含 SIMD 预筛）: " << totalChecks << std::endl;
    std::cout << "平均每秒评估区块数: " << perSec << std::endl;

    return found ? 0 : 1;
}
