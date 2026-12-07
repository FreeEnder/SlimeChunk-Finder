// 性能基准：原始实现 vs 快速标量 vs AVX-512 批量
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "h_isSlimeChunk.h"
#include "h_slime_fast.h"

static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 逐点判定的统一测法：遍历 side×side 的区块区域（按行，固定 x 变 z）
template <typename F>
static double benchPoints(F f, int32_t x0, int32_t z0, int side, int reps, uint64_t& sink) {
    double best = 1e30;
    for (int r = 0; r < reps; ++r) {
        uint64_t acc = 0;
        double t0 = now();
        for (int i = 0; i < side; ++i) {
            int32_t x = x0 + i;
            for (int j = 0; j < side; ++j) acc += f(x, z0 + j) ? 1 : 0;
        }
        double t1 = now();
        if (t1 - t0 < best) best = t1 - t0;
        sink += acc;
    }
    return best;
}

// 批量接口测法：按行整行求值
template <typename F>
static double benchRows(F f, int32_t x0, int32_t z0, int side, int reps, uint64_t& sink) {
    std::vector<uint8_t> buf((size_t)side);
    double best = 1e30;
    for (int r = 0; r < reps; ++r) {
        uint64_t acc = 0;
        double t0 = now();
        for (int i = 0; i < side; ++i) {
            f(x0 + i, z0, side, buf.data());
            for (int j = 0; j < side; ++j) acc += buf[j];
        }
        double t1 = now();
        if (t1 - t0 < best) best = t1 - t0;
        sink += acc;
    }
    return best;
}

int main(int argc, char** argv) {
    const int side = (argc > 1) ? std::atoi(argv[1]) : 4096;
    const int reps = (argc > 2) ? std::atoi(argv[2]) : 3;
    const int64_t seed = 123456789LL;
    const int64_t total = (int64_t)side * side;

    SlimeCtx ctx = makeSlimeCtx(seed);
    uint64_t sink = 0;

    std::printf("快速实现: %s\n", slimeImplName());
    std::printf("种子 %lld，区域 %d x %d = %lld 区块，取 %d 次最快值\n\n",
                (long long)seed, side, side, (long long)total, reps);

    // 附近坐标（|坐标| < 4096，扫描器常用范围）
    const int32_t nearX = -side / 2, nearZ = -side / 2;
    // 远处坐标（32 位大坐标，检验是否有意外的范围依赖）
    const int32_t farX = 1000000000, farZ = -1500000000;

    struct Row {
        const char* name;
        double secNear, secFar;
    };
    std::vector<Row> rows;

    auto add = [&](const char* name, double a, double b) { rows.push_back({name, a, b}); };

    {
        uint64_t s1 = 0, s2 = 0;
        double a = benchPoints([&](int32_t x, int32_t z) { return isSlimeChunk(seed, x, z); },
                               nearX, nearZ, side, reps, s1);
        double b = benchPoints([&](int32_t x, int32_t z) { return isSlimeChunk(seed, x, z); },
                               farX, farZ, side, reps, s2);
        sink += s1 + s2;
        add("isSlimeChunk (原始)", a, b);
    }
    {
        uint64_t s1 = 0, s2 = 0;
        double a = benchPoints([&](int32_t x, int32_t z) { return slimeAt(ctx, x, z); },
                               nearX, nearZ, side, reps, s1);
        double b = benchPoints([&](int32_t x, int32_t z) { return slimeAt(ctx, x, z); },
                               farX, farZ, side, reps, s2);
        sink += s1 + s2;
        add("slimeAt (快速标量)", a, b);
    }
    {
        uint64_t s1 = 0, s2 = 0;
        double a = benchRows([&](int32_t x, int32_t z, int n, uint8_t* o) {
                        slimeRowZ(ctx, x, z, n, o);
                    }, nearX, nearZ, side, reps, s1);
        double b = benchRows([&](int32_t x, int32_t z, int n, uint8_t* o) {
                        slimeRowZ(ctx, x, z, n, o);
                    }, farX, farZ, side, reps, s2);
        sink += s1 + s2;
        add("slimeRowZ (AVX-512)", a, b);
    }
    {
        uint64_t s1 = 0, s2 = 0;
        double a = benchRows([&](int32_t x, int32_t z, int n, uint8_t* o) {
                        slimeRowX(ctx, x, z, n, o);
                    }, nearX, nearZ, side, reps, s1);
        double b = benchRows([&](int32_t x, int32_t z, int n, uint8_t* o) {
                        slimeRowX(ctx, x, z, n, o);
                    }, farX, farZ, side, reps, s2);
        sink += s1 + s2;
        add("slimeRowX (AVX-512)", a, b);
    }

    const double baseNear = rows[0].secNear, baseFar = rows[0].secFar;
    std::printf("%-24s %14s %16s %14s %16s\n", "实现", "近坐标 ns/区块", "M区块/秒",
                "远坐标 ns/区块", "M区块/秒");
    std::printf("%s\n", std::string(94, '-').c_str());
    for (const auto& r : rows) {
        std::printf("%-24s %14.2f %16.1f %14.2f %16.1f\n", r.name, r.secNear / total * 1e9,
                    total / r.secNear / 1e6, r.secFar / total * 1e9, total / r.secFar / 1e6);
    }
    std::printf("%s\n", std::string(94, '-').c_str());
    std::printf("%-24s %14.1fx %15s %14.1fx\n", "相对原始实现的加速", baseNear / rows[1].secNear, "",
                baseFar / rows[1].secFar);
    std::printf("%-24s %14.1fx %15s %14.1fx\n", "（AVX-512 行批量）", baseNear / rows[2].secNear, "",
                baseFar / rows[2].secFar);

    std::printf("\n[sink=%llu]\n", (unsigned long long)sink);
    return 0;
}
