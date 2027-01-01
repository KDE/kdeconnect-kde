/**
 * SPDX-FileCopyrightText: 2016 Saikrishna Arcot <saiarcot895@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "bluetoothlinkproviderimpl.h"

#include <QBluetoothServiceInfo>
#include <QCoreApplication>

#include "bluetoothdevicelink.h"
#include "bluetoothlinkprovider.h"
#include "connectionmultiplexer.h"
#include "core_debug.h"
#include "dbushelper.h"
#include "kdeconnectconfig.h"
#include "multiplexchannel.h"

#ifdef Q_OS_MACOS
#include "macospaireddevices.h"
#elif defined(Q_OS_WIN)
#include "windowspaireddevices.h"
#else
#include "bluezpaireddevices.h"
#endif

static const int MAX_IDENTITY_PACKET_SIZE = 64 * 1024;

BluetoothLinkProviderImpl::BluetoothLinkProviderImpl(BluetoothLinkProvider *parent)
    : QObject(parent)
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    , mServiceDiscoveryAgent(new QBluetoothServiceDiscoveryAgent(this))
#endif
    , mServiceUuid(QBluetoothUuid(QStringLiteral("185f3df4-3268-4e3f-9fca-d4d5059915bd")))
    , mParent(parent)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::ctor executed";

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    mServiceDiscoveryAgent->setUuidFilter(mServiceUuid);
    connect(mServiceDiscoveryAgent, &QBluetoothServiceDiscoveryAgent::serviceDiscovered, this, &BluetoothLinkProviderImpl::serviceDiscovered);
    connect(mServiceDiscoveryAgent, &QBluetoothServiceDiscoveryAgent::finished, this, &BluetoothLinkProviderImpl::queryNextPairedDevice, Qt::QueuedConnection);
#endif
#ifdef Q_OS_WIN
    // On Windows, when a query fails the agent doesn't emit finished and stays active forever unless we stop it
    connect(mServiceDiscoveryAgent, &QBluetoothServiceDiscoveryAgent::errorOccurred, mServiceDiscoveryAgent, &QBluetoothServiceDiscoveryAgent::stop);
    connect(mServiceDiscoveryAgent, &QBluetoothServiceDiscoveryAgent::canceled, this, &BluetoothLinkProviderImpl::queryNextPairedDevice, Qt::QueuedConnection);
#endif

    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::ctor finished";
}

void BluetoothLinkProviderImpl::onStart()
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::onStart executed";
    tryToInitialise();
    onStartDiscovery();
}

// Scanning slows down Bluetooth traffic, and only finds devices that are in discoverable mode, which phones usually aren't.
// Look for KDE Connect in the paired devices instead, but only the ones the OS is connected to: looking for absent devices keeps the radio busy.
void BluetoothLinkProviderImpl::onStartDiscovery()
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::onStartDiscovery executed";
#if defined(Q_OS_MACOS)
    if (mServiceDiscoveryAgent->isActive()) {
        return;
    }
    mPairedDevicesToQuery = macosPairedDevices();
    queryNextPairedDevice();
#elif defined(Q_OS_WIN)
    if (mServiceDiscoveryAgent->isActive()) {
        return;
    }
    windowsPairedDevices().then(this, [this](const QList<QBluetoothAddress> &addresses) {
        mPairedDevicesToQuery = addresses;
        queryNextPairedDevice();
    });
#else
    // No need to query the services first: BlueZ already looks for ours when connecting
    bluezPairedDevices().then(this, [this](const QList<QBluetoothAddress> &addresses) {
        for (const QBluetoothAddress &address : addresses) {
            if (QBluetoothSocket *socket = createClientSocket(address)) {
                socket->connectToService(address, mServiceUuid);
            }
        }
    });
#endif
}

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
void BluetoothLinkProviderImpl::queryNextPairedDevice()
{
    if (mServiceDiscoveryAgent->isActive()) {
        return;
    }
    while (!mPairedDevicesToQuery.isEmpty()) {
        const QBluetoothAddress address = mPairedDevicesToQuery.takeFirst();
        if (mSockets.contains(address) || mConnectingSockets.value(address)) {
            continue;
        }
        // The agent doesn't report again the services it already knows, so we couldn't reconnect. This also clears the filter.
        mServiceDiscoveryAgent->clear();
        mServiceDiscoveryAgent->setUuidFilter(mServiceUuid);
        mServiceDiscoveryAgent->setRemoteAddress(address);
        mServiceDiscoveryAgent->start(QBluetoothServiceDiscoveryAgent::FullDiscovery);
        return;
    }
}
#endif

void BluetoothLinkProviderImpl::tryToInitialise()
{
    QBluetoothLocalDevice localDevice;
    if (!localDevice.isValid()) {
        qCWarning(KDECONNECT_CORE) << "No local bluetooth adapter found";
        return;
    }
    if (!mBluetoothServer) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::tryToInitialise re-setting up mBluetoothServer";

        mBluetoothServer = new QBluetoothServer(QBluetoothServiceInfo::RfcommProtocol, this);
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::tryToInitialise new mBluetoothServer completed";

        mBluetoothServer->setSecurityFlags(QBluetooth::Security::Encryption | QBluetooth::Security::Secure);
        connect(mBluetoothServer, &QBluetoothServer::newConnection, this, &BluetoothLinkProviderImpl::serverNewConnection);

        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::tryToInitialise About to start server listen";
        mKdeconnectService = mBluetoothServer->listen(mServiceUuid, QStringLiteral("KDE Connect"));

#ifdef Q_OS_MACOS
        // macOS keeps advertising the service after we exit. Other devices would find the old one, even
        // after we start again, and fail to connect to it.
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this]() {
            mKdeconnectService.unregisterService();
        });
#endif
    }
}

void BluetoothLinkProviderImpl::onStop()
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::onStop executed";
    if (!mBluetoothServer) {
        return;
    }

    mKdeconnectService.unregisterService();
    mBluetoothServer->close();
    mBluetoothServer->deleteLater();
}

void BluetoothLinkProviderImpl::onNetworkChange()
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::onNetworkChange executed";
    tryToInitialise();
}

void BluetoothLinkProviderImpl::connectError()
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::connectError executed";
    QBluetoothSocket *socket = qobject_cast<QBluetoothSocket *>(sender());
    if (!socket)
        return;

    qCWarning(KDECONNECT_CORE) << "Couldn't connect to bluetooth socket:" << socket->errorString();

    disconnect(socket, &QBluetoothSocket::connected, this, nullptr);
    disconnect(socket, &QBluetoothSocket::readyRead, this, nullptr);
    disconnect(socket, QOverload<QBluetoothSocket::SocketError>::of(&QBluetoothSocket::errorOccurred), this, nullptr);

    // Don't touch mSockets: this socket isn't there yet, but another one connected to the same device could be
    socket->deleteLater();
}

void BluetoothLinkProviderImpl::addLink(BluetoothDeviceLink *deviceLink, const QString &deviceId)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::addLink executed";
    // Delete the old link first, so Device never holds both
    delete mLinks.value(deviceId);
    mLinks[deviceId] = deviceLink;

    Q_EMIT connectionReceived(deviceLink);
}

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
void BluetoothLinkProviderImpl::serviceDiscovered(const QBluetoothServiceInfo &old_info)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::serviceDiscovered executed ";

    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::serviceDiscovered info: " << old_info.device().address() << old_info.serviceName()
                             << old_info.serviceDescription() << old_info.socketProtocol() << old_info.isValid() << old_info.isComplete()
                             << old_info.isRegistered() << old_info.serviceClassUuids();

    QBluetoothServiceInfo info = old_info;
    info.setServiceUuid(mServiceUuid);
    QBluetoothSocket *socket = createClientSocket(info.device().address());
    if (!socket) {
        return;
    }

    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::serviceDiscovered about to call connectToService";

    socket->connectToService(info);

    if (socket->error() != QBluetoothSocket::SocketError::NoSocketError) {
        qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl Socket connection error:" << socket->errorString();
    }
}
#endif

// Returns a socket ready to call connectToService() on it, or null if we are already connected or connecting to this device
QBluetoothSocket *BluetoothLinkProviderImpl::createClientSocket(const QBluetoothAddress &address)
{
    if (mSockets.contains(address)) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::createClientSocket sockets contains address, returning";
        return nullptr;
    }
    // A second socket to the same service can't work. On macOS, it even closes the first one when it times out.
    if (mConnectingSockets.value(address)) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::createClientSocket already connecting, returning";
        return nullptr;
    }

    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl Connecting to" << address;
    QBluetoothSocket *socket = new QBluetoothSocket(QBluetoothServiceInfo::RfcommProtocol);
    socket->setPreferredSecurityFlags(QBluetooth::Security::Encryption | QBluetooth::Security::Secure);
    mConnectingSockets[address] = socket;

    // Delay before sending data
    QPointer<QBluetoothSocket> deleteableSocket = socket;
    connect(socket, &QBluetoothSocket::connected, this, [this, deleteableSocket, address]() {
        QTimer::singleShot(500, this, [this, deleteableSocket, address]() {
            qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::createClientSocket after delay, executing clientConnected";
            clientConnected(deleteableSocket, address);
        });
    });
    connect(socket, QOverload<QBluetoothSocket::SocketError>::of(&QBluetoothSocket::errorOccurred), this, &BluetoothLinkProviderImpl::connectError);

    return socket;
}

// I'm the new device and I'm connected to the existing device. Time to get data.
void BluetoothLinkProviderImpl::clientConnected(QPointer<QBluetoothSocket> socket, const QBluetoothAddress &address)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::clientConnected executed";
    if (!socket)
        return;

    if (socket->state() != QBluetoothSocket::SocketState::ConnectedState) {
        qCWarning(KDECONNECT_CORE) << "Disconnected right after connecting";
        socket->deleteLater();
        return;
    }

    auto peer = socket->peerAddress();

    qCDebug(KDECONNECT_CORE) << "Connected to" << peer;

    if (mSockets.contains(socket->peerAddress())) {
        qCWarning(KDECONNECT_CORE) << "Duplicate connection to" << peer;
        socket->close();
        socket->deleteLater();
        return;
    }

    ConnectionMultiplexer *multiplexer = new ConnectionMultiplexer(socket, this);

    // No longer connecting. The socket can outlive the connection, so it would block the next attempts if it stayed here
    mConnectingSockets.remove(address);
    mSockets.insert(peer, multiplexer);
    disconnect(socket, nullptr, this, nullptr);

    auto channel = QSharedPointer<MultiplexChannel>{multiplexer->getDefaultChannel().release()};
    connect(channel.data(), &MultiplexChannel::readyRead, this, [this, peer, channel]() {
        clientIdentityReceived(peer, channel);
    });
    connect(channel.data(), &MultiplexChannel::aboutToClose, this, [this, peer, channel]() {
        socketDisconnected(peer, channel.data());
    });

    if (channel->bytesAvailable())
        clientIdentityReceived(peer, channel);
    if (!channel->isOpen())
        socketDisconnected(peer, channel.data());
}

// I'm the new device and the existing device sent me data.
void BluetoothLinkProviderImpl::clientIdentityReceived(const QBluetoothAddress &peer, QSharedPointer<MultiplexChannel> socket)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::clientIdentityReceived executed";

    const QByteArray identityArray = socket->readFullLine();
    if (identityArray.isEmpty()) {
        if (socket->partialLineSize() > MAX_IDENTITY_PACKET_SIZE) {
            qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl: Identity packet is too large";
            mSockets.take(peer)->deleteLater();
            socket->close();
        }
        return;
    }

    disconnect(socket.data(), &MultiplexChannel::readyRead, this, nullptr);

    NetworkPacket receivedPacket;
    bool success = NetworkPacket::unserialize(identityArray, &receivedPacket);

    if (!success || !DeviceInfo::isValidIdentityPacket(&receivedPacket)) {
        qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl: Invalid identity packet received";
        mSockets.take(peer)->deleteLater();
        socket->close();
        return;
    }

    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl Received identity packet from" << peer;

    QString certificateBody = receivedPacket.get<QString>(QStringLiteral("certificate"));
    if (certificateBody.startsWith(QStringLiteral("-----BEGIN CERTIFICATE-----")) == false) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl clientIdentityReceived Fixing PEM encoding";
        certificateBody = certificateBody.prepend(QStringLiteral("-----BEGIN CERTIFICATE-----\n")).append(QStringLiteral("\n-----END CERTIFICATE-----\n"));
    }
    QSslCertificate receivedCertificate(certificateBody.toLatin1());
    DeviceInfo deviceInfo = DeviceInfo::FromIdentityPacketAndCert(receivedPacket, receivedCertificate);
    if (!isCertificateValid(deviceInfo)) {
        mSockets.take(peer)->deleteLater();
        socket->close();
        return;
    }
    BluetoothDeviceLink *deviceLink = new BluetoothDeviceLink(deviceInfo, mParent, mSockets[peer], socket);

    DeviceInfo myDeviceInfo = KdeConnectConfig::instance().deviceInfo();
    NetworkPacket myIdentity = myDeviceInfo.toIdentityPacket();
    myIdentity.set(QStringLiteral("certificate"), QString::fromLatin1(myDeviceInfo.certificate.toPem()));
    success = deviceLink->sendPacket(myIdentity);

    if (success) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl Handshaking done (I'm the new device)";

        // We kill any possible link from this same device
        addLink(deviceLink, deviceInfo.id);

    } else {
        // Connection might be lost. Delete it.
        delete deviceLink;
    }

    // We don't delete the socket because now it's owned by the BluetoothDeviceLink
}

// I'm the existing device, a new device is kindly introducing itself.
void BluetoothLinkProviderImpl::serverNewConnection()
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::serverNewConnection executed";
    auto *server = qobject_cast<QBluetoothServer *>(sender());
    if (!server || server != mBluetoothServer) {
        qCDebug(KDECONNECT_CORE) << "Ignoring connection from a stale server";
        return;
    }

    while (server->hasPendingConnections()) {
        QBluetoothSocket *socket = server->nextPendingConnection();
        handleIncomingSocket(socket);
    }
}

void BluetoothLinkProviderImpl::handleIncomingSocket(QBluetoothSocket *socket)
{
    qCDebug(KDECONNECT_CORE) << socket->peerAddress() << "Received connection";

    QBluetoothAddress peer = socket->peerAddress();

    if (mSockets.contains(peer)) {
        qCDebug(KDECONNECT_CORE) << "Duplicate connection from" << peer;
        socket->close();
        socket->deleteLater();
        return;
    }

    ConnectionMultiplexer *multiplexer = new ConnectionMultiplexer(socket, this);

    qCDebug(KDECONNECT_CORE) << socket->peerAddress() << "Multiplexer Instantiated";

    mSockets.insert(peer, multiplexer);
    disconnect(socket, nullptr, this, nullptr);

    auto channel = QSharedPointer<MultiplexChannel>{multiplexer->getDefaultChannel().release()};
    connect(channel.data(), &MultiplexChannel::readyRead, this, [this, peer, channel]() {
        serverDataReceived(peer, channel);
    });
    connect(channel.data(), &MultiplexChannel::aboutToClose, this, [this, peer, channel]() {
        socketDisconnected(peer, channel.data());
    });

    if (!channel->isOpen()) {
        socketDisconnected(peer, channel.data());
        return;
    }

    qCDebug(KDECONNECT_CORE) << socket->peerAddress() << "Building and sending identity Packet ";

    DeviceInfo myDeviceInfo = KdeConnectConfig::instance().deviceInfo();
    NetworkPacket myIdentity = myDeviceInfo.toIdentityPacket();
    myIdentity.set(QStringLiteral("certificate"), QString::fromLatin1(myDeviceInfo.certificate.toPem()));
    auto identityPacket = myIdentity.serialize();

    channel->write(identityPacket);

    qCDebug(KDECONNECT_CORE) << "Sent identity packet on default channel to" << socket->peerAddress();
}

// I'm the existing device and this is the answer to my identity packet (data received)
void BluetoothLinkProviderImpl::serverDataReceived(const QBluetoothAddress &peer, QSharedPointer<MultiplexChannel> socket)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::serverDataReceived executed";
    if (!socket) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl::serverDataReceived but socket no longer exists";
        return;
    }

    const QByteArray identityArray = socket->readFullLine();
    if (identityArray.isEmpty()) {
        if (socket->partialLineSize() > MAX_IDENTITY_PACKET_SIZE) {
            qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl: Identity packet is too large";
            mSockets.take(peer)->deleteLater();
            socket->close();
        }
        return;
    }

    disconnect(socket.data(), &MultiplexChannel::readyRead, this, nullptr);

    NetworkPacket receivedPacket;
    bool success = NetworkPacket::unserialize(identityArray, &receivedPacket);

    if (!success || !DeviceInfo::isValidIdentityPacket(&receivedPacket)) {
        qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl: Invalid identity packet received";
        mSockets.take(peer)->deleteLater();
        socket->close();
        return;
    }

    qCDebug(KDECONNECT_CORE) << "Received identity packet from" << peer;

    QString certificateBody = receivedPacket.get<QString>(QStringLiteral("certificate"));
    if (certificateBody.startsWith(QStringLiteral("-----BEGIN CERTIFICATE-----")) == false) {
        qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl serverDataReceived remoteDeviceInfo fixing PEM encoding";
        certificateBody = certificateBody.prepend(QStringLiteral("-----BEGIN CERTIFICATE-----\n")).append(QStringLiteral("-----END CERTIFICATE-----\n"));
    }
    QSslCertificate receivedCertificate(certificateBody.toLatin1());
    DeviceInfo deviceInfo = DeviceInfo::FromIdentityPacketAndCert(receivedPacket, receivedCertificate);
    if (!isCertificateValid(deviceInfo)) {
        mSockets.take(peer)->deleteLater();
        socket->close();
        return;
    }
    BluetoothDeviceLink *deviceLink = new BluetoothDeviceLink(deviceInfo, mParent, mSockets[peer], socket);

    addLink(deviceLink, deviceInfo.id);
}

bool BluetoothLinkProviderImpl::isCertificateValid(const DeviceInfo &deviceInfo)
{
    QString certDeviceId = deviceInfo.certificate.subjectDisplayName();
    DBusHelper::filterNonExportableCharacters(certDeviceId);
    if (certDeviceId != deviceInfo.id) {
        qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl: DeviceID in cert doesn't match deviceID in identity packet." << deviceInfo.id << "vs"
                                   << certDeviceId;
        return false;
    }

    if (KdeConnectConfig::instance().trustedDevices().contains(deviceInfo.id)
        && deviceInfo.certificate != KdeConnectConfig::instance().getTrustedDeviceCertificate(deviceInfo.id)) {
        qCWarning(KDECONNECT_CORE) << "BluetoothLinkProviderImpl: Certificate doesn't match the one stored for trusted device" << deviceInfo.id;
        return false;
    }

    return true;
}

void BluetoothLinkProviderImpl::onLinkDestroyed(const QString &deviceId, DeviceLink *oldPtr)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl deviceLinkDestroyed" << deviceId;
    DeviceLink *link = mLinks.take(deviceId);
    Q_ASSERT(link == oldPtr);
}

void BluetoothLinkProviderImpl::socketDisconnected(const QBluetoothAddress &peer, MultiplexChannel *socket)
{
    qCDebug(KDECONNECT_CORE) << "BluetoothLinkProviderImpl socketDisconnected";
    disconnect(socket, nullptr, this, nullptr);
    qCDebug(KDECONNECT_CORE) << "socketDisconnected :: After calling disconnect";

    mSockets.remove(peer);
    qCDebug(KDECONNECT_CORE) << "socketDisconnected :: After calling remove";
}

BluetoothLinkProviderImpl::~BluetoothLinkProviderImpl()
{
}

#include "moc_bluetoothlinkproviderimpl.cpp"
