// GlobalShortcuts portal 热键后端(KDE 适配,docs/29 §5.2 的 Wayland 腿)。
//
// 为什么需要:Wayland 原生会话下合成器不再给客户端全局键盘事件,XGrabKey 只对
// XWayland 侧的焦点窗口生效(hotkeys.cpp 的既有腿);KWin 自家的 Wayland 窗口
// (Dolphin/Konsole/浏览器原生构建)持有焦点时热键根本不进 X。XDG portal 的
// GlobalShortcuts 接口是合成器背书的正解 —— KDE Plasma 5.27+ 已实现(xdg-
// desktop-portal-kde),首次绑定弹系统对话框由用户确认,之后全局生效。
//
// 与 X11 腿的关系(二选一,防双触发):qpa=wayland 会话走本腿;xcb 会话走
// XGrabKey。本腿绑定失败(KDE 对话框被关/portal 不在)→ 发 failed(),由
// Hotkeys 决定是否回落 X11 腿(降级契约,docs/29 §8.2)。
//
// portal 协议要点(接口版本 ≥1,本机 xdg-desktop-portal 1.20/Plasma 6.8):
//   CreateSession → Request 对象 → Response(results["session_handle"]);
//   BindShortcuts(session, [(id, {description, preferred_trigger})]) →
//     Request → Response(绑定的快捷键列表);preferred_trigger 直接用设置里
//     存的 KDE 风格串("Meta+Shift+V",与 KDE 快捷键语法同构,portal 原生解析);
//   Activated(session, shortcut_id, timestamp, options) 全局广播 → 查表派发。
//
// app_id 前置:portal 以 QGuiApplication::desktopFileName 查应用元数据,
// main.cpp 已设 "nextboard";对应 .desktop 须在 XDG 数据目录(安装态打包保证,
// 开发态由 packaging 侧登记)。
#pragma once

#include <QObject>
#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <QVariantMap>

class QDBusMessage;
class QEventLoop;

namespace nb {

class HotkeyPortal : public QObject {
    Q_OBJECT
public:
    explicit HotkeyPortal(QObject* parent = nullptr);

    /// Wayland 原生会话(qpa=wayland):本腿的启用判据。
    static bool waylandNativeSession();

    /// portal 服务 + GlobalShortcuts 接口是否可达(不发起会话)。
    bool available() const;

    /// 批量绑定:(组合键串, 动作 id)。异步:CreateSession → BindShortcuts,
    /// 结果经 bound()/failed() 回报。组合键串即 KDE 语法("Meta+Shift+V")。
    void bind(const QList<QPair<QString, int>>& combos);

signals:
    /// 快捷键命中(shortcut_id = 应用侧 id,映射回动作 id 后发出)。
    void fired(int actionInt);
    /// 绑定确认完成(KDE 对话框被用户确认;携带成功条数)。
    void bound(int count);
    /// 绑定失败(portal 出错/用户取消)。reason 面向日志与 toast。
    void failed(const QString& reason);

private slots:
    /// DBus Response 信号中转(QDBusConnection::connect 只收字符串槽;
    /// 以 sender 的 requestPath 匹配 waitForResponse 的等待者)。
    void handleResponse(const QDBusMessage& msg);
    /// Activated 广播:session/shortcut_id → fired(动作 id)。
    void handleActivated(const QDBusMessage& msg);

private:
    void createSession();
    void bindShortcuts();

    /// waitForResponse 登记的等待点:requestPath → 当前 results/loop 上下文。
    /// 同一时刻只有一个等待(调用链串行),以 path 匹配防串扰。
    friend QVariantMap waitResponse(HotkeyPortal* self, const QString& requestPath,
                                    int timeoutMs);
    QString m_waitPath;
    QVariantMap* m_waitResults = nullptr;
    QEventLoop* m_waitLoop = nullptr;
    /// 早到的 Response 缓存(请求已发出而等待方尚未登记时的竞态兜底)。
    QString m_lastRequest;
    QVariantMap m_lastResponse;

    QList<QPair<QString, int>> m_pending;          // 本轮待绑定
    QString m_sessionPath;                          // portal session handle
    int m_generation = 0;                           // 会话代次(重应用时新建会话)
    QHash<QString, int> m_actionById;               // shortcut_id → 动作 id
};

} // namespace nb
