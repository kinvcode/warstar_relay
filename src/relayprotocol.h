#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

namespace RelayProtocol {

constexpr int kProtocolVersion = 1;
constexpr quint16 kDefaultPort = 19780;
constexpr quint32 kMaxFrameBytes = 1024u * 1024u; // 1 MiB 单帧上限，防异常扫描包撑爆内存

// 将 JSON 对象编码为 [4 字节大端长度 + UTF-8 Compact JSON] 帧
QByteArray encodeFrame(const QJsonObject &obj);

// 从接收缓冲区尝试解码一帧：
// - 成功解码一帧：消费 buffer 对应字节，写入 outObj，返回 true
// - 数据尚不完整：不消费 buffer，outFatalError 为空，返回 false
// - 帧长度越界或 JSON 非法：写入 outFatalError，返回 false（调用方应立即断开连接）
bool tryDecodeFrame(QByteArray &inOutBuffer, QJsonObject &outObj, QString *outFatalError = nullptr);

} // namespace RelayProtocol
