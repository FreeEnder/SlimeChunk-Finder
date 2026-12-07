#!/bin/bash
# 端到端一致性检查：ref（原始 LCG 实现）与 fast（快速实现）的完整输出
# （除耗时/计数/实现名外）必须完全一致。
# 用法: ./e2e_check.sh [最大搜索半径] [线程数列表...]
R=${1:-2000}
shift || true
THREADS=${@:-1 4}
fail=0
for f in test_3x3_all_slime.txt test_4x4_all_slime.txt test_5x5_all_slime.txt \
         input.txt test_4x4_all_stone.txt; do
  for T in $THREADS; do
    a=$(./scanner $f $R $T ref  2>/dev/null | grep -v -E "查找用时|评估区块数|平均每秒|线程 |判定实现")
    b=$(./scanner $f $R $T fast 2>/dev/null | grep -v -E "查找用时|评估区块数|平均每秒|线程 |判定实现")
    if [ "$a" == "$b" ]; then
      echo "OK   $f  半径=$R 线程=$T"
    else
      echo "差异 $f  半径=$R 线程=$T"
      diff <(echo "$a") <(echo "$b")
      fail=1
    fi
  done
done
exit $fail
