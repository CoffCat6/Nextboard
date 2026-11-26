#include "memory_probe.hpp"

#include <QDebug>
#include <QFile>
#include <QTextStream>

#if defined(Q_OS_WIN)
#include <windows.h>
#include <psapi.h>
#endif

namespace nb {
namespace {

QString toMb(unsigned long long bytes) {
    return QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0), 'f', 1);
}

#if !defined(Q_OS_WIN)
/// 从 /proc 文本里取 "Key:\t <n> kB" 的 n(单位 kB),缺失返回 0。
unsigned long long procKb(const QByteArray& text, const char* key) {
    const QByteArray needle = QByteArray(key) + ':';
    const int at = text.indexOf(needle);
    if (at < 0) return 0;
    const int lineEnd = text.indexOf('\n', at);
    const int len = (lineEnd < 0 ? text.size() : lineEnd) - at;
    const QByteArray line = text.mid(at, len);
    // 形如 "VmRSS:\t  123456 kB" —— 取第二列数字
    const QList<QByteArray> parts = line.simplified().split(' ');
    if (parts.size() < 2) return 0;
    return parts.at(1).toULongLong() * 1024ull;
}
#endif

} // namespace

MemorySnapshot memorySnapshot() {
    MemorySnapshot snapshot;
#if defined(Q_OS_WIN)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (::GetProcessMemoryInfo(::GetCurrentProcess(),
                               reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                               sizeof(counters))) {
        snapshot.workingSet = counters.WorkingSetSize;
        snapshot.privateBytes = counters.PrivateUsage;
        snapshot.peakWorkingSet = counters.PeakWorkingSetSize;
    }
#else
    QFile status(QStringLiteral("/proc/self/status"));
    if (status.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QByteArray text = status.readAll();
        snapshot.workingSet = procKb(text, "VmRSS");
        snapshot.peakWorkingSet = procKb(text, "VmHWM");
        snapshot.anonRss = procKb(text, "RssAnon");
        snapshot.fileRss = procKb(text, "RssFile");
    }
    QFile rollup(QStringLiteral("/proc/self/smaps_rollup"));
    if (rollup.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QByteArray text = rollup.readAll();
        snapshot.privateBytes =
            procKb(text, "Private_Clean") + procKb(text, "Private_Dirty");
        snapshot.pss = procKb(text, "Pss");
    }
#endif
    return snapshot;
}

QString memoryDetail(const MemorySnapshot& snapshot) {
#if defined(Q_OS_WIN)
    return QStringLiteral("工作集 %1 MB · 私有 %2 MB · 峰值 %3 MB")
        .arg(toMb(snapshot.workingSet), toMb(snapshot.privateBytes),
             toMb(snapshot.peakWorkingSet));
#else
    // Linux:PSS 与私有并列,RSS 也留着 —— 前者是"真实占用",后者是用户
    // 在 System Monitor 里看到的那个数,排障时常被问"为什么你说是 84MB"。
    return QStringLiteral("RSS %1 MB · PSS %2 MB · 私有 %3 MB · 匿名 %4 MB · 峰值 %5 MB")
        .arg(toMb(snapshot.workingSet), toMb(snapshot.pss), toMb(snapshot.privateBytes),
             toMb(snapshot.anonRss), toMb(snapshot.peakWorkingSet));
#endif
}

QString memorySummary() {
    const MemorySnapshot snapshot = memorySnapshot();
    return QStringLiteral("工作集 %1 MB · 私有 %2 MB")
        .arg(toMb(snapshot.workingSet), toMb(snapshot.privateBytes));
}


void logMemory(const char* tag) {
    const MemorySnapshot s = memorySnapshot();
    qInfo().noquote() << QStringLiteral("mem[%1] %2")
                             .arg(QString::fromUtf8(tag), memoryDetail(s));
}

} // namespace nb
