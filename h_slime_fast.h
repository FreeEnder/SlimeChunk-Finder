#ifndef H_SLIME_FAST_H
#define H_SLIME_FAST_H

#include <cstdint>
#include <cstddef>

// ===========================================================================
// 史莱姆区块快速判定
// ---------------------------------------------------------------------------
// 与 f_isSlimeChunk.cpp 的 isSlimeChunk() 逐位等价，但把判定改写为“按轴预计算
// 贡献 + 单次 LCG 步进”：
//
//     initialSeed ≡ seed + F(chunkX) + G(chunkZ)   (mod 2^48)
//     seed48      = (initialSeed ^ 987234911 ^ MULT) & (2^48-1)
//     next        = (seed48 * MULT + 0xB) & (2^48-1)
//     slime       ⇔  (next >>> 17) % 10 == 0
//
// 依据：
//   1) 最终只用到低 48 位 —— Random 构造函数与 next(31) 都做了 & ((1<<48)-1)，
//      加法/异或都是低位置独立的，所以整个判定只依赖 initialSeed mod 2^48。
//   2) 两轴贡献可分离 —— (long)(x*x*4987142) 与 (long)(x*5947611) 只依赖 x，
//      (long)(z*z)*4392871L 与 (long)(z*389711) 只依赖 z，各自先模 2^48 再相加。
//      常量 987234911 与 MULT 两次异或可合并成一个常量。
//   3) n % 10 == 0 用乘法判定（无除法）：见 below 的 inv5 技巧，或直接用
//      unsigned % 常量（编译器会生成等价的乘/移位序列）。
//
// 单点判定退化为：2 次 32 位乘法求 F，3 次乘法求 G，1 次 48 位乘法走 LCG。
// 真正的加速来自批量接口（slimeRowZ / slimeRowX）：固定一轴后，另一轴贡献用
// AVX-512 一次算 16 个区块。
// ===========================================================================

constexpr uint64_t SLIME_MASK48  = (1ULL << 48) - 1;
constexpr uint64_t SLIME_MULT    = 0x5DEECE66DULL;   // java.util.Random 乘子
constexpr uint64_t SLIME_ADDEND  = 0xBULL;           // java.util.Random 加数
constexpr uint64_t SLIME_XOR_K   = (987234911ULL ^ SLIME_MULT) & SLIME_MASK48;

// 每个世界种子只需构造一次的上下文（保存 worldSeed mod 2^48）
struct SlimeCtx {
    uint64_t base;  // worldSeed mod 2^48
};

// ---- F(x)：只含 chunkX 的贡献（mod 2^48）----
inline uint64_t slimeContribX(int32_t chunkX) {
    uint32_t x  = static_cast<uint32_t>(chunkX);
    uint32_t t1 = (x * x) * 4987142u;  // Java: (long)(chunkX * chunkX * 0x4C1906)
    uint32_t t2 = x * 5947611u;        // Java: (long)(chunkX * 0x5AC0DB)
    // Java 里两项各自被符号扩展成 long 后再相加，故必须分别符号扩展
    return (static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(t1))) +
            static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(t2)))) &
           SLIME_MASK48;
}

// ---- G(z)：只含 chunkZ 的贡献（mod 2^48）----
inline uint64_t slimeContribZ(int32_t chunkZ) {
    uint32_t z  = static_cast<uint32_t>(chunkZ);
    // Java: (long)(chunkZ * chunkZ) —— 先做 int 乘法（模 2^32）再符号扩展成 long
    int64_t t3 = static_cast<int64_t>(static_cast<int32_t>(z * z)) * 4392871LL;
    int64_t t4 = static_cast<int64_t>(static_cast<int32_t>(z * 389711u));
    return static_cast<uint64_t>(t3 + t4) & SLIME_MASK48;
}

// ---- 收尾：一次 LCG 步进 + nextInt(10) == 0 ----
// n 恒 < 2^31，用无符号取模，编译器生成“乘法 + 旋转 + 比较”的无分支序列。
inline bool slimeFinalCheck(uint64_t u) {
    uint64_t s = (((u ^ SLIME_XOR_K) * SLIME_MULT) + SLIME_ADDEND) & SLIME_MASK48;
    return static_cast<uint32_t>(s >> 17) % 10u == 0u;
}

