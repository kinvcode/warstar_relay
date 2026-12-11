#pragma once

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

struct RelayServerOptions
{
    QHostAddress bindAddress = QHostAddress::Any;
    quint16 port = 19780;
    QString authToken;
    QString allowedRealm;         // 可选：静态锁定单一游戏服（空则由首连客户端动态锁定，禁止跨服共用）
    int handshakeTimeoutSec = 10;
    int idleTimeoutSec = 25;
    int snapshotThrottleMs = 250; // 同房状态快照合批节流间隔（ms），防止 10~40 人团本 O(N^2) 广播风暴
    int statsIntervalSec = 60;    // 定期汇总房间与在线人数日志间隔（秒）
};

// Warstar 跨公网组队协同轻量中继服务端 v2（纯 Qt6 Core + Network，零业务耦合）
// 职责：
// 1. 严格协议版本一致校验（v2）+ Token 鉴权 + 单服专用防护（禁止跨不同游戏服共用）
// 2. 按游戏内 partyLeaderGuid 自动多队分房与动态迁房（同服多支队伍物理隔离）
// 3. 按房间合批节流（默认 250ms）广播 room_snapshot，消除多队/团本 O(N^2) 广播风暴
// 4. 按业务模块（core/quest/grind/dungeon/raid）分槽即时转发 module_command / module_ack
// 5. 双向支持队员主动请求 member_request 与队长审批 request_decision，严格校验队长权限
class RelayServer : public QObject
{
    Q_OBJECT
public:
    explicit RelayServer(QObject *parent = nullptr);
    ~RelayServer() override;

    bool start(const RelayServerOptions &options, QString *errorMessage = nullptr);
    void stop();

    bool isListening() const { return m_server.isListening(); }
    quint16 serverPort() const { return m_server.serverPort(); }
    int connectedClientCount() const { return static_cast<int>(m_sessions.size()); }
    int activeRoomCount() const { return static_cast<int>(m_rooms.size()); }
    QString lockedRealm() const;

signals:
    void serverLog(const QString &level, const QString &message);

private:
    struct ClientSession
    {
        QTcpSocket *socket = nullptr;
        QByteArray recvBuffer;
        bool authenticated = false;
        qint64 connectedAtMs = 0;
        qint64 lastSeenMs = 0;

        QString realmName;
        QString playerGuid;
        QString characterName;
        QString role;            // "leader" | "member"
        QString partyLeaderGuid; // 当前所在小队房间 ID（规范化小写十六进制）
        QJsonObject state;       // 客户端最新上报的分层快照 { core: {...}, modules: {...} }
    };

    struct PartyRoom
    {
        QString roomId; // partyLeaderGuid
        QSet<QTcpSocket *> members;
        QHash<QString, QJsonObject> activeCommands; // key = module ("core"|"quest"|"grind"|"dungeon"|"raid")
        QHash<QString, QJsonObject> activeRequests; // key = reqId
        bool snapshotDirty = false;
    };

    void onNewConnection();
    void onSocketReadyRead(QTcpSocket *socket);
    void onSocketDisconnected(QTcpSocket *socket);
    void onSweepTimeouts();
    void onFlushDirtySnapshots();
    void onEmitPeriodicStats();

    void handleMessage(ClientSession &session, const QJsonObject &msg);
    void handleHello(ClientSession &session, const QJsonObject &msg);
    void handleStateUpdate(ClientSession &session, const QJsonObject &msg);
    void handleModuleCommand(ClientSession &session, const QJsonObject &msg);
    void handleModuleAck(ClientSession &session, const QJsonObject &msg);
    void handleMemberRequest(ClientSession &session, const QJsonObject &msg);
    void handleRequestDecision(ClientSession &session, const QJsonObject &msg);

    void moveSessionToRoom(ClientSession &session, const QString &newRoomId, bool broadcastNewRoom);
    void leaveCurrentRoom(ClientSession &session, bool broadcastOldRoom);
    void scheduleRoomSnapshot(const QString &roomId, bool immediate = false);
    void broadcastRoomSnapshot(const QString &roomId);
    void sendJson(QTcpSocket *socket, const QJsonObject &obj);
    void sendError(QTcpSocket *socket, const QString &errorCode, const QString &detail);
    void closeAndRemoveSession(QTcpSocket *socket, const QString &reason);
    void logRoomSummary(const QString &eventTag);

    static QString normalizeGuidKey(const QString &raw);
    static qint64 nowMs();

    QTcpServer m_server;
    QTimer m_sweepTimer;
    QTimer m_snapshotFlushTimer;
    QTimer m_statsTimer;
    RelayServerOptions m_options;
    QString m_staticRealmKey;
    QString m_dynamicLockedRealm;

    QHash<QTcpSocket *, ClientSession> m_sessions;
    QHash<QString, QTcpSocket *> m_socketByPlayerGuid;
    QHash<QString, PartyRoom> m_rooms;
};
