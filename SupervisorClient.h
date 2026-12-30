//
// Author  : Sylvain Deguire (VA2OPS)
// Date    : May 2026
// Purpose : IPC client for et-supervisor Unix socket.
//           Mirrors the Python SupervisorClient — sends JSON commands,
//           receives JSON responses. Uses QLocalSocket (non-blocking).
//

#pragma once

#include <QObject>
#include <QLocalSocket>
#include <QJsonObject>
#include <QString>
#include <QQueue>

class SupervisorClient : public QObject
{
    Q_OBJECT

public:
    explicit SupervisorClient(QObject *parent = nullptr);

    void startMode(const QString &modeId, const QJsonObject &params = QJsonObject());
    void stopAll();
    void requestStatus();

    // Multi-rig (Liaison Pro): synchronous mode->rig resolve over a short-lived
    // socket (a quick localhost round-trip, like the dashboard's other blocking
    // waits). Returns the supervisor's "resolve" object, or {} if unavailable.
    QJsonObject resolveRigSync(const QString &modeId, int timeoutMs = 2000,
                               const QString &cmdName = "resolve-rig",
                               const QString &modem = QString());

    // Multi-rig POOL engine (the real concurrent engine): dispatch a mode onto
    // a rig (fire-and-forget; the supervisor spawns rigctld + chain + releases
    // on app-close). poolResolveSync uses pool-running state for availability.
    // modem (BBS/QtTermTCP: vara-hf/vara-fm/1200/9600/300) drives band + chain.
    QJsonObject poolResolveSync(const QString &mode, int timeoutMs = 2000,
                                const QString &modem = QString())
        { return resolveRigSync(mode, timeoutMs, "pool-resolve", modem); }
    void stopPool(const QString &rigId);
    void startPool(const QString &mode, const QString &rigId,
                   const QString &modem = QString());
    // Running pool state: { rigId: {mode, model, rigctld_port}, ... }
    QJsonObject poolStatusSync(int timeoutMs = 1500);

signals:
    void statusReceived(const QJsonObject &status);
    void connected();
    void disconnected();
    void error(const QString &msg);
    void linkChanged(bool up);               // the supervisor stopped answering / answers again
    void commandDropped(const QString &what); // a start/stop that could NOT be sent (never kept for later)

private slots:
    void onConnected();
    void onDisconnected();
    void onReadyRead();
    void onError(QLocalSocket::LocalSocketError err);

private:
    void sendCommand(const QJsonObject &cmd);
    void sendOneShot(const QJsonObject &cmd);   // on its own connection: never waits behind a start
    void connectToSupervisor();
    void setLink(bool up);
    bool                 m_linkKnown = false, m_linkUp = false;

    QLocalSocket        *m_socket;
    QString              m_socketPath;
    QByteArray           m_buffer;
    QQueue<QJsonObject>  m_pending;   // commands queued while reconnecting
};
