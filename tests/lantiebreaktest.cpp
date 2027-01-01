/**
 * SPDX-FileCopyrightText: 2026 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <QObject>
#include <QTest>

#include <array>

#include "core/backends/lan/landevicelink.h"

static constexpr qint64 MAX_NUMBER = LanDeviceLink::MAX_CONNECTION_NUMBER;

// Two devices and the connections between them, without using the network
struct Simulation {
    struct Connection {
        std::array<qint64, 2> steps; // The random number each device adds to the number of its current connection
        std::array<qint64, 2> sentNumbers = {};
        std::array<bool, 2> finished = {};
    };

    int connectionCount;
    std::array<qint64, 2> links = {}; // The number of the connection each device is using
    std::array<Connection, 3> connections = {{{{5, 1}}, {{2, 6}}, {{3, 4}}}};
    std::array<int, 12> events = {};
    int eventCount = 0;

    bool canSend(int device, int i) const
    {
        return connections[i].sentNumbers[device] == 0;
    }

    void send(int device, int i)
    {
        connections[i].sentNumbers[device] = links[device] + connections[i].steps[device];
        events[eventCount++] = i * 4 + device;
    }

    bool canFinish(int device, int i) const
    {
        const Connection &connection = connections[i];
        return connection.sentNumbers[0] != 0 && connection.sentNumbers[1] != 0 && !connection.finished[device];
    }

    void finish(int device, int i)
    {
        Connection &connection = connections[i];
        connection.finished[device] = true;
        const qint64 number = LanDeviceLink::combineConnectionNumbers(connection.sentNumbers[device], connection.sentNumbers[1 - device]);
        if (!LanDeviceLink::shouldKeepCurrentConnection(links[device], number)) {
            links[device] = number;
        }
        events[eventCount++] = i * 4 + 2 + device;
    }

    QString log() const
    {
        QStringList log;
        for (int i = 0; i < eventCount; ++i) {
            const QLatin1String action(events[i] & 2 ? "finishes" : "sends");
            log.append(QStringLiteral("%1 %2 %3").arg(events[i] & 1 ? u'B' : u'A').arg(action).arg(events[i] / 4));
        }
        return log.join(QStringLiteral(", "));
    }
};

class TestLanTieBreak : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testAllOrderings_data()
    {
        QTest::addColumn<int>("connectionCount");
        QTest::addColumn<qint64>("numberOfA");
        QTest::addColumn<qint64>("numberOfB");
        QTest::addColumn<int>("expectedOrderings");

        // The 2 sends of each connection go before its 2 finishes: 8! / (4! ^ 2) * (2 * 2) ^ 2, and 12! / (4! ^ 3) * (2 * 2) ^ 3
        for (const auto &[connectionCount, orderings] : {std::pair(2, 1120), std::pair(3, 2217600)}) {
            QTest::addRow("%d connections, no previous link", connectionCount) << connectionCount << qint64(0) << qint64(0) << orderings;
            QTest::addRow("%d connections, previous link", connectionCount) << connectionCount << qint64(100) << qint64(100) << orderings;
            QTest::addRow("%d connections, only A has a previous link", connectionCount) << connectionCount << qint64(100) << qint64(0) << orderings;
        }
    }

    // Both devices choose the same connection, whatever the order in which each of them handles the handshakes
    void testAllOrderings()
    {
        QFETCH(int, connectionCount);
        QFETCH(qint64, numberOfA);
        QFETCH(qint64, numberOfB);
        QFETCH(int, expectedOrderings);

        int orderings = 0;
        int failures = 0;
        QString firstFailure;
        runAllOrderings({.connectionCount = connectionCount, .links = {numberOfA, numberOfB}}, orderings, failures, firstFailure);

        QCOMPARE(orderings, expectedOrderings);
        QVERIFY2(failures == 0, qPrintable(QStringLiteral("%1 orderings failed, the first one: %2").arg(failures).arg(firstFailure)));
    }

    // It's enough that one of the devices was using the current connection for the new one to replace it
    void testLaterConnectionReplacesCurrent()
    {
        const qint64 current = 1000;
        for (int i = 0; i < 1000; ++i) {
            const qint64 sent = LanDeviceLink::generateConnectionNumber(current);
            QVERIFY(sent > current);
            QVERIFY(sent <= current + LanDeviceLink::MAX_CONNECTION_NUMBER_STEP);
            QVERIFY(!LanDeviceLink::shouldKeepCurrentConnection(current, LanDeviceLink::combineConnectionNumbers(sent, 1)));
            QVERIFY(!LanDeviceLink::shouldKeepCurrentConnection(current, LanDeviceLink::combineConnectionNumbers(1, sent)));
        }
    }

    void testCombine_data()
    {
        QTest::addColumn<qint64>("sent");
        QTest::addColumn<qint64>("received");
        QTest::addColumn<qint64>("expected");

        QTest::newRow("sent is higher") << qint64(2) << qint64(1) << qint64(2);
        QTest::newRow("received is higher") << qint64(1) << qint64(2) << qint64(2);
        QTest::newRow("equal") << qint64(2) << qint64(2) << qint64(2);
        QTest::newRow("maximum") << qint64(1) << MAX_NUMBER << MAX_NUMBER;
        QTest::newRow("too large") << qint64(1) << MAX_NUMBER + 1 << qint64(0);
        QTest::newRow("negative") << qint64(1) << qint64(-1) << qint64(0);
        QTest::newRow("not received") << qint64(1) << qint64(0) << qint64(0);
        QTest::newRow("not sent") << qint64(0) << qint64(1) << qint64(0);
    }

    void testCombine()
    {
        QFETCH(qint64, sent);
        QFETCH(qint64, received);
        QFETCH(qint64, expected);
        QCOMPARE(LanDeviceLink::combineConnectionNumbers(sent, received), expected);
    }

    void testGenerateCloseToMaximum()
    {
        QCOMPARE(LanDeviceLink::generateConnectionNumber(MAX_NUMBER), 0);
        QVERIFY(LanDeviceLink::generateConnectionNumber(MAX_NUMBER - LanDeviceLink::MAX_CONNECTION_NUMBER_STEP) != 0);
    }

    // The newest connection is used if any of them has no number, or if they are equal
    void testNewestIsUsed()
    {
        QVERIFY(!LanDeviceLink::shouldKeepCurrentConnection(0, 0));
        QVERIFY(!LanDeviceLink::shouldKeepCurrentConnection(0, 1));
        QVERIFY(!LanDeviceLink::shouldKeepCurrentConnection(1, 0));
        QVERIFY(!LanDeviceLink::shouldKeepCurrentConnection(1, 1));
    }

private:
    static void runAllOrderings(const Simulation &simulation, int &orderings, int &failures, QString &firstFailure)
    {
        bool finished = true;
        for (int i = 0; i < simulation.connectionCount; ++i) {
            for (int device : {0, 1}) {
                if (simulation.canSend(device, i)) {
                    finished = false;
                    Simulation next = simulation;
                    next.send(device, i);
                    runAllOrderings(next, orderings, failures, firstFailure);
                } else if (simulation.canFinish(device, i)) {
                    finished = false;
                    Simulation next = simulation;
                    next.finish(device, i);
                    runAllOrderings(next, orderings, failures, firstFailure);
                }
            }
        }
        if (finished) {
            ++orderings;
            if (simulation.links[0] != simulation.links[1] && failures++ == 0) {
                firstFailure = simulation.log();
            }
        }
    }
};

QTEST_GUILESS_MAIN(TestLanTieBreak);

#include "lantiebreaktest.moc"
