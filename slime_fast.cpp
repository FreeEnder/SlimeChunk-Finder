#include "h_slime_fast.h"

#include <immintrin.h>

// ===========================================================================
// 批量（AVX-512）实现
// ---------------------------------------------------------------------------
// 固定一轴后，连续的 16 个区块只有单轴贡献在变。每 16 个区块只需：
//   * 2 次 vpmulld  —— 32 位乘法：x*x（或 z*z）与 z*389711 / x*5947611
//   * 4 次 vpmullq  —— 48 位域需要的 64 位乘法：轴贡献的高位部分与 LCG 步进
//   * 1 次 vpmulld  —— n % 10 == 0 的乘法判零
// 其余都是加减/移位/掩码/比较。相比逐点实现省掉了重复的轴项与全部取模运算。
//
// 判零技巧（与 GCC 对 (n % 10u) == 0 生成的序列一致）：
//   n % 10 == 0  ⇔  rotr32(n * 0xCCCCCCCD, 1) <= 0x19999999
// 其中 0xCCCCCCCD = ceil(2^35 / 10)，旋转操作顺带判掉了奇偶性，全程无分支。
// ===========================================================================

namespace {

#define SLIME_AVX512 __attribute__((target("avx512f,avx512dq")))

bool detectAVX512() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq");
}

const bool g_avx512 = detectAVX512();  // 进程启动时确定一次

inline bool haveAVX512() { return g_avx512; }

// 一次 LCG 步进并右移 17 位（Java: next(31) 后 seed >>> 17），8 个 64 位车道
SLIME_AVX512 inline __m512i lcgStep8(__m512i u, __m512i vmask, __m512i vk, __m512i vmult,
                                     __m512i vadd) {
    __m512i s = _mm512_and_si512(
        _mm512_add_epi64(_mm512_mullo_epi64(_mm512_xor_si512(u, vk), vmult), vadd), vmask);
    return _mm512_srli_epi64(s, 17);
}

// 16 车道的公共收尾：LCG 步进 + nextInt(10)==0 判定，返回 16 个 0/1 字节。
// u_lo / u_hi 分别是车道 0..7 与 8..15 的 initialSeed mod 2^48。
SLIME_AVX512 inline __mmask16 finalize16Mask(__m512i u_lo, __m512i u_hi) {
    const __m512i vmask  = _mm512_set1_epi64(static_cast<long long>(SLIME_MASK48));
    const __m512i vk     = _mm512_set1_epi64(static_cast<long long>(SLIME_XOR_K));
    const __m512i vmult  = _mm512_set1_epi64(static_cast<long long>(SLIME_MULT));
    const __m512i vadd   = _mm512_set1_epi64(static_cast<long long>(SLIME_ADDEND));
    const __m512i vinv10 = _mm512_set1_epi32(static_cast<int>(0xCCCCCCCDu));
    const __m512i vlim   = _mm512_set1_epi32(0x19999999);

    // 8+8 个 64 位车道 -> 16 个 32 位车道（此时每个值都 < 2^31）
    __m512i n32 = _mm512_inserti64x4(
        _mm512_castsi256_si512(_mm512_cvtepi64_epi32(lcgStep8(u_lo, vmask, vk, vmult, vadd))),
        _mm512_cvtepi64_epi32(lcgStep8(u_hi, vmask, vk, vmult, vadd)), 1);
    __m512i prod = _mm512_mullo_epi32(n32, vinv10);
    __m512i rot  = _mm512_or_si512(_mm512_srli_epi32(prod, 1), _mm512_slli_epi32(prod, 31));
    return _mm512_cmple_epu32_mask(rot, vlim);
}

// 16 个 0/1 字节
SLIME_AVX512 inline __m128i finalize16(__m512i u_lo, __m512i u_hi) {
    __mmask16 ok = finalize16Mask(u_lo, u_hi);
    return _mm512_cvtepi32_epi8(_mm512_maskz_set1_epi32(ok, 1));
}

