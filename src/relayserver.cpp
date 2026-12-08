#include "relayserver.h"
#include "relayprotocol.h"

#include <QDateTime>
#include <QJsonArray>

RelayServer::RelayServer(QObject *parent)
    : QObject(parent)
{
    connect(&m_server, &QTcpServer::newConnection, this, &RelayServer::onNewConnection);
    m_sweepTimer.setInterval(2000);
    connect(&m_sweepTimer, &QTimer::timeout, this, &RelayServer::onSweepTimeouts);
}

RelayServer::~RelayServer()
{
    stop();
}

qint64 RelayServer::nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString RelayServer::normalizeGuidKey(const QString &raw)
{
    return raw.trimmed().toLower();
}

bool RelayServer::start(const RelayServerOptions &options, QString *errorMessage)
{
    stop();
    m_options = options;

    if (!m_server.listen(m_options.bindAddress, m_options.port)) {
        if (errorMessage)
            *errorMessage = m_server.errorString();
        emit serverLog(QStringLiteral("ERROR"),
                       QStringLiteral("Listen failed on %1:%2 -> %3")
                           .arg(m_options.bindAddress.toString())
                           .arg(m_options.port)
                           .arg(m_server.errorString()));
        return false;
    }

    m_sweepTimer.start();
    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("warstar_relay listening on %1:%2 (auth=%3, idleTimeout=%4s)")
                       .arg(m_server.serverAddress().toString())
                       .arg(m_server.serverPort())
                       .arg(m_options.authToken.isEmpty() ? QStringLiteral("off") : QStringLiteral("token"))
                       .arg(m_options.idleTimeoutSec));
    return true;
}

void RelayServer::stop()
{
    m_sweepTimer.stop();
    if (m_server.isListening())
        m_server.close();

    const QList<QTcpSocket *> sockets = m_sessions.keys();
    for (QTcpSocket *sock : sockets) {
        if (!sock)
            continue;
        sock->disconnect(this);
        sock->disconnectFromHost();
        if (sock->state() != QAbstractSocket::UnconnectedState)
            sock->abort();
        sock->deleteLater();
    }
    m_sessions.clear();
    m_socketByPlayerGuid.clear();
    m_rooms.clear();
}

void RelayServer::onNewConnection()
{
    while (m_server.hasPendingConnections()) {
        QTcpSocket *sock = m_server.nextPendingConnection();
        if (!sock)
            continue;

        sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        sock->setSocketOption(QAbstractSocket::KeepAliveOption, 1);

        const qint64 now = nowMs();
        ClientSession session{};
        session.socket = sock;
        session.connectedAtMs = now;
        session.lastSeenMs = now;
        m_sessions.insert(sock, std::move(session));

        connect(sock, &QTcpSocket::readyRead, this, [this, sock]() {
            onSocketReadyRead(sock);
        });
        connect(sock, &QTcpSocket::disconnected, this, [this, sock]() {
            onSocketDisconnected(sock);
        });
    }
}

void RelayServer::onSocketReadyRead(QTcpSocket *socket)
{
    auto it = m_sessions.find(socket);
    if (it == m_sessions.end())
        return;

    it->lastSeenMs = nowMs();
    it->recvBuffer.append(socket->readAll());

    if (static_cast<quint32>(it->recvBuffer.size()) > RelayProtocol::kMaxFrameBytes * 2u) {
        closeAndRemoveSession(socket, QStringLiteral("recv buffer overflow"));
        return;
    }

    while (m_sessions.contains(socket)) {
        ClientSession &cur = m_sessions[socket];
        QJsonObject msg;
        QString fatalErr;
        if (!RelayProtocol::tryDecodeFrame(cur.recvBuffer, msg, &fatalErr)) {
            if (!fatalErr.isEmpty())
                closeAndRemoveSession(socket, fatalErr);
            break;
        }
        handleMessage(cur, msg);
    }
}

void RelayServer::onSocketDisconnected(QTcpSocket *socket)
{
    closeAndRemoveSession(socket, QStringLiteral("peer disconnected"));
}

