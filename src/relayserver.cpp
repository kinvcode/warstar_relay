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

    m_snapshotFlushTimer.setInterval(250);
    connect(&m_snapshotFlushTimer, &QTimer::timeout, this, &RelayServer::onFlushDirtySnapshots);

    m_statsTimer.setInterval(60000);
    connect(&m_statsTimer, &QTimer::timeout, this, &RelayServer::onEmitPeriodicStats);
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
    return RelayProtocol::normalizeKey(raw);
}

QString RelayServer::lockedRealm() const
{
    return !m_staticRealmKey.isEmpty() ? m_staticRealmKey : m_dynamicLockedRealm;
}

bool RelayServer::start(const RelayServerOptions &options, QString *errorMessage)
{
    stop();
    m_options = options;
    m_staticRealmKey = RelayProtocol::normalizeKey(m_options.allowedRealm);
    m_dynamicLockedRealm.clear();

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
    if (m_options.snapshotThrottleMs > 0) {
        m_snapshotFlushTimer.setInterval(m_options.snapshotThrottleMs);
        m_snapshotFlushTimer.start();
    }
    if (m_options.statsIntervalSec > 0) {
        m_statsTimer.setInterval(m_options.statsIntervalSec * 1000);
        m_statsTimer.start();
    }

    emit serverLog(
        QStringLiteral("INFO"),
        QStringLiteral("warstar_relay v%1 listening on %2:%3 (auth=%4, realm=%5, idleTimeout=%6s, snapshotThrottle=%7ms)")
            .arg(RelayProtocol::kProtocolVersion)
            .arg(m_server.serverAddress().toString())
            .arg(m_server.serverPort())
            .arg(m_options.authToken.isEmpty() ? QStringLiteral("off") : QStringLiteral("token"))
            .arg(m_staticRealmKey.isEmpty() ? QStringLiteral("auto-lock-first") : m_staticRealmKey)
            .arg(m_options.idleTimeoutSec)
            .arg(m_options.snapshotThrottleMs));
    return true;
}

void RelayServer::stop()
{
    m_sweepTimer.stop();
    m_snapshotFlushTimer.stop();
    m_statsTimer.stop();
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
    m_dynamicLockedRealm.clear();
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

void RelayServer::onFlushDirtySnapshots()
{
    QStringList dirtyRooms;
    for (auto it = m_rooms.begin(); it != m_rooms.end(); ++it) {
        if (it->snapshotDirty) {
            it->snapshotDirty = false;
            dirtyRooms.append(it.key());
        }
    }
    for (const QString &roomId : dirtyRooms) {
        broadcastRoomSnapshot(roomId);
    }
}

void RelayServer::onEmitPeriodicStats()
{
    if (m_sessions.isEmpty() && m_rooms.isEmpty())
        return;
    logRoomSummary(QStringLiteral("periodic"));
}

void RelayServer::logRoomSummary(const QString &eventTag)
{
    QStringList roomParts;
    for (auto it = m_rooms.constBegin(); it != m_rooms.constEnd(); ++it) {
        roomParts.append(QStringLiteral("%1(%2)")
                             .arg(it.key().left(8))
                             .arg(it.value().members.size()));
    }
    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("Stats[%1]: activeRooms=%2 totalClients=%3 realm=%4 rooms=[%5]")
                       .arg(eventTag)
                       .arg(m_rooms.size())
                       .arg(m_sessions.size())
                       .arg(lockedRealm().isEmpty() ? QStringLiteral("<unlocked>") : lockedRealm())
                       .arg(roomParts.join(QStringLiteral(", "))));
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
        sendError(session.socket, QStringLiteral("unauthenticated"), QStringLiteral("Handshake required"));
        closeAndRemoveSession(session.socket, QStringLiteral("message before hello"));
        return;
    }

    if (type == QStringLiteral("state_update")) {
        handleStateUpdate(session, msg);
    } else if (type == QStringLiteral("module_command")) {
        handleModuleCommand(session, msg);
    } else if (type == QStringLiteral("module_ack")) {
        handleModuleAck(session, msg);
    } else if (type == QStringLiteral("member_request")) {
        handleMemberRequest(session, msg);
    } else if (type == QStringLiteral("request_decision")) {
        handleRequestDecision(session, msg);
    } else {
        sendError(session.socket, QStringLiteral("unknown_message_type"),
                  QStringLiteral("Unsupported v2 message type: %1").arg(type));
    }
}