// 16 个连续区块，坐标由 vz32 / vx32 给出（int32 车道），c0 = base + 另一轴贡献。
template <bool axisZ, bool wantMask>
SLIME_AVX512 inline auto kernel16(__m512i vcoord, __m512i vc0) {
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(SLIME_MASK48));
    const __m512i v3     = _mm512_set1_epi64(4392871LL);   // 0x4307A7
    const __m512i v4     = _mm512_set1_epi32(389711);      // 0x5F24F
    const __m512i v1     = _mm512_set1_epi32(4987142);     // 0x4C1906
    const __m512i v2     = _mm512_set1_epi32(5947611);     // 0x5AC0DB

    __m512i sq = _mm512_mullo_epi32(vcoord, vcoord);       // (int32)(c*c)
    __m512i lo, hi;
    if (axisZ) {
        // G(z) = sext((int32)(z*z)) * 4392871 + sext((int32)(z*389711))
        __m512i t4 = _mm512_mullo_epi32(vcoord, v4);
        lo = _mm512_add_epi64(
                 _mm512_mullo_epi64(_mm512_cvtepi32_epi64(_mm512_castsi512_si256(sq)), v3),
                 _mm512_cvtepi32_epi64(_mm512_castsi512_si256(t4)));
        hi = _mm512_add_epi64(
                 _mm512_mullo_epi64(_mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(sq, 1)), v3),
                 _mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(t4, 1)));
    } else {
        // F(x) = sext((int32)(x*x*4987142)) + sext((int32)(x*5947611))
        __m512i t2 = _mm512_mullo_epi32(vcoord, v2);
        __m512i t1 = _mm512_mullo_epi32(sq, v1);
        lo = _mm512_add_epi64(_mm512_cvtepi32_epi64(_mm512_castsi512_si256(t1)),
                              _mm512_cvtepi32_epi64(_mm512_castsi512_si256(t2)));
        hi = _mm512_add_epi64(_mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(t1, 1)),
                              _mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(t2, 1)));
    }
    lo = _mm512_and_si512(_mm512_add_epi64(vc0, lo), vmask);
    hi = _mm512_and_si512(_mm512_add_epi64(vc0, hi), vmask);
    if constexpr (wantMask) return finalize16Mask(lo, hi);
    else return finalize16(lo, hi);
}

// 沿某轴连续 n 个区块的通用实现
template <bool axisZ>
SLIME_AVX512 void rowAvx512(const SlimeCtx& ctx, int32_t fixed, int32_t start, int n,
                            uint8_t* out) {
    const uint64_t other = axisZ ? slimeContribX(fixed) : slimeContribZ(fixed);
    const __m512i vc0 = _mm512_set1_epi64(static_cast<long long>((ctx.base + other) & SLIME_MASK48));
    const __m512i v16 = _mm512_set1_epi32(16);
    __m512i vcoord = _mm512_add_epi32(_mm512_set1_epi32(start),
                                      _mm512_set_epi32(15, 14, 13, 12, 11, 10, 9, 8,
                                                       7, 6, 5, 4, 3, 2, 1, 0));
    int i = 0;
    for (; i + 16 <= n; i += 16) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i),
                         axisZ ? kernel16<true, false>(vcoord, vc0)
                               : kernel16<false, false>(vcoord, vc0));
        vcoord = _mm512_add_epi32(vcoord, v16);
    }
    for (; i < n; ++i) {
        int32_t c = static_cast<int32_t>(start + i);
        out[i] = (axisZ ? slimeAtInline(ctx, fixed, c) : slimeAtInline(ctx, c, fixed)) ? 1 : 0;
    }
}

