#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <QJsonObject>
#include <QByteArray>

namespace Protocol {

constexpr int version = 2; // protocol version
constexpr quint32 maxHeaderSize = 16384; // 16 KiB header size (limitting attacks where they pass large headers - prevents excessive memory usage)
constexpr quint16 defaultPort = 45454; // Port number for both the sender and receiver

// helps in keeping a structure of how long a process lasts (prevents slow loris attack)
struct Timeouts {
    int helloMs = 10000; // 10 seconds to wait for the "hello" back message from SendSession (encodeFrame())
    int firstPairMessageMs = 60000; // 60 seconds to wait for enterring the PIN
    int pairMessageMs = 5000; // 5 seconds to wait for the reply from per trip in the 20 round trip game
    int pairTotalMs = 30000; // 30 seconds for the entire 20 round trip game to be completed
    int idleMs = 30000; // 30 seconds of idle activity gives up the session
    int pinLifetimeMs = 120000; // life time of the PIN displayed on the new device
};

enum class decodeStatus {Ok, NeedMoreData, Invalid};
// Ok -> header filling operation done and those filled bytes are removed from the buffer
// NeedMoreData -> header filling operation incomplete and need more data
// Invalid -> invalid header formed; should follow disconnect operation

// JSON -> bytes by the SendSession
QByteArray encodeFrame(const QJsonObject &header); // builds the byte array for the prefix and the JSON header

// bytes -> JSON by the ReceiveSession
decodeStatus tryDecodeFrame(QByteArray &buffer, QJsonObject &header);
}

#endif // PROTOCOL_H
