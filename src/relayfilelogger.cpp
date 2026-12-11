#include "relayfilelogger.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>

RelayFileLogger::RelayFileLogger(const QString &logDir, int retentionDays, bool echoConsole)
    : m_logDir(logDir.trimmed().isEmpty() ? QStringLiteral("logs") : logDir.trimmed())
    , m_retentionDays(qMax(1, retentionDays))
    , m_echoConsole(echoConsole)
{
}

RelayFileLogger::~RelayFileLogger()
{
    close();
}

bool RelayFileLogger::open(QString *errorMessage)
{
    return ensureDailyFile(QDate::currentDate(), errorMessage);
}

void RelayFileLogger::close()
{
    if (m_file.isOpen()) {
        m_file.flush();
        m_file.close();
    }
    m_currentDate = QDate();
}

bool RelayFileLogger::ensureDailyFile(const QDate &today, QString *errorMessage)
{
    if (m_file.isOpen() && m_currentDate == today)
        return true;

    close();

    QDir dir(m_logDir);
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Failed to create log directory: %1").arg(m_logDir);
        return false;
    }

    const QString fileName = QStringLiteral("warstar_relay_%1.log")
        .arg(today.toString(QStringLiteral("yyyy-MM-dd")));
    m_currentFilePath = dir.filePath(fileName);
    m_file.setFileName(m_currentFilePath);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Failed to open log file %1: %2")
                .arg(m_currentFilePath, m_file.errorString());
        return false;
    }

    m_currentDate = today;
    pruneOldLogs(today);
    return true;
}

void RelayFileLogger::pruneOldLogs(const QDate &today)
{
    QDir dir(m_logDir);
    const QFileInfoList entries = dir.entryInfoList(
        QStringList{QStringLiteral("warstar_relay_*.log")},
        QDir::Files | QDir::NoSymLinks);
    for (const QFileInfo &fi : entries) {
        const QString base = fi.completeBaseName(); // warstar_relay_yyyy-MM-dd
        const QString dateStr = base.mid(QStringLiteral("warstar_relay_").size());
        const QDate fileDate = QDate::fromString(dateStr, QStringLiteral("yyyy-MM-dd"));
        if (fileDate.isValid() && fileDate.daysTo(today) > m_retentionDays) {
            QFile::remove(fi.absoluteFilePath());
        }
    }
}

void RelayFileLogger::write(const QString &level, const QString &message)
{
    const QDateTime now = QDateTime::currentDateTime();
    const QString line = QStringLiteral("[%1] [%2] %3\n")
        .arg(now.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")), level, message);

    if (m_echoConsole) {
        QTextStream out(level == QStringLiteral("ERROR") ? stderr : stdout);
        out << line;
        out.flush();
    }

    if (ensureDailyFile(now.date())) {
        m_file.write(line.toUtf8());
        m_file.flush();
    }
}
