/**
 * SPDX-FileCopyrightText: 2016 Saikrishna Arcot <saiarcot895@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QBluetoothAddress>
#include <QBluetoothDeviceDiscoveryAgent>
#include <QBluetoothLocalDevice>
#include <QBluetoothServer>
#include <QBluetoothServiceDiscoveryAgent>
#include <QBluetoothSocket>
#include <QBluetoothUuid>
#include <QObject>
#include <QPointer>

#include "../devicelink.h"

class BluetoothDeviceLink;
class ConnectionMultiplexer;
class MultiplexChannel;
class BluetoothLinkProvider;

class BluetoothLinkProviderImpl : public QObject
{
    Q_OBJECT

public:
    explicit BluetoothLinkProviderImpl(BluetoothLinkProvider *parent = nullptr);

    ~BluetoothLinkProviderImpl() override;

public Q_SLOTS:
    virtual void onNetworkChange();
    virtual void onStart();
    virtual void onStop();
    virtual void onLinkDestroyed(const QString &deviceId, DeviceLink *oldPtr);
    void onStartDiscovery();
    void connectError();

private Q_SLOTS:
    void socketDisconnected(const QBluetoothAddress &peerAddress, MultiplexChannel *socket);

    void serverNewConnection();
    void serverDataReceived(const QBluetoothAddress &peerAddress, QSharedPointer<MultiplexChannel> socket);
    void clientConnected(QPointer<QBluetoothSocket> socket, const QBluetoothAddress &address);
    void clientIdentityReceived(const QBluetoothAddress &peerAddress, QSharedPointer<MultiplexChannel> socket);

Q_SIGNALS:
    void connectionReceived(DeviceLink *);

private:
    void addLink(BluetoothDeviceLink *deviceLink, const QString &deviceId);
    bool isCertificateValid(const DeviceInfo &deviceInfo);
    void tryToInitialise();
    void handleIncomingSocket(QBluetoothSocket *socket);
    QBluetoothSocket *createClientSocket(const QBluetoothAddress &address);
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    void serviceDiscovered(const QBluetoothServiceInfo &info);
    void queryNextPairedDevice();

    QBluetoothServiceDiscoveryAgent *mServiceDiscoveryAgent;
    QList<QBluetoothAddress> mPairedDevicesToQuery;
#endif

    QBluetoothUuid mServiceUuid;
    QPointer<QBluetoothServer> mBluetoothServer;
    QBluetoothServiceInfo mKdeconnectService;

    QMap<QString, DeviceLink *> mLinks;

    QMap<QBluetoothAddress, ConnectionMultiplexer *> mSockets;
    // Connection attempts in progress, until they are moved to mSockets. Null if the attempt failed.
    QMap<QBluetoothAddress, QPointer<QBluetoothSocket>> mConnectingSockets;
    BluetoothLinkProvider *mParent;
};