// 单区块判定（内联快速路径）
inline bool slimeAtInline(const SlimeCtx& ctx, int32_t chunkX, int32_t chunkZ) {
    uint64_t u = (ctx.base + slimeContribX(chunkX) + slimeContribZ(chunkZ)) & SLIME_MASK48;
    return slimeFinalCheck(u);
}

// 由世界种子构造上下文
SlimeCtx makeSlimeCtx(int64_t worldSeed);

// 单区块判定（导出符号，供外部/基准测试调用）
bool slimeAt(const SlimeCtx& ctx, int32_t chunkX, int32_t chunkZ);

// 批量判定：沿 z 方向连续 n 个区块（chunkX 固定，chunkZ = z0 .. z0+n-1）。
// out[k] 写入 0/1。调用方需保证 z0 .. z0+n-1 均在 int32 取值范围内。
void slimeRowZ(const SlimeCtx& ctx, int32_t chunkX, int32_t z0, int n, uint8_t* out);

// 批量判定：沿 x 方向连续 n 个区块（chunkZ 固定，chunkX = x0 .. x0+n-1）。
void slimeRowX(const SlimeCtx& ctx, int32_t x0, int32_t chunkZ, int n, uint8_t* out);

// 批量判定（预筛用）：沿 z 方向连续 n 个区块（n <= 16），返回 16 位掩码，
// 第 t 位 = (第 t 个区块状态 == wantSlime)。wantSlime 取 0 或 1。
uint32_t slimeMask16Z(const SlimeCtx& ctx, int32_t chunkX, int32_t z0, int n, int wantSlime);

// 同上，沿 x 方向（chunkX = x0 .. x0+n-1）。
uint32_t slimeMask16X(const SlimeCtx& ctx, int32_t x0, int32_t chunkZ, int n, int wantSlime);

// 预计算「seed + 固定轴贡献」（mod 2^48）：沿某个环边扫描时固定不变，可提到循环外
//   axisFixedIsX = true  —— 固定的是 chunkX（即沿 z 方向扫描），返回 seed + F(chunkX)
//   axisFixedIsX = false —— 固定的是 chunkZ，返回 seed + G(chunkZ)
inline uint64_t slimeFixedAxisBase(const SlimeCtx& ctx, int32_t fixedCoord, bool axisFixedIsX) {
    return (ctx.base + (axisFixedIsX ? slimeContribX(fixedCoord) : slimeContribZ(fixedCoord))) &
           SLIME_MASK48;
}

// 同上批量接口，但由调用方给出 slimeFixedAxisBase 的结果（省掉每次调用的固定轴开销）
uint32_t slimeMask16ZFromBase(uint64_t fixedBase, int32_t z0, int n, int wantSlime);
uint32_t slimeMask16XFromBase(uint64_t fixedBase, int32_t x0, int n, int wantSlime);

// ---------- 逐条（strip）扫描用的位图接口 ----------
// 沿 x 方向扫描时，F(x) 与行号无关，可以整条线只算一次：
//   fx[i] = (ctx.base + F(x0 + i)) mod 2^48
void slimeFillFx(const SlimeCtx& ctx, int32_t x0, int len, uint64_t* fx);

// 用预计算的 fx 生成一整行的状态位图：u = (fx[i] + gz) mod 2^48，
// 结果按低位在前打包成 64 位字。
//   * out 需要 (len>>6) + 2 个 64 位字（末尾留一个 0 的哨兵字，便于越界取位）
//   * fx 需要至少 ceil(len/16)*16 个可读元素（SIMD 尾部按 16 个一组读取）
//   * 超出 len 的位写 0
void slimeBitsFromFx(const uint64_t* fx, uint64_t gz, int len, uint64_t* out);

// 当前使用的实现名（"avx512" 或 "scalar"）
const char* slimeImplName();

#endif