// 沿某轴连续 n（<=16）个区块，返回“状态 == wantSlime”的位掩码
// fixedBase 已含 seed 与固定轴的贡献
template <bool axisZ>
SLIME_AVX512 uint32_t mask16Avx512(uint64_t fixedBase, int32_t start, int n, int wantSlime) {
    const __m512i vc0 = _mm512_set1_epi64(static_cast<long long>(fixedBase));
    __m512i vcoord = _mm512_add_epi32(_mm512_set1_epi32(start),
                                      _mm512_set_epi32(15, 14, 13, 12, 11, 10, 9, 8,
                                                       7, 6, 5, 4, 3, 2, 1, 0));
    __mmask16 m = axisZ ? kernel16<true, true>(vcoord, vc0) : kernel16<false, true>(vcoord, vc0);
    uint32_t bits = wantSlime ? static_cast<uint32_t>(m) : (~static_cast<uint32_t>(m) & 0xFFFFu);
    return bits & ((1u << n) - 1u);
}

}  // namespace

// =============================== 对外接口 ===============================

SlimeCtx makeSlimeCtx(int64_t worldSeed) {
    return SlimeCtx{static_cast<uint64_t>(worldSeed) & SLIME_MASK48};
}

bool slimeAt(const SlimeCtx& ctx, int32_t chunkX, int32_t chunkZ) {
    return slimeAtInline(ctx, chunkX, chunkZ);
}

void slimeRowZ(const SlimeCtx& ctx, int32_t chunkX, int32_t z0, int n, uint8_t* out) {
    if (n <= 0) return;
    if (haveAVX512()) {
        rowAvx512<true>(ctx, chunkX, z0, n, out);
        return;
    }
    for (int i = 0; i < n; ++i)
        out[i] = slimeAtInline(ctx, chunkX, static_cast<int32_t>(z0 + i)) ? 1 : 0;
}

void slimeRowX(const SlimeCtx& ctx, int32_t x0, int32_t chunkZ, int n, uint8_t* out) {
    if (n <= 0) return;
    if (haveAVX512()) {
        rowAvx512<false>(ctx, chunkZ, x0, n, out);
        return;
    }
    for (int i = 0; i < n; ++i)
        out[i] = slimeAtInline(ctx, static_cast<int32_t>(x0 + i), chunkZ) ? 1 : 0;
}

uint32_t slimeMask16Z(const SlimeCtx& ctx, int32_t chunkX, int32_t z0, int n, int wantSlime) {
    if (n <= 0) return 0;
    if (n > 16) n = 16;  // 掩码只有 16 位
    if (haveAVX512()) return mask16Avx512<true>(slimeFixedAxisBase(ctx, chunkX, true), z0, n, wantSlime);
    uint32_t bits = 0;
    for (int i = 0; i < n; ++i)
        if (slimeAtInline(ctx, chunkX, static_cast<int32_t>(z0 + i)) == (wantSlime != 0))
            bits |= 1u << i;
    return bits;
}

uint32_t slimeMask16X(const SlimeCtx& ctx, int32_t x0, int32_t chunkZ, int n, int wantSlime) {
    if (n <= 0) return 0;
    if (n > 16) n = 16;  // 掩码只有 16 位
    if (haveAVX512()) return mask16Avx512<false>(slimeFixedAxisBase(ctx, chunkZ, false), x0, n, wantSlime);
    uint32_t bits = 0;
    for (int i = 0; i < n; ++i)
        if (slimeAtInline(ctx, static_cast<int32_t>(x0 + i), chunkZ) == (wantSlime != 0))
            bits |= 1u << i;
    return bits;
}

uint32_t slimeMask16ZFromBase(uint64_t fixedBase, int32_t z0, int n, int wantSlime) {
    if (n <= 0) return 0;
    if (n > 16) n = 16;
    if (haveAVX512()) return mask16Avx512<true>(fixedBase, z0, n, wantSlime);
    uint32_t bits = 0;
    for (int i = 0; i < n; ++i) {
        uint64_t u = (fixedBase + slimeContribZ(static_cast<int32_t>(z0 + i))) & SLIME_MASK48;
        if (slimeFinalCheck(u) == (wantSlime != 0)) bits |= 1u << i;
    }
    return bits;
}

