#!/usr/bin/env python3
"""独立实现 Java java.util.Random / Minecraft 史莱姆判定，交叉验证 C++ 扫描器结果。"""
import sys

MASK48 = (1 << 48) - 1
MULT = 0x5DEECE66D
ADD = 0xB

def mul32(a, b):
    """Java int 乘法（32 位有符号溢出）"""
    r = (a * b) & 0xFFFFFFFF
    return r - 0x100000000 if r >= 0x80000000 else r

def is_slime(seed, x, z):
    """严格模拟 Java 的 seededSlimeChunk 运算顺序与溢出"""
    x = int(x); z = int(z)
    t1 = mul32(mul32(x, x), 4987142)            # (long)(chunkX*chunkX*0x4C1906)
    t2 = mul32(x, 5947611)                      # (long)(chunkX*0x5AC0DB)
    t3 = mul32(z, z) * 4392871                  # (long)(chunkZ*chunkZ*0x4307A7L)
    t4 = mul32(z, 389711)                       # (long)(chunkZ*0x5F24F)
    initial = (seed + t1 + t2 + t3 + t4) ^ 987234911
    initial &= 0xFFFFFFFFFFFFFFFF                # long 溢出环绕
    s = (initial ^ MULT) & MASK48               # Random 构造
    s = (s * MULT + ADD) & MASK48               # next(31)
    bits = s >> 17
    return (bits % 10) == 0

def parse_tok(v):
    """解析模板元素：1=史莱姆，0=非史莱姆，?=通配(-1)"""
    return -1 if v == "?" else int(v)

def main():
    if len(sys.argv) >= 4:
        seed = int(sys.argv[1])
        W, H = int(sys.argv[2]), int(sys.argv[3])
        pat = []
        for _ in range(H):
            pat.append([parse_tok(v) for v in sys.stdin.readline().split()])
    else:
        path = sys.argv[1] if len(sys.argv) > 1 else "input.txt"
        with open(path) as f:
            seed = int(f.readline())
            W, H = map(int, f.readline().split())
            pat = [[parse_tok(v) for v in f.readline().split()] for _ in range(H)]
    assert len(pat) == H and all(len(r) == W for r in pat)

    found = None
    # 暴力：按与扫描器相同的环顺序搜索
    r = 0
    while found is None:
        ring = [(0, 0)] if r == 0 else (
            [(x, -r) for x in range(-r, r + 1)] +
            [(r, z) for z in range(-r + 1, r + 1)] +
            [(x, r) for x in range(r - 1, -r - 1, -1)] +
            [(-r, z) for z in range(r - 1, -r, -1)])
        for (x, z) in ring:
            ok = True
            for i in range(H):
                for j in range(W):
                    # 模板 (i, j) 对应区块 (x + j, z + i)：行 = z、列 = x
                    if pat[i][j] != -1 and is_slime(seed, x + j, z + i) != (pat[i][j] == 1):
                        ok = False; break
                if not ok: break
            if ok:
                found = (x, z); break
        r += 1
    print(f"anchor=({found[0]},{found[1]}) ring={max(abs(found[0]), abs(found[1]))}")

if __name__ == "__main__":
    main()
