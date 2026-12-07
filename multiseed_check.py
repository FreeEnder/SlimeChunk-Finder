#!/usr/bin/env python3
"""无种子（多种子）模式的差分验证

1. 顺序模式 N:M —— 与"逐个种子单独运行"的结果比对：
   期望的最优解 = 各单种子结果中（环距离, 环内序号）最小者，
   同分时取种子序号更小的（T=1 时线程按种子升序处理）。
2. 随机模式 —— 用程序报告的最优种子里再单独跑一次，锚点必须一致。
3. 一致性 —— 同一个种子用 ring / line、fast / ref 四种组合得到的锚点必须相同。

用法: python3 multiseed_check.py [随机种子] [用例数]
"""
import os
import re
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SCANNER = os.path.join(HERE, "scanner")


def write_input(path, seed, pat):
    """pat[i][j] 中 i 是 x 偏移、j 是 z 偏移；文件里 H 行，每行 W 个"""
    H, W = len(pat), len(pat[0])
    with open(path, "w") as f:
        f.write(f"{W} {H}\n")
        for i in range(H):
            f.write(" ".join(str(v) if v >= 0 else "?" for v in pat[i]) + "\n")


def write_input_seed(path, seed):
    """在已有无种子输入上插入一行种子"""
    body = open(path).read().split("\n")
    with open(path, "w") as f:
        f.write(f"{seed}\n")
        f.write("\n".join(body))


def run(args, timeout=600):
    r = subprocess.run([SCANNER] + args, capture_output=True, text=True, timeout=timeout)
    return r.stdout


def run_then_interrupt(args, seconds=1.5):
    """随机模式没有自然终点：跑一会儿后发 SIGINT，取当前最优解"""
    p = subprocess.Popen([SCANNER] + args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                         text=True)
    time.sleep(seconds)
    p.send_signal(signal.SIGINT)
    out, _ = p.communicate(timeout=60)
    return out


def anchor_of(out):
    m = re.search(r"匹配区域锚点（左上角区块）: x = (-?\d+), z = (-?\d+)", out)
    return (int(m.group(1)), int(m.group(2))) if m else None


def seed_of(out):
    m = re.search(r"世界种子: (-?\d+)", out)
    return int(m.group(1)) if m else None


def ring_dist(x, z):
    return max(abs(x), abs(z))


def ring_index(x, z):
    r = ring_dist(x, z)
    if r == 0:
        return 0
    if z == -r:
        return x + r
    if x == r:
        return 3 * r + z
    if z == r:
        return 5 * r - x
    return 7 * r - z


def main():
    import random
    rnd = random.Random(int(sys.argv[1]) if len(sys.argv) > 1 else 2024)
    cases = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    tmp_noseed = os.path.join(HERE, "_ms_noseed.txt")
    tmp_seeded = os.path.join(HERE, "_ms_seeded.txt")
    bad = 0

    for case in range(cases):
        W = rnd.randint(1, 3)
        H = rnd.randint(1, 3)
        # 保证至少有一个必需格（否则任何种子都匹配，测试意义不大）
        pat = [[-1] * W for _ in range(H)]
        for _ in range(rnd.randint(1, 3)):
            pat[rnd.randrange(H)][rnd.randrange(W)] = rnd.choice([0, 1, 1])
        radius = rnd.choice([200, 400, 800])
        s0 = rnd.randint(-5000, 5000)
        s1 = s0 + rnd.randint(2, 6)

        write_input(tmp_noseed, None, pat)
        # 多种子（T=1 保证种子按升序处理，结果可预期）
        mode = rnd.choice(["line", "ring"])
        out_multi = run([tmp_noseed, str(radius), "1", "fast", mode, f"{s0}:{s1}"])
        got_anchor = anchor_of(out_multi)
        got_seed = seed_of(out_multi)

        # 逐个种子单独跑
        singles = []
        for s in range(s0, s1 + 1):
            write_input(tmp_noseed, None, pat)
            write_input_seed(tmp_noseed, s)
            o = run([tmp_noseed, str(radius), "1", "fast", mode])
            a = anchor_of(o)
            if a is not None:
                singles.append((ring_dist(*a), ring_index(*a), s, a))

        if singles:
            best = min(singles)  # (环距离, 环内序号, 种子, 锚点)
            expect = (best[2], best[3])
            expect_anchor = best[3]
            seeds_with_best = {s for (d, i, s, a) in singles if a == expect_anchor}
        else:
            expect = (None, None)
            expect_anchor = None
            seeds_with_best = set()

        ok = (expect[0] == got_seed) and (expect[1] == got_anchor)
        # 多线程（T=4）：锚点必须相同，种子只需是"能给出该锚点"的种子之一
        ok_mt = True
        if expect_anchor is not None:
            write_input(tmp_noseed, None, pat)
            out_mt = run([tmp_noseed, str(radius), "4", "fast", mode, f"{s0}:{s1}"])
            mt_anchor, mt_seed = anchor_of(out_mt), seed_of(out_mt)
            ok_mt = (mt_anchor == expect_anchor) and (mt_seed in seeds_with_best)
        ok = ok and ok_mt
        # 四种组合一致性（用返回的种子单独跑）
        ok4 = True
        if got_seed is not None:
            anchors = set()
            for m in ("fast", "ref"):
                for srch in ("ring", "line"):
                    write_input(tmp_noseed, None, pat)
                    write_input_seed(tmp_noseed, got_seed)
                    anchors.add(anchor_of(run([tmp_noseed, str(radius), "1", m, srch])))
            ok4 = len(anchors) == 1
        status = "OK " if (ok and ok4) else "差异"
        if not (ok and ok4):
            bad += 1
        print(f"{status} 用例{case}: {H}x{W} 模板 半径{radius} 种子{s0}:{s1} 方式{mode}  "
              f"多种子->种子{got_seed} 锚点{got_anchor}  期望->种子{expect[0]} 锚点{expect[1]}"
              f"{'' if ok4 else '  [四种组合不一致]'}{'' if ok_mt else '  [多线程不一致]'}")

    # 随机模式自洽性检查
    for case in range(2):
        W = H = 2
        pat = [[1, 1], [1, 1]]      # 2x2 全史莱姆：多试几个种子就能命中
        write_input(tmp_noseed, None, pat)
        out = run_then_interrupt([tmp_noseed, "3000", "8", "fast", "line"], seconds=1.5)
        s = seed_of(out)
        a = anchor_of(out)
        if s is None:
            print(f"随机模式用例{case}: 未命中（种子数不足，跳过）")
            continue
        write_input(tmp_noseed, None, pat)
        write_input_seed(tmp_noseed, s)
        a2 = anchor_of(run([tmp_noseed, "3000", "8", "fast", "line"]))
        ok = (a == a2)
        if not ok:
            bad += 1
        print(f"{'OK ' if ok else '差异'} 随机模式用例{case}: 最优种子 {s} 锚点 {a}，"
              f"单独复跑锚点 {a2}")
    for f in (tmp_noseed, tmp_seeded):
        if os.path.exists(f):
            os.remove(f)
    print(f"\n不一致用例: {bad}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