uint32_t slimeMask16XFromBase(uint64_t fixedBase, int32_t x0, int n, int wantSlime) {
    if (n <= 0) return 0;
    if (n > 16) n = 16;
    if (haveAVX512()) return mask16Avx512<false>(fixedBase, x0, n, wantSlime);
    uint32_t bits = 0;
    for (int i = 0; i < n; ++i) {
        uint64_t u = (fixedBase + slimeContribX(static_cast<int32_t>(x0 + i))) & SLIME_MASK48;
        if (slimeFinalCheck(u) == (wantSlime != 0)) bits |= 1u << i;
    }
    return bits;
}

// ---------- 逐条扫描用的位图生成 ----------

void slimeFillFx(const SlimeCtx& ctx, int32_t x0, int len, uint64_t* fx) {
    for (int i = 0; i < len; ++i)
        fx[i] = (ctx.base + slimeContribX(static_cast<int32_t>(x0 + i))) & SLIME_MASK48;
}

namespace {

// 由预计算的 fx 生成一行 64 个状态位（k = 0..3，每 16 个一组）
SLIME_AVX512 inline uint64_t bits64Avx512(const uint64_t* fx, __m512i vgz, int k) {
    const __m512i vmask  = _mm512_set1_epi64(static_cast<long long>(SLIME_MASK48));
    __m512i lo = _mm512_and_si512(_mm512_add_epi64(_mm512_loadu_si512(fx + 16 * k), vgz), vmask);
    __m512i hi = _mm512_and_si512(_mm512_add_epi64(_mm512_loadu_si512(fx + 16 * k + 8), vgz), vmask);
    return static_cast<uint64_t>(finalize16Mask(lo, hi));
}

// 不足 16 个的尾部（n < 16）
SLIME_AVX512 inline uint32_t bitsN_avx512(const uint64_t* fx, __m512i vgz, int n) {
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(SLIME_MASK48));
    __m512i lo = _mm512_and_si512(_mm512_add_epi64(_mm512_loadu_si512(fx), vgz), vmask);
    __m512i hi = _mm512_and_si512(_mm512_add_epi64(_mm512_loadu_si512(fx + 8), vgz), vmask);
    uint32_t m = static_cast<uint32_t>(finalize16Mask(lo, hi));
    return m & ((1u << n) - 1u);
}

SLIME_AVX512 void bitsFromFxAvx512(const uint64_t* fx, uint64_t gz, int len, uint64_t* out) {
    const __m512i vgz = _mm512_set1_epi64(static_cast<long long>(gz));
    int i = 0;
    for (; i + 64 <= len; i += 64) {
        uint64_t w = bits64Avx512(fx + i, vgz, 0);
        w |= bits64Avx512(fx + i, vgz, 1) << 16;
        w |= bits64Avx512(fx + i, vgz, 2) << 32;
        w |= bits64Avx512(fx + i, vgz, 3) << 48;
        out[i >> 6] = w;
    }
    // 尾部所在字与哨兵字先清零，再按 16 位一段填入
    const int tailWord = i >> 6;
    out[tailWord] = 0;
    out[tailWord + 1] = 0;
    for (; i < len; i += 16) {
        const int n = (len - i >= 16) ? 16 : (len - i);
        uint32_t m = bitsN_avx512(fx + i, vgz, n);
        out[i >> 6] |= static_cast<uint64_t>(m) << (i & 63);
    }
}

}  // namespace

void slimeBitsFromFx(const uint64_t* fx, uint64_t gz, int len, uint64_t* out) {
    if (len <= 0) return;
    if (haveAVX512()) {
        bitsFromFxAvx512(fx, gz, len, out);
        return;
    }
    // 标量回退
    const int words = (len >> 6) + 2;
    for (int wd = 0; wd < words; ++wd) out[wd] = 0;
    for (int i = 0; i < len; ++i) {
        uint64_t u = (fx[i] + gz) & SLIME_MASK48;
        if (slimeFinalCheck(u)) out[i >> 6] |= 1ULL << (i & 63);
    }
}

const char* slimeImplName() { return haveAVX512() ? "avx512" : "scalar"; }
