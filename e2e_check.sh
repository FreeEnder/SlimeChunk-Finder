#!/bin/bash
# 端到端一致性检查
#   1) 环形模式：ref（原始 LCG 实现）与 fast（快速实现）的完整输出必须一致（除耗时/计数行）
#   2) 四种组合（ref/fast × ring/line）给出的"锚点"必须一致
#      —— 逐条扫描会跑满整个区域后取最接近的解，应当与环形搜索的最早命中相同
# 用法: ./e2e_check.sh [最大搜索半径] [线程数列表...]
R=${1:-2000}
shift || true
THREADS=${@:-1 4}
fail=0
anchor() { # $1=文件 $2=模式 $3=搜索方式 $4=线程  -> 只输出锚点或"未找到"
  local out
  out=$(./scanner "$1" "$R" "$4" "$2" "$3" 2>/dev/null |
        grep -E "匹配区域锚点|未找到" | head -1)
  case "$out" in
    匹配区域锚点*) echo "$out" ;;
    *) echo "未找到" ;;
  esac
}
for f in test_3x3_all_slime.txt test_4x4_all_slime.txt test_5x5_all_slime.txt \
         input.txt test_4x4_all_stone.txt; do
  for T in $THREADS; do
    a=$(./scanner $f $R $T ref  2>/dev/null | grep -v -E "查找用时|评估区块数|平均每秒|线程 |判定实现")
    b=$(./scanner $f $R $T fast 2>/dev/null | grep -v -E "查找用时|评估区块数|平均每秒|线程 |判定实现")
    if [ "$a" != "$b" ]; then
      echo "差异(环形输出) $f 半径=$R 线程=$T"
      diff <(echo "$a") <(echo "$b")
      fail=1
    fi
    r1=$(anchor $f ref  ring $T)
    r2=$(anchor $f fast ring $T)
    r3=$(anchor $f ref  line $T)
    r4=$(anchor $f fast line $T)
    if [ "$r1" == "$r2" ] && [ "$r1" == "$r3" ] && [ "$r1" == "$r4" ]; then
      echo "OK   $f  半径=$R 线程=$T  ->  ${r1}"
    else
      echo "差异(四种组合) $f 半径=$R 线程=$T"
      echo "  ref/ring : $r1"
      echo "  fast/ring: $r2"
      echo "  ref/line : $r3"
      echo "  fast/line: $r4"
      fail=1
    fi
  done
done
exit $fail
