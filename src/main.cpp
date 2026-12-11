#include "relayfilelogger.h"
#include "relayprotocol.h"
#include "relayserver.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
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
    QCoreApplication::setApplicationVersion(QStringLiteral("2.0.0"));

    std::signal(SIGINT, handlePosixSignal);
    std::signal(SIGTERM, handlePosixSignal);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Warstar Cross-Internet Party Sync Relay Server v2 (Qt6 / Ubuntu 22.04+)"));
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
        QStringLiteral("Shared authentication token (optional; or WARSTAR_RELAY_TOKEN env var)."),
        QStringLiteral("token"));
    QCommandLineOption realmOpt(
        {QStringLiteral("r"), QStringLiteral("realm")},
        QStringLiteral("Single game realm lock (optional; if omitted, locks to first client's realm; or WARSTAR_RELAY_REALM env var)."),
        QStringLiteral("realm"));
    QCommandLineOption timeoutOpt(
        QStringLiteral("idle-timeout"),
        QStringLiteral("Client idle heartbeat timeout in seconds (default: 25)."),
        QStringLiteral("seconds"),
        QStringLiteral("25"));
    QCommandLineOption throttleOpt(
        QStringLiteral("snapshot-throttle-ms"),
        QStringLiteral("Per-room snapshot coalescing interval in ms (default: 250)."),
        QStringLiteral("ms"),
        QStringLiteral("250"));
    QCommandLineOption logDirOpt(
        QStringLiteral("log-dir"),
        QStringLiteral("Directory for daily .log files (default: ./logs; or WARSTAR_RELAY_LOG_DIR env var)."),
        QStringLiteral("dir"));
    QCommandLineOption logDaysOpt(
        QStringLiteral("log-retention-days"),
        QStringLiteral("Days to retain daily log files (default: 7)."),
        QStringLiteral("days"),
        QStringLiteral("7"));

    parser.addOption(bindOpt);
    parser.addOption(portOpt);
    parser.addOption(tokenOpt);
    parser.addOption(realmOpt);
    parser.addOption(timeoutOpt);
    parser.addOption(throttleOpt);
    parser.addOption(logDirOpt);
    parser.addOption(logDaysOpt);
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
    opts.allowedRealm = parser.isSet(realmOpt)
        ? parser.value(realmOpt)
        : qEnvironmentVariable("WARSTAR_RELAY_REALM");
    opts.idleTimeoutSec = qMax(5, parser.value(timeoutOpt).toInt());
    opts.snapshotThrottleMs = qBound(0, parser.value(throttleOpt).toInt(), 5000);

    const QString envLogDir = qEnvironmentVariable("WARSTAR_RELAY_LOG_DIR");
    const QString defaultLogDir = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("logs"));
    const QString logDir = parser.isSet(logDirOpt)
        ? parser.value(logDirOpt)
        : (!envLogDir.isEmpty() ? envLogDir : defaultLogDir);
    const int logRetentionDays = qMax(1, parser.value(logDaysOpt).toInt());

    RelayFileLogger logger(logDir, logRetentionDays, /*echoConsole=*/true);
    QString logErr;
    if (!logger.open(&logErr)) {
        QTextStream(stderr) << "Warning: failed to open relay log file: " << logErr << Qt::endl;
    } else {
        logger.write(QStringLiteral("INFO"),
                     QStringLiteral("Log file initialized: %1 (retention=%2d)")
                         .arg(logger.currentLogFilePath())
                         .arg(logRetentionDays));
    }

    RelayServer server;
    QObject::connect(&server, &RelayServer::serverLog, &app, [&logger](const QString &level, const QString &msg) {
        logger.write(level, msg);
    });

    QString err;
    if (!server.start(opts, &err))
        return 2;

    QTimer sigPoll;
    sigPoll.setInterval(250);
    QObject::connect(&sigPoll, &QTimer::timeout, &app, [&]() {
        if (g_quitRequested != 0) {
            logger.write(QStringLiteral("INFO"), QStringLiteral("Received shutdown signal; stopping relay server"));
            server.stop();
            QCoreApplication::quit();
        }
    });
    sigPoll.start();

    return app.exec();
}
