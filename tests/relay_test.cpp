#include "relayfilelogger.h"
#include "relayprotocol.h"
#include "relayserver.h"

#include <QFile>
#include <QJsonArray>
#include <QTcpSocket>
#include <QTemporaryDir>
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

    int countOfType(const QString &type) const
    {
        int n = 0;
        for (const QJsonObject &m : messages) {
            if (m.value(QStringLiteral("type")).toString() == type)
                ++n;
        }
        return n;
    }

    bool hasType(const QString &type) const
    {
        return countOfType(type) > 0;
    }
};

} // namespace

class RelayServerTest : public QObject
{
    Q_OBJECT
private slots:
    void strictVersionAuthSingleRealmAndMultiPartyIsolation()
    {
        RelayServer server;
        RelayServerOptions opts{};
        opts.bindAddress = QHostAddress::LocalHost;
        opts.port = 0;
        opts.authToken = QStringLiteral("warstar-secret");
        opts.snapshotThrottleMs = 0; // 即时推便于功能断言

        QString err;
        QVERIFY2(server.start(opts, &err), qPrintable(err));
        const quint16 port = server.serverPort();
        QVERIFY(port > 0);

        // 1. 协议版本不一致（v1 或无版本号）必须拒绝
        {
            TestRelayPeer oldPeer;
            QVERIFY(oldPeer.connectTo(port));
            oldPeer.send(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("hello")},
                {QStringLiteral("version"), 1},
                {QStringLiteral("token"), QStringLiteral("warstar-secret")},
                {QStringLiteral("playerGuid"), QStringLiteral("0011")},
            });
            QTRY_VERIFY(oldPeer.hasType(QStringLiteral("hello_ack")));
            const QJsonObject ack = oldPeer.takeNextOfType(QStringLiteral("hello_ack"));
            QVERIFY(!ack.value(QStringLiteral("ok")).toBool());
            QCOMPARE(ack.value(QStringLiteral("error")).toString(), QStringLiteral("protocol_version_mismatch"));
            QCOMPARE(ack.value(QStringLiteral("serverVersion")).toInt(), RelayProtocol::kProtocolVersion);
            QTRY_COMPARE(server.connectedClientCount(), 0);
        }

        // 2. 错误 Token 必须被拒绝并断开
        {
            TestRelayPeer badPeer;
            QVERIFY(badPeer.connectTo(port));
            badPeer.send(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("hello")},
                {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
                {QStringLiteral("token"), QStringLiteral("wrong-token")},
                {QStringLiteral("playerGuid"), QStringLiteral("0011")},
            });
            QTRY_VERIFY(badPeer.hasType(QStringLiteral("hello_ack")));
            const QJsonObject ack = badPeer.takeNextOfType(QStringLiteral("hello_ack"));
            QVERIFY(!ack.value(QStringLiteral("ok")).toBool());
            QCOMPARE(ack.value(QStringLiteral("error")).toString(), QStringLiteral("invalid_token"));
            QTRY_COMPARE(server.connectedClientCount(), 0);
        }

        // 3. 队伍 A 连入（动态锁定单服为 "forever71139"）
        TestRelayPeer leaderA;
        TestRelayPeer memberA;
        QVERIFY(leaderA.connectTo(port));
        QVERIFY(memberA.connectTo(port));

        const QString roomA = QStringLiteral("0102030405060708090a0b0c0d0e0f10");
        const QString memberAGuid = QStringLiteral("1112131415161718191a1b1c1d1e1f20");

        leaderA.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("token"), QStringLiteral("warstar-secret")},
            {QStringLiteral("realmName"), QStringLiteral("Forever71139")},
            {QStringLiteral("playerGuid"), roomA},
            {QStringLiteral("characterName"), QStringLiteral("LeaderA")},
            {QStringLiteral("role"), QStringLiteral("leader")},
            {QStringLiteral("partyLeaderGuid"), roomA},
        });
        memberA.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("token"), QStringLiteral("warstar-secret")},
            {QStringLiteral("realmName"), QStringLiteral("forever71139")},
            {QStringLiteral("playerGuid"), memberAGuid},
            {QStringLiteral("characterName"), QStringLiteral("MemberA")},
            {QStringLiteral("role"), QStringLiteral("member")},
            {QStringLiteral("partyLeaderGuid"), roomA},
        });
        QTRY_COMPARE(server.connectedClientCount(), 2);
        QTRY_COMPARE(server.activeRoomCount(), 1);
        QCOMPARE(server.lockedRealm(), QStringLiteral("forever71139"));

        // 4. 不同私服的客户端试图共用同一中继 -> 必须拒绝（realm_mismatch）
        {
            TestRelayPeer foreignPeer;
            QVERIFY(foreignPeer.connectTo(port));
            foreignPeer.send(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("hello")},
                {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
                {QStringLiteral("token"), QStringLiteral("warstar-secret")},
                {QStringLiteral("realmName"), QStringLiteral("OtherPrivateServer")},
                {QStringLiteral("playerGuid"), QStringLiteral("99999999999999999999999999999999")},
                {QStringLiteral("characterName"), QStringLiteral("ForeignGuy")},
                {QStringLiteral("role"), QStringLiteral("leader")},
                {QStringLiteral("partyLeaderGuid"), QStringLiteral("99999999999999999999999999999999")},
            });
            QTRY_VERIFY(foreignPeer.hasType(QStringLiteral("hello_ack")));
            const QJsonObject ack = foreignPeer.takeNextOfType(QStringLiteral("hello_ack"));
            QVERIFY(!ack.value(QStringLiteral("ok")).toBool());
            QCOMPARE(ack.value(QStringLiteral("error")).toString(), QStringLiteral("realm_mismatch"));
            QTRY_COMPARE(server.connectedClientCount(), 2);
        }

        // 5. 同服第二支队伍 B 同时连入 -> 形成 2 个物理隔离房间，指令 0 串包
        TestRelayPeer leaderB;
        TestRelayPeer memberB;
        QVERIFY(leaderB.connectTo(port));
        QVERIFY(memberB.connectTo(port));

        const QString roomB = QStringLiteral("a1a2a3a4a5a6a7a8a9aaabacadaeafb0");
        const QString memberBGuid = QStringLiteral("b1b2b3b4b5b6b7b8b9babbbcbdbebfc0");

        leaderB.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("token"), QStringLiteral("warstar-secret")},
            {QStringLiteral("realmName"), QStringLiteral("Forever71139")},
            {QStringLiteral("playerGuid"), roomB},
            {QStringLiteral("characterName"), QStringLiteral("LeaderB")},
            {QStringLiteral("role"), QStringLiteral("leader")},
            {QStringLiteral("partyLeaderGuid"), roomB},
        });
        memberB.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("token"), QStringLiteral("warstar-secret")},
            {QStringLiteral("realmName"), QStringLiteral("Forever71139")},
            {QStringLiteral("playerGuid"), memberBGuid},
            {QStringLiteral("characterName"), QStringLiteral("MemberB")},
            {QStringLiteral("role"), QStringLiteral("member")},
            {QStringLiteral("partyLeaderGuid"), roomB},
        });
        QTRY_COMPARE(server.connectedClientCount(), 4);
        QTRY_COMPARE(server.activeRoomCount(), 2);

        memberA.messages.clear();
        memberB.messages.clear();

        leaderA.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("module_command")},
            {QStringLiteral("module"), QStringLiteral("quest")},
            {QStringLiteral("cmdId"), 101},
            {QStringLiteral("action"), QStringLiteral("accept_quest")},
            {QStringLiteral("payload"), QJsonObject{{QStringLiteral("questId"), 928}}},
        });
        QTRY_VERIFY(memberA.hasType(QStringLiteral("module_command")));
        QTest::qWait(80);
        QVERIFY2(!memberB.hasType(QStringLiteral("module_command")), "队伍 A 指令绝不可串包到队伍 B");
    }

    void moduleSlotIsolationLeaderPermissionAndBidirectionalRequest()
    {
        RelayServer server;
        RelayServerOptions opts{};
        opts.bindAddress = QHostAddress::LocalHost;
        opts.port = 0;
        opts.snapshotThrottleMs = 0;

        QVERIFY(server.start(opts));
        const quint16 port = server.serverPort();

        TestRelayPeer leader;
        TestRelayPeer member;
        QVERIFY(leader.connectTo(port));
        QVERIFY(member.connectTo(port));

        const QString roomGuid = QStringLiteral("0102030405060708090a0b0c0d0e0f10");
        const QString memberGuid = QStringLiteral("1112131415161718191a1b1c1d1e1f20");

        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("playerGuid"), roomGuid},
            {QStringLiteral("characterName"), QStringLiteral("Lead")},
            {QStringLiteral("role"), QStringLiteral("leader")},
            {QStringLiteral("partyLeaderGuid"), roomGuid},
        });
        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("playerGuid"), memberGuid},
            {QStringLiteral("characterName"), QStringLiteral("Mem")},
            {QStringLiteral("role"), QStringLiteral("member")},
            {QStringLiteral("partyLeaderGuid"), roomGuid},
        });
        QTRY_COMPARE(server.activeRoomCount(), 1);
        QTRY_VERIFY(member.hasType(QStringLiteral("room_snapshot")));
        leader.messages.clear();
        member.messages.clear();

        // 1. 非队长严禁发送 module_command 与 request_decision
        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("module_command")},
            {QStringLiteral("module"), QStringLiteral("grind")},
            {QStringLiteral("cmdId"), 1},
            {QStringLiteral("action"), QStringLiteral("town_errands_begin")},
        });
        QTRY_VERIFY(member.hasType(QStringLiteral("error")));
        QCOMPARE(member.takeNextOfType(QStringLiteral("error")).value(QStringLiteral("error")).toString(),
                 QStringLiteral("leader_only_command"));
        QVERIFY(!leader.hasType(QStringLiteral("module_command")));

        // 2. 队长同时下发 quest 与 grind 两个模块指令 -> 分槽共存互不覆盖
        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("module_command")},
            {QStringLiteral("module"), QStringLiteral("quest")},
            {QStringLiteral("cmdId"), 10},
            {QStringLiteral("action"), QStringLiteral("accept_quest")},
        });
        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("module_command")},
            {QStringLiteral("module"), QStringLiteral("grind")},
            {QStringLiteral("cmdId"), 20},
            {QStringLiteral("action"), QStringLiteral("town_errands_begin")},
        });
        QTRY_COMPARE(member.countOfType(QStringLiteral("module_command")), 2);

        // 触发一次快照校验 activeCommands 同时包含 quest 与 grind
        member.messages.clear();
        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("state_update")},
            {QStringLiteral("state"), QJsonObject{{QStringLiteral("core"), QJsonObject{{QStringLiteral("mapId"), 0}}}}},
        });
        QTRY_VERIFY(member.hasType(QStringLiteral("room_snapshot")));
        const QJsonObject snap = member.takeNextOfType(QStringLiteral("room_snapshot"));
        const QJsonObject activeCmds = snap.value(QStringLiteral("activeCommands")).toObject();
        QVERIFY(activeCmds.contains(QStringLiteral("quest")));
        QVERIFY(activeCmds.contains(QStringLiteral("grind")));

        // 3. 队员发起 member_request -> 队长收到并回复 request_decision
        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("member_request")},
            {QStringLiteral("reqId"), QStringLiteral("req-druid-10")},
            {QStringLiteral("module"), QStringLiteral("quest")},
            {QStringLiteral("requestType"), QStringLiteral("party_assist_quest")},
            {QStringLiteral("payload"), QJsonObject{{QStringLiteral("questId"), 6001}}},
        });
        QTRY_VERIFY(leader.hasType(QStringLiteral("member_request")));
        const QJsonObject req = leader.takeNextOfType(QStringLiteral("member_request"));
        QCOMPARE(req.value(QStringLiteral("reqId")).toString(), QStringLiteral("req-druid-10"));
        QCOMPARE(req.value(QStringLiteral("requesterGuid")).toString(), memberGuid);

        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("request_decision")},
            {QStringLiteral("reqId"), QStringLiteral("req-druid-10")},
            {QStringLiteral("module"), QStringLiteral("quest")},
            {QStringLiteral("decision"), QStringLiteral("approved")},
            {QStringLiteral("detail"), QStringLiteral("全队前往支援")},
        });
        QTRY_VERIFY(member.hasType(QStringLiteral("request_decision")));
        const QJsonObject dec = member.takeNextOfType(QStringLiteral("request_decision"));
        QCOMPARE(dec.value(QStringLiteral("decision")).toString(), QStringLiteral("approved"));

        // 4. 队员下线 -> 其遗留的 activeRequest 自动清理
        leader.messages.clear();
        member.socket.disconnectFromHost();
        QTRY_VERIFY(leader.hasType(QStringLiteral("room_snapshot")));
        const QJsonObject afterDrop = leader.takeNextOfType(QStringLiteral("room_snapshot"));
        QCOMPARE(afterDrop.value(QStringLiteral("activeRequests")).toArray().size(), 0);
    }

    void snapshotThrottlingPreventsBroadcastStorm()
    {
        RelayServer server;
        RelayServerOptions opts{};
        opts.bindAddress = QHostAddress::LocalHost;
        opts.port = 0;
        opts.snapshotThrottleMs = 200;

        QVERIFY(server.start(opts));
        const quint16 port = server.serverPort();

        TestRelayPeer leader;
        TestRelayPeer member;
        QVERIFY(leader.connectTo(port));
        QVERIFY(member.connectTo(port));

        const QString roomGuid = QStringLiteral("0102030405060708090a0b0c0d0e0f10");
        leader.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("playerGuid"), roomGuid},
            {QStringLiteral("role"), QStringLiteral("leader")},
            {QStringLiteral("partyLeaderGuid"), roomGuid},
        });
        member.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("hello")},
            {QStringLiteral("version"), RelayProtocol::kProtocolVersion},
            {QStringLiteral("playerGuid"), QStringLiteral("1112131415161718191a1b1c1d1e1f20")},
            {QStringLiteral("role"), QStringLiteral("member")},
            {QStringLiteral("partyLeaderGuid"), roomGuid},
        });
        QTRY_VERIFY(member.hasType(QStringLiteral("room_snapshot")));
        QTest::qWait(250);
        member.messages.clear();

        // 连续爆发 10 次 state_update，节流应合批为 1~2 次 room_snapshot，而不是 10 次
        for (int i = 0; i < 10; ++i) {
            leader.send(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("state_update")},
                {QStringLiteral("state"), QJsonObject{{QStringLiteral("core"), QJsonObject{{QStringLiteral("x"), i * 1.0}}}}},
            });
        }
        QTest::qWait(320);
        const int snapCount = member.countOfType(QStringLiteral("room_snapshot"));
        QVERIFY2(snapCount >= 1 && snapCount <= 2,
                 qPrintable(QStringLiteral("Expected coalesced 1..2 snapshots, got %1").arg(snapCount)));
    }

    void fileLoggerWritesDailyLogFile()
    {
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());

        RelayFileLogger logger(tmpDir.path(), 7, /*echoConsole=*/false);
        QString err;
        QVERIFY2(logger.open(&err), qPrintable(err));
        logger.write(QStringLiteral("INFO"), QStringLiteral("relay v2 test line"));
        logger.close();

        QFile f(logger.currentLogFilePath());
        QVERIFY(f.exists());
        QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString content = QString::fromUtf8(f.readAll());
        QVERIFY(content.contains(QStringLiteral("[INFO] relay v2 test line")));
    }
};

QTEST_MAIN(RelayServerTest)
#include "relay_test.moc"
