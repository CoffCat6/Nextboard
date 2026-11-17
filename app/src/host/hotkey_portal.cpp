#include "hotkey_portal.hpp"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QDebug>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMetaType>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QEventLoop>
#include <QTimer>
#include <QVariantMap>

// a(sa{sv}) 数组元素类型注册:BindShortcuts 的 shortcuts 参数封送必需。
// Q_DECLARE_METATYPE 要求全局域(命名空间内特例化 QMetaTypeId 跨域报错);
// 流式运算符同样要全局(在 nb:: 里 ADL 也能找到,但 qDBusRegisterMetaType 的
// 实例化点在全局模板里,保险起见同层放)。
struct ShortcutDef {
    QString id;
    QVariantMap properties;
};
Q_DECLARE_METATYPE(ShortcutDef)

/// QDBusArgument 流式运算符:结构 (s id, a{sv} properties)。
inline QDBusArgument& operator<<(QDBusArgument& arg, const ShortcutDef& def) {
    arg.beginStructure();
    arg << def.id;
    arg.beginMap(QMetaType::fromType<QString>().id(), QMetaType::fromType<QDBusVariant>().id());
    for (auto it = def.properties.constBegin(); it != def.properties.constEnd(); ++it) {
        arg.beginMapEntry();
        arg << it.key() << QDBusVariant(it.value());
        arg.endMapEntry();
    }
    arg.endMap();
    arg.endStructure();
    return arg;
}

/// 反向流式:portal 返回的 shortcuts a(sa{sv}) 逐条解包。
inline const QDBusArgument& operator>>(const QDBusArgument& arg, ShortcutDef& def) {
    QDBusArgument copy = arg;   // beginStructure 需要 hers 也可改的副本
    copy.beginStructure();
    copy >> def.id;
    copy.beginMap();
    while (!copy.atEnd()) {
        QString key;
        QVariant value;
        copy.beginMapEntry();
        copy >> key >> value;
        copy.endMapEntry();
        def.properties.insert(key, value);
    }
    copy.endMap();
    copy.endStructure();
    return arg;
}

