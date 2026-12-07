#!/bin/bash
# ref / fast 两种判定实现的端到端对比（相同输入、相同线程数、相同扫描范围）
R=${1:-8000}
T=${2:-31}
printf "%-24s %10s %10s %10s %8s %12s\n" "输入(模板)" "ref 用时" "fast 用时" "加速" "线程" "评估区块数(fast)"
for f in test_3x3_all_slime.txt test_4x4_all_slime.txt test_5x5_all_slime.txt input.txt test_4x4_all_stone.txt; do
  a=$(./scanner $f $R $T ref  2>/dev/null | awk '/查找用时/{print $2}')
  b=$(./scanner $f $R $T fast 2>/dev/null | awk '/查找用时/{print $2}')
  n=$(./scanner $f $R $T fast 2>/dev/null | awk '/^评估区块数/{print $NF}')
  sp=$(python3 -c "print(f'{$a/$b:.2f}x')")
  printf "%-24s %10s %10s %10s %8s %14s\n" "$f" "$a" "$b" "$sp" "$T" "$n"
done
