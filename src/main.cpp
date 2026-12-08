#include "relayprotocol.h"
#include "relayserver.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QHostAddress>
#include <QTextStream>
#include <QTimer>

#include <csignal>

namespace {
volatile std::sig_atomic_t g_quitRequested = 0;

void handlePosixSignal(int)
{
    g_quitRequested = 1;
}
} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("warstar_relay"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    std::signal(SIGINT, handlePosixSignal);
    std::signal(SIGTERM, handlePosixSignal);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Warstar Cross-Internet Party Sync Relay Server (Qt6 / Ubuntu 22.04+)"));
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption bindOpt(
        {QStringLiteral("b"), QStringLiteral("bind")},
        QStringLiteral("Bind IP address (default: 0.0.0.0)."),
        QStringLiteral("ip"),
        QStringLiteral("0.0.0.0"));
    QCommandLineOption portOpt(
        {QStringLiteral("p"), QStringLiteral("port")},
        QStringLiteral("Listen TCP port (default: 19780)."),
        QStringLiteral("port"),
        QString::number(RelayProtocol::kDefaultPort));
    QCommandLineOption tokenOpt(
        {QStringLiteral("t"), QStringLiteral("token")},
        QStringLiteral("Shared authentication token (optional; can also use WARSTAR_RELAY_TOKEN env var)."),
        QStringLiteral("token"));
    QCommandLineOption timeoutOpt(
        QStringLiteral("idle-timeout"),
        QStringLiteral("Client idle heartbeat timeout in seconds (default: 25)."),
        QStringLiteral("seconds"),
        QStringLiteral("25"));

    parser.addOption(bindOpt);
    parser.addOption(portOpt);
    parser.addOption(tokenOpt);
    parser.addOption(timeoutOpt);
    parser.process(app);

    RelayServerOptions opts{};
    if (!opts.bindAddress.setAddress(parser.value(bindOpt))) {
        QTextStream(stderr) << "Invalid bind IP address: " << parser.value(bindOpt) << Qt::endl;
        return 1;
    }

    bool portOk = false;
    const uint rawPort = parser.value(portOpt).toUInt(&portOk);
    if (!portOk || rawPort == 0 || rawPort > 65535u) {
        QTextStream(stderr) << "Invalid TCP port: " << parser.value(portOpt) << Qt::endl;
        return 1;
    }
    opts.port = static_cast<quint16>(rawPort);

    opts.authToken = parser.isSet(tokenOpt)
        ? parser.value(tokenOpt)
        : qEnvironmentVariable("WARSTAR_RELAY_TOKEN");
    opts.idleTimeoutSec = qMax(5, parser.value(timeoutOpt).toInt());

    RelayServer server;
    QObject::connect(&server, &RelayServer::serverLog, &app, [](const QString &level, const QString &msg) {
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
        QTextStream out(level == QStringLiteral("ERROR") ? stderr : stdout);
        out << "[" << ts << "] [" << level << "] " << msg << Qt::endl;
    });

    QString err;
    if (!server.start(opts, &err))
        return 2;

    QTimer sigPoll;
    sigPoll.setInterval(250);
    QObject::connect(&sigPoll, &QTimer::timeout, &app, [&]() {
        if (g_quitRequested != 0) {
            server.stop();
            QCoreApplication::quit();
        }
    });
    sigPoll.start();

    return app.exec();
}
