#!/usr/bin/env python3
"""三方差分验证：scanner ref 模式 / scanner fast 模式 / verify.py 独立实现

随机生成若干（种子, 模板），在给定半径内比较三者找到的锚点是否完全一致。
"""
import random
import subprocess
import sys
import os

HERE = os.path.dirname(os.path.abspath(__file__))


def run_scanner(mode, seed, pat, radius, threads=1, search="ring"):
    path = os.path.join(HERE, "_cc_input.txt")
    with open(path, "w") as f:
        f.write(f"{seed}\n{len(pat[0])} {len(pat)}\n")
        for row in pat:
            f.write(" ".join(row) + "\n")
    r = subprocess.run([os.path.join(HERE, "scanner"), path, str(radius), str(threads), mode,
                        search], capture_output=True, text=True)
    for line in r.stdout.splitlines():
        if "锚点（左上角区块）" in line:
            parts = line.split("x =")[1]
            x, z = parts.split(", z =")
            return int(x), int(z)
    return None


def run_verify(seed, pat, radius):
    # 让 verify.py 只搜索到半径 radius：借助 timeout 风险较大，改为直接调用其内部实现
    sys.path.insert(0, HERE)
    import verify
    W, H = len(pat[0]), len(pat)
    grid = [[verify.parse_tok(v) for v in row] for row in pat]

    def ok(x, z):
        for i in range(H):
            for j in range(W):
                if grid[i][j] != -1 and verify.is_slime(seed, x + i, z + j) != (grid[i][j] == 1):
                    return False
        return True

    r = 0
    while r <= radius:
        ring = [(0, 0)] if r == 0 else (
            [(x, -r) for x in range(-r, r + 1)] +
            [(r, z) for z in range(-r + 1, r + 1)] +
            [(x, r) for x in range(r - 1, -r - 1, -1)] +
            [(-r, z) for z in range(r - 1, -r, -1)])
        for (x, z) in ring:
            if ok(x, z):
                return (x, z)
        r += 1
    return None


def main():
    seed_arg = int(sys.argv[1]) if len(sys.argv) > 1 else 7
    radius = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    threads = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    random.seed(seed_arg)
    cases = 0
    bad = 0
    for trial in range(int(sys.argv[4]) if len(sys.argv) > 4 else 60):
        seed = random.choice([0, 1, -1, random.randint(-2**63, 2**63 - 1),
                              random.randint(-2**31, 2**31 - 1), 12345])
        W = random.randint(1, 4)
        H = random.randint(1, 4)
        pat = [[random.choice("01??1") for _ in range(W)] for _ in range(H)]
        a = run_scanner("ref", seed, pat, radius, threads, "ring")
        b = run_scanner("fast", seed, pat, radius, threads, "ring")
        # 逐条扫描：跑满整个区域后取"最接近"的解，应当与环形搜索的最优解一致
        d = run_scanner("fast", seed, pat, radius, threads, "line")
        e = run_scanner("ref", seed, pat, radius, threads, "line")
        c = run_verify(seed, pat, radius)
        cases += 1
        if not (a == b == c == d == e):
            bad += 1
            print(f"不一致! seed={seed} pat={pat} ref/ring={a} fast/ring={b} "
                  f"fast/line={d} ref/line={e} py={c}")
        else:
            print(f"OK seed={seed:<22} {W}x{H} {''.join(r[0] for r in pat)} -> {a}")
    print(f"\n共 {cases} 组，不一致 {bad} 组")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
