#pragma once

#include <QObject>
#include <QHash>
#include <QIcon>
#include <QTimer>

#include <functional>
#include <utility>

class KStatusNotifierItem;
class UpdateController;

class UpdaterTray final : public QObject
{
    Q_OBJECT
public:
    explicit UpdaterTray(UpdateController *controller, QObject *parent = nullptr);
    void setShowWindowCallback(std::function<void()> callback);

private slots:
    void setState(const QString &state);
    void advanceSpinner();
    void sendNotification(const QString &summary, const QString &body,
                          const QString &kind, int timeout);
    void notificationAction(uint id, const QString &action);

private:
    void showWindow();
    UpdateController *m_controller = nullptr;
    KStatusNotifierItem *m_item = nullptr;
    QTimer *m_spinnerTimer = nullptr;
    QList<QIcon> m_spinnerIcons;
    QHash<QString, uint> m_notificationIds;
    std::function<void()> m_showWindow;
    int m_spinnerFrame = 0;
};
