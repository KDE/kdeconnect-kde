/**
 * SPDX-FileCopyrightText: 2013 Albert Vaca <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#ifndef LANLINKPROVIDER_H
#define LANLINKPROVIDER_H

#include <memory>

#include <QNetworkInformation>
#include <QObject>
#include <QSslSocket>
#include <QTcpServer>
#include <QTimer>
#include <QUdpSocket>

#include "backends/linkprovider.h"
#include "kdeconnectcore_export.h"
#include "landevicelink.h"
#include "mdnsdiscovery.h"
#include "server.h"

class KDECONNECTCORE_EXPORT LanLinkProvider : public LinkProvider
{
    Q_OBJECT

public:
    /**
     * @param testMode Some special overrides needed while testing
     */
    LanLinkProvider(bool testMode = false, bool disabled = false);
    ~LanLinkProvider() override;

    QString id() const override
    {
        return QStringLiteral("lan");
    }

    QString displayName() const override
    {
        return i18nc("@info", "LAN");
    }

    int priority() override
    {
        return 20;
    }

    void enable() override;
    void disable() override;

    void deviceDiscovered(const QHostAddress &address, int port, const QString &deviceId, int protocolVersion);

    static void configureSslSocket(QSslSocket *socket, const QString &deviceId, bool isDeviceTrusted);
    static void configureSocket(QSslSocket *socket);
    static void enableKeepAlive(QSslSocket *socket);

    /**
     * Converts IPv4-mapped IPv6 addresses (eg: from dual-stack sockets) to their IPv4 form, and returns any other address as is
     */
    static QHostAddress normalizeAddress(const QHostAddress &address);

#ifdef BUILD_TESTING
    // Must be called before onStart()
    void testSetLoopbackAddress(const QHostAddress &address)
    {
        m_testLoopbackAddress = address;
    }
#endif

    uint16_t tcpPort() const
    {
        return m_tcpPort;
    }

    /**
     * This is the default UDP port both for broadcasting and receiving identity packets
     */
    const static quint16 UDP_PORT = 1716;
    const static quint16 MIN_TCP_PORT = 1716;
    const static quint16 MAX_TCP_PORT = 1764;

public Q_SLOTS:
    void onNetworkChange() override;
    void onLinkDestroyed(const QString &deviceId, DeviceLink *oldPtr) override;
    void onStart() override;
    void onStop() override;
    void tcpSocketConnected(QSslSocket *socket, const QString &deviceId, int protocolVersion);
    void encrypted(QSslSocket *socket, const QString &deviceId, int protocolVersion);
    void recoverConnectionError(QHostAddress address);

private Q_SLOTS:
    void udpBroadcastReceived();
    void newTcpConnection();
    void tcpPacketReceived();
    void sslErrors(const QList<QSslError> &errors);
    void debouncedOnNetworkChange();

private:
    void addLink(QSslSocket *socket, const DeviceInfo &deviceInfo, qint64 connectionNumber);
    QList<QHostAddress> getBroadcastAddresses();
    void sendUdpDiscoveryPacket(const QList<QHostAddress> &addresses);
    void broadcastUdpDiscoveryPacket();
    bool isProtocolDowngrade(const QString &deviceId, int protocolVersion) const;
    bool rateLimitUdpByIp(const QHostAddress &address);
    bool rateLimitTcpByIp(const QHostAddress &address);
    bool rateLimitByDeviceId(const QString &deviceId);

    Server *m_server;
    QUdpSocket m_udpSocket;
    quint16 m_tcpPort;

    QMap<QString, LanDeviceLink *> m_links;

    QMap<QString, qint64> m_lastConnectionTimeByDeviceId;
    qint64 m_lastConnectionTimeByDeviceIdCleanup = 0;
    QHash<QHostAddress, qint64> m_lastUdpTimeByIp;
    qint64 m_lastUdpTimeByIpCleanup = 0;
    QHash<QHostAddress, qint64> m_lastTcpTimeByIp;
    qint64 m_lastTcpTimeByIpCleanup = 0;
    const bool m_testMode;
    QHostAddress m_testLoopbackAddress = QHostAddress::LocalHost;
    QTimer m_combineNetworkChangeTimer;

    bool m_disabled;

    MdnsDiscovery *m_mdnsDiscovery = nullptr;
};

#endif
