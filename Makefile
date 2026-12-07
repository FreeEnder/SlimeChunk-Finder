CXX      = g++
CXXFLAGS = -O2 -std=c++20 -Wall -pthread
TARGET   = scanner
SRCS     = main.cpp slime_fast.cpp scan_ring.cpp scan_strip.cpp f_isSlimeChunk.cpp cpu_info.cpp
HDRS     = h_ring.h h_slime_fast.h h_scan_ring.h h_scan_strip.h h_isSlimeChunk.h cpu_info.h

all: $(TARGET) test_slime_fast bench_slime

# 扫描器本体
$(TARGET): $(SRCS) $(HDRS)
	$(CXX) $(CXXFLAGS) -o $@ $(SRCS)

# 正确性验证（快速实现 vs 原始 Java 语义实现，含环分解自检）
test_slime_fast: test_slime_fast.cpp slime_fast.cpp f_isSlimeChunk.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -o $@ test_slime_fast.cpp slime_fast.cpp f_isSlimeChunk.cpp

# 判定性能基准（用 LTO 让两种实现都内联，比较更公平）
bench_slime: bench_slime.cpp slime_fast.cpp f_isSlimeChunk.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -flto -o $@ bench_slime.cpp slime_fast.cpp f_isSlimeChunk.cpp

test: test_slime_fast
	./test_slime_fast

clean:
	rm -f $(TARGET) test_slime_fast bench_slime

.PHONY: all test clean