void RelayServer::onSweepTimeouts()
{
    const qint64 now = nowMs();
    const qint64 hsLimitMs = static_cast<qint64>(qMax(3, m_options.handshakeTimeoutSec)) * 1000;
    const qint64 idleLimitMs = static_cast<qint64>(qMax(5, m_options.idleTimeoutSec)) * 1000;

    QList<QTcpSocket *> expired;
    for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
        const ClientSession &s = it.value();
        if (!s.authenticated && (now - s.connectedAtMs) > hsLimitMs)
            expired.append(it.key());
        else if (s.authenticated && (now - s.lastSeenMs) > idleLimitMs)
            expired.append(it.key());
    }

    for (QTcpSocket *sock : expired)
        closeAndRemoveSession(sock, QStringLiteral("timeout"));
}

void RelayServer::handleMessage(ClientSession &session, const QJsonObject &msg)
{
    const QString type = msg.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("ping")) {
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("pong")},
            {QStringLiteral("ts"), msg.value(QStringLiteral("ts"))},
        });
        return;
    }

    if (type == QStringLiteral("hello")) {
        handleHello(session, msg);
        return;
    }

    if (!session.authenticated) {
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("error")},
            {QStringLiteral("error"), QStringLiteral("unauthenticated")},
        });
        closeAndRemoveSession(session.socket, QStringLiteral("message before hello"));
        return;
    }

    if (type == QStringLiteral("state_update")) {
        handleStateUpdate(session, msg);
    } else if (type == QStringLiteral("leader_command")) {
        handleLeaderCommand(session, msg);
    } else if (type == QStringLiteral("member_ack")) {
        handleMemberAck(session, msg);
    }
}

void RelayServer::handleHello(ClientSession &session, const QJsonObject &msg)
{
    const QString token = msg.value(QStringLiteral("token")).toString();
    if (!m_options.authToken.isEmpty() && token != m_options.authToken) {
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello_ack")},
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("invalid_token")},
        });
        closeAndRemoveSession(session.socket, QStringLiteral("invalid auth token"));
        return;
    }

    const QString pGuid = normalizeGuidKey(msg.value(QStringLiteral("playerGuid")).toString());
    const QString charName = msg.value(QStringLiteral("characterName")).toString().trimmed();
    const QString role = msg.value(QStringLiteral("role")).toString(QStringLiteral("member")).trimmed().toLower();
    const QString leaderGuid = normalizeGuidKey(msg.value(QStringLiteral("partyLeaderGuid")).toString());

    // 若同一角色断线重连，先安全剔除残留的旧连接
    if (!pGuid.isEmpty()) {
        QTcpSocket *oldSock = m_socketByPlayerGuid.value(pGuid, nullptr);
        if (oldSock && oldSock != session.socket) {
            closeAndRemoveSession(oldSock, QStringLiteral("replaced by new session for same playerGuid"));
        }
        m_socketByPlayerGuid.insert(pGuid, session.socket);
    }

    session.authenticated = true;
    session.playerGuid = pGuid;
    session.characterName = charName;
    session.role = (role == QStringLiteral("leader")) ? QStringLiteral("leader") : QStringLiteral("member");
    if (msg.value(QStringLiteral("state")).isObject())
        session.state = msg.value(QStringLiteral("state")).toObject();

    sendJson(session.socket, QJsonObject{
        {QStringLiteral("type"), QStringLiteral("hello_ack")},
        {QStringLiteral("ok"), true},
        {QStringLiteral("serverVersion"), RelayProtocol::kProtocolVersion},
        {QStringLiteral("roomId"), leaderGuid},
    });

    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("Client authenticated: char=%1 guid=%2 role=%3 room=%4")
                       .arg(charName.isEmpty() ? QStringLiteral("<unknown>") : charName,
                            pGuid,
                            session.role,
                            leaderGuid.isEmpty() ? QStringLiteral("<lobby>") : leaderGuid));

    moveSessionToRoom(session, leaderGuid, /*broadcastNewRoom=*/true);
}

