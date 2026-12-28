/**
 * SPDX-FileCopyrightText: 2016 Saikrishna Arcot <saiarcot895@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "bluetoothdevicelink.h"

#include "../linkprovider.h"
#include "bluetoothlinkprovider.h"
#include "bluetoothuploadjob.h"
#include "connectionmultiplexer.h"
#include "core_debug.h"
#include "kdeconnectconfig.h"
#include "multiplexchannel.h"

static const int MAX_PACKET_SIZE = 32 * 1024 * 1024;
static const int MAX_UNPAIRED_PACKET_SIZE = 64 * 1024;

BluetoothDeviceLink::BluetoothDeviceLink(const DeviceInfo &deviceInfo,
                                         BluetoothLinkProvider *parent,
                                         ConnectionMultiplexer *connection,
                                         QSharedPointer<MultiplexChannel> socket)
    : DeviceLink(deviceInfo.id, parent)
    , mConnection(connection)
    , mChannel(socket)
    , mDeviceInfo(deviceInfo)
{
    connect(socket.data(), &QIODevice::readyRead, this, &BluetoothDeviceLink::dataReceived);

    // We take ownership of the connection.
    // When the link provider destroys us,
    // the socket (and the reader) will be
    // destroyed as well
    mConnection->setParent(this);
    connect(socket.data(), &MultiplexChannel::aboutToClose, this, &QObject::deleteLater);
}

QString BluetoothDeviceLink::address() const
{
    return mConnection->address().toString();
}

bool BluetoothDeviceLink::sendPacket(NetworkPacket &np)
{
    if (np.hasPayload()) {
        BluetoothUploadJob *uploadJob = new BluetoothUploadJob(np.payload(), mConnection, this);
        if (!uploadJob->start()) {
            return false;
        }
        np.setPayloadTransferInfo(uploadJob->transferInfo());
    }
    // TODO: handle too-big packets
    int written = mChannel->write(np.serialize());
    return (written != -1);
}

void BluetoothDeviceLink::dataReceived()
{
    while (true) {
        QByteArray line = mChannel->readFullLine();
        if (line.isEmpty()) {
            break;
        }

        NetworkPacket packet;
        bool success = NetworkPacket::unserialize(line, &packet);
        line = QByteArray(); // Free it before the plugins handle the packet
        if (!success) {
            // unserialize already logs
            continue;
        }

        // qCDebug(KDECONNECT_CORE) << "BluetoothDeviceLink dataReceived" << packet;

        if (packet.hasPayloadTransferInfo()) {
            const QBluetoothUuid id{packet.payloadTransferInfo().value(QStringLiteral("uuid")).toString()};
            packet.setPayload(QSharedPointer<MultiplexChannel>{mConnection->getChannel(id).release()}, packet.payloadSize());
        }

        Q_EMIT receivedPacket(packet);
    }

    const qint64 pendingSize = mChannel->partialLineSize();
    if (pendingSize > MAX_PACKET_SIZE || (pendingSize > MAX_UNPAIRED_PACKET_SIZE && !KdeConnectConfig::instance().trustedDevices().contains(deviceId()))) {
        qCWarning(KDECONNECT_CORE) << "Received a packet that's too large, closing connection" << deviceId();
        mChannel->close();
    }
}

#include "moc_bluetoothdevicelink.cpp"
