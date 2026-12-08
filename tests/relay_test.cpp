#include "relayprotocol.h"
#include "relayserver.h"

#include <QJsonArray>
#include <QTcpSocket>
#include <QtTest>

namespace {

class TestRelayPeer : public QObject
{
    Q_OBJECT
public:
    QTcpSocket socket;
    QByteArray recvBuf;
    QVector<QJsonObject> messages;

    TestRelayPeer()
    {
        connect(&socket, &QTcpSocket::readyRead, this, [this]() {
            recvBuf.append(socket.readAll());
            QJsonObject obj;
            QString err;
            while (RelayProtocol::tryDecodeFrame(recvBuf, obj, &err)) {
                messages.append(obj);
            }
        });
    }

    bool connectTo(quint16 port)
    {
        socket.connectToHost(QHostAddress::LocalHost, port);
        return socket.waitForConnected(2000);
    }

    void send(const QJsonObject &obj)
    {
        socket.write(RelayProtocol::encodeFrame(obj));
        socket.flush();
    }

    QJsonObject takeNextOfType(const QString &type)
    {
        for (int i = 0; i < messages.size(); ++i) {
            if (messages[i].value(QStringLiteral("type")).toString() == type) {
                QJsonObject found = messages[i];
                messages.removeAt(i);
                return found;
            }
        }
        return {};
    }

    bool hasType(const QString &type) const
    {
        for (const QJsonObject &m : messages) {
            if (m.value(QStringLiteral("type")).toString() == type)
                return true;
        }
        return false;
    }
};

} // namespace

class RelayServerTest : public QObject
{
    Q_OBJECT
private slots:
    void authAutoRoomGroupingCommandForwardingAndMigration()
    {
        RelayServer server;
        RelayServerOptions opts{};
        opts.bindAddress = QHostAddress::LocalHost;
        opts.port = 0; // 由操作系统自动分配空闲端口
        opts.authToken = QStringLiteral("warstar-secret");

        QString err;
        QVERIFY2(server.start(opts, &err), qPrintable(err));
        const quint16 port = server.serverPort();
        QVERIFY(port > 0);

        // 1. 错误 Token 必须被拒绝并断开
        {
            TestRelayPeer badPeer;
            QVERIFY(badPeer.connectTo(port));
            badPeer.send(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("hello")},
                {QStringLiteral("token"), QStringLiteral("wrong-token")},
                {QStringLiteral("playerGuid"), QStringLiteral("0011")},
            });
            QTRY_VERIFY(badPeer.hasType(QStringLiteral("hello_ack")));
            const QJsonObject ack = badPeer.takeNextOfType(QStringLiteral("hello_ack"));
            QVERIFY(!ack.value(QStringLiteral("ok")).toBool());
            QTRY_COMPARE(server.connectedClientCount(), 0);
        }

        // 2. 队长与队员上报相同 partyLeaderGuid -> 自动归入同一小队房间并互推 room_snapshot
        TestRelayPeer leader;
        TestRelayPeer member;
        QVERIFY(leader.connectTo(port));
        QVERIFY(member.connectTo(port));

        const QString roomGuid = QStringLiteral("0102030405060708090a0b0c0d0e0f10");
        const QString memberGuid = QStringLiteral("1112131415161718191a1b1c1d1e1f20");

        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("token"), QStringLiteral("warstar-secret")},
            {QStringLiteral("playerGuid"), roomGuid},
            {QStringLiteral("characterName"), QStringLiteral("LeaderElf")},
            {QStringLiteral("role"), QStringLiteral("leader")},
            {QStringLiteral("partyLeaderGuid"), roomGuid},
            {QStringLiteral("state"), QJsonObject{{QStringLiteral("level"), 5}}},
        });
        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("token"), QStringLiteral("warstar-secret")},
            {QStringLiteral("playerGuid"), memberGuid},
            {QStringLiteral("characterName"), QStringLiteral("MemberHunt")},
            {QStringLiteral("role"), QStringLiteral("member")},
            {QStringLiteral("partyLeaderGuid"), roomGuid},
            {QStringLiteral("state"), QJsonObject{{QStringLiteral("level"), 5}}},
        });

        QTRY_COMPARE(server.connectedClientCount(), 2);
        QTRY_COMPARE(server.activeRoomCount(), 1);
        QTRY_VERIFY(leader.hasType(QStringLiteral("room_snapshot")));
        QTRY_VERIFY(member.hasType(QStringLiteral("room_snapshot")));

        QJsonObject lastSnap;
        while (leader.hasType(QStringLiteral("room_snapshot")))
            lastSnap = leader.takeNextOfType(QStringLiteral("room_snapshot"));
        QCOMPARE(lastSnap.value(QStringLiteral("members")).toArray().size(), 2);

        // 3. 队长发送协同接任务指令 leader_command -> 队员实时收到，队员回执 member_ack -> 队长实时收到
        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("leader_command")},
            {QStringLiteral("cmdId"), 7},
            {QStringLiteral("action"), QStringLiteral("accept_quest")},
            {QStringLiteral("questId"), 928},
            {QStringLiteral("npcEntry"), 2079},
        });
        QTRY_VERIFY(member.hasType(QStringLiteral("leader_command")));
        const QJsonObject cmd = member.takeNextOfType(QStringLiteral("leader_command"));
        QCOMPARE(cmd.value(QStringLiteral("cmdId")).toInt(), 7);
        QCOMPARE(cmd.value(QStringLiteral("questId")).toInt(), 928);

        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("member_ack")},
            {QStringLiteral("cmdId"), 7},
            {QStringLiteral("questId"), 928},
            {QStringLiteral("status"), QStringLiteral("done")},
            {QStringLiteral("reason"), QStringLiteral("已接取")},
        });
        QTRY_VERIFY(leader.hasType(QStringLiteral("member_ack")));
        const QJsonObject mAck = leader.takeNextOfType(QStringLiteral("member_ack"));
        QCOMPARE(mAck.value(QStringLiteral("status")).toString(), QStringLiteral("done"));
        QCOMPARE(mAck.value(QStringLiteral("playerGuid")).toString(), memberGuid);

        // 4. 队员退队（partyLeaderGuid 置空）-> 自动迁出原房间，原房间人数变回 1
        member.messages.clear();
        leader.messages.clear();
        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("state_update")},
            {QStringLiteral("partyLeaderGuid"), QString()},
        });
        QTRY_VERIFY(leader.hasType(QStringLiteral("room_snapshot")));
        const QJsonObject afterLeave = leader.takeNextOfType(QStringLiteral("room_snapshot"));
        QCOMPARE(afterLeave.value(QStringLiteral("members")).toArray().size(), 1);
    }
};

QTEST_MAIN(RelayServerTest)
#include "relay_test.moc"
