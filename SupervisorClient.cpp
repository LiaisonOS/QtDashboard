//
// Author  : Sylvain Deguire (VA2OPS)
// Date    : May 2026
// Purpose : IPC client for et-supervisor Unix socket.
//

#include "SupervisorClient.h"
#include <QJsonDocument>
#include <QElapsedTimer>
#include <QDateTime>
#include <QTimer>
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

    m_socketPath = QString("/run/user/%1/li-supervisor.sock").arg(uid);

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
    sendOneShot(cmd);
}

void SupervisorClient::stopAll()
{
    QJsonObject cmd;
    cmd["cmd"] = "stop";
    sendOneShot(cmd);
}

void SupervisorClient::sendOneShot(const QJsonObject &cmd)
{
    // STOP goes on a connection of its own. The supervisor answers one command
    // at a time per connection, and a start holds the main one until the mode
    // is up: a STOP sent there waited up to a minute behind it.
    QLocalSocket *s = new QLocalSocket(this);
    QTimer *limit = new QTimer(s);
    limit->setSingleShot(true);
    const QString what = cmd.value("cmd").toString();
    connect(s, &QLocalSocket::connected, s, [s, cmd]() {
        s->write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n");
        s->flush();
    });
    connect(s, &QLocalSocket::readyRead, this, [this, s]() {
        QByteArray buf = s->property("buf").toByteArray() + s->readAll();
        bool got = false;
        while (buf.contains('\n')) {
            const int idx = buf.indexOf('\n');
            const QByteArray line = buf.left(idx).trimmed();
            buf = buf.mid(idx + 1);
            if (line.isEmpty()) continue;
            const QJsonDocument doc = QJsonDocument::fromJson(line);
            if (!doc.isNull() && doc.isObject()) { emit statusReceived(doc.object()); got = true; }
        }
        s->setProperty("buf", buf);
        if (got) { s->disconnect(this); s->disconnectFromServer(); s->deleteLater(); }
    });
    connect(s, &QLocalSocket::errorOccurred, this, [this, s, what](QLocalSocket::LocalSocketError) {
        if (s->property("dropped").toBool()) return;
        s->setProperty("dropped", true);
        emit commandDropped(what);
        s->deleteLater();
    });
    connect(limit, &QTimer::timeout, s, [s]() { s->abort(); s->deleteLater(); });
    limit->start(20000);
    s->connectToServer(m_socketPath);
}

void SupervisorClient::setLink(bool up)
{
    if (m_linkKnown && m_linkUp == up) return;
    const bool tell = m_linkKnown || !up;      // a normal first connection is not news
    m_linkKnown = true; m_linkUp = up;
    if (tell) emit linkChanged(up);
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
        // Not connected. Nothing is kept for later: a command replayed when the
        // supervisor comes back (an old STOP, minutes after it was pressed)
        // acted on a mode started since. A status poll is simply not sent; a
        // start or stop is reported as NOT sent. The only exception is the
        // moment of connecting (start-up): what is asked then is sent as soon
        // as the connection is up, if that is within 5 seconds.
        const QString what = cmd.value("cmd").toString();
        if (m_socket->state() == QLocalSocket::ConnectingState) {
            if (what != "status") {
                QJsonObject held = cmd;
                held["_asked_ms"] = double(QDateTime::currentMSecsSinceEpoch());
                m_pending.enqueue(held);
            }
            return;
        }
        if (what != "status") emit commandDropped(what);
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
    setLink(true);
    // What was asked while the connection was coming up - only if still fresh.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    while (!m_pending.isEmpty()) {
        QJsonObject cmd = m_pending.dequeue();
        const qint64 asked = qint64(cmd.take("_asked_ms").toDouble());
        if (now - asked <= 5000) sendCommand(cmd);
        else emit commandDropped(cmd.value("cmd").toString());
    }
    requestStatus();
}

void SupervisorClient::onDisconnected()
{
    emit disconnected();
    setLink(false);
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
    if (m_socket->state() != QLocalSocket::ConnectedState) {
        setLink(false);
        while (!m_pending.isEmpty())           // the connection did not come up: nothing waits
            emit commandDropped(m_pending.dequeue().value("cmd").toString());
    }
}
