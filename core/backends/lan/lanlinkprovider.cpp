/**
 * SPDX-FileCopyrightText: 2013 Albert Vaca <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "lanlinkprovider.h"
#include "core_debug.h"

#include <memory>
#include <optional>

#ifndef Q_OS_WIN
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#else
#include <winsock2.h>
// Winsock2 needs to be included before any other header
#include <mstcpip.h>
#endif

#include <QHostInfo>
#include <QMetaEnum>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QSslCipher>
#include <QSslConfiguration>
#include <QSslKey>
#include <QStringList>
#include <QTcpServer>
#include <QUdpSocket>

#include "daemon.h"
#include "dbushelper.h"
#include "kdeconnectconfig.h"
#include "landevicelink.h"
#include "mdnshdiscovery.h"
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
#include "avahidiscovery.h"
#endif

// The size here is arbitrary, it needs to be considerably long as it includes the capabilities but there needs to be a limit.
// Tested between my systems and I get around 2000 per identity package.
static const int MAX_IDENTITY_PACKET_SIZE = 8192;

static const int MAX_UNPAIRED_CONNECTIONS = 42;

static const long MILLIS_DELAY_BETWEEN_CONNECTIONS_TO_SAME_DEVICE = 500;

static const int MAX_TRACKED_CONNECTION_TIMES = 1024;

template<typename Map, typename Key>
static bool isRecent(const Map &lastConnectionTime, const Key &key)
{
    const auto last = lastConnectionTime.constFind(key);
    return last != lastConnectionTime.cend() && last.value() + MILLIS_DELAY_BETWEEN_CONNECTIONS_TO_SAME_DEVICE > QDateTime::currentMSecsSinceEpoch();
}

LanLinkProvider::LanLinkProvider(bool testMode, bool isDisabled)
    : m_server(new Server(this))
    , m_udpSocket(this)
    , m_tcpPort(0)
    , m_testMode(testMode)
    , m_combineNetworkChangeTimer(this)
    , m_disabled(isDisabled)
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // TODO: Both Windows and macOS have system APIs for mDNS that we could use.
    //       Windows docs: https://learn.microsoft.com/en-us/uwp/api/windows.networking.servicediscovery.dnssd
    m_mdnsDiscovery = new MdnshDiscovery(this);
#else
    if (AvahiDiscovery::hasAvahiDaemonRunning()) {
        qCDebug(KDECONNECT_CORE) << "Using Avahi for mDNS discovery";
        m_mdnsDiscovery = new AvahiDiscovery(this);
    } else {
        qCDebug(KDECONNECT_CORE) << "Using mdnsh for mDNS discovery";
        m_mdnsDiscovery = new MdnshDiscovery(this);
    }
#endif

    m_combineNetworkChangeTimer.setInterval(0); // increase this if waiting a single event-loop iteration is not enough
    m_combineNetworkChangeTimer.setSingleShot(true);
    connect(&m_combineNetworkChangeTimer, &QTimer::timeout, this, &LanLinkProvider::debouncedOnNetworkChange);

    connect(&m_udpSocket, &QIODevice::readyRead, this, &LanLinkProvider::udpBroadcastReceived);

    m_server->setProxy(QNetworkProxy::NoProxy);
    connect(m_server, &QTcpServer::newConnection, this, &LanLinkProvider::newTcpConnection);

    m_udpSocket.setProxy(QNetworkProxy::NoProxy);

    connect(&m_udpSocket, &QAbstractSocket::errorOccurred, this, [](QAbstractSocket::SocketError socketError) {
        qWarning() << "Error sending UDP packet:" << socketError;
    });

    const auto checkNetworkChange = [this]() {
        if (QNetworkInformation::instance()->reachability() == QNetworkInformation::Reachability::Online) {
            onNetworkChange();
        }
    };
    // Detect when a network interface changes status, so we announce ourselves in the new network
    QNetworkInformation::loadBackendByFeatures(QNetworkInformation::Feature::Reachability);

    // We want to know if our current network reachability has changed, or if we change from one network to another
    connect(QNetworkInformation::instance(), &QNetworkInformation::reachabilityChanged, this, checkNetworkChange);
    connect(QNetworkInformation::instance(), &QNetworkInformation::transportMediumChanged, this, checkNetworkChange);
}

LanLinkProvider::~LanLinkProvider()
{
    delete m_mdnsDiscovery;
}

void LanLinkProvider::enable()
{
    if (m_disabled == true) {
        m_disabled = false;
        onStart();
    }
}

void LanLinkProvider::disable()
{
    if (m_disabled == false) {
        onStop();
        m_disabled = true;
    }
}

void LanLinkProvider::onStart()
{
    if (m_disabled) {
        return;
    }

    const QHostAddress bindAddress = m_testMode ? m_testLoopbackAddress : QHostAddress::Any;

    bool success = m_udpSocket.bind(bindAddress, UDP_PORT, QUdpSocket::ShareAddress);
    if (!success) {
        QAbstractSocket::SocketError sockErr = m_udpSocket.error();
        // Refer to https://doc.qt.io/qt-5/qabstractsocket.html#SocketError-enum to decode socket error number
        QString errorMessage = QString::fromLatin1(QMetaEnum::fromType<QAbstractSocket::SocketError>().valueToKey(sockErr));
        qCritical(KDECONNECT_CORE) << "Failed to bind UDP socket on port" << UDP_PORT << "with error" << errorMessage;
    }
    Q_ASSERT(success);

    m_tcpPort = MIN_TCP_PORT;
    while (!m_server->listen(bindAddress, m_tcpPort)) {
        m_tcpPort++;
        if (m_tcpPort > MAX_TCP_PORT) { // No ports available?
            qCritical(KDECONNECT_CORE) << "Error opening a port in range" << MIN_TCP_PORT << "-" << MAX_TCP_PORT;
            m_tcpPort = 0;
            return;
        }
    }

    broadcastUdpDiscoveryPacket();

    if (!m_testMode) {
        m_mdnsDiscovery->onStart();
    }

    qCDebug(KDECONNECT_CORE) << "LanLinkProvider started";
}

void LanLinkProvider::onStop()
{
    if (m_disabled) {
        return;
    }
    if (!m_testMode) {
        m_mdnsDiscovery->onStop();
    }
    m_udpSocket.close();
    m_server->close();
    qCDebug(KDECONNECT_CORE) << "LanLinkProvider stopped";
}

void LanLinkProvider::onNetworkChange()
{
    if (m_disabled) {
        return;
    }
    if (m_combineNetworkChangeTimer.isActive()) {
        qCDebug(KDECONNECT_CORE) << "Device discovery triggered too fast, ignoring";
        return;
    }
    m_combineNetworkChangeTimer.start();
}

// I'm in a new network, let's be polite and introduce myself
void LanLinkProvider::debouncedOnNetworkChange()
{
    if (m_disabled) {
        return;
    }
    if (!m_server->isListening()) {
        qWarning() << "TCP server not listening, not broadcasting";
        return;
    }

    Q_ASSERT(m_tcpPort != 0);

    broadcastUdpDiscoveryPacket();
    if (!m_testMode) {
        m_mdnsDiscovery->onNetworkChange();
    }
}

void LanLinkProvider::broadcastUdpDiscoveryPacket()
{
    if (qEnvironmentVariableIsSet("KDECONNECT_DISABLE_UDP_BROADCAST")) {
        qWarning() << "Not broadcasting UDP because KDECONNECT_DISABLE_UDP_BROADCAST is set";
        return;
    }
    qCDebug(KDECONNECT_CORE) << "Broadcasting UDP discovery packet";

    sendUdpDiscoveryPacket(getBroadcastAddresses());
}

QList<QHostAddress> LanLinkProvider::getBroadcastAddresses()
{
    const QStringList customDevices = KdeConnectConfig::instance().customDevices();

    QList<QHostAddress> destinations;
    destinations.reserve(customDevices.length() + 1);

    // Default broadcast address
    destinations.append(m_testMode ? m_testLoopbackAddress : QHostAddress::Broadcast);

    // Custom device addresses
    for (auto &customDevice : customDevices) {
        QHostAddress address(customDevice);
        if (address.isNull()) {
            qCWarning(KDECONNECT_CORE) << "Invalid custom device address" << customDevice;
        } else {
            destinations.append(address);
        }
    }

    return destinations;
}

void LanLinkProvider::sendUdpDiscoveryPacket(const QList<QHostAddress> &addresses)
{
    // Broadcast from every local IP address to reach all networks
    std::optional<QByteArray> payload;
    QUdpSocket sendSocket;
    sendSocket.setProxy(QNetworkProxy::NoProxy);
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if ((iface.flags() & QNetworkInterface::IsUp) && (iface.flags() & QNetworkInterface::IsRunning)) {
            for (const QNetworkAddressEntry &ifaceAddress : iface.addressEntries()) {
                QHostAddress sourceAddress = ifaceAddress.ip();
                if (sourceAddress.protocol() == QAbstractSocket::IPv4Protocol && sourceAddress != QHostAddress::LocalHost) {
                    if (!payload) {
                        payload = KdeConnectConfig::instance().deviceInfo().toUdpDiscoveryPacket(m_tcpPort).serialize();
                    }
                    qCDebug(KDECONNECT_CORE) << "Broadcasting as" << sourceAddress;
                    sendSocket.bind(sourceAddress);
                    for (const auto &address : addresses) {
                        sendSocket.writeDatagram(*payload, address, UDP_PORT);
                    }
                    sendSocket.close();
                }
            }
        }
    }
}

// I'm the existing device, a new device is kindly introducing itself.
// I will create a TcpSocket and try to connect. This can result in either tcpSocketConnected() or connectError().
void LanLinkProvider::udpBroadcastReceived()
{
    while (m_udpSocket.hasPendingDatagrams()) {
        QByteArray datagram;
        datagram.resize(m_udpSocket.pendingDatagramSize());
        QHostAddress sender;

        m_udpSocket.readDatagram(datagram.data(), datagram.size(), &sender);
        // qCDebug(KDECONNECT_CORE) << "Datagram " << datagram.data() ;

        if (sender.isLoopback() && !m_testMode) {
            continue;
        }

        // If they are already connecting to us, we don't need to connect to them
        if (isRecent(m_lastTcpTimeByIp, normalizeAddress(sender)) || rateLimitUdpByIp(sender)) {
            continue;
        }

        NetworkPacket receivedPacket;
        bool success = NetworkPacket::unserialize(datagram, &receivedPacket);
        if (!success || !DeviceInfo::isValidUdpDiscoveryPacket(&receivedPacket)) {
            qCWarning(KDECONNECT_CORE) << "Invalid connection packet received";
            continue;
        }

        QString deviceId = receivedPacket.get<QString>(QStringLiteral("deviceId"));
        if (deviceId == KdeConnectConfig::instance().deviceId()) {
            // Ignore my own broadcast
            continue;
        }
        int protocolVersion = receivedPacket.get<int>(QStringLiteral("protocolVersion"), 0);
        int tcpPort = receivedPacket.get<int>(QStringLiteral("tcpPort"));

        deviceDiscovered(sender, tcpPort, deviceId, protocolVersion);
    }
}

// We discovered a device (via mDNS or UDP broadcast) and want to connect to it.
void LanLinkProvider::deviceDiscovered(const QHostAddress &address, int port, const QString &deviceId, int protocolVersion)
{
    const QHostAddress connectAddress = normalizeAddress(address);

    if (protocolVersion < 8) {
        qCWarning(KDECONNECT_CORE) << "LanLinkProvider/encrypted: Ignoring device" << deviceId << "using too old protocol version" << protocolVersion;
        return;
    }

    if (port < MIN_TCP_PORT || port > MAX_TCP_PORT) {
        qCDebug(KDECONNECT_CORE) << "TCP port outside of kdeconnect's range";
        return;
    }

    if (rateLimitByDeviceId(deviceId)) {
        return;
    }

    bool isDeviceTrusted = KdeConnectConfig::instance().trustedDevices().contains(deviceId);
    if (isDeviceTrusted && isProtocolDowngrade(deviceId, protocolVersion)) {
        qCWarning(KDECONNECT_CORE) << "Refusing to connect to a device using an older protocol version. Ignoring " << deviceId;
        return;
    }

    qCDebug(KDECONNECT_CORE) << "Attempting to connect to " << connectAddress << port;

    QSslSocket *socket = new QSslSocket(this);
    socket->setProxy(QNetworkProxy::NoProxy);
    connect(socket, &QAbstractSocket::errorOccurred, this, [this, socket, connectAddress](QAbstractSocket::SocketError socketError) {
        qCWarning(KDECONNECT_CORE) << socket->errorString() << socketError;
        recoverConnectionError(connectAddress);
        socket->deleteLater();
    });
    connect(socket, &QAbstractSocket::connected, this, [this, socket, deviceId, protocolVersion]() {
        tcpSocketConnected(socket, deviceId, protocolVersion);
    });
    socket->connectToHost(connectAddress, port);
}

void LanLinkProvider::recoverConnectionError(QHostAddress sender)
{
    qCInfo(KDECONNECT_CORE) << "Connection error, attempting reverse connection";
    NetworkPacket np = KdeConnectConfig::instance().deviceInfo().toUdpDiscoveryPacket(m_tcpPort);
    m_udpSocket.writeDatagram(np.serialize(), sender, UDP_PORT);
}

// We discovered a device and connected to it via TCP. This gets called on a successful connection.
void LanLinkProvider::tcpSocketConnected(QSslSocket *socket, const QString &deviceId, int protocolVersion)
{
    disconnect(socket, &QAbstractSocket::errorOccurred, this, nullptr);

    configureSocket(socket);

    // If socket disconnects due to any reason after connection, link on ssl failure
    connect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);

    NetworkPacket response = KdeConnectConfig::instance().deviceInfo().toConnectionPacket(deviceId, protocolVersion);
    response.set(QStringLiteral("supportsTieBreak"), true);
    socket->write(response.serialize());
    bool success = socket->waitForBytesWritten();
    if (!success) {
        recoverConnectionError(socket->peerAddress());
        socket->abort(); // Triggers deleteLater
        return;
    }

    bool isDeviceTrusted = KdeConnectConfig::instance().trustedDevices().contains(deviceId);
    configureSslSocket(socket, deviceId, isDeviceTrusted);

    qCDebug(KDECONNECT_CORE) << "Starting server SSL (I'm the client TCP socket)" << deviceId;

    connect(socket, &QSslSocket::encrypted, this, [this, socket, deviceId, protocolVersion]() {
        encrypted(socket, deviceId, protocolVersion);
    });

    connect(socket, &QSslSocket::sslErrors, this, &LanLinkProvider::sslErrors);

    socket->startServerEncryption();
}

void LanLinkProvider::encrypted(QSslSocket *socket, const QString &deviceId, int protocolVersion)
{
    qCDebug(KDECONNECT_CORE) << "Successfully established an SSL connection with" << deviceId;

    Q_ASSERT(socket->mode() != QSslSocket::UnencryptedMode);

    QTimer *timer = new QTimer(socket);
    timer->setSingleShot(true);
    timer->setInterval(1000);
    connect(timer, &QTimer::timeout, socket, [socket] {
        qCWarning(KDECONNECT_CORE) << "LanLinkProvider/encrypted: Host timed out without sending its encrypted identity." << socket->peerAddress();
        socket->abort();
    });
    timer->start();

    const LanDeviceLink *currentLink = m_links.value(deviceId);
    const qint64 sentNumber = LanDeviceLink::generateConnectionNumber(currentLink ? currentLink->connectionNumber() : 0);

    connect(socket, &QIODevice::readyRead, this, [this, socket, timer, protocolVersion, deviceId, sentNumber]() {
        if (socket->bytesAvailable() > MAX_IDENTITY_PACKET_SIZE) {
            qCWarning(KDECONNECT_CORE) << "Remote device sent a packet too large";
            socket->abort();
            return;
        }
        if (!socket->canReadLine()) {
            // This can happen if the packet is large enough to be split in two chunks
            return;
        }
        disconnect(socket, &QIODevice::readyRead, nullptr, nullptr);
        QByteArray identityString = socket->readLine();

        NetworkPacket secureIdentityPacket;
        bool success = NetworkPacket::unserialize(identityString, &secureIdentityPacket);
        if (!success || !DeviceInfo::isValidIdentityPacket(&secureIdentityPacket)) {
            qCWarning(KDECONNECT_CORE) << "Remote device doesn't correctly implement protocol version 8";
            socket->abort();
            return;
        }
        int newProtocolVersion = secureIdentityPacket.get<int>(QStringLiteral("protocolVersion"), 0);
        if (newProtocolVersion != protocolVersion) {
            qCWarning(KDECONNECT_CORE) << "Protocol version changed half-way through the handshake:" << protocolVersion << "->" << newProtocolVersion;
            socket->abort();
            return;
        }
        QString newDeviceId = secureIdentityPacket.get<QString>(QStringLiteral("deviceId"));
        if (newDeviceId != deviceId) {
            qCWarning(KDECONNECT_CORE) << "Device ID changed half-way through the handshake:" << deviceId << "->" << newDeviceId;
            socket->abort();
            return;
        }
        DeviceInfo deviceInfo = DeviceInfo::FromIdentityPacketAndCert(secureIdentityPacket, socket->peerCertificate());

        timer->stop();
        timer->deleteLater();

        const QVariant receivedNumber = secureIdentityPacket.body().value(QStringLiteral("connectionNumber"));
        const bool isInteger = receivedNumber.metaType() == QMetaType::fromType<qint64>();
        addLink(socket, deviceInfo, LanDeviceLink::combineConnectionNumbers(sentNumber, isInteger ? receivedNumber.toLongLong() : 0));
    });

    NetworkPacket myIdentity = KdeConnectConfig::instance().deviceInfo().toIdentityPacket();
    if (sentNumber != 0) {
        myIdentity.set(QStringLiteral("connectionNumber"), sentNumber);
    }
    socket->write(myIdentity.serialize());
    socket->flush();
}

void LanLinkProvider::sslErrors(const QList<QSslError> &errors)
{
    bool fatal = false;
    for (const QSslError &error : errors) {
        if (error.error() != QSslError::SelfSignedCertificate) {
            qCCritical(KDECONNECT_CORE) << "Disconnecting due to fatal SSL Error: " << error;
            fatal = true;
        } else {
            qCDebug(KDECONNECT_CORE) << "Ignoring self-signed cert error";
        }
    }

    if (fatal) {
        QSslSocket *socket = qobject_cast<QSslSocket *>(sender());
        if (socket) {
            // Disconnect should trigger deleteLater
            socket->abort();
        }
    }
}

// Another device discovered us and is connecting to us via TCP.
void LanLinkProvider::newTcpConnection()
{
    qCDebug(KDECONNECT_CORE) << "LanLinkProvider newTcpConnection";

    while (m_server->hasPendingConnections()) {
        QSslSocket *socket = m_server->nextPendingConnection();

        if (rateLimitTcpByIp(socket->peerAddress())) {
            socket->abort();
            socket->deleteLater();
            continue;
        }

        configureSocket(socket);
        // This socket is still managed by us (and child of the QTcpServer), if
        // it disconnects before we manage to pass it to a LanDeviceLink, it's
        // our responsibility to delete it. We do so with this connection.
        connect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QIODevice::readyRead, this, &LanLinkProvider::tcpPacketReceived);

        QTimer *timer = new QTimer(socket);
        timer->setSingleShot(true);
        timer->setInterval(1000);
        connect(socket, &QSslSocket::encrypted, timer, &QObject::deleteLater);
        connect(timer, &QTimer::timeout, socket, [socket] {
            qCWarning(KDECONNECT_CORE) << "LanLinkProvider/newTcpConnection: Host timed out without sending any identity." << socket->peerAddress();
            socket->abort();
        });
        timer->start();
    }
}

// Another device discovered us and we received their connection packet.
void LanLinkProvider::tcpPacketReceived()
{
    QSslSocket *socket = qobject_cast<QSslSocket *>(sender());
    if (socket->bytesAvailable() > MAX_IDENTITY_PACKET_SIZE) {
        qCWarning(KDECONNECT_CORE) << "LanLinkProvider/newTcpConnection: Suspiciously long identity package received. Closing connection."
                                   << socket->peerAddress() << socket->bytesAvailable();
        socket->abort();
        return;
    }

    if (!socket->canReadLine()) {
        // Not an error. This can happen if the packet is large enough to be split in two chunks.
        return;
    }

    const QByteArray data = socket->readLine();
    // qCDebug(KDECONNECT_CORE) << "LanLinkProvider received connection packet:" << data;

    NetworkPacket receivedPacket;
    bool success = NetworkPacket::unserialize(data, &receivedPacket);
    if (!success || !DeviceInfo::isValidConnectionPacket(&receivedPacket)) {
        qCWarning(KDECONNECT_CORE) << "Invalid connection packet received";
        socket->abort();
        return;
    }

    QString targetDeviceId = receivedPacket.get<QString>(QStringLiteral("targetDeviceId"));
    int targetProtocolVersion = receivedPacket.get<int>(QStringLiteral("targetProtocolVersion"), -1);
    if (!targetDeviceId.isEmpty() && targetDeviceId != KdeConnectConfig::instance().deviceId()) {
        qCWarning(KDECONNECT_CORE) << "Received a connection request for a device that isn't me:" << targetDeviceId;
        socket->abort();
        return;
    }
    if (targetProtocolVersion != -1 && targetProtocolVersion != NetworkPacket::s_protocolVersion) {
        qCWarning(KDECONNECT_CORE) << "Received a connection request for a protocol version that isn't mine:" << targetProtocolVersion;
        socket->abort();
        return;
    }

    // We might be connecting to them already because of their UDP packet, and only the tie-break can handle simultaneous connections
    if (!receivedPacket.get<bool>(QStringLiteral("supportsTieBreak"), false) && isRecent(m_lastUdpTimeByIp, normalizeAddress(socket->peerAddress()))) {
        qCDebug(KDECONNECT_CORE) << "Discarding connection from" << socket->peerAddress() << "received too quickly after an UDP packet";
        socket->abort();
        return;
    }

    const QString &deviceId = receivedPacket.get<QString>(QStringLiteral("deviceId"));

    bool isDeviceTrusted = KdeConnectConfig::instance().trustedDevices().contains(deviceId);
    int protocolVersion = receivedPacket.get<int>(QStringLiteral("protocolVersion"), 0);
    if (isDeviceTrusted && isProtocolDowngrade(deviceId, protocolVersion)) {
        qCWarning(KDECONNECT_CORE) << "Refusing to connect to a device using an older protocol version" << protocolVersion << ". Ignoring" << deviceId;
        socket->abort();
        return;
    }
    if (protocolVersion < 8) {
        qCWarning(KDECONNECT_CORE) << "LanLinkProvider/tcpPacketReceived: Ignoring device" << deviceId << "using too old protocol version" << protocolVersion;
        socket->abort();
        return;
    }

    // Update the time, so we don't connect to them if we also discover them via mDNS or from another address
    if (!isRecent(m_lastConnectionTimeByDeviceId, deviceId)) {
        rateLimitByDeviceId(deviceId);
    }

    // This socket will now be owned by the LanDeviceLink or we don't want more data to be received, forget about it
    disconnect(socket, &QIODevice::readyRead, this, &LanLinkProvider::tcpPacketReceived);

    configureSslSocket(socket, deviceId, isDeviceTrusted);

    qCDebug(KDECONNECT_CORE) << "Starting client SSL (I'm the server TCP socket)" << deviceId;

    connect(socket, &QSslSocket::encrypted, this, [this, socket, deviceId, protocolVersion]() {
        encrypted(socket, deviceId, protocolVersion);
    });

    if (isDeviceTrusted) {
        connect(socket, &QSslSocket::sslErrors, this, &LanLinkProvider::sslErrors);
    }

    socket->startClientEncryption(); // Will call encrypted()
}

bool LanLinkProvider::isProtocolDowngrade(const QString &deviceId, int protocolVersion) const
{
    int lastKnownProtocolVersion = KdeConnectConfig::instance().getTrustedDeviceProtocolVersion(deviceId);
    return lastKnownProtocolVersion > protocolVersion;
}

template<typename Map, typename Key>
static bool rateLimit(Map &lastConnectionTime, qint64 &lastCleanup, const Key &key)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - lastCleanup >= MILLIS_DELAY_BETWEEN_CONNECTIONS_TO_SAME_DEVICE) {
        for (auto it = lastConnectionTime.begin(); it != lastConnectionTime.end();) {
            if (it.value() + MILLIS_DELAY_BETWEEN_CONNECTIONS_TO_SAME_DEVICE <= now) {
                it = lastConnectionTime.erase(it);
            } else {
                ++it;
            }
        }
        lastCleanup = now;
    }

    if (isRecent(lastConnectionTime, key)) {
        qCDebug(KDECONNECT_CORE) << "Discarding second connection from" << key << "received too quickly";
        return true;
    }
    if (!lastConnectionTime.contains(key) && lastConnectionTime.size() >= MAX_TRACKED_CONNECTION_TIMES) {
        qCDebug(KDECONNECT_CORE) << "Too many recent connections, ignoring" << key;
        return true;
    }
    lastConnectionTime.insert(key, now);
    return false;
}

QHostAddress LanLinkProvider::normalizeAddress(const QHostAddress &address)
{
    bool isIPv4;
    const quint32 ipv4 = address.toIPv4Address(&isIPv4);
    return isIPv4 ? QHostAddress(ipv4) : address;
}

bool LanLinkProvider::rateLimitUdpByIp(const QHostAddress &address)
{
    return rateLimit(m_lastUdpTimeByIp, m_lastUdpTimeByIpCleanup, normalizeAddress(address));
}

bool LanLinkProvider::rateLimitTcpByIp(const QHostAddress &address)
{
    return rateLimit(m_lastTcpTimeByIp, m_lastTcpTimeByIpCleanup, normalizeAddress(address));
}

bool LanLinkProvider::rateLimitByDeviceId(const QString &deviceId)
{
    return rateLimit(m_lastConnectionTimeByDeviceId, m_lastConnectionTimeByDeviceIdCleanup, deviceId);
}

void LanLinkProvider::onLinkDestroyed(const QString &deviceId, DeviceLink *oldPtr)
{
    qCDebug(KDECONNECT_CORE) << "LanLinkProvider deviceLinkDestroyed" << deviceId;
    DeviceLink *link = m_links.take(deviceId);
    Q_ASSERT(link == oldPtr);
}

void LanLinkProvider::configureSslSocket(QSslSocket *socket, const QString &deviceId, bool isDeviceTrusted)
{
    // Configure for ssl
    QSslConfiguration sslConfig;
    sslConfig.setLocalCertificate(KdeConnectConfig::instance().certificate());
    sslConfig.setPrivateKey(KdeConnectConfig::instance().privateKey());

    if (isDeviceTrusted) {
        QSslCertificate certificate = KdeConnectConfig::instance().getTrustedDeviceCertificate(deviceId);
        sslConfig.setCaCertificates({certificate});
        sslConfig.setPeerVerifyMode(QSslSocket::VerifyPeer);
    } else {
        sslConfig.setPeerVerifyMode(QSslSocket::QueryPeer);
    }
    socket->setSslConfiguration(sslConfig);
    socket->setPeerVerifyName(deviceId);

    // Usually SSL errors are only bad for trusted devices. Uncomment this section to log errors in any case, for debugging.
    // connect(socket, &QSslSocket::sslErrors, [](const QList<QSslError>& errors)
    // {
    //      for (const QSslError& error : errors) {
    //          qCDebug(KDECONNECT_CORE) << "SSL Error:" << error.errorString();
    //      }
    // });
}

void LanLinkProvider::configureSocket(QSslSocket *socket)
{
    socket->setProxy(QNetworkProxy::NoProxy);
    socket->setSocketOption(QAbstractSocket::LowDelayOption, QVariant(1));
    enableKeepAlive(socket);
}

void LanLinkProvider::enableKeepAlive(QSslSocket *socket)
{
    socket->setSocketOption(QAbstractSocket::KeepAliveOption, QVariant(1));

#if defined(TCP_KEEPIDLE) || defined(TCP_KEEPALIVE) || defined(TCP_USER_TIMEOUT)
    // Detect dead connections in ~60s instead of the system default (~7875s on
    // Linux, ~7800s on macOS). Without this, a phone that silently disappears
    // (e.g. WiFi off) leaves a stale connection where isReachable() remains true
    // and sends fail without any user-visible error (BUG 476747).
    int fd = socket->socketDescriptor();
    if (fd >= 0) {
#if defined(TCP_KEEPIDLE) || defined(TCP_KEEPALIVE)
        int idle = 30; // seconds before first keepalive probe
        int intvl = 10; // seconds between probes
        int cnt = 3; // failed probes before connection is dropped
#ifdef TCP_KEEPIDLE
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#else
        // Darwin has no TCP_KEEPIDLE, TCP_KEEPALIVE is its equivalent
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#endif
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
#ifdef TCP_USER_TIMEOUT
        // Force unacknowledged retransmissions to abort after 60s
        // (matches idle + intvl * cnt), preventing 15-minute retransmit delays
        unsigned int userTimeout = 60000; // milliseconds
        setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &userTimeout, sizeof(userTimeout));
#endif
    }
#endif
}

void LanLinkProvider::addLink(QSslSocket *socket, const DeviceInfo &deviceInfo, qint64 connectionNumber)
{
    QString certDeviceId = socket->peerCertificate().subjectDisplayName();
    DBusHelper::filterNonExportableCharacters(certDeviceId);
    if (deviceInfo.id != certDeviceId) {
        socket->abort();
        qCWarning(KDECONNECT_CORE) << "DeviceID in cert doesn't match deviceID in identity packet." << deviceInfo.id << "vs" << certDeviceId;
        return;
    }

    // Socket disconnection will now be handled by LanDeviceLink
    disconnect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);

    LanDeviceLink *deviceLink;
    // Do we have a link for this device already?
    QMap<QString, LanDeviceLink *>::iterator linkIterator = m_links.find(deviceInfo.id);
    if (linkIterator != m_links.end()) {
        deviceLink = linkIterator.value();
        if (deviceLink->deviceInfo().certificate != deviceInfo.certificate) {
            qWarning() << "LanLink was asked to replace a socket but the certificate doesn't match, aborting";
            socket->abort();
            socket->deleteLater();
            return;
        }
        if (deviceLink->shouldKeepCurrentConnection(connectionNumber)) {
            qCDebug(KDECONNECT_CORE) << "Both devices connected at the same time, keeping the current connection to" << deviceInfo.id;
            socket->abort();
            socket->deleteLater();
            return;
        }
        // qCDebug(KDECONNECT_CORE) << "Reusing link to" << deviceId;
        deviceLink->reset(socket, deviceInfo, connectionNumber);
        Q_EMIT deviceInfoUpdated(deviceInfo);
    } else {
        bool isDeviceTrusted = KdeConnectConfig::instance().trustedDevices().contains(deviceInfo.id);
        if (!isDeviceTrusted && m_links.size() >= MAX_UNPAIRED_CONNECTIONS) {
            qCWarning(KDECONNECT_CORE) << "Too many devices on the network. Ignoring" << deviceInfo.id;
            socket->abort();
            socket->deleteLater();
            return;
        }
        deviceLink = new LanDeviceLink(deviceInfo, this, socket, connectionNumber);
        // Socket disconnection will now be handled by LanDeviceLink
        disconnect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);
        m_links[deviceInfo.id] = deviceLink;
        Q_EMIT connectionReceived(deviceLink);
    }
}

#include "moc_lanlinkprovider.cpp"
