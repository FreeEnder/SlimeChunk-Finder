#include <cstdint>

// 严格模拟 Java 的 int 乘法（32位有符号溢出，模 2^32 后按二进制补码解释）
static inline int32_t java_int_mul(int32_t a, int32_t b) {
    // 转为无符号做乘法（自动模 2^32），再转回有符号（二进制补码）
    return static_cast<int32_t>(static_cast<uint32_t>(a) * static_cast<uint32_t>(b));
}

bool isSlimeChunk(int64_t worldSeed, int32_t chunkX, int32_t chunkZ) {
    // ---------- 1. 严格模拟 Java 的 int 乘法溢出 ----------
    // 对应 (long)(chunkX * chunkX * 4987142)
    int32_t xSq = java_int_mul(chunkX, chunkX);
    int32_t term1 = java_int_mul(xSq, 4987142);      // 已溢出

    // 对应 (long)(chunkX * 5947611)
    int32_t term2 = java_int_mul(chunkX, 5947611);

    // 对应 (long)(chunkZ * chunkZ) * 4392871L
    // 注意：chunkZ * chunkZ 是 int 溢出，先算，再符号扩展为 long，最后做 long 乘法
    int32_t zSq = java_int_mul(chunkZ, chunkZ);
    int64_t term3 = static_cast<int64_t>(zSq) * 4392871LL;

    // 对应 (long)(chunkZ * 389711)
    int32_t term4 = java_int_mul(chunkZ, 389711);

    // ---------- 2. 严格模拟 Java 的 long 加法/异或溢出 ----------
    // 使用 uint64_t 保证模 2^64 环绕（定义明确）
    uint64_t initialSeed = static_cast<uint64_t>(worldSeed);
    initialSeed += static_cast<uint64_t>(static_cast<int64_t>(term1));
    initialSeed += static_cast<uint64_t>(static_cast<int64_t>(term2));
    initialSeed += static_cast<uint64_t>(term3);
    initialSeed += static_cast<uint64_t>(static_cast<int64_t>(term4));
    // 最后异或（按位，不分符号）
    initialSeed ^= static_cast<uint64_t>(987234911LL);

    // ---------- 3. 模拟 Java Random 构造函数 ----------
    const uint64_t multiplier = 0x5DEECE66DULL;
    const uint64_t addend     = 0xBULL;
    const uint64_t mask48     = (1ULL << 48) - 1;

    uint64_t seed = (initialSeed ^ multiplier) & mask48;

    // ---------- 4. 模拟 rng.nextInt(10) ----------
    // nextInt(10) 内部调用 next(31)
    // next(31): seed = (seed * multiplier + addend) & mask; return (int)(seed >>> (48 - 31))
    seed = (seed * multiplier + addend) & mask48;
    int32_t bits = static_cast<int32_t>(seed >> 17); // 等价于 >>> 17

    return (bits % 10) == 0;
}