void RelayServer::handleStateUpdate(ClientSession &session, const QJsonObject &msg)
{
    const QString newPGuid = normalizeGuidKey(msg.value(QStringLiteral("playerGuid")).toString());
    if (!newPGuid.isEmpty() && newPGuid != session.playerGuid) {
        if (!session.playerGuid.isEmpty() && m_socketByPlayerGuid.value(session.playerGuid) == session.socket)
            m_socketByPlayerGuid.remove(session.playerGuid);
        QTcpSocket *oldSock = m_socketByPlayerGuid.value(newPGuid, nullptr);
        if (oldSock && oldSock != session.socket)
            closeAndRemoveSession(oldSock, QStringLiteral("replaced by state_update playerGuid"));
        session.playerGuid = newPGuid;
        m_socketByPlayerGuid.insert(newPGuid, session.socket);
    }

    const QString charName = msg.value(QStringLiteral("characterName")).toString().trimmed();
    if (!charName.isEmpty())
        session.characterName = charName;

    const QString role = msg.value(QStringLiteral("role")).toString().trimmed().toLower();
    if (!role.isEmpty())
        session.role = (role == QStringLiteral("leader")) ? QStringLiteral("leader") : QStringLiteral("member");

    if (msg.value(QStringLiteral("state")).isObject())
        session.state = msg.value(QStringLiteral("state")).toObject();

    const QString newRoomId = msg.contains(QStringLiteral("partyLeaderGuid"))
        ? normalizeGuidKey(msg.value(QStringLiteral("partyLeaderGuid")).toString())
        : session.partyLeaderGuid;

    if (newRoomId != session.partyLeaderGuid) {
        moveSessionToRoom(session, newRoomId, /*broadcastNewRoom=*/true);
    } else if (!session.partyLeaderGuid.isEmpty()) {
        broadcastRoomSnapshot(session.partyLeaderGuid);
    }
}

void RelayServer::handleLeaderCommand(ClientSession &session, const QJsonObject &msg)
{
    if (session.partyLeaderGuid.isEmpty())
        return;

    auto roomIt = m_rooms.find(session.partyLeaderGuid);
    if (roomIt == m_rooms.end())
        return;

    const QString action = msg.value(QStringLiteral("action")).toString();
    QJsonObject forward = msg;
    forward.insert(QStringLiteral("type"), QStringLiteral("leader_command"));
    forward.insert(QStringLiteral("roomId"), session.partyLeaderGuid);
    forward.insert(QStringLiteral("senderGuid"), session.playerGuid);
    forward.insert(QStringLiteral("senderName"), session.characterName);

    if (action == QStringLiteral("clear_command"))
        roomIt->activeCommand = QJsonObject{};
    else
        roomIt->activeCommand = forward;

    for (QTcpSocket *memberSock : std::as_const(roomIt->members)) {
        if (memberSock && memberSock != session.socket)
            sendJson(memberSock, forward);
    }
}

void RelayServer::handleMemberAck(ClientSession &session, const QJsonObject &msg)
{
    if (session.partyLeaderGuid.isEmpty())
        return;

    auto roomIt = m_rooms.find(session.partyLeaderGuid);
    if (roomIt == m_rooms.end())
        return;

    QJsonObject forward = msg;
    forward.insert(QStringLiteral("type"), QStringLiteral("member_ack"));
    forward.insert(QStringLiteral("roomId"), session.partyLeaderGuid);
    if (!forward.contains(QStringLiteral("playerGuid")) || forward.value(QStringLiteral("playerGuid")).toString().isEmpty())
        forward.insert(QStringLiteral("playerGuid"), session.playerGuid);
    if (!forward.contains(QStringLiteral("characterName")) || forward.value(QStringLiteral("characterName")).toString().isEmpty())
        forward.insert(QStringLiteral("characterName"), session.characterName);

    for (QTcpSocket *memberSock : std::as_const(roomIt->members)) {
        if (memberSock && memberSock != session.socket)
            sendJson(memberSock, forward);
    }
}

