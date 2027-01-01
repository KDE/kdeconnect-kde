/**
 * SPDX-FileCopyrightText: 2026 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <QBluetoothSocket>
#include <QBluetoothUuid>
#include <QLocalServer>
#include <QTest>
#include <QUuid>
#include <QtEndian>

#include "core/backends/bluetooth/connectionmultiplexer.h"
#include "core/backends/bluetooth/multiplexchannel.h"
#include "core/backends/bluetooth/multiplexchannelstate.h"

static const QUuid DEFAULT_CHANNEL(QStringLiteral("a0d0aaf4-1072-4d81-aa35-902a954b1266"));

// The other end of the connection. Like Android, never writes more than what was requested.
class Peer
{
public:
    QLocalSocket *socket = nullptr;
    QHash<QUuid, int> credit;
    QSet<QUuid> closedChannels;

    void sendMessage(char type, const QUuid &channel, const QByteArray &data = {})
    {
        QByteArray message(3, 0);
        message[0] = type;
        qToBigEndian<quint16>(data.size(), message.data() + 1);
        socket->write(message + channel.toRfc4122() + data);
    }

    void readMessages()
    {
        buffer += socket->readAll();
        while (buffer.size() >= 19) {
            const int length = qFromBigEndian<quint16>(buffer.constData() + 1);
            if (buffer.size() < 19 + length) {
                return;
            }
            const QUuid channel = QUuid::fromRfc4122(buffer.mid(3, 16));
            if (buffer[0] == 2) {
                closedChannels.insert(channel);
            } else if (buffer[0] == 3) {
                credit[channel] += qFromBigEndian<quint16>(buffer.constData() + 19);
            }
            buffer.remove(0, 19 + length);
        }
    }

    // Returns false if the other end stops requesting data before everything is sent
    bool write(const QUuid &channel, QByteArray data)
    {
        while (!data.isEmpty()) {
            if (!QTest::qWaitFor(
                    [&] {
                        return credit.value(channel) > 0;
                    },
                    1000)) {
                return false;
            }
            const int amount = qMin<int>(credit[channel], data.size());
            sendMessage(4, channel, data.left(amount));
            credit[channel] -= amount;
            data.remove(0, amount);
        }
        return true;
    }

private:
    QByteArray buffer;
};

class BluetoothMultiplexerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        QLocalServer server;
        QVERIFY(server.listen(QStringLiteral("kdeconnect-multiplexertest-%1").arg(QCoreApplication::applicationPid())));
        m_socket = new QBluetoothSocket;
        m_socket->connectToServer(server.fullServerName());
        QVERIFY(server.waitForNewConnection(1000));
        QVERIFY(m_socket->waitForConnected(1000));

        m_peer = Peer();
        m_peer.socket = server.nextPendingConnection();
        m_peer.socket->setParent(this);
        connect(m_peer.socket, &QIODevice::readyRead, this, [this] {
            m_peer.readMessages();
        });

        m_multiplexer = new ConnectionMultiplexer(m_socket);
        m_channel = m_multiplexer->getDefaultChannel();
        m_lines.clear();
        connect(m_channel.get(), &QIODevice::readyRead, this, [this] {
            for (QByteArray line = m_channel->readFullLine(); !line.isEmpty(); line = m_channel->readFullLine()) {
                m_lines.append(line);
            }
        });
        m_peer.sendMessage(0, QUuid(), QByteArray::fromHex("00010001"));
    }

    void cleanup()
    {
        m_channel.reset();
        delete m_multiplexer;
        delete m_socket;
        delete m_peer.socket;
    }

    void testLongLines()
    {
        const QByteArrayList lines{
            QByteArray(MultiplexChannelState::BUFFER_SIZE, 'a') + '\n',
            QByteArray(3 * MultiplexChannelState::BUFFER_SIZE, 'b') + '\n',
            QByteArrayLiteral("short\n"),
        };
        QVERIFY(m_peer.write(DEFAULT_CHANNEL, lines.join()));
        QTRY_COMPARE(m_lines, lines);
        QCOMPARE(m_channel->partialLineSize(), 0);
    }

    void testDestroyedChannelIsClosed()
    {
        const QUuid payload = QUuid::createUuid();
        m_peer.sendMessage(1, payload);
        std::unique_ptr<MultiplexChannel> channel;
        QVERIFY(QTest::qWaitFor([&] {
            channel = m_multiplexer->getChannel(QBluetoothUuid(payload));
            return channel != nullptr;
        }));
        QVERIFY(!m_peer.closedChannels.contains(payload));

        channel.reset();
        QTRY_VERIFY(m_peer.closedChannels.contains(payload));

        // The rest of the connection still works
        QVERIFY(m_peer.write(DEFAULT_CHANNEL, QByteArrayLiteral("hello\n")));
        QTRY_COMPARE(m_lines, QByteArrayList{QByteArrayLiteral("hello\n")});
    }

private:
    QBluetoothSocket *m_socket = nullptr;
    ConnectionMultiplexer *m_multiplexer = nullptr;
    std::unique_ptr<MultiplexChannel> m_channel;
    Peer m_peer;
    QByteArrayList m_lines;
};

QTEST_GUILESS_MAIN(BluetoothMultiplexerTest)

#include "bluetoothmultiplexertest.moc"
