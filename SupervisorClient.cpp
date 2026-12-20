//
// Author  : Sylvain Deguire (VA2OPS)
// Date    : May 2026
// Purpose : IPC client for et-supervisor Unix socket.
//

#include "SupervisorClient.h"
#include <QJsonDocument>
#include <QElapsedTimer>
#include <QProcessEnvironment>
#include <QDir>
#include <unistd.h>
#include <pwd.h>

SupervisorClient::SupervisorClient(QObject *parent)
    : QObject(parent)
    , m_socket(new QLocalSocket(this))
{
    uid_t uid = getuid();

    // If running as root via sudo, use the real user's UID instead
    if (uid == 0) {
        QByteArray sudoUser = qgetenv("SUDO_USER");
        if (!sudoUser.isEmpty()) {
            struct passwd *pw = getpwnam(sudoUser.constData());
            if (pw)
                uid = pw->pw_uid;
        }
    }

    m_socketPath = QString("/run/user/%1/et-supervisor.sock").arg(uid);

    connect(m_socket, &QLocalSocket::connected,    this, &SupervisorClient::onConnected);
    connect(m_socket, &QLocalSocket::disconnected, this, &SupervisorClient::onDisconnected);
    connect(m_socket, &QLocalSocket::readyRead,    this, &SupervisorClient::onReadyRead);
    connect(m_socket, &QLocalSocket::errorOccurred, this, &SupervisorClient::onError);

    connectToSupervisor();
}

void SupervisorClient::connectToSupervisor()
{
    m_socket->connectToServer(m_socketPath);
}

void SupervisorClient::startMode(const QString &modeId, const QJsonObject &params)
{
    QJsonObject cmd;
    cmd["cmd"]  = "start-mode";
    cmd["mode"] = modeId;
    if (!params.isEmpty())
        cmd["params"] = params;
    sendCommand(cmd);
}

QJsonObject SupervisorClient::resolveRigSync(const QString &modeId, int timeoutMs,
                                             const QString &cmdName,
                                             const QString &modem)
{
    // A dedicated throwaway connection so we don't race the main socket's
    // async reads. The supervisor accepts multiple connections.
    QLocalSocket s;
    s.connectToServer(m_socketPath);
    if (!s.waitForConnected(timeoutMs))
        return QJsonObject();

    QJsonObject cmd;
    cmd["cmd"]  = cmdName;
    cmd["mode"] = modeId;
    if (!modem.isEmpty()) cmd["modem"] = modem;
    s.write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n");
    s.flush();

    QElapsedTimer timer;
    timer.start();
    QByteArray buf;
    while (timer.elapsed() < timeoutMs) {
        if (!s.waitForReadyRead(qMax(1, timeoutMs - int(timer.elapsed()))))
            break;
        buf += s.readAll();
        while (buf.contains('\n')) {
            int idx = buf.indexOf('\n');
            QByteArray line = buf.left(idx).trimmed();
            buf = buf.mid(idx + 1);
            if (line.isEmpty())
                continue;
            QJsonObject obj = QJsonDocument::fromJson(line).object();
            if (obj.contains("resolve")) {   // ours (ignore any status push)
                s.disconnectFromServer();
                return obj.value("resolve").toObject();
            }
        }
    }
    return QJsonObject();
}

QJsonObject SupervisorClient::poolStatusSync(int timeoutMs)
{
    QLocalSocket s;
    s.connectToServer(m_socketPath);
    if (!s.waitForConnected(timeoutMs))
        return QJsonObject();

    QJsonObject cmd;
    cmd["cmd"] = "pool-status";
    s.write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n");
    s.flush();

    QElapsedTimer timer;
    timer.start();
    QByteArray buf;
    while (timer.elapsed() < timeoutMs) {
        if (!s.waitForReadyRead(qMax(1, timeoutMs - int(timer.elapsed()))))
            break;
        buf += s.readAll();
        while (buf.contains('\n')) {
            int idx = buf.indexOf('\n');
            QByteArray line = buf.left(idx).trimmed();
            buf = buf.mid(idx + 1);
            if (line.isEmpty())
                continue;
            QJsonObject obj = QJsonDocument::fromJson(line).object();
            if (obj.contains("pool")) {       // ours (ignore any status push)
                s.disconnectFromServer();
                return obj.value("pool").toObject();
            }
        }
    }
    return QJsonObject();
}

void SupervisorClient::startPool(const QString &mode, const QString &rigId,
                                 const QString &modem)
{
    // Dispatch a mode onto a rig via the multi-rig pool engine. Fire-and-forget:
    // the supervisor spawns the rig's rigctld + chain and releases on app-close.
    QJsonObject cmd;
    cmd["cmd"] = "start-pool";
    cmd["mode"] = mode;
    cmd["rig"]  = rigId;
    if (!modem.isEmpty()) cmd["modem"] = modem;
    sendCommand(cmd);
}

void SupervisorClient::stopPool(const QString &rigId)
{
    // Release one pooled rig (kills its mode's processes, frees the rig).
    QJsonObject cmd;
    cmd["cmd"] = "stop-pool";
    cmd["rig"] = rigId;
    sendCommand(cmd);
}

void SupervisorClient::stopAll()
{
    QJsonObject cmd;
    cmd["cmd"] = "stop";
    sendCommand(cmd);
}

void SupervisorClient::requestStatus()
{
    QJsonObject cmd;
    cmd["cmd"] = "status";
    sendCommand(cmd);
}

void SupervisorClient::sendCommand(const QJsonObject &cmd)
{
    if (m_socket->state() != QLocalSocket::ConnectedState) {
        m_pending.enqueue(cmd);
        if (m_socket->state() == QLocalSocket::UnconnectedState)
            connectToSupervisor();
        return;
    }
    QByteArray data = QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n";
    m_socket->write(data);
    m_socket->flush();
}

void SupervisorClient::onConnected()
{
    emit connected();
    // Flush any commands queued while we were reconnecting
    while (!m_pending.isEmpty())
        sendCommand(m_pending.dequeue());
    requestStatus();
}

void SupervisorClient::onDisconnected()
{
    emit disconnected();
}

void SupervisorClient::onReadyRead()
{
    m_buffer += m_socket->readAll();

    while (m_buffer.contains('\n')) {
        int idx = m_buffer.indexOf('\n');
        QByteArray line = m_buffer.left(idx).trimmed();
        m_buffer = m_buffer.mid(idx + 1);

        if (line.isEmpty())
            continue;

        QJsonDocument doc = QJsonDocument::fromJson(line);
        if (!doc.isNull() && doc.isObject())
            emit statusReceived(doc.object());
    }
}

void SupervisorClient::onError(QLocalSocket::LocalSocketError err)
{
    Q_UNUSED(err)
    emit error(m_socket->errorString());
}
