#include "sendsession.h"
#include "identity.h"
#include "protocol.h"
#include "tlsconfig.h"
#include "truststore.h"

#include <QDebug>
#include <QFileInfo>
#include <QJsonObject>

// SendSession constructor
SendSession :: SendSession (const QString &host, quint16 port, const QString &filePath, const Services &services, QObject *parent) : QObject(parent), socket(new QSslSocket(this)), services(services), filePath(filePath), fileName(QFileInfo(filePath).fileName())
{
    socket -> setSslConfiguration(services.tls);

    connect(socket, &QSslSocket :: encrypted, this, &SendSession :: onEncrypted);
    connect(socket, &QSslSocket :: sslErrors, this, [this] (const QList<QSslError> &errors) { TlsConfig :: acceptSelfSigned(socket, errors); });
    connect(socket, &QTcpSocket :: disconnected, this, &SendSession :: onDisconnected);
    connect(socket, &QTcpSocket :: errorOccurred, this, &SendSession :: onSocketError);
    connect(socket, &QTcpSocket :: bytesWritten, this, &SendSession :: sendMore);
    connect(socket, &QTcpSocket :: readyRead, this, &SendSession :: onReadyRead);

    deadline.setSingleShot(true);
    exchangeTimer.setSingleShot(true);
    connect(&deadline, &QTimer :: timeout, this, &SendSession :: onDeadline);
    connect(&exchangeTimer, &QTimer :: timeout, this, &SendSession :: onDeadline);

    qDebug() << "Sender session: connecting to: " << host << port;
    socket -> connectToHostEncrypted(host, port);

    QTimer :: singleShot(connectTimeoutMs, this, [this] {
        if (!socket -> isEncrypted() && !reported) {
            fail("No answer from the other device. Check the address, and that OneNode is open there.");
            socket -> abort();
            deleteLater();
        }
    });
}

// destructor
SendSession :: ~SendSession()
{
    qDebug() << "Sender session destroyed";
}

void SendSession :: onEncrypted()
{
    const QFileInfo info(filePath); // the file path

    if (!info.exists() || !info.isFile()) { // checks if the path exist and points to a file rather than a directory
        abortWith("Sender Session file not found: " + filePath);
        return;
    }

    file = new QFile(filePath, this); // creating the file within the file path
    if (!file -> open(QIODevice :: ReadOnly)) { // checkes if the file has read access
        const QString reason = file -> errorString(); // ssaving the error when accessing file
        const QString name = file -> fileName(); // the file name
        delete file; // deleting the corrupt/ unusable file
        file = nullptr; // reinitialize the file to null pointer
        abortWith("Sender session cannot open this file: " + name + " error: " + reason);
        return;
    }
    totalSize = file -> size(); // update totalSize with the files size in bytes

    peerFingerprint = Identity :: fingerprint(socket -> peerCertificate()); // read the fingerprint (hash of digital ID) from the other device
    if (!TrustStore :: isValidFingerprint(peerFingerprint)) { // Check if its a valid fingerprint
        abortWith("The other device did not present a certificate.");
        return;
    }
    
    // The imersonation guard
    if (!services.expectedFingerprint.isEmpty() && services.expectedFingerprint != peerFingerprint) { // checking if the fingerprint is the same as expected
        abortWith("This is not the device it claims to be, so nothing was sent. Try again, or pair it again.");
        return;
    }

    // building and sending the "hello" frame
    QJsonObject hello;
    hello["v"] = Protocol :: version;
    hello["type"] = "hello";
    hello["name"] = services.ownName;
    hello["known"] = services.trust && services.trust -> isTrusted(peerFingerprint); // do WE have the other device on our list?
    socket -> write(Protocol :: encodeFrame(hello));

    state = State :: AwaitHelloResult; // change state
    deadline.start(services.timeouts.helloMs); // start the timer for helloMs reply
}

void SendSession :: onDisconnected()
{
    fail("Sender session disconnected before reply; transfer failed");
    deleteLater();
}

// transport failure - host unreachable
void SendSession :: onSocketError(QAbstractSocket :: SocketError)
{
    fail(socket -> errorString());

    if (socket -> state() == QAbstractSocket :: UnconnectedState) {
        deleteLater();
    } else {
        socket -> abort(); // if no disconnect signal is passed, instant abort to treat half-opened socket (reduces risk of pointless open socket)
    }
}

// timeout trigger
void SendSession :: onDeadline()
{
    abortWith(peerName + " took too long to answer.");
}


// drops the connection safely
void SendSession :: abortWith (const QString &reason)
{
    fail(reason); // notifies the reason
    deadline.stop(); // disarms both the deadline and exchangeTimer
    exchangeTimer.stop();
    socket -> disconnectFromHost();
}