namespace nb {
namespace {

constexpr const char* kPortalService = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kPortalIface = "org.freedesktop.portal.GlobalShortcuts";
constexpr const char* kRequestIface = "org.freedesktop.portal.Request";

/// Qt 组合键串 → XDG shortcuts 规范语法。"Meta+Alt+V" → "<Meta><Alt>v"。
/// (portal-kde 解析器按 gnome-desktop 风格解析修饰名;末键保持单字符小写,
/// F 键/具名键大写原名。)解析不出修饰/键位的段原样保留(宽松)。
QString toXdgTrigger(const QString& combo) {
    QStringList parts = combo.split('+', Qt::SkipEmptyParts);
    QString mods, key;
    for (QString p : parts) {
        p = p.trimmed();
        const QString lower = p.toLower();
        if (lower == "ctrl") mods += "<Control>";
        else if (lower == "shift") mods += "<Shift>";
        else if (lower == "alt") mods += "<Alt>";
        else if (lower == "meta" || lower == "win" || lower == "super") mods += "<Meta>";
        else key = (p.length() == 1) ? lower : p;
    }
    return mods + key;
}

/// 解析 BindShortcuts Response 的 shortcuts a(sa{sv}) 数组,返回条数
/// (条目存在即视为绑定成功;KDE 取消对话框时 results 为空或数组为空)。
int parseShortcutCount(const QVariant& shortcutsVar) {
    if (!shortcutsVar.canConvert<QDBusArgument>()) return 0;
    const QDBusArgument arr = shortcutsVar.value<QDBusArgument>();
    if (arr.currentType() != QDBusArgument::ArrayType) return 0;
    int count = 0;
    arr.beginArray();
    while (!arr.atEnd()) {
        // 每条 = (id s, props a{sv});只数条数,id 就是应用自己传的 actionInt 串
        QString id;
        QVariantMap props;
        arr.beginStructure();
        arr >> id >> props;
        arr.endStructure();
        ++count;
    }
    arr.endArray();
    return count;
}

/// Request.Response(u response_code, a{sv} results) 的 results 抽取
/// (首参是响应码,0 = 成功;结果在第二参)。
QVariantMap extractResults(const QDBusMessage& msg) {
    QVariantMap out;
    if (msg.arguments().size() < 2) return out;
    const QDBusArgument arg = msg.arguments().at(1).value<QDBusArgument>();
    if (arg.currentType() != QDBusArgument::MapType) return out;
    arg.beginMap();
    while (!arg.atEnd()) {
        QString key;
        QVariant value;
        arg.beginMapEntry();
        arg >> key >> value;
        arg.endMapEntry();
        out.insert(key, value);
    }
    arg.endMap();
    return out;
}

} // namespace

void HotkeyPortal::handleResponse(const QDBusMessage& msg) {
    // ⚠️ Request.Response 的签名是 (u response_code, a{sv} results) —— 首参是
    // 响应码不是 handle!request 句柄只在**信号的 path** 上
    // (/org/freedesktop/portal/desktop/request/<sender>/<token>)。
    const QString path = msg.path();
    if (msg.arguments().size() < 2) return;
    const QVariantMap results = extractResults(msg);
    // 等待中:直接投递给等待方(portal 对每个 request 只发一次)
    if (m_waitLoop && path == m_waitPath) {
        *m_waitResults = results;
        m_waitLoop->quit();
        return;
    }
    // 早到(等待方还没登记):缓存,waitResponse 入口先查这里
    m_lastRequest = path;
    m_lastResponse = results;
}

/// 局部等待:登记等待点 → 起 loop → 超时或信号唤醒。返回 results(空 = 超时)。
/// (声明为 nb 命名空间函数,与头文件的 friend 匹配。)
/// ⚠️ 竞态防御:请求已发出但 Response 可能先于本函数到达 —— 槽里把早到的
/// results 缓存在 m_lastResponse/m_lastRequest,这里先查缓存再等。
QVariantMap waitResponse(HotkeyPortal* self, const QString& requestPath,
                         int timeoutMs) {
    // 早到缓存命中:portal 对失败请求几乎立即回 Response,异步槽可能还没跑完
    if (self->m_lastRequest == requestPath) {
        QVariantMap out = self->m_lastResponse;
        self->m_lastRequest.clear();
        self->m_lastResponse.clear();
        if (!out.isEmpty()) return out;
    }
    QVariantMap results;
    self->m_waitPath = requestPath;
    self->m_waitResults = &results;
    QEventLoop loop;
    self->m_waitLoop = &loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    self->m_waitLoop = nullptr;
    self->m_waitResults = nullptr;
    self->m_waitPath.clear();
    return results;
}

bool HotkeyPortal::waylandNativeSession() {
    return QGuiApplication::platformName() == QLatin1String("wayland");
}

HotkeyPortal::HotkeyPortal(QObject* parent) : QObject(parent) {
    // Activated(session_handle o, shortcut_id s, timestamp t, options a{sv})
    // 全局广播:焦点在任何窗口(KWin 自家的 Wayland 原生窗口也算)都送达。
    QDBusConnection::sessionBus().connect(
        kPortalService, kPortalPath, kPortalIface, "Activated", this,
        SLOT(handleActivated(QDBusMessage)));
    // Response(handle o, results a{sv}):portal 各 request 的应答。
    // 信号匹配不限 path(request 句柄是动态的),槽内按 m_waitPath 过滤。
    if (!QDBusConnection::sessionBus().connect(
            kPortalService, QString(), kRequestIface, "Response", this,
            SLOT(handleResponse(QDBusMessage)))) {
        qWarning() << "portal: Response 信号连接失败(DBus match 注册被拒)";
    }
}

bool HotkeyPortal::available() const {
    return QDBusConnection::sessionBus().interface()->isServiceRegistered(kPortalService);
}

void HotkeyPortal::bind(const QList<QPair<QString, int>>& combos) {
    m_pending = combos;
    m_actionById.clear();
    for (const auto& pair : combos)
        m_actionById.insert(QString::number(pair.second), pair.second);
    createSession();
}

void HotkeyPortal::createSession() {
    QVariantMap options;
    options.insert("handle_token",
                   QString::fromLatin1("nb%1").arg(QCoreApplication::applicationPid()));
    // ⚠️ session_handle_token 必带:xdg-desktop-portal 1.22.1 的
    // xdp_session_initable_init 在 token 为 NULL 时直接 g_assert 崩溃
    // (journal 实证:x85session.c:296 → portal 服务整个挂掉,"Remote peer
    // disconnected")。规范里它是可选项,实现里是命门 —— 传进程唯一 token。
    options.insert("session_handle_token",
                   QString::fromLatin1("nb%1").arg(QCoreApplication::applicationPid()));
    QDBusMessage call = QDBusMessage::createMethodCall(
        kPortalService, kPortalPath, kPortalIface, "CreateSession");
    call.setArguments({QVariant::fromValue(options)});
    auto* watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher* w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        if (!reply.isValid()) {
            emit failed(QStringLiteral("CreateSession 失败:%1").arg(reply.error().message()));
            return;
        }
        const QVariantMap results = waitResponse(this, reply.value().path(), 10000);
        m_sessionPath = results.value("session_handle").toString();
        if (m_sessionPath.isEmpty()) {
            emit failed(QStringLiteral("session_handle 未返回(超时或 portal 拒绝)"));
            return;
        }
        bindShortcuts();
    });
}

