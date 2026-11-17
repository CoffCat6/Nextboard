// 会话形态与平台能力探测(KDE 适配,docs/29 §8"Wayland 能力探测降级"的落地件)。
//
// 背景:项目 v1 基线 = X11 全功能;Wayland 会话按能力逐项降级。但 KDE Plasma
// Wayland 上 Qt 默认选**原生 wayland** QPA 插件,而热键(XGrabKey)/自动粘贴
// (XTest)/窗口枚举(EWMH)三腿都是 X11 直连 —— 它们只对 XWayland 侧的窗口
// 生效。此前没有一处把这些事实落到代码里,各文件注释各说各话。
//
// ⚠️ 2026-11-17 起**默认不再落在原生 wayland**:main.cpp 的
//    preferXcbOnWaylandSession() 在 Wayland 会话里把 QPA 切到 xcb(协议层不
//    允许客户端定位顶层窗口,见 docs/29 K13)。本文件因此在默认路径下观测到的
//    是 qpa=xcb,四项能力全绿;只有显式 --native-wayland / QT_QPA_PLATFORM=wayland
//    时才回到"能力逐项降级"的形态。
//
// 本文件职责(全部为**纯探测**,不做降级决策 —— 决策留在各功能域):
//   1. sessionCaps():一次性探测 QPA 插件/会话类型/X11 可达性,进程级缓存;
//   2. logSessionCaps():启动时打一条能力清单日志(排查"热键为什么不响"的第一站);
//   3. setX11WindowTopMost():X11 _NET_WM_STATE_ABOVE 置顶助手(panel/note 共用,
//      补 docs/29 §9.1 欠账的"M2/X11 property")。
//
// 置顶:默认(xcb)走 _NET_WM_STATE_ABOVE,可用。Wayland **原生**窗口无全局置顶
// 协议(层壳仅 layer-surfaces),此时助手按 topMostAvailable=false 返回 false
// 并 no-op —— 与 docs/29 §8.2"置顶 → 隐藏该设置项"的降级契约一致。
#pragma once

class QWidget;

namespace nb {

/// 会话能力快照(进程级,首次调用后不变 —— 会话类型在进程生命周期内不会切换)。
struct SessionCaps {
    /// Qt 实际使用的 QPA 插件("wayland"/"xcb";优先 platformName,兜底环境变量)。
    const char* qpaPlatform = "?";
    /// XDG_SESSION_TYPE 原始值(wayland/x11,空 = 未知)。
    const char* sessionType = "";
    /// 置顶:仅 X11 直连(xcb 插件,或 wayland 插件下 X server 可达 —— XWayland)。
    bool topMostAvailable = false;
    /// X11 热键/自动粘贴腿(XGrabKey/XTest):X server 可达即可用;Wayland 原生
    /// 窗口持有焦点时按键不进 X —— 生效范围限制在 XWayland 客户端,日志注明。
    bool x11LegAvailable = false;
};

/// 探测(幂等;首次后缓存)。不打开新的 X 连接 —— 复用环境判定,零开销。
const SessionCaps& sessionCaps();

/// 启动时打一条能力清单(仅 Linux;qInfo 便于从日志直接回答"为什么热键不响")。
void logSessionCaps();

/// X11 置顶切换:_NET_WM_STATE_ABOVE 增删 property(_NET_WM_STATE 协议,
/// KWin/Mutter/xfwm4 均支持;窗口须已创建,widget->testAttribute(WA_WState_...))。
/// 非 X11 环境(wayland 原生/探测失败)no-op 并返回 false。免重建窗口 ——
/// 与 Windows SetWindowPos 同语义(不能用 setWindowFlag,见 note_window.cpp 头注释)。
bool setX11WindowTopMost(QWidget* widget, bool on);

} // namespace nb