// runs when the data starts arriving
void SendSession :: onReadyRead()
{
    if (reported) { // exactly one reply per session
        return;
    }

    receivedBuffer.append(socket -> readAll()); // adds the bytes to the buffer

    // there may be several frames in the buffer (the receiver's last pairing message and pair_result come together)
    while (!reported) {
        QJsonObject reply;
        const Protocol :: decodeStatus status = Protocol :: tryDecodeFrame(receivedBuffer, reply);
        if (status == Protocol :: decodeStatus :: NeedMoreData) {
            return;
        }
        if (status == Protocol :: decodeStatus :: Invalid) {
            abortWith("Invalid reply from receiver");
            return;
        }

        bool more = false; // decides whether JSON frame can be decoded
        switch (state) {
        case State :: AwaitHelloResult:
            more = handleHelloResult(reply); 
            break;

        case State :: Pairing:
            more = handlePairMessage(reply);
            break;

        case State :: AwaitPairResult:
            more = handlePairResult(reply);
            break;

        case State :: Sending:
            handleFileResult(reply);
            return;

        case State :: WaitingForPin:
            // intentionally left empty
            // shares the same case as the below case (fallthrough)

        case State :: Connecting:
            // when there is an error in the reply stats
            if (reply.value("type").toString() == "pair_result" && reply.value("status").toString() == "error") {
                abortWith(friendlyError(reply.value("code").toString()));
            } else { // when there is an unexpected reply (out of all given status/ type)
                abortWith("Unexpected message from receiver");
            }
            return;
        }

        if (!more) {
            return; // wait for more bytes
        }
    }
}

// checks the device response to "hello" frame
bool SendSession :: handleHelloResult (const QJsonObject &reply)
{
    if (reply.value("type").toString() != "hello_result" || reply.value("v").toInt() != Protocol :: version) {
        abortWith("Unexpected reply to hello");
        return false;
    }
    deadline.stop(); // since the operation is aborted

    if (reply.value("name").isString()) {
        peerName = TrustStore :: cleanName(reply.value("name").toString()); // save the readable name to the variable
    }

    const QString result = reply.value("status").toString();

    if (result == "ok") {
        if (!services.trust || !services.trust -> isTrusted(peerFingerprint)) { // check if device is in trusted list or it's fingerprint is trusted
            abortWith("The other device is not paired with this one.");
            return false;
        }
        emit ready(); // emit the signal that the receiver is trusted
        beginFile(); // start the transfer process
        return false;
    }

    if (result == "pairing_required") {
        state = State :: WaitingForPin;
        emit pinNeeded(peerName); // emit the signal asking for PIN
        return false;
    }

    abortWith(friendlyError(reply.value("code").toString())); // converts error code into readable text and disconnect
    return false;
}

// bridge between the UI and the pairing engine
QString SendSession :: submitPin (const QString &input)
{
    if (state != State :: WaitingForPin || reported) {
        return "There is nothing to pair with right now.";
    }

    int pin = 0; // initializing the pin variable

    if (!PairingEngine :: parsePin(input, pin)) { // validates the given input and if successful, injects it into "pin"
        return "The PIN is 6 digits.";
    }

    // allocating a new pairing engine in Sender mode, passing pin iwth TLS fingerprint and the peer fingerprint.
    engine = std :: make_unique<PairingEngine>(PairingEngine :: Role :: Sender, pin,
                                               PairingEngine :: fingerprintBytes(Identity :: fingerprint(services.tls.localCertificate())),
                                               PairingEngine :: fingerprintBytes(peerFingerprint));
    state = State :: Pairing; // change the state to pairing
    exchangeTimer.start(services.timeouts.pairTotalMs); // start timer for the 20 round pairing game
    driveEngine(); // starts the 20 round pairing game
    return QString();
}

 // called when the user closes the PIN prompt in UI
void SendSession :: cancelPairing()
{
    if (state == State :: WaitingForPin || state == State :: Pairing || state == State :: AwaitPairResult) {
        abortWith("Pairing was cancelled.");
    }
}

// asks the pairing engine for the next action
void SendSession :: driveEngine()
{
    // when engine says send commit or open message
    while (engine -> action() == PairingEngine :: Action :: SendCommit || engine -> action() == PairingEngine :: Action :: SendOpen) {
        socket -> write(Protocol :: encodeFrame(engine -> makeMessage())); // converting the JSON object from makeMessage() into frame(ByteArray) 
    }

    // when engine says pairing done
    if (engine -> action() == PairingEngine :: Action :: Done) {
        state = State :: AwaitPairResult; // all 20 rounds passed on our side: now the receiver's verdict
    }
    // when engine says pairing action failed
    else if (engine -> action() == PairingEngine :: Action :: Failed) {
        abortWith(friendlyError("pairing_failed"));
        return;
    }

    // stats the deadline timer for the pairing action
    deadline.start(services.timeouts.pairMessageMs);
}

// handles the messages during the 20 rounds pairing game
bool SendSession :: handlePairMessage (const QJsonObject &reply)
{
    // receiver has ended the pairing instead of sending the expected pairing message 
    if (reply.value("type").toString() == "pair_result") {
        abortWith(friendlyError(reply.value("code").toString()));
        return false;
    }
    if (!engine -> accept(reply)) { // validating the reply
        abortWith(friendlyError("pairing_failed"));
        return false;
    }
    driveEngine();
    return !reported; // true
}

