//! 堆回收的平台收口(docs/30 §4.5)。
//!
//! ## 为什么需要显式 trim
//!
//! glibc 的 malloc 把已 free 的空闲页留在 arena 里,**不会主动还给 OS**。桌面常驻
//! 程序(本程序一开几周)没有"下一次 brk 收缩"的时机,于是:
//!
//! * 实测用户真机实例(运行数小时、开过贴图与多次截图):malloc_info 报 14 个
//!   arena 常驻 59.1MB,其中 **28.9MB 是已 free 的空闲页**;
//! * 对该实例执行一次 malloc_trim(0),RSS 从 174.9MB 直接降到 161.6MB(**-13.3MB**)
//!   —— 这部分是纯粹的白占,不是泄漏,但用户看到的"内存"就是它。
//!
//! Windows 的进程堆没有这个按线程 arena 的放大,所以同一份代码在 Windows 上
//! 看不到这段差额 —— 这也是"Linux 内存明显更高"的成因之一(另一部分是 RSS 与
//! 私有内存的口径差异,见 memory_probe.hpp)。
//!
//! ## 为什么**不**调 mallopt
//!
//! 试过 M_ARENA_MAX=2 / M_MMAP_THRESHOLD=1MB / M_TRIM_THRESHOLD=1MB,并用同一台
//! 机器做了 A/B(隐藏态 + 连续 5 次真实框选会话 + 连续 8 轮两种验收流):
//!
//! | 配置 | 隐藏态 RSS | 负载后 arena 总量 |
//! | --- | --- | --- |
//! | 调参后 | 111.7MB | 43MB |
//! | 基线(默认) | 111.1MB | 35MB |
//!
//! **没有收益,arena 总量反而更高**(M_MMAP_THRESHOLD 把大块挪出 arena 之后,
//! 小块的堆增长显得更突出)。既然量不出来就不留 —— 多两个旋钮只会在排障时
//! 多两个可疑变量。
//!
//! ## trim 的调用纪律
//!
//! trim 要遍历 arena 的 free list(毫秒级),**只能在确定不是热路径的地方调**:
//! 截图会话真正结束、面板收起 1s 后。绝不在鼠标移动、滚动、每帧采集里调。
#pragma once

namespace nb {

/// 把已 free 的空闲页归还 OS(glibc malloc_trim)。
///
/// 返回是否真的收缩了(日志用);非 glibc 平台恒 false。
bool trimHeap();

} // namespace nb
