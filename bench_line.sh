#!/bin/bash
# ring（环形）vs line（逐条）端到端对比：相同半径、相同线程数
R=${1:-8000}
shift || true
THREADS=${@:-1 16 31}
get() { ./scanner "$1" "$2" "$3" "$4" "$5" 2>/dev/null | awk -v k="$6" '$0 ~ k {print $(NF-1)}'; }
printf "%-8s %6s %12s %12s %12s %12s %10s %10s\n" "模板" "线程" "ref ring" "fast ring" "ref line" "fast line" "fast/ring→line" "总计提升"
for f in test_3x3_all_slime.txt test_4x4_all_slime.txt test_5x5_all_slime.txt; do
  for T in $THREADS; do
    a=$(get $f $R $T ref  ring '^查找用时'); b=$(get $f $R $T fast ring '^查找用时')
    c=$(get $f $R $T ref  line '^查找用时'); d=$(get $f $R $T fast line '^查找用时')
    s1=$(python3 -c "print(f'{$b/$d:.2f}x')" 2>/dev/null)
    s2=$(python3 -c "print(f'{$a/$d:.1f}x')" 2>/dev/null)
    printf "%-8s %6s %12s %12s %12s %12s %10s %10s\n" "${f#test_}" "$T" "$a" "$b" "$c" "$d" "$s1" "$s2"
  done
done