void RelayServer::moveSessionToRoom(ClientSession &session, const QString &newRoomId, bool broadcastNewRoom)
{
    const QString normNew = normalizeGuidKey(newRoomId);
    if (session.partyLeaderGuid == normNew) {
        if (broadcastNewRoom && !normNew.isEmpty())
            broadcastRoomSnapshot(normNew);
        return;
    }

    leaveCurrentRoom(session, /*broadcastOldRoom=*/true);
    session.partyLeaderGuid = normNew;

    if (normNew.isEmpty()) {
        // 已退队（处于大厅态），向该客户端推一次空房间快照
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("room_snapshot")},
            {QStringLiteral("roomId"), QString()},
            {QStringLiteral("members"), QJsonArray{}},
            {QStringLiteral("activeCommand"), QJsonObject{}},
        });
        return;
    }

    PartyRoom &room = m_rooms[normNew];
    room.roomId = normNew;
    room.members.insert(session.socket);

    if (broadcastNewRoom)
        broadcastRoomSnapshot(normNew);
}

void RelayServer::leaveCurrentRoom(ClientSession &session, bool broadcastOldRoom)
{
    const QString oldRoom = session.partyLeaderGuid;
    if (oldRoom.isEmpty())
        return;

    session.partyLeaderGuid.clear();
    auto roomIt = m_rooms.find(oldRoom);
    if (roomIt == m_rooms.end())
        return;

    roomIt->members.remove(session.socket);
    if (roomIt->members.isEmpty()) {
        m_rooms.erase(roomIt);
        return;
    }

    // 若原队长离开房间且房间内已无队长，清空悬挂的 activeCommand
    bool hasLeaderLeft = false;
    for (QTcpSocket *s : std::as_const(roomIt->members)) {
        auto sit = m_sessions.constFind(s);
        if (sit != m_sessions.constEnd() && sit->role == QStringLiteral("leader")) {
            hasLeaderLeft = true;
            break;
        }
    }
    if (!hasLeaderLeft)
        roomIt->activeCommand = QJsonObject{};

    if (broadcastOldRoom)
        broadcastRoomSnapshot(oldRoom);
}

void RelayServer::broadcastRoomSnapshot(const QString &roomId)
{
    auto roomIt = m_rooms.constFind(roomId);
    if (roomIt == m_rooms.constEnd())
        return;

    QJsonArray membersArr;
    for (QTcpSocket *sock : roomIt->members) {
        auto sit = m_sessions.constFind(sock);
        if (sit == m_sessions.constEnd() || !sit->authenticated)
            continue;
        membersArr.append(QJsonObject{
            {QStringLiteral("playerGuid"), sit->playerGuid},
            {QStringLiteral("characterName"), sit->characterName},
            {QStringLiteral("role"), sit->role},
            {QStringLiteral("partyLeaderGuid"), sit->partyLeaderGuid},
            {QStringLiteral("state"), sit->state},
        });
    }

    const QJsonObject snapshot{
        {QStringLiteral("type"), QStringLiteral("room_snapshot")},
        {QStringLiteral("roomId"), roomId},
        {QStringLiteral("members"), membersArr},
        {QStringLiteral("activeCommand"), roomIt->activeCommand},
    };

    for (QTcpSocket *sock : roomIt->members) {
        if (sock)
            sendJson(sock, snapshot);
    }
}

void RelayServer::sendJson(QTcpSocket *socket, const QJsonObject &obj)
{
    if (!socket || socket->state() != QAbstractSocket::ConnectedState)
        return;
    socket->write(RelayProtocol::encodeFrame(obj));
}

void RelayServer::closeAndRemoveSession(QTcpSocket *socket, const QString &reason)
{
    if (!socket)
        return;
    auto it = m_sessions.find(socket);
    if (it == m_sessions.end())
        return;

    const QString charName = it->characterName;
    const QString pGuid = it->playerGuid;
    const bool wasAuthed = it->authenticated;

    leaveCurrentRoom(*it, /*broadcastOldRoom=*/true);
    if (!pGuid.isEmpty() && m_socketByPlayerGuid.value(pGuid) == socket)
        m_socketByPlayerGuid.remove(pGuid);

    m_sessions.erase(it);

    socket->disconnect(this);
    if (socket->state() != QAbstractSocket::UnconnectedState)
        socket->disconnectFromHost();
    socket->deleteLater();

    if (wasAuthed) {
        emit serverLog(QStringLiteral("INFO"),
                       QStringLiteral("Client disconnected: char=%1 guid=%2 (%3)")
                           .arg(charName.isEmpty() ? QStringLiteral("<unknown>") : charName, pGuid, reason));
    }
}
