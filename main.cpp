// 史莱姆区块分布扫描器
//
// 功能：给定世界种子与一个 N×M 的目标分布模板，从区块坐标 (0,0) 出发，
//       按方块环（max(|x|,|z|) 递增）向外螺旋搜索，找到离起点最近的、
//       分布完全匹配的区域并输出其位置。
//
// 用法：
//   ./scanner [输入文件] [最大搜索半径]
//     输入文件默认为 input.txt；最大搜索半径默认为 100000。
//
// 输入格式 (input.txt)：
//   第一行：世界种子（int64，可为负）
//   第二行：目标区域大小（宽 高）
//   之后 H 行：每行 W 个 0/1/?，表示区域内各区块的史莱姆状态要求
//     （1 = 必须是史莱姆区块，0 = 必须是普通区块，? = 通配，均可接受）
//
// 输出：匹配区域的锚点（左上角）区块坐标、覆盖范围、实际分布，
//       以及查找用时和平均每秒搜索区块数。

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>
#include "h_isSlimeChunk.h"

static const int64_t DEFAULT_MAX_RADIUS = 100000; // 搜索半径上限，防止无匹配时无限循环

static inline int64_t iabs(int64_t v) { return v < 0 ? -v : v; }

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
    uint64_t chunkChecks = 0; // 累计调用 isSlimeChunk 的次数（即搜索过的区块数）
    auto matches = [&](int64_t x, int64_t z) -> bool {
        for (int i = 0; i < H; ++i) {
            for (int j = 0; j < W; ++j) {
                if (pattern[i][j] < 0) continue; // 通配，跳过
                int64_t cx = x + i, cz = z + j;
                if (cx < INT32_MIN || cx > INT32_MAX || cz < INT32_MIN || cz > INT32_MAX)
                    return false;
                ++chunkChecks;
                bool slime = isSlimeChunk(worldSeed, static_cast<int32_t>(cx),
                                          static_cast<int32_t>(cz));
                if (slime != (pattern[i][j] == 1))
                    return false; // 第一个不匹配即可提前退出
            }
        }
        return true;
    };

    // ---------- 从 (0,0) 按方块环向外螺旋搜索 ----------
    // 环 r 上的点满足 max(|x|, |z|) == r；环内按固定顺序（顺时针螺旋）扫描。
    // 这样第一个命中的区域即离起点（按环距离）最近。
    auto tStart = std::chrono::steady_clock::now(); // 计时开始
    int64_t foundX = 0, foundZ = 0;
    bool found = false;

    for (int64_t r = 0; r <= maxRadius && !found; ++r) {
        if (r > 0 && r % 10000 == 0) {
            std::cerr << "已搜索到环 r = " << r << " ..." << std::endl;
        }
        if (r == 0) {
            if (matches(0, 0)) { foundX = 0; foundZ = 0; found = true; }
            continue;
        }
        // 顶行 (z = -r)：从左到右
        for (int64_t x = -r; x <= r && !found; ++x)
            if (matches(x, -r)) { foundX = x; foundZ = -r; found = true; }
        // 右列 (x = r)：从上到下
        for (int64_t z = -r + 1; z <= r && !found; ++z)
            if (matches(r, z)) { foundX = r; foundZ = z; found = true; }
        // 底行 (z = r)：从右到左
        for (int64_t x = r - 1; x >= -r && !found; --x)
            if (matches(x, r)) { foundX = x; foundZ = r; found = true; }
        // 左列 (x = -r)：从下到上
        for (int64_t z = r - 1; z >= -r + 1 && !found; --z)
            if (matches(-r, z)) { foundX = -r; foundZ = z; found = true; }
    }

    // ---------- 输出结果 ----------
    auto tEnd = std::chrono::steady_clock::now(); // 计时结束
    double elapsedSec = std::chrono::duration<double>(tEnd - tStart).count();

    if (found) {
        std::cout << "世界种子: " << worldSeed << "\n";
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
        std::cout << "在环半径 " << maxRadius << " 内未找到匹配的分布区域\n";
    }

    // ---------- 统计信息（查找用时 / 平均每秒搜索区块数） ----------
    uint64_t perSec = (elapsedSec > 0.0)
                          ? static_cast<uint64_t>(chunkChecks / elapsedSec)
                          : 0;
    std::cout << "\n查找用时: " << std::fixed << std::setprecision(3) << elapsedSec
              << " 秒" << std::endl;
    std::cout << "搜索区块数（isSlimeChunk 调用次数）: " << chunkChecks << std::endl;
    std::cout << "平均每秒搜索区块数: " << perSec << std::endl;

    return found ? 0 : 1;
}