void HotkeyPortal::bindShortcuts() {
    // (id, {description, preferred_trigger});preferred_trigger 直接给 KDE 语法
    // 组合键串("Meta+Shift+V"),portal-kde 原生解析,系统对话框里即预填该键。
    // ⚠️ a(sa{sv}) 手工组包:QList<QPair<...>> 未注册 metatype 直接封送失败
    // (实测 Marshalling failed)。qDBusRegisterMetaType 给 ShortcutDef 标上
    // DBus 签名 "(sa{sv})",beginArray 才能写出正确的元素类型。
    qDBusRegisterMetaType<ShortcutDef>();
    QDBusArgument defs;
    defs.beginArray(qMetaTypeId<ShortcutDef>());
    for (const auto& pair : m_pending) {
        ShortcutDef def;
        def.id = QString::number(pair.second);
        def.properties.insert("description", pair.first);   // 对话框展示:组合键本身
        // ⚠️ preferred_trigger 用 XDG shortcuts 规范语法(GNOME 式 "<Meta><Shift>v"):
        // portal-kde 的解析器不认 Qt NativeText 的 "Meta+Shift+V"(journal 实证
        // Unknown modifier "Meta" ×5,触发器预填全部落空)。Qt→XDG 翻译:
        // Ctrl→<Control> Shift→<Shift> Alt→<Alt> Meta/Win/Super→<Meta>。
        def.properties.insert("preferred_trigger", toXdgTrigger(pair.first));
        defs << def;
    }
    defs.endArray();
    QVariantMap opts;
    opts.insert("handle_token",
                QString::fromLatin1("nb%1").arg(QCoreApplication::applicationPid()));
    opts.insert("session_handle_token",
                QString::fromLatin1("nb%1").arg(QCoreApplication::applicationPid()));
    QDBusMessage call = QDBusMessage::createMethodCall(
        kPortalService, kPortalPath, kPortalIface, "BindShortcuts");
    // 签名 (osa(sa{sv})sa{sv}):仅 session_handle 是 'o'(实测 QString 会被当
    // 's' 拒收);parent_window 是普通字符串(空 = 无父窗口),报文签名 (o a(sa{sv}) s a{sv})。
    call.setArguments({QDBusObjectPath(m_sessionPath), QVariant::fromValue(defs),
                       QString() /* parent_window:托盘应用无头 */, QVariant::fromValue(opts)});
    auto* watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher* w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        if (!reply.isValid()) {
            emit failed(QStringLiteral("BindShortcuts 失败:%1").arg(reply.error().message()));
            return;
        }
        // 用户在 KDE 确认对话框上的动作可能要很久 → 放宽到 2 分钟。
        // Response 的 results.shortcuts = a(sa{sv}) 实际绑定列表。
        const QVariantMap results = waitResponse(this, reply.value().path(), 120000);
        const int count = parseShortcutCount(results.value("shortcuts"));
        if (count == 0) {
            emit failed(QStringLiteral("portal 绑定未确认(KDE 对话框被取消)"));
            return;
        }
        emit bound(count);
    });
}

void HotkeyPortal::handleActivated(const QDBusMessage& msg) {
    if (msg.arguments().size() < 2) return;
    // 旧会话的迟到信号丢弃(重应用后 sessionPath 已换);防双触发自查。
    if (msg.arguments().at(0).toString() != m_sessionPath) return;
    const QString sid = msg.arguments().at(1).toString();
    const auto it = m_actionById.constFind(sid);
    if (it != m_actionById.constEnd()) emit fired(it.value());
}

} // namespace nb
