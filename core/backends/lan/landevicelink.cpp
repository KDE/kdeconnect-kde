/**
 * SPDX-FileCopyrightText: 2013 Albert Vaca <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "landevicelink.h"

#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QTimer>

#include <KLocalizedString>

#include <algorithm>

#include "backends/linkprovider.h"
#include "core_debug.h"
#include "daemon.h"
#include "kdeconnectconfig.h"
#include "lanlinkprovider.h"
#include "plugins/share/shareplugin.h"

static const int MAX_PACKET_SIZE = 32 * 1024 * 1024;
static const int MAX_UNPAIRED_PACKET_SIZE = 64 * 1024;

LanDeviceLink::LanDeviceLink(const DeviceInfo &deviceInfo, LanLinkProvider *parent, QSslSocket *socket, qint64 connectionNumber)
    : DeviceLink(deviceInfo.id, parent)
    , m_socket(nullptr)
    , m_deviceInfo(deviceInfo)
{
    reset(socket, deviceInfo, connectionNumber);
}

void LanDeviceLink::reset(QSslSocket *socket, const DeviceInfo &deviceInfo, qint64 connectionNumber)
{
    m_deviceInfo = deviceInfo;

    if (m_socket) {
        disconnect(m_socket, &QAbstractSocket::disconnected, this, nullptr);
        delete m_socket;
    }

    m_socket = socket;
    m_connectionNumber = connectionNumber;
    socket->setParent(this);

    connect(socket, &QAbstractSocket::disconnected, this, [this, socket]() {
        QTimer::singleShot(0, this, [this, socket]() {
            if (m_socket == socket) {
                delete this;
            }
        });
    });
    connect(socket, &QAbstractSocket::readyRead, this, &LanDeviceLink::dataReceived);

    if (socket->bytesAvailable() > 0) {
        // Packets that arrived together with the identity packet are already buffered and won't trigger readyRead
        QMetaObject::invokeMethod(this, &LanDeviceLink::dataReceived, Qt::QueuedConnection);
    }
}

qint64 LanDeviceLink::generateConnectionNumber(qint64 currentNumber)
{
    const qint64 number = currentNumber + 1 + QRandomGenerator::global()->bounded(MAX_CONNECTION_NUMBER_STEP);
    return number <= MAX_CONNECTION_NUMBER ? number : 0;
}

qint64 LanDeviceLink::combineConnectionNumbers(qint64 sent, qint64 received)
{
    if (sent <= 0 || received <= 0 || received > MAX_CONNECTION_NUMBER) {
        return 0;
    }
    return std::max(sent, received);
}

bool LanDeviceLink::shouldKeepCurrentConnection(qint64 currentNumber, qint64 newNumber)
{
    return newNumber != 0 && currentNumber > newNumber;
}

bool LanDeviceLink::shouldKeepCurrentConnection(qint64 newNumber) const
{
    return m_socket->state() == QAbstractSocket::ConnectedState && shouldKeepCurrentConnection(m_connectionNumber, newNumber);
}

QHostAddress LanDeviceLink::hostAddress() const
{
    if (!m_socket) {
        return QHostAddress::Null;
    }
    return LanLinkProvider::normalizeAddress(m_socket->peerAddress());
}

bool LanDeviceLink::sendPacket(NetworkPacket &np)
{
    // FIXME: Remove packet-type-specific logic from the link
    if (np.type() == PACKET_TYPE_SHARE_REQUEST && np.payload()) {
        // A new file to share (even one with no payload, like an empty file, which still has a
        // payload device attached by SharePlugin::shareUrl() even though its size is 0). This
        // goes through the composite job so it gets counted and sequenced with the others.
        // Note: CompositeUploadJob strips the payload device before re-sending this packet as a
        // header once it's this file's turn, so that re-send falls through to the plain write
        // below instead of being mistaken for another new file and re-enqueued.
        Device *device = Daemon::instance()->getDevice(deviceId());
        if (device == nullptr) {
            qCWarning(KDECONNECT_CORE) << "Device disconnected" << deviceId();
            return false;
        }

        if (!m_compositeUploadJob || !m_compositeUploadJob->isRunning()) {
            m_compositeUploadJob = new CompositeUploadJob(device, true);
        }

        m_compositeUploadJob->addSubjob(new UploadJob(np));

        if (!m_compositeUploadJob->isRunning()) {
            m_compositeUploadJob->start();
        }

        return true;
    } else if (np.payload() && np.hasPayload()) { // Infinite stream
        Device *device = Daemon::instance()->getDevice(deviceId());
        if (device == nullptr) {
            qCWarning(KDECONNECT_CORE) << "Device disconnected" << deviceId();
            return false;
        }

        CompositeUploadJob *fireAndForgetJob = new CompositeUploadJob(device, false);
        fireAndForgetJob->addSubjob(new UploadJob(np));
        fireAndForgetJob->start();

        return true;
    } else {
        int written = m_socket->write(np.serialize());

        // Actually we can't detect if a packet is received or not. We keep TCP
        //"ESTABLISHED" connections that look legit (return true when we use them),
        // but that are actually broken (until keepalive detects that they are down).
        return (written != -1);
    }
}

void LanDeviceLink::dataReceived()
{
    if (!m_socket->canReadLine() && m_socket->bytesAvailable() > MAX_UNPAIRED_PACKET_SIZE) {
        if (!KdeConnectConfig::instance().trustedDevices().contains(deviceId())) {
            qCWarning(KDECONNECT_CORE) << "Packet from unpaired device is too large, closing connection" << deviceId();
            m_socket->abort();
            return;
        }
        if (m_socket->bytesAvailable() > MAX_PACKET_SIZE) {
            qCWarning(KDECONNECT_CORE) << "Discarding packet that's too large";
            m_socket->readAll();
        }
    }
    while (m_socket->canReadLine()) {
        NetworkPacket packet;
        // Don't store the line in a variable, so it's freed before the plugins handle the packet
        bool success = NetworkPacket::unserialize(m_socket->readLine(), &packet);
        if (!success) {
            // unserialize already logs
            continue;
        }

        // qCDebug(KDECONNECT_CORE) << "LanDeviceLink dataReceived" << packet;

        if (packet.hasPayloadTransferInfo()) {
            // qCDebug(KDECONNECT_CORE) << "HasPayloadTransferInfo";
            const QVariantMap transferInfo = packet.payloadTransferInfo();

            QSharedPointer<QSslSocket> socket(new QSslSocket);
            socket->setProxy(QNetworkProxy::NoProxy);

            LanLinkProvider::configureSslSocket(socket.data(), deviceId(), true);

            // emit readChannelFinished when the socket gets disconnected. This seems to be a bug in upstream QSslSocket.
            // Needs investigation and upstreaming of the fix. QTBUG-62257
            connect(socket.data(), &QAbstractSocket::disconnected, socket.data(), &QAbstractSocket::readChannelFinished);
            connect(socket.data(), &QAbstractSocket::connected, socket.data(), [socket = socket.data()]() {
                LanLinkProvider::enableKeepAlive(socket);
            });

            const QString address = m_socket->peerAddress().toString();
            const quint16 port = transferInfo[QStringLiteral("port")].toInt();
            socket->connectToHostEncrypted(address, port, QIODevice::ReadWrite);
            packet.setPayload(socket, packet.payloadSize());
        }

        Q_EMIT receivedPacket(packet);
    }
}

#include "moc_landevicelink.cpp"