void RelayServer::handleHello(ClientSession &session, const QJsonObject &msg)
{
    // 1. 严格协议版本一致校验（必须等于 kProtocolVersion == 2）
    const int clientVersion = msg.value(QStringLiteral("version")).toInt(0);
    if (clientVersion != RelayProtocol::kProtocolVersion) {
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello_ack")},
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("protocol_version_mismatch")},
            {QStringLiteral("serverVersion"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("clientVersion"), clientVersion},
        });
        emit serverLog(QStringLiteral("WARN"),
                       QStringLiteral("Rejected client due to protocol mismatch: clientVersion=%1 serverVersion=%2")
                           .arg(clientVersion)
                           .arg(RelayProtocol::kProtocolVersion));
        closeAndRemoveSession(session.socket, QStringLiteral("protocol version mismatch"));
        return;
    }

    // 2. Token 鉴权
    const QString token = msg.value(QStringLiteral("token")).toString();
    if (!m_options.authToken.isEmpty() && token != m_options.authToken) {
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello_ack")},
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("invalid_token")},
            {QStringLiteral("serverVersion"), RelayProtocol::kProtocolVersion},
        });
        emit serverLog(QStringLiteral("WARN"), QStringLiteral("Rejected client due to invalid auth token"));
        closeAndRemoveSession(session.socket, QStringLiteral("invalid auth token"));
        return;
    }

    // 3. 单服专用防护：严禁跨不同私服/游戏服务器共用同一中继
    const QString clientRealm = RelayProtocol::normalizeKey(msg.value(QStringLiteral("realmName")).toString());
    if (!m_staticRealmKey.isEmpty()) {
        if (clientRealm != m_staticRealmKey) {
            sendJson(session.socket, QJsonObject{
                {QStringLiteral("type"), QStringLiteral("hello_ack")},
                {QStringLiteral("ok"), false},
                {QStringLiteral("error"), QStringLiteral("realm_mismatch")},
                {QStringLiteral("expectedRealm"), m_staticRealmKey},
                {QStringLiteral("clientRealm"), clientRealm},
                {QStringLiteral("serverVersion"), RelayProtocol::kProtocolVersion},
            });
            emit serverLog(QStringLiteral("WARN"),
                           QStringLiteral("Rejected cross-realm client: expected=%1 client=%2")
                               .arg(m_staticRealmKey, clientRealm.isEmpty() ? QStringLiteral("<empty>") : clientRealm));
            closeAndRemoveSession(session.socket, QStringLiteral("realm mismatch"));
            return;
        }
    } else if (!clientRealm.isEmpty()) {
        if (!m_dynamicLockedRealm.isEmpty() && clientRealm != m_dynamicLockedRealm) {
            sendJson(session.socket, QJsonObject{
                {QStringLiteral("type"), QStringLiteral("hello_ack")},
                {QStringLiteral("ok"), false},
                {QStringLiteral("error"), QStringLiteral("realm_mismatch")},
                {QStringLiteral("expectedRealm"), m_dynamicLockedRealm},
                {QStringLiteral("clientRealm"), clientRealm},
                {QStringLiteral("serverVersion"), RelayProtocol::kProtocolVersion},
            });
            emit serverLog(QStringLiteral("WARN"),
                           QStringLiteral("Rejected cross-realm client: locked=%1 client=%2")
                               .arg(m_dynamicLockedRealm, clientRealm));
            closeAndRemoveSession(session.socket, QStringLiteral("realm mismatch"));
            return;
        }
        if (m_dynamicLockedRealm.isEmpty()) {
            m_dynamicLockedRealm = clientRealm;
            emit serverLog(QStringLiteral("INFO"),
                           QStringLiteral("Locked relay realm dynamically to: %1").arg(m_dynamicLockedRealm));
        }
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
    session.realmName = clientRealm;
    session.playerGuid = pGuid;
    session.characterName = charName;
    session.role = (role == QStringLiteral("leader")) ? QStringLiteral("leader") : QStringLiteral("member");
    if (msg.value(QStringLiteral("state")).isObject())
        session.state = msg.value(QStringLiteral("state")).toObject();

    sendJson(session.socket, QJsonObject{
        {QStringLiteral("type"), QStringLiteral("hello_ack")},
        {QStringLiteral("ok"), true},
        {QStringLiteral("serverVersion"), RelayProtocol::kProtocolVersion},
        {QStringLiteral("lockedRealm"), lockedRealm()},
        {QStringLiteral("roomId"), leaderGuid},
    });

    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("Client authenticated: char=%1 guid=%2 role=%3 realm=%4 room=%5")
                       .arg(charName.isEmpty() ? QStringLiteral("<unknown>") : charName,
                            pGuid,
                            session.role,
                            clientRealm.isEmpty() ? QStringLiteral("<none>") : clientRealm,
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
        scheduleRoomSnapshot(session.partyLeaderGuid, /*immediate=*/false);
    }
}

