// 进程内存探测:内存收口(S6.1)与内存验收(S6.5)的可观测手段。
//
// 为什么需要它:贴图/遮罩/编辑器各自持有大位图,任何"优化"若不落到实测数字上
// 都只是猜测。这里给出统一口径的读数,关键事件处各写一条日志,就能把内存变化
// 挂到具体动作上做前后对比。
//
// ## 口径(docs/30 §4.6)
//
// ⚠️ **RSS 不是私有内存**,直接拿 Linux 的 RSS 与 Windows 的 PrivateUsage 比会得出
// "Linux 吃两倍内存"的错误结论。实测同机隐藏态:RSS 162MB 里 PSS 只有 84MB,
// 差额 85MB 是 Qt 库/字体/驱动映射的共享只读页 —— 内存在压力下可直接回收,
// 不属于本进程独占。
//
// | 字段 | Windows | Linux |
// | --- | --- | --- |
// | workingSet | WorkingSetSize | VmRSS(含共享页) |
// | privateBytes | PrivateUsage | Private_Clean + Private_Dirty |
// | pss | —(无对应物) | Pss(共享页按比例摊派) |
// | anonRss / fileRss | — | RssAnon / RssFile(拆解共享来源) |
//
// **预算与跨平台对比请用 privateBytes 或 pss**,不要用 workingSet。
#pragma once

#include <QString>

namespace nb {

/// 进程内存快照(单位:字节)。
struct MemorySnapshot {
    unsigned long long workingSet = 0;   ///< 工作集 = VmRSS / WorkingSetSize(含共享页)
    unsigned long long privateBytes = 0; ///< 私有提交:本进程独占
    unsigned long long peakWorkingSet = 0;
    /// 以下仅 Linux 有值(Windows 保持 0)。
    unsigned long long pss = 0;      ///< 共享页按比例摊派后的"真实占用"
    unsigned long long anonRss = 0;  ///< 匿名页(堆/栈,不可回收)
    unsigned long long fileRss = 0;  ///< 文件映射页(库/字体,可回收)
};

/// 读取当前进程内存;失败时各字段为 0。
MemorySnapshot memorySnapshot();

/// 与日志同一格式的一行明细(托盘/验收共用)。
/// Linux: `工作集 162.2 MB · PSS 83.8 MB · 私有 84.5 MB · 匿名 59.5 MB`
/// Windows:`工作集 128.4 MB · 私有 96.2 MB`
QString memoryDetail(const MemorySnapshot& snapshot);

/// `工作集 128.4 MB · 私有 96.2 MB` —— 托盘显示用的短格式。
QString memorySummary();

/// 按 tag 写一条内存日志,用于把内存变化挂到具体事件上(启动/显隐/会话始末/贴图增删)。
void logMemory(const char* tag);

} // namespace nb
