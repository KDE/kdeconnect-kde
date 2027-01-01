/**
 * SPDX-FileCopyrightText: 2026 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <QObject>
#include <QSignalSpy>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTest>
#include <QUdpSocket>

#include <memory>

#include "core/backends/lan/landevicelink.h"
#include "core/backends/lan/lanlinkprovider.h"
#include "core/backends/lan/server.h"
#include "core/deviceinfo.h"
#include "core/kdeconnectconfig.h"
#include "core/networkpacket.h"
#include "core/sslhelper.h"

// Higher than any number the provider sends in the first connection, and it doesn't fit in 32 bits
static constexpr qint64 HIGH_NUMBER = Q_INT64_C(1) << 40;

// Connects a LanLinkProvider and a fake peer to each other at the same time
class TestLanCrossedConnections : public QObject
{
    Q_OBJECT
public:
    TestLanCrossedConnections()
    {
        QStandardPaths::setTestModeEnabled(true);
    }

private Q_SLOTS:
    void init()
    {
        m_provider = std::make_unique<LanLinkProvider>(true);
        m_provider->onStart();
        QVERIFY(m_provider->tcpPort() != 0);

        m_peerServer = std::make_unique<Server>();
        quint16 port = LanLinkProvider::MIN_TCP_PORT;
        while (!m_peerServer->listen(QHostAddress::LocalHost, port)) {
            ++port;
            QVERIFY(port <= LanLinkProvider::MAX_TCP_PORT);
        }

        createPeer();

        // Let the rate-limit entry created by receiving our own UDP broadcast expire
        QTest::qWait(600);
    }

    void cleanup()
    {
        m_provider->onStop();
        m_provider.reset();
        m_peerServer.reset();
    }

    void testCrossedConnections_data()
    {
        QTest::addColumn<bool>("peerConnectionIsHigher");
        QTest::addColumn<bool>("peerConnectionFinishesFirst");
        QTest::addColumn<int>("delay");

        QTest::newRow("peer connection is higher and first") << true << true << 0;
        QTest::newRow("peer connection is higher, ours is first") << true << false << 0;
        QTest::newRow("our connection is higher, the peer's is first") << false << true << 0;
        QTest::newRow("our connection is higher and first") << false << false << 0;
        QTest::newRow("peer connection is higher and much earlier") << true << true << 600;
        QTest::newRow("our connection is higher and much earlier") << false << false << 600;
    }

    // Regardless of the order and the time between them, we keep the connection with the highest number
    void testCrossedConnections()
    {
        QFETCH(bool, peerConnectionIsHigher);
        QFETCH(bool, peerConnectionFinishesFirst);
        QFETCH(int, delay);

        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(startedByUs);
        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);

        QSslSocket *higher = peerConnectionIsHigher ? startedByPeer.get() : startedByUs.get();
        QSslSocket *lower = peerConnectionIsHigher ? startedByUs.get() : startedByPeer.get();
        const bool higherFinishesFirst = peerConnectionIsHigher == peerConnectionFinishesFirst;
        if (higherFinishesFirst) {
            QVERIFY(finishHandshake(higher, HIGH_NUMBER));
            QTest::qWait(delay);
            QVERIFY(finishHandshake(lower, 1));
        } else {
            QVERIFY(finishHandshake(lower, 1));
            QTest::qWait(delay);
            QVERIFY(finishHandshake(higher, HIGH_NUMBER));
        }

        verifyKept(higher, lower);
    }

    void testPeerWithoutTieBreak_data()
    {
        QTest::addColumn<bool>("peerConnectionFinishesFirst");

        QTest::newRow("peer connection first") << true;
        QTest::newRow("our connection first") << false;
    }

    // Devices without the tie-break always keep the newest connection, so we have to do the same
    void testPeerWithoutTieBreak()
    {
        QFETCH(bool, peerConnectionFinishesFirst);
        m_peerSupportsTieBreak = false;

        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(startedByUs);
        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);

        QSslSocket *first = peerConnectionFinishesFirst ? startedByPeer.get() : startedByUs.get();
        QSslSocket *second = peerConnectionFinishesFirst ? startedByUs.get() : startedByPeer.get();
        QVERIFY(finishHandshake(first, {}));
        QVERIFY(finishHandshake(second, {}));

        verifyKept(second, first);
    }

    void testInvalidNumber_data()
    {
        QTest::addColumn<QVariant>("number");

        QTest::newRow("zero") << QVariant(0);
        QTest::newRow("negative") << QVariant(-1);
        QTest::newRow("too large") << QVariant(LanDeviceLink::MAX_CONNECTION_NUMBER + 1);
        QTest::newRow("much too large") << QVariant(1e300);
        QTest::newRow("not an integer") << QVariant(1.5);
        QTest::newRow("string") << QVariant(QStringLiteral("5"));
        QTest::newRow("boolean") << QVariant(true);
    }

    // It's the same as not sending it, so the newest connection is used
    void testInvalidNumber()
    {
        QFETCH(QVariant, number);

        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(startedByUs);
        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);

        QVERIFY(finishHandshake(startedByPeer.get(), HIGH_NUMBER));
        QVERIFY(finishHandshake(startedByUs.get(), number));

        verifyKept(startedByUs.get(), startedByPeer.get());
    }

    // The peer can't force us to keep a connection by sending the highest possible number
    void testReplaceConnectionWithMaximumNumber()
    {
        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(startedByUs);
        QVERIFY(finishHandshake(startedByUs.get(), LanDeviceLink::MAX_CONNECTION_NUMBER));

        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);
        QCOMPARE(m_receivedNumbers[startedByPeer.get()], 0);
        QVERIFY(finishHandshake(startedByPeer.get(), 1));

        verifyKept(startedByPeer.get(), startedByUs.get());
    }

    // Both devices connect to each other because of the other's UDP packet
    void testSimultaneousUdpDiscovery()
    {
        std::unique_ptr<QSslSocket> startedByUs(connectFromProviderViaUdp());
        QVERIFY(startedByUs);
        std::unique_ptr<QSslSocket> startedByPeer(tryConnectFromPeer());
        QVERIFY(startedByPeer);

        QVERIFY(finishHandshake(startedByUs.get(), HIGH_NUMBER));
        QVERIFY(finishHandshake(startedByPeer.get(), 1));

        verifyKept(startedByUs.get(), startedByPeer.get());
    }

    // If the peer is already connecting to us, we don't need to connect to it
    void testDiscoveryAfterPeerConnection()
    {
        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);
        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(!startedByUs);

        // The rate limit has expired
        startedByUs.reset(connectFromProvider());
        QVERIFY(startedByUs);
    }

    // Without the tie-break we can't handle both connections, so we reject the one we receive
    void testSimultaneousUdpDiscoveryWithoutTieBreak()
    {
        m_peerSupportsTieBreak = false;

        std::unique_ptr<QSslSocket> startedByUs(connectFromProviderViaUdp());
        QVERIFY(startedByUs);
        std::unique_ptr<QSslSocket> startedByPeer(tryConnectFromPeer());
        QVERIFY(!startedByPeer);
    }

    // A connection started after the current one always replaces it, even if the peer sends a lower number
    void testReplaceEstablishedConnection()
    {
        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(startedByUs);
        QVERIFY(finishHandshake(startedByUs.get(), HIGH_NUMBER));

        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);
        QVERIFY(m_receivedNumbers[startedByPeer.get()] > HIGH_NUMBER);
        QVERIFY(finishHandshake(startedByPeer.get(), 1));

        verifyKept(startedByPeer.get(), startedByUs.get());
    }

    void testPeerAlreadyUsingOneConnection_data()
    {
        QTest::addColumn<bool>("oldestFinishesFirst");

        QTest::newRow("oldest connection first") << true;
        QTest::newRow("newest connection first") << false;
    }

    // The peer was using our connection when it sent its identity in the other one, so the other one is the newest
    void testPeerAlreadyUsingOneConnection()
    {
        QFETCH(bool, oldestFinishesFirst);

        std::unique_ptr<QSslSocket> startedByUs(connectFromProvider());
        QVERIFY(startedByUs);
        std::unique_ptr<QSslSocket> startedByPeer(connectFromPeer());
        QVERIFY(startedByPeer);

        const qint64 newestNumber = m_receivedNumbers[startedByUs.get()] + 1;
        if (oldestFinishesFirst) {
            QVERIFY(finishHandshake(startedByUs.get(), 1));
            QVERIFY(finishHandshake(startedByPeer.get(), newestNumber));
        } else {
            QVERIFY(finishHandshake(startedByPeer.get(), newestNumber));
            QVERIFY(finishHandshake(startedByUs.get(), 1));
        }

        verifyKept(startedByPeer.get(), startedByUs.get());
    }

    void testOverlappingConnectionsFromSameDevice_data()
    {
        QTest::addColumn<bool>("firstIsHigher");

        QTest::newRow("first is higher") << true;
        QTest::newRow("second is higher") << false;
    }

    void testOverlappingConnectionsFromSameDevice()
    {
        QFETCH(bool, firstIsHigher);

        std::unique_ptr<QSslSocket> first(connectFromProvider());
        QVERIFY(first);
        // Wait for the rate limit before finishing the first handshake, so neither is in use when the other starts
        QTest::qWait(600);
        std::unique_ptr<QSslSocket> second(connectFromProvider());
        QVERIFY(second);

        QVERIFY(finishHandshake(first.get(), firstIsHigher ? HIGH_NUMBER : 1));
        QVERIFY(finishHandshake(second.get(), firstIsHigher ? 1 : HIGH_NUMBER));

        verifyKept(firstIsHigher ? first.get() : second.get(), firstIsHigher ? second.get() : first.get());
    }

private:
    void createPeer()
    {
        const QString peerId(32, QLatin1Char('0'));
        m_peerKey = SslHelper::generateEcPrivateKey();
        const QSslCertificate certificate = SslHelper::generateSelfSignedCertificate(m_peerKey, peerId);
        m_peerInfo = std::make_unique<DeviceInfo>(peerId, certificate, QStringLiteral("Fake peer"), DeviceType::Desktop, NetworkPacket::s_protocolVersion);
        m_peerSupportsTieBreak = true;
        m_receivedNumbers.clear();
    }

    void configurePeerSocket(QSslSocket *socket)
    {
        QSslConfiguration sslConfig;
        sslConfig.setLocalCertificate(m_peerInfo->certificate);
        sslConfig.setPrivateKey(m_peerKey);
        sslConfig.setPeerVerifyMode(QSslSocket::QueryPeer);
        socket->setSslConfiguration(sslConfig);
    }

    // Returns the peer's end of an encrypted connection started by the provider, or null on failure
    QSslSocket *connectFromProvider()
    {
        QSignalSpy newConnectionSpy(m_peerServer.get(), &QTcpServer::newConnection);
        m_provider->deviceDiscovered(QHostAddress::LocalHost, m_peerServer->serverPort(), m_peerInfo->id, NetworkPacket::s_protocolVersion);
        return acceptFromProvider(newConnectionSpy);
    }

    // Same as connectFromProvider(), but the provider discovers the peer via UDP
    QSslSocket *connectFromProviderViaUdp()
    {
        QSignalSpy newConnectionSpy(m_peerServer.get(), &QTcpServer::newConnection);
        QUdpSocket udpSocket;
        const QByteArray packet = m_peerInfo->toUdpDiscoveryPacket(m_peerServer->serverPort()).serialize();
        udpSocket.writeDatagram(packet, QHostAddress::LocalHost, LanLinkProvider::UDP_PORT);
        return acceptFromProvider(newConnectionSpy);
    }

    QSslSocket *acceptFromProvider(QSignalSpy &newConnectionSpy)
    {
        if (!newConnectionSpy.wait(1000)) {
            return nullptr;
        }

        std::unique_ptr<QSslSocket> socket(m_peerServer->nextPendingConnection());
        socket->setParent(nullptr);
        if (!QTest::qWaitFor([&socket] {
                return socket->canReadLine();
            })) {
            return nullptr;
        }
        socket->readLine(); // The connection packet

        configurePeerSocket(socket.get());
        socket->startClientEncryption();
        if (!waitForIdentity(socket.get())) {
            return nullptr;
        }
        return socket.release();
    }

    // Returns the peer's end of an encrypted connection started by the peer, or null on failure
    QSslSocket *connectFromPeer()
    {
        QSslSocket *socket = tryConnectFromPeer();
        if (!socket) {
            // Any other packet from localhost can make us hit the rate limit, try again once it expires
            QTest::qWait(600);
            socket = tryConnectFromPeer();
        }
        return socket;
    }

    QSslSocket *tryConnectFromPeer()
    {
        auto socket = std::make_unique<QSslSocket>();
        socket->connectToHost(QHostAddress::LocalHost, m_provider->tcpPort());
        if (!socket->waitForConnected(1000)) {
            return nullptr;
        }
        NetworkPacket packet = m_peerInfo->toConnectionPacket(KdeConnectConfig::instance().deviceId(), NetworkPacket::s_protocolVersion);
        if (m_peerSupportsTieBreak) {
            packet.set(QStringLiteral("supportsTieBreak"), true);
        }
        socket->write(packet.serialize());
        socket->waitForBytesWritten();

        configurePeerSocket(socket.get());
        socket->startServerEncryption();
        if (!waitForIdentity(socket.get())) {
            return nullptr;
        }
        return socket.release();
    }

    // Waits for the provider's identity, which it sends once its end is encrypted
    bool waitForIdentity(QSslSocket *socket)
    {
        const auto isReady = [socket] {
            return socket->isEncrypted() && socket->canReadLine();
        };
        const bool finished = QTest::qWaitFor([socket, isReady] {
            return isReady() || socket->state() != QAbstractSocket::ConnectedState;
        });
        NetworkPacket identity;
        if (!finished || !isReady() || !NetworkPacket::unserialize(socket->readLine(), &identity)) {
            return false;
        }
        m_receivedNumbers[socket] = identity.get<qint64>(QStringLiteral("connectionNumber"), 0);
        return true;
    }

    // The provider adds the link when it receives the peer's identity
    bool finishHandshake(QSslSocket *socket, const QVariant &connectionNumber)
    {
        NetworkPacket identity = m_peerInfo->toIdentityPacket();
        if (connectionNumber.isValid()) {
            identity.set(QStringLiteral("connectionNumber"), connectionNumber);
        }
        socket->write(identity.serialize());
        const bool success = socket->waitForBytesWritten();
        QTest::qWait(50);
        return success;
    }

    void verifyKept(QSslSocket *kept, QSslSocket *closed)
    {
        QTRY_COMPARE(closed->state(), QAbstractSocket::UnconnectedState);
        QTest::qWait(100);
        QCOMPARE(kept->state(), QAbstractSocket::ConnectedState);
    }

    std::unique_ptr<LanLinkProvider> m_provider;
    std::unique_ptr<Server> m_peerServer;
    std::unique_ptr<DeviceInfo> m_peerInfo;
    QSslKey m_peerKey;
    bool m_peerSupportsTieBreak = true;
    QHash<QSslSocket *, qint64> m_receivedNumbers; // The ones sent by the provider, 0 if it didn't send it
};

QTEST_MAIN(TestLanCrossedConnections);

#include "lancrossedconnectionstest.moc"