void RelayServer::handleModuleCommand(ClientSession &session, const QJsonObject &msg)
{
    if (session.partyLeaderGuid.isEmpty())
        return;

    // 严格角色权限校验：仅队长允许下发 module_command
    if (session.role != QStringLiteral("leader")) {
        sendError(session.socket, QStringLiteral("leader_only_command"),
                  QStringLiteral("Only leader can dispatch module_command"));
        emit serverLog(QStringLiteral("WARN"),
                       QStringLiteral("Blocked non-leader module_command: char=%1 guid=%2 room=%3")
                           .arg(session.characterName, session.playerGuid, session.partyLeaderGuid));
        return;
    }

    auto roomIt = m_rooms.find(session.partyLeaderGuid);
    if (roomIt == m_rooms.end())
        return;

    const QString action = msg.value(QStringLiteral("action")).toString().trimmed();
    const QString module = RelayProtocol::normalizeKey(msg.value(QStringLiteral("module")).toString());
    const bool allowWildcard = (action == QStringLiteral("clear_command"));
    if (!RelayProtocol::isValidModuleName(module, allowWildcard)) {
        sendError(session.socket, QStringLiteral("invalid_module"),
                  QStringLiteral("Invalid module name: %1").arg(module));
        return;
    }

    QJsonObject forward = msg;
    forward.insert(QStringLiteral("type"), QStringLiteral("module_command"));
    forward.insert(QStringLiteral("version"), RelayProtocol::kProtocolVersion);
    forward.insert(QStringLiteral("module"), module);
    forward.insert(QStringLiteral("roomId"), session.partyLeaderGuid);
    forward.insert(QStringLiteral("senderGuid"), session.playerGuid);
    forward.insert(QStringLiteral("senderName"), session.characterName);
    forward.insert(QStringLiteral("serverTsMs"), nowMs());

    if (action == QStringLiteral("clear_command")) {
        if (module == QLatin1String(RelayProtocol::kModuleAll))
            roomIt->activeCommands.clear();
        else
            roomIt->activeCommands.remove(module);
    } else {
        roomIt->activeCommands.insert(module, forward);
    }

    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("[CMD] room=%1 leader=%2 module=%3 action=%4 cmdId=%5")
                       .arg(session.partyLeaderGuid.left(8),
                            session.characterName,
                            module,
                            action,
                            QString::number(forward.value(QStringLiteral("cmdId")).toInteger(0))));

    // 指令类消息 0 延迟即时转发给同房其他成员
    for (QTcpSocket *memberSock : std::as_const(roomIt->members)) {
        if (memberSock && memberSock != session.socket)
            sendJson(memberSock, forward);
    }
}

