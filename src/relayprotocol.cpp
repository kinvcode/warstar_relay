#include "relayprotocol.h"

#include <QJsonDocument>
#include <QJsonParseError>
#include <QtEndian>
#include <cstring>

namespace RelayProtocol {

bool isValidModuleName(const QString &module, bool allowWildcard)
{
    const QString m = module.trimmed().toLower();
    if (allowWildcard && m == QLatin1String(kModuleAll))
        return true;
    return m == QLatin1String(kModuleCore)
        || m == QLatin1String(kModuleQuest)
        || m == QLatin1String(kModuleGrind)
        || m == QLatin1String(kModuleDungeon)
        || m == QLatin1String(kModuleRaid);
}

QString normalizeKey(const QString &raw)
{
    return raw.trimmed().toLower();
}

QByteArray encodeFrame(const QJsonObject &obj)
{
    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    const quint32 len = static_cast<quint32>(payload.size());
    quint32 beLen = qToBigEndian<quint32>(len);

    QByteArray frame;
    frame.resize(static_cast<int>(sizeof(beLen)) + payload.size());
    std::memcpy(frame.data(), &beLen, sizeof(beLen));
    if (!payload.isEmpty())
        std::memcpy(frame.data() + sizeof(beLen), payload.constData(), static_cast<size_t>(payload.size()));
    return frame;
}

bool tryDecodeFrame(QByteArray &inOutBuffer, QJsonObject &outObj, QString *outFatalError)
{
    if (outFatalError)
        outFatalError->clear();

    if (static_cast<size_t>(inOutBuffer.size()) < sizeof(quint32))
        return false;

    quint32 beLen = 0;
    std::memcpy(&beLen, inOutBuffer.constData(), sizeof(beLen));
    const quint32 payloadLen = qFromBigEndian<quint32>(beLen);

    if (payloadLen == 0 || payloadLen > kMaxFrameBytes) {
        if (outFatalError) {
            *outFatalError = QStringLiteral("Invalid frame length: %1 bytes").arg(payloadLen);
        }
        return false;
    }

    const qsizetype totalNeeded = static_cast<qsizetype>(sizeof(quint32)) + static_cast<qsizetype>(payloadLen);
    if (inOutBuffer.size() < totalNeeded)
        return false;

    const QByteArray payload = inOutBuffer.mid(static_cast<qsizetype>(sizeof(quint32)),
                                               static_cast<qsizetype>(payloadLen));
    inOutBuffer.remove(0, totalNeeded);

    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        if (outFatalError) {
            *outFatalError = QStringLiteral("Malformed JSON payload: %1").arg(parseErr.errorString());
        }
        return false;
    }

    outObj = doc.object();
    return true;
}

} // namespace RelayProtocol
