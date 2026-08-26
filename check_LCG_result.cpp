#include <iostream>
#include "h_isSlimeChunk.h"
int main() {
    int64_t seed = 12345LL;
    for (int32_t x = -5; x <= 5; ++x) {
        for (int32_t z = -5; z <= 5; ++z) {
            if (isSlimeChunk(seed, x, z)) {
                std::cout << "x=" << x << ", z=" << z << std::endl;
            }
        }
    }
    return 0;
}