void RelayServer::handleModuleAck(ClientSession &session, const QJsonObject &msg)
{
    if (session.partyLeaderGuid.isEmpty())
        return;

    auto roomIt = m_rooms.find(session.partyLeaderGuid);
    if (roomIt == m_rooms.end())
        return;

    const QString module = RelayProtocol::normalizeKey(msg.value(QStringLiteral("module")).toString());
    if (!RelayProtocol::isValidModuleName(module, /*allowWildcard=*/false)) {
        sendError(session.socket, QStringLiteral("invalid_module"),
                  QStringLiteral("Invalid module name in module_ack: %1").arg(module));
        return;
    }

    QJsonObject forward = msg;
    forward.insert(QStringLiteral("type"), QStringLiteral("module_ack"));
    forward.insert(QStringLiteral("version"), RelayProtocol::kProtocolVersion);
    forward.insert(QStringLiteral("module"), module);
    forward.insert(QStringLiteral("roomId"), session.partyLeaderGuid);
    forward.insert(QStringLiteral("serverTsMs"), nowMs());
    if (!forward.contains(QStringLiteral("playerGuid")) || forward.value(QStringLiteral("playerGuid")).toString().isEmpty())
        forward.insert(QStringLiteral("playerGuid"), session.playerGuid);
    if (!forward.contains(QStringLiteral("characterName")) || forward.value(QStringLiteral("characterName")).toString().isEmpty())
        forward.insert(QStringLiteral("characterName"), session.characterName);

    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("[ACK] room=%1 member=%2 module=%3 cmdId=%4 status=%5")
                       .arg(session.partyLeaderGuid.left(8),
                            session.characterName,
                            module,
                            QString::number(forward.value(QStringLiteral("cmdId")).toInteger(0)),
                            forward.value(QStringLiteral("status")).toString()));

    for (QTcpSocket *memberSock : std::as_const(roomIt->members)) {
        if (memberSock && memberSock != session.socket)
            sendJson(memberSock, forward);
    }
}

void RelayServer::handleMemberRequest(ClientSession &session, const QJsonObject &msg)
{
    if (session.partyLeaderGuid.isEmpty())
        return;

    auto roomIt = m_rooms.find(session.partyLeaderGuid);
    if (roomIt == m_rooms.end())
        return;

    const QString module = RelayProtocol::normalizeKey(msg.value(QStringLiteral("module")).toString());
    if (!RelayProtocol::isValidModuleName(module, /*allowWildcard=*/false)) {
        sendError(session.socket, QStringLiteral("invalid_module"),
                  QStringLiteral("Invalid module name in member_request: %1").arg(module));
        return;
    }

    const QString reqId = msg.value(QStringLiteral("reqId")).toString().trimmed();
    const QString action = msg.value(QStringLiteral("action")).toString(QStringLiteral("submit")).trimmed().toLower();
    const QString requestType = msg.value(QStringLiteral("requestType")).toString().trimmed();
    if (reqId.isEmpty()) {
        sendError(session.socket, QStringLiteral("invalid_request_id"),
                  QStringLiteral("member_request requires non-empty reqId"));
        return;
    }

    QJsonObject forward = msg;
    forward.insert(QStringLiteral("type"), QStringLiteral("member_request"));
    forward.insert(QStringLiteral("version"), RelayProtocol::kProtocolVersion);
    forward.insert(QStringLiteral("module"), module);
    forward.insert(QStringLiteral("action"), action);
    forward.insert(QStringLiteral("roomId"), session.partyLeaderGuid);
    forward.insert(QStringLiteral("requesterGuid"), session.playerGuid);
    forward.insert(QStringLiteral("requesterName"), session.characterName);
    forward.insert(QStringLiteral("serverTsMs"), nowMs());

    if (action == QStringLiteral("cancel")) {
        roomIt->activeRequests.remove(reqId);
    } else {
        if (!forward.contains(QStringLiteral("decision")))
            forward.insert(QStringLiteral("decision"), QStringLiteral("pending"));
        roomIt->activeRequests.insert(reqId, forward);
    }

    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("[REQ] room=%1 member=%2 module=%3 action=%4 type=%5 reqId=%6")
                       .arg(session.partyLeaderGuid.left(8),
                            session.characterName,
                            module,
                            action,
                            requestType,
                            reqId));

    for (QTcpSocket *memberSock : std::as_const(roomIt->members)) {
        if (memberSock && memberSock != session.socket)
            sendJson(memberSock, forward);
    }
}

