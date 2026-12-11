#pragma once

#include <QDate>
#include <QFile>
#include <QString>

// 轻量级按天滚动文件日志器（纯 Qt6::Core，原生支持 Windows 与 Ubuntu 22.04+）
class RelayFileLogger
{
public:
    explicit RelayFileLogger(const QString &logDir = QStringLiteral("logs"),
                             int retentionDays = 7,
                             bool echoConsole = true);
    ~RelayFileLogger();

    bool open(QString *errorMessage = nullptr);
    void close();

    void write(const QString &level, const QString &message);

    QString logDir() const { return m_logDir; }
    QString currentLogFilePath() const { return m_currentFilePath; }
    bool isOpen() const { return m_file.isOpen(); }

private:
    bool ensureDailyFile(const QDate &today, QString *errorMessage = nullptr);
    void pruneOldLogs(const QDate &today);

    QString m_logDir;
    int m_retentionDays = 7;
    bool m_echoConsole = true;
    QDate m_currentDate;
    QString m_currentFilePath;
    QFile m_file;
};
