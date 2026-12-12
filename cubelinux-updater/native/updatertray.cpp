#include "updatertray.h"

#include "updatecontroller.h"

#include <KStatusNotifierItem>
#include <QAction>
#include <QColor>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QMenu>
#include <QMap>
#include <QPainter>
#include <QPen>
#include <QPixmap>
#include <QTimer>
#include <QtMath>

namespace {
QList<QIcon> spinnerIcons()
{
    constexpr int count = 8;
    QList<QIcon> icons;
    for (int frame = 0; frame < count; ++frame) {
        QPixmap pixmap(24, 24); pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap); painter.setRenderHint(QPainter::Antialiasing);
        for (int dot = 0; dot < count; ++dot) {
            const int age = (dot - frame + count) % count;
            const int alpha = 55 + 200 * (count - age) / count;
            QPen pen(QColor(50, 125, 220, alpha), 2.5); pen.setCapStyle(Qt::RoundCap); painter.setPen(pen);
            constexpr qreal pi = 3.14159265358979323846;
            const qreal angle = 2 * pi * dot / count - pi / 2;
            painter.drawPoint(qRound(12 + 7 * qCos(angle)), qRound(12 + 7 * qSin(angle)));
        }
        icons.append(QIcon(pixmap));
    }
    return icons;
}
}

UpdaterTray::UpdaterTray(UpdateController *controller, QObject *parent)
    : QObject(parent), m_controller(controller), m_item(new KStatusNotifierItem(QStringLiteral("cubelinux-updater"), this)),
      m_spinnerTimer(new QTimer(this)), m_spinnerIcons(spinnerIcons())
{
    m_item->setCategory(KStatusNotifierItem::ApplicationStatus);
    m_item->setStatus(KStatusNotifierItem::Passive);
    m_item->setTitle(tr("Updater"));
    m_item->setIconByName(QStringLiteral("system-software-update"));
    m_item->setToolTipTitle(tr("Updater"));
    m_item->setToolTipIconByName(QStringLiteral("system-software-update"));
    m_item->setStandardActionsEnabled(false);
    m_spinnerTimer->setInterval(120);
    connect(m_spinnerTimer, &QTimer::timeout, this, &UpdaterTray::advanceSpinner);
    connect(m_controller, &UpdateController::trayStateChanged, this, &UpdaterTray::setState);
    connect(m_controller, &UpdateController::notificationRequested, this, &UpdaterTray::sendNotification);
    connect(m_item, &KStatusNotifierItem::activateRequested, this, [this](bool, const QPoint &) { showWindow(); });
    auto *menu = new QMenu;
    auto *open = menu->addAction(tr("Open Updater"));
    connect(open, &QAction::triggered, this, [this] { showWindow(); });
    m_item->setContextMenu(menu);

    const bool connected = QDBusConnection::sessionBus().connect(
        QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("ActionInvoked"), this,
        SLOT(notificationAction(uint,QString)));
    if (!connected) qWarning() << "Could not connect to notification actions; notification activation is disabled";
    setState(QStringLiteral("idle"));
}

void UpdaterTray::setShowWindowCallback(std::function<void()> callback) { m_showWindow = std::move(callback); }
void UpdaterTray::showWindow() { if (m_showWindow) m_showWindow(); }

void UpdaterTray::advanceSpinner()
{
    if (!m_item || m_spinnerIcons.isEmpty()) return;
    m_item->setIconByPixmap(m_spinnerIcons.at(m_spinnerFrame));
    m_spinnerFrame = (m_spinnerFrame + 1) % m_spinnerIcons.size();
}

void UpdaterTray::setState(const QString &state)
{
    if (state == QLatin1String("busy")) {
        m_item->setStatus(KStatusNotifierItem::Active);
        m_item->setToolTipTitle(tr("Updater")); m_item->setToolTipSubTitle(tr("Working on your update"));
        m_spinnerTimer->start(); return;
    }
    m_spinnerTimer->stop();
    if (state == QLatin1String("idle") || state == QLatin1String("checking")) {
        m_item->setIconByName(QStringLiteral("system-software-update")); m_item->setStatus(KStatusNotifierItem::Passive);
        m_item->setToolTipTitle(tr("Updater")); m_item->setToolTipSubTitle(tr("No update needs attention")); return;
    }
    const QMap<QString, QString> icons{{QStringLiteral("available"), QStringLiteral("software-update-available")},
        {QStringLiteral("staged"), QStringLiteral("system-reboot")}, {QStringLiteral("rebooting"), QStringLiteral("system-reboot")},
        {QStringLiteral("error"), QStringLiteral("dialog-error")}};
    const QString icon = icons.value(state, QStringLiteral("system-software-update"));
    const QMap<QString, QString> tips{{QStringLiteral("available"), tr("Updater: update available")},
        {QStringLiteral("staged"), tr("Updater: restart to finish installing the update")},
        {QStringLiteral("rebooting"), tr("Updater: restarting to finish the update")},
        {QStringLiteral("error"), tr("Updater: operation failed")}};
    m_item->setIconByName(icon); m_item->setStatus(KStatusNotifierItem::Active);
    m_item->setToolTipIconByName(icon); m_item->setToolTipTitle(tr("Updater"));
    m_item->setToolTipSubTitle(tips.value(state, tr("Updater")));
}

void UpdaterTray::sendNotification(const QString &summary, const QString &body,
                                   const QString &kind, int timeout)
{
    if (!QDBusConnection::sessionBus().interface()) return;
    if (kind == QLatin1String("staged") && m_notificationIds.contains(QStringLiteral("available"))) {
        QDBusInterface iface(QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
                             QStringLiteral("org.freedesktop.Notifications"), QDBusConnection::sessionBus());
        iface.call(QStringLiteral("CloseNotification"), m_notificationIds.take(QStringLiteral("available")));
    }
    QDBusInterface iface(QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
                         QStringLiteral("org.freedesktop.Notifications"), QDBusConnection::sessionBus());
    const QVariantList args{QStringLiteral("cubelinux Updater"), QVariant::fromValue(m_notificationIds.value(kind, 0)),
        QStringLiteral("system-software-update"), summary, body,
        QStringList{QStringLiteral("default"), tr("Open Updater")}, QVariantMap{}, timeout};
    const QDBusMessage reply = iface.callWithArgumentList(QDBus::Block, QStringLiteral("Notify"), args);
    if (reply.type() == QDBusMessage::ErrorMessage || reply.arguments().isEmpty()) {
        qWarning().noquote() << "Could not show updater notification:" << reply.errorMessage(); return;
    }
    m_notificationIds.insert(kind, reply.arguments().first().toUInt());
}

void UpdaterTray::notificationAction(uint id, const QString &action)
{
    if (action != QLatin1String("default")) return;
    if (m_notificationIds.values().contains(id)) showWindow();
}

