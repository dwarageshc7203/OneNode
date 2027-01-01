#include "pairingengine.h"
#include "protocol.h"

#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QRegularExpression>

// this facilitates the 20 rounds pairing game

namespace { // limits randomBytes() and isHex() to this file

QByteArray randomBytes (int n) // creates ByteArray of n random bytes
{
    QByteArray bytes(n, '\0');
    QRandomGenerator :: system() -> fillRange(reinterpret_cast<quint32 *>(bytes.data()), n / 4); // 32 bits = 4 bytes; n/4 to help decide how many 32 bit values needed
    return bytes;

    // used for the 20 rounds pairing game
}

bool isHex (const QString &text, int length)
{
    static const QRegularExpression hex("^[0-9a-f]+$");
    return text.size() == length && hex.match(text).hasMatch();
}

}

// constructor
PairingEngine :: PairingEngine (Role role, int pin, const QByteArray &senderFingerprint, const QByteArray &receiverFingerprint, std::function<QByteArray(int)> nonceSource)
    : role(role), pin(pin), fpSender(senderFingerprint), fpReceiver(receiverFingerprint), nonceSource(std :: move(nonceSource))
{
    // a pin outside 0 - 999999 or a fingerprint that is not 32 bytes can not work
    if (pin < 0 || pin > maxPin || fpSender.size() != 32 || fpReceiver.size() != 32) {
        failed = true;
    }
}

// the order of action according to the role with index
PairingEngine :: Step PairingEngine :: current() const
{
    static const Step senderOrder[4]   = { Step :: Commit, Step :: OtherCommit, Step :: Open, Step :: OtherOpen };
    static const Step receiverOrder[4] = { Step :: OtherCommit, Step :: Commit, Step :: OtherOpen, Step :: Open };
    return (role == Role :: Sender ? senderOrder : receiverOrder)[index];
}

// tells what the engine should do next
PairingEngine :: Action PairingEngine :: action() const
{
    if (failed) {
        return Action :: Failed;
    }
    if (round >= rounds) {
        return Action :: Done;
    }
    switch (current()) {
    case Step :: Commit:
        return Action :: SendCommit;
    case Step :: OtherCommit:
        return Action :: ExpectCommit;
    case Step :: Open:
        return Action :: SendOpen;
    case Step :: OtherOpen:
        return Action :: ExpectOpen;
    }
    return Action :: Failed;
}

// calculates the PIN bit for the current round
int PairingEngine :: myBit() const
{
    return (pin >> (rounds - 1 - round)) & 1;
}

// adding the protocol label, device role, fingerprints, round number, nonce and the bit to be hashed collectively
QByteArray PairingEngine :: commitFor (bool fromSender, const QByteArray &nonce, int bit) const
{
    QCryptographicHash hash(QCryptographicHash :: Sha256);
    hash.addData(QByteArrayView("OneNode-v2"));
    hash.addData(QByteArrayView(fromSender ? "S" : "R", 1));
    hash.addData(fpSender);
    hash.addData(fpReceiver);
    const char roundByte = static_cast<char>(round);
    hash.addData(QByteArrayView(&roundByte, 1));
    hash.addData(nonce);
    const char bitByte = static_cast<char>(bit);
    hash.addData(QByteArrayView(&bitByte, 1));
    return hash.result();
}

bool PairingEngine :: fail()
{
    failed = true;
    return false;
}

// if all 4 steps of the round are done, move to the next round
void PairingEngine :: advance()
{
    if (++index == 4) {
        index = 0;
        ++round;
    }
}

// builds the JSON message for each step of the 20 rounds pairing game
QJsonObject PairingEngine :: makeMessage()
{
    QJsonObject message;
    if (failed || round >= rounds) {
        return message;
    }

    message["v"] = Protocol :: version;
    message["round"] = round;

    const Step step = current(); // checking the current step with the the index
    if (step == Step :: Commit) {
        myNonce = nonceSource ? nonceSource(round) : randomBytes(16); // injecting myNonce with 16 random bytes
        // nonceSource here is used for the testing environment. Else [myNonce = randomeBytes(16);] is a correct code too
        message["type"] = "pair_commit";
        message["commit"] = QString :: fromLatin1(commitFor(role == Role :: Sender, myNonce, myBit()).toHex());
        advance();
    } else if (step == Step :: Open) {
        message["type"] = "pair_open";
        message["nonce"] = QString :: fromLatin1(myNonce.toHex());
        advance();
    } else {
        return QJsonObject(); // for other stages of the round
    }

    return message;
}

// accpeting and advancing the pairing rounds
bool PairingEngine :: accept (const QJsonObject &message)
{
    if (failed || round >= rounds) {
        return false;
    }
    if (message.value("v").toInt(-1) != Protocol :: version) {
        return fail();
    }
    if (message.value("round").toInt(-1) != round || !message.value("round").isDouble()) {
        return fail();
    }

    const Step step = current();
    if (step == Step :: OtherCommit) { // handles the other device's commit
        const QString text = message.value("commit").toString(); // extract the hash of the other device (hashes are hexadecimal btw)
        if (message.value("type").toString() != "pair_commit" || !isHex(text, 64)) { // validating the hash
            return fail();
        }
        otherCommit = QByteArray :: fromHex(text.toLatin1()); // just converting hash (hex) -> bytes (not dehashing or anything)
        advance();
        return true;
    }

    if (step == Step :: OtherOpen) { // handles the other device's nonce reveal
        const QString text = message.value("nonce").toString(); // extracting the nonce
        if (message.value("type").toString() != "pair_open" || !isHex(text, 32)) {
            return fail();
        }
        const QByteArray nonce = QByteArray :: fromHex(text.toLatin1()); // other device's nonce into bytes

        // checking if the commit is right  by commiting it ourself with the nonce the other device sent and the bit here
        const bool otherIsSender = (role == Role :: Receiver);
        if (commitFor(otherIsSender, nonce, myBit()) != otherCommit) {
            return fail();
        }
        advance();
        return true;
    }

    return fail();
}

int PairingEngine :: generatePin()
{
    return static_cast<int>(QRandomGenerator :: system() -> bounded(maxPin + 1)); // values from 0 - 999 999 (and integers)
}

QString PairingEngine :: formatPin (int pin)
{
    const QString digits = QString("%1").arg(pin, 6, 10, QChar('0')); // width of 6, deciaml base 10, zero padding with the pin
    return digits.left(3) + " " + digits.mid(3); // adding a space between the first 3 and the rest of the PIN digits
}

bool PairingEngine :: parsePin (const QString &input, int &pin)
{
    QString digits = input;
    digits.remove(' '); // remove spaces from the input (from the UI)
    static const QRegularExpression sixDigits("^[0-9]{6}$"); // creating a regex filter to check if the input is 6 digits and just numbers
    if (!sixDigits.match(digits).hasMatch()) { // checks if the input matches with the regex
        return false;
    }
    pin = digits.toInt(); // converts the string input to int
    return true;
}

QByteArray PairingEngine :: fingerprintBytes (const QString &hex)
{
    if (!isHex(hex.toLower(), 64)) { // validating the hex of 64 bytes
        return QByteArray();
    }
    return QByteArray :: fromHex(hex.toLatin1());
}
