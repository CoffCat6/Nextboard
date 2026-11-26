#include "alloc_tuning.hpp"

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace nb {

bool trimHeap() {
#if defined(__GLIBC__)
    // malloc_trim(0) 只释放**已 free** 的页,不触碰在用内存,任意时刻调用都安全。
    // 返回 1 表示确实收缩了(有页还给 OS),0 表示本来就没有可还的。
    return ::malloc_trim(0) != 0;
#else
    return false;
#endif
}

} // namespace nb