void RelayServer::handleRequestDecision(ClientSession &session, const QJsonObject &msg)
{
    if (session.partyLeaderGuid.isEmpty())
        return;

    if (session.role != QStringLiteral("leader")) {
        sendError(session.socket, QStringLiteral("leader_only_decision"),
                  QStringLiteral("Only leader can issue request_decision"));
        emit serverLog(QStringLiteral("WARN"),
                       QStringLiteral("Blocked non-leader request_decision: char=%1 guid=%2 room=%3")
                           .arg(session.characterName, session.playerGuid, session.partyLeaderGuid));
        return;
    }

    auto roomIt = m_rooms.find(session.partyLeaderGuid);
    if (roomIt == m_rooms.end())
        return;

    const QString reqId = msg.value(QStringLiteral("reqId")).toString().trimmed();
    const QString module = RelayProtocol::normalizeKey(msg.value(QStringLiteral("module")).toString());
    const QString decision = msg.value(QStringLiteral("decision")).toString().trimmed().toLower();
    if (reqId.isEmpty() || !RelayProtocol::isValidModuleName(module, /*allowWildcard=*/false)) {
        sendError(session.socket, QStringLiteral("invalid_decision"),
                  QStringLiteral("request_decision requires valid reqId and module"));
        return;
    }

    QJsonObject forward = msg;
    forward.insert(QStringLiteral("type"), QStringLiteral("request_decision"));
    forward.insert(QStringLiteral("version"), RelayProtocol::kProtocolVersion);
    forward.insert(QStringLiteral("module"), module);
    forward.insert(QStringLiteral("decision"), decision);
    forward.insert(QStringLiteral("roomId"), session.partyLeaderGuid);
    forward.insert(QStringLiteral("leaderGuid"), session.playerGuid);
    forward.insert(QStringLiteral("leaderName"), session.characterName);
    forward.insert(QStringLiteral("serverTsMs"), nowMs());

    const bool isTerminal = (decision == QStringLiteral("rejected")
                             || decision == QStringLiteral("completed")
                             || decision == QStringLiteral("cancelled"));
    if (isTerminal) {
        roomIt->activeRequests.remove(reqId);
    } else if (roomIt->activeRequests.contains(reqId)) {
        QJsonObject reqObj = roomIt->activeRequests.value(reqId);
        reqObj.insert(QStringLiteral("decision"), decision);
        reqObj.insert(QStringLiteral("decisionDetail"), forward.value(QStringLiteral("detail")).toString());
        roomIt->activeRequests.insert(reqId, reqObj);
    }

    emit serverLog(QStringLiteral("INFO"),
                   QStringLiteral("[DECISION] room=%1 leader=%2 module=%3 reqId=%4 decision=%5")
                       .arg(session.partyLeaderGuid.left(8),
                            session.characterName,
                            module,
                            reqId,
                            decision));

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
            scheduleRoomSnapshot(normNew, /*immediate=*/true);
        return;
    }

    leaveCurrentRoom(session, /*broadcastOldRoom=*/true);
    session.partyLeaderGuid = normNew;

    if (normNew.isEmpty()) {
        sendJson(session.socket, QJsonObject{
            {QStringLiteral("type"), QStringLiteral("room_snapshot")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("roomId"), QString()},
            {QStringLiteral("serverTsMs"), nowMs()},
            {QStringLiteral("members"), QJsonArray{}},
            {QStringLiteral("activeCommands"), QJsonObject{}},
            {QStringLiteral("activeRequests"), QJsonArray{}},
        });
        return;
    }

    const bool isNewRoom = !m_rooms.contains(normNew);
    PartyRoom &room = m_rooms[normNew];
    room.roomId = normNew;
    room.members.insert(session.socket);

    if (isNewRoom)
        logRoomSummary(QStringLiteral("room_created"));

    if (broadcastNewRoom)
        scheduleRoomSnapshot(normNew, /*immediate=*/true);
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

    // 清理该离开成员遗留的挂起请求，防止僵尸请求阻塞房间
    if (!session.playerGuid.isEmpty()) {
        for (auto rit = roomIt->activeRequests.begin(); rit != roomIt->activeRequests.end();) {
            if (rit.value().value(QStringLiteral("requesterGuid")).toString() == session.playerGuid)
                rit = roomIt->activeRequests.erase(rit);
            else
                ++rit;
        }
    }

    if (roomIt->members.isEmpty()) {
        m_rooms.erase(roomIt);
        logRoomSummary(QStringLiteral("room_destroyed"));
        return;
    }

    // 若原队长离开房间且房间内已无队长，清空悬挂的 activeCommands
    bool hasLeaderLeft = false;
    for (QTcpSocket *s : std::as_const(roomIt->members)) {
        auto sit = m_sessions.constFind(s);
        if (sit != m_sessions.constEnd() && sit->role == QStringLiteral("leader")) {
            hasLeaderLeft = true;
            break;
        }
    }
    if (!hasLeaderLeft)
        roomIt->activeCommands.clear();

    if (broadcastOldRoom)
        scheduleRoomSnapshot(oldRoom, /*immediate=*/true);
}

