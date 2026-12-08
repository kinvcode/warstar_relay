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
    int handshakeTimeoutSec = 10;
    int idleTimeoutSec = 25;
};

// Warstar 跨公网组队协同轻量中继服务端（纯 Qt6 Core + Network，无数据库/任务库耦合）
// 职责：
// 1. Token 鉴权 + 握手/心跳超时清理
// 2. 按客户端上报的游戏内 partyLeaderGuid 自动分房与动态迁房
// 3. 缓存同房成员最新任务/背包/位置快照并广播 room_snapshot
// 4. 低延迟转发队长协同指令 leader_command 与队员回执 member_ack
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

        QString playerGuid;
        QString characterName;
        QString role;            // "leader" | "member"
        QString partyLeaderGuid; // 当前所在小队房间 ID（规范化小写十六进制）
        QJsonObject state;       // 客户端最新上报的轻量快照
    };

    struct PartyRoom
    {
        QString roomId; // partyLeaderGuid
        QSet<QTcpSocket *> members;
        QJsonObject activeCommand;
    };

    void onNewConnection();
    void onSocketReadyRead(QTcpSocket *socket);
    void onSocketDisconnected(QTcpSocket *socket);
    void onSweepTimeouts();

    void handleMessage(ClientSession &session, const QJsonObject &msg);
    void handleHello(ClientSession &session, const QJsonObject &msg);
    void handleStateUpdate(ClientSession &session, const QJsonObject &msg);
    void handleLeaderCommand(ClientSession &session, const QJsonObject &msg);
    void handleMemberAck(ClientSession &session, const QJsonObject &msg);

    void moveSessionToRoom(ClientSession &session, const QString &newRoomId, bool broadcastNewRoom);
    void leaveCurrentRoom(ClientSession &session, bool broadcastOldRoom);
    void broadcastRoomSnapshot(const QString &roomId);
    void sendJson(QTcpSocket *socket, const QJsonObject &obj);
    void closeAndRemoveSession(QTcpSocket *socket, const QString &reason);

    static QString normalizeGuidKey(const QString &raw);
    static qint64 nowMs();

    QTcpServer m_server;
    QTimer m_sweepTimer;
    RelayServerOptions m_options;

    QHash<QTcpSocket *, ClientSession> m_sessions;
    QHash<QString, QTcpSocket *> m_socketByPlayerGuid;
    QHash<QString, PartyRoom> m_rooms;
};
