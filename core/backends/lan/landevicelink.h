/**
 * SPDX-FileCopyrightText: 2013 Albert Vaca <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#ifndef LANDEVICELINK_H
#define LANDEVICELINK_H

#include <QObject>
#include <QPointer>
#include <QSslSocket>
#include <QString>

#include "backends/devicelink.h"
#include "compositeuploadjob.h"
#include "deviceinfo.h"
#include "uploadjob.h"
#include <kdeconnectcore_export.h>

class LanLinkProvider;

class KDECONNECTCORE_EXPORT LanDeviceLink : public DeviceLink
{
    Q_OBJECT

public:
    LanDeviceLink(const DeviceInfo &deviceInfo, LanLinkProvider *parent, QSslSocket *socket, qint64 connectionNumber);
    void reset(QSslSocket *socket, const DeviceInfo &deviceInfo, qint64 connectionNumber);

    /**
     * When two devices connect to each other at the same time, each can see a different socket as the newest and close the other.
     * To avoid it, both keep the connection with the highest number. In each connection, both devices send a random number higher
     * than the number of the connection they are using, if any, and the highest of the two is the number of the new connection.
     * This way a connection started later always has a higher number. The Android and iOS apps must follow the same rules.
     *
     * Connections have no number (0) if the other device doesn't support this. In that case we use the newest.
     */
    static constexpr qint64 MAX_CONNECTION_NUMBER = (Q_INT64_C(1) << 53) - 1; // Larger integers aren't exact in JSON
    static constexpr quint32 MAX_CONNECTION_NUMBER_STEP = 1u << 31;
    static qint64 generateConnectionNumber(qint64 currentNumber); // Returns 0 if it would be too large
    static qint64 combineConnectionNumbers(qint64 sent, qint64 received); // Returns 0 if any of them isn't valid
    static bool shouldKeepCurrentConnection(qint64 currentNumber, qint64 newNumber);
    bool shouldKeepCurrentConnection(qint64 newNumber) const;

    qint64 connectionNumber() const
    {
        return m_connectionNumber;
    }

    bool sendPacket(NetworkPacket &np) override;

    DeviceInfo deviceInfo() const override
    {
        return m_deviceInfo;
    }

    QString address() const override
    {
        return hostAddress().toString();
    }

    QHostAddress hostAddress() const;

private Q_SLOTS:
    void dataReceived();

private:
    QSslSocket *m_socket;
    qint64 m_connectionNumber = 0;
    QPointer<CompositeUploadJob> m_compositeUploadJob;
    DeviceInfo m_deviceInfo;
};

#endif