void RelayServer::scheduleRoomSnapshot(const QString &roomId, bool immediate)
{
    auto roomIt = m_rooms.find(roomId);
    if (roomIt == m_rooms.end())
        return;

    if (immediate || m_options.snapshotThrottleMs <= 0) {
        roomIt->snapshotDirty = false;
        broadcastRoomSnapshot(roomId);
    } else {
        roomIt->snapshotDirty = true;
    }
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
            {QStringLiteral("realmName"), sit->realmName},
            {QStringLiteral("partyLeaderGuid"), sit->partyLeaderGuid},
            {QStringLiteral("state"), sit->state},
        });
    }

    QJsonObject activeCmdsObj;
    for (auto cit = roomIt->activeCommands.constBegin(); cit != roomIt->activeCommands.constEnd(); ++cit) {
        activeCmdsObj.insert(cit.key(), cit.value());
    }

    QJsonArray activeReqsArr;
    for (auto rit = roomIt->activeRequests.constBegin(); rit != roomIt->activeRequests.constEnd(); ++rit) {
        activeReqsArr.append(rit.value());
    }

    const QJsonObject snapshot{
        {QStringLiteral("type"), QStringLiteral("room_snapshot")},
        {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
        {QStringLiteral("roomId"), roomId},
        {QStringLiteral("serverTsMs"), nowMs()},
        {QStringLiteral("members"), membersArr},
        {QStringLiteral("activeCommands"), activeCmdsObj},
        {QStringLiteral("activeRequests"), activeReqsArr},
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

void RelayServer::sendError(QTcpSocket *socket, const QString &errorCode, const QString &detail)
{
    sendJson(socket, QJsonObject{
        {QStringLiteral("type"), QStringLiteral("error")},
        {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
        {QStringLiteral("error"), errorCode},
        {QStringLiteral("detail"), detail},
    });
}

void RelayServer::closeAndRemoveSession(QTcpSocket *socket, const QString &reason)
{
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

    // 若所有客户端均已断开且未配置静态 --realm，自动释放动态单服锁以便切换测试服
    if (m_sessions.isEmpty() && m_staticRealmKey.isEmpty() && !m_dynamicLockedRealm.isEmpty()) {
        emit serverLog(QStringLiteral("INFO"),
                       QStringLiteral("All clients disconnected; released dynamic realm lock (%1)")
                           .arg(m_dynamicLockedRealm));
        m_dynamicLockedRealm.clear();
    }

    socket->disconnect(this);
    if (socket->state() != QAbstractSocket::UnconnectedState) {
        socket->flush();
        socket->disconnectFromHost();
    }
    socket->deleteLater();

    if (wasAuthed) {
        emit serverLog(QStringLiteral("INFO"),
                       QStringLiteral("Client disconnected: char=%1 guid=%2 (%3)")
                           .arg(charName.isEmpty() ? QStringLiteral("<unknown>") : charName, pGuid, reason));
    }
}