// processes the final response after the 20 rounds pairing game
bool SendSession :: handlePairResult (const QJsonObject &reply)
{
    // stoping the timers since the game is done
    deadline.stop();
    exchangeTimer.stop();

    // checking if the final response is successful or not
    if (reply.value("type").toString() != "pair_result" || reply.value("status").toString() != "ok") {
        abortWith(friendlyError(reply.value("code").toString()));
        return false;
    }

    // adding the device to the trusted list, if not already there
    const QString problem = services.trust ? services.trust -> add(peerFingerprint, peerName) : QString("no trust list");
    if (!problem.isEmpty()) { // if saving returned any errors
        abortWith("Paired, but the list of paired devices could not be saved: " + problem);
        return false;
    }

    engine.reset(); // quiting the pairing engine, it's not needed anymore
    emit paired(peerFingerprint, peerName); // send signal to the UI about the new device
    emit ready(); // transfer is ready to proceed
    beginFile();

    return !reported;
}

// start with the file transfer process
void SendSession :: beginFile()
{
    state = State :: Sending;

    // creating the JSON header as part of the protocol, with all it's fields
    QJsonObject header;
    header["v"] = Protocol :: version;
    header["type"] = "file";
    header["filename"] = fileName;
    header["size"] = totalSize;

    socket -> write(Protocol :: encodeFrame(header)); // writes the frame onto the connected session socket using Protocol method

    sendMore(); // starts queuing the file data on the queue after the header
}

// function to handle sending of chunks over the limited size queue
void SendSession :: sendMore()
{
    if (reported || state != State :: Sending) { // checking if the oepration is already completed, or we have not reached the file yet
        return;
    }

    if (file) { // when the operation is done or failed, file is set to nullptr. we are checking on that
        while (sentSize < totalSize && socket -> bytesToWrite() < maxQueuedBytes) { // checks whether there are bytes to transfer and if there is any space within the limit for more bytes
            const QByteArray chunk = file -> read (qMin (chunkSize, totalSize - sentSize)); // slice or partition of data of either defined size (chunkSize) or if only less bytes are available, then the remaining bytes

            if(chunk.isEmpty()) { // if the chunk of data is empty, it means there is no data to partition - signalling session break or unreadable file
                file -> close();
                delete file;
                file = nullptr;

                fail("Sender session file ended early or could not be read");

                socket -> disconnectFromHost();
                return;
            }

            hash.addData(chunk);
            socket -> write(chunk); // write chunk onto the socket
            sentSize += chunk.size(); // update sent size after writing
        }

        if (sentSize == totalSize) {
            qDebug() << "Sender session all " << sentSize << " bytes queued";

            QJsonObject trailer;
            trailer["v"] = Protocol :: version;
            trailer["type"] = "file_end";
            trailer["sha256"] = QString :: fromLatin1(hash.result().toHex());
            socket -> write(Protocol :: encodeFrame(trailer));
            file -> close();
            delete file;
            file = nullptr;
        }
    }

    // we tell how much bytes left the socket by finding (sent bytes - still waiting in queue bytes)
    const qint64 done = qMax<qint64>(0, sentSize - socket -> bytesToWrite()); // bytes actually handed to the network, not just queued

    if (progressThrottle.shouldEmit(done, totalSize)) {
        emit progress(fileName, done, totalSize);
    }
}

// checking out for a reply from the receiver - file received successfully or not
void SendSession :: handleFileResult (const QJsonObject &reply)
{
    if(reply.value("status").toString() == "ok") { // checking the value of the reply code
        reported = true;
        emit finished(fileName);
    }
    else {
        fail("Sender session transfer failed, code: " + reply.value("code").toString());
    }

    socket -> disconnectFromHost();
}

void SendSession :: fail(const QString &reason)
{
    if (reported) {
        return; // if the process is done, no need for declaring fail
    }

    reported = true;
    qDebug() << "Sender session failed: " << reason;
    emit failed(fileName, reason);
}

// convert the error codes into readable messages
QString SendSession :: friendlyError (const QString &code) const
{
    if (code == "pairing_off") {
        return "This device is not paired with " + peerName + ". On " + peerName + ", choose \"Pair a new device\", then send again.";
    }
    if (code == "busy") {
        return peerName + " is busy pairing with another device. Try again in a moment.";
    }
    if (code == "not_paired") {
        return peerName + " does not know this device yet.";
    }
    if (code == "pairing_failed") {
        return "Pairing failed: the PIN was wrong, or someone is interfering. On " + peerName + ", start pairing again to get a new PIN.";
    }
    if (code == "pairing_timeout") {
        return "The PIN has expired. On " + peerName + ", start pairing again to get a new PIN.";
    }
    if (code == "timeout") {
        return peerName + " took too long to answer.";
    }
    if (code == "unsupported") {
        return peerName + " uses a different version of OneNode.";
    }
    return "Sender session transfer failed, code: " + code;
}
