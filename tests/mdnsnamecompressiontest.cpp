/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

// Regression test: mDNS responses built by mdns.h must never contain a DNS name-compression
// pointer loop. On macOS QHostInfo::localHostName() returns "<name>.local", which we used to turn
// into "<name>.local.local.", and mdns.h then compressed the second "local" into a pointer to the
// first one, producing a self-referencing name that crashes some mDNS parsers (e.g. Android's
// NsdService, which restarts system_server).

#include <QSet>
#include <QTest>

#include "core/backends/lan/mdns.h"

#include <arpa/inet.h>
#include <cstring>

namespace
{
mdns_string_t mdnsString(const QByteArray &str)
{
    return mdns_string_t{str.constData(), (size_t)str.length()};
}

// Strict DNS name walker. Returns the offset after the name, or -1 if the name loops or
// is out of bounds. Appends the decoded labels to |name|.
long walkName(const QByteArray &packet, size_t offset, QByteArray &name)
{
    const auto *p = reinterpret_cast<const unsigned char *>(packet.constData());
    const size_t size = packet.size();
    QSet<size_t> visited;
    long end = -1;
    for (int labels = 0; labels < 128; ++labels) {
        if (offset >= size) {
            return -1;
        }
        const unsigned len = p[offset];
        if (len == 0) {
            return end >= 0 ? end : (long)offset + 1;
        }
        if ((len & 0xC0) == 0xC0) {
            if (offset + 1 >= size) {
                return -1;
            }
            const size_t target = ((len & 0x3F) << 8) | p[offset + 1];
            if (target >= offset || visited.contains(target)) {
                return -1; // forward/self pointer or cycle
            }
            visited.insert(target);
            if (end < 0) {
                end = offset + 2;
            }
            offset = target;
            continue;
        }
        if (len > 63 || offset + 1 + len > size) {
            return -1;
        }
        name += QByteArray(packet.constData() + offset + 1, len) + '.';
        offset += 1 + len;
    }
    return -1;
}

// Builds a response the same way mdns_answer_multicast_rclass_ttl() does (AAAA answer with an A
// record and TXT records as additionals, like Announcer's AAAA reply), without sending it.
QByteArray buildAaaaResponse(const QByteArray &hostname, const QByteArray &serviceInstance)
{
    mdns_record_t answer{};
    answer.type = MDNS_RECORDTYPE_AAAA;
    answer.name = mdnsString(hostname);
    answer.data.aaaa.addr.sin6_family = AF_INET6;
    inet_pton(AF_INET6, "fe80::854:f533:716f:70d3", &answer.data.aaaa.addr.sin6_addr);

    mdns_record_t additional[3]{};
    additional[0].type = MDNS_RECORDTYPE_A;
    additional[0].name = mdnsString(hostname);
    additional[0].data.a.addr.sin_family = AF_INET;
    inet_pton(AF_INET, "192.168.0.74", &additional[0].data.a.addr.sin_addr);
    static const QByteArray k1("type"), v1("desktop"), k2("protocol"), v2("8");
    additional[1].type = MDNS_RECORDTYPE_TXT;
    additional[1].name = mdnsString(serviceInstance);
    additional[1].data.txt.key = mdnsString(k1);
    additional[1].data.txt.value = mdnsString(v1);
    additional[2].type = MDNS_RECORDTYPE_TXT;
    additional[2].name = mdnsString(serviceInstance);
    additional[2].data.txt.key = mdnsString(k2);
    additional[2].data.txt.value = mdnsString(v2);

    char buffer[2048] = {};
    auto *header = reinterpret_cast<struct mdns_header_t *>(buffer);
    header->flags = htons(0x8400);
    header->answer_rrs = htons(1);
    header->additional_rrs = htons(mdns_answer_get_record_count(additional, 3));
    mdns_string_table_t stringTable = {{0}, 0, 0};
    void *data = MDNS_POINTER_OFFSET(buffer, sizeof(struct mdns_header_t));
    mdns_record_t record = answer;
    mdns_record_update_rclass_ttl(&record, MDNS_CLASS_IN, 60);
    data = mdns_answer_add_record(buffer, sizeof(buffer), data, record, &stringTable);
    for (const mdns_record_t &add : additional) {
        record = add;
        mdns_record_update_rclass_ttl(&record, MDNS_CLASS_IN, 60);
        data = mdns_answer_add_record(buffer, sizeof(buffer), data, record, &stringTable);
    }
    data = mdns_answer_add_txt_record(buffer, sizeof(buffer), data, additional, 3, MDNS_CLASS_IN, 60, &stringTable);
    if (!data) {
        return {};
    }
    return QByteArray(buffer, MDNS_POINTER_DIFF(data, buffer));
}

// Decodes the owner names of all records; fails on any loop
QList<QByteArray> recordNames(const QByteArray &packet)
{
    const auto *p = reinterpret_cast<const unsigned char *>(packet.constData());
    const int count = ((p[6] << 8) | p[7]) + ((p[8] << 8) | p[9]) + ((p[10] << 8) | p[11]);
    QList<QByteArray> names;
    size_t offset = 12;
    for (int i = 0; i < count; ++i) {
        QByteArray name;
        const long end = walkName(packet, offset, name);
        if (end < 0 || (size_t)end + 10 > (size_t)packet.size()) {
            names.append(QByteArrayLiteral("<LOOP>"));
            return names;
        }
        names.append(name);
        const unsigned rdlength = (p[end + 8] << 8) | p[end + 9];
        offset = end + 10 + rdlength;
    }
    return names;
}
} // namespace

class TestMdnsNameCompression : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testNoCompressionLoop_data()
    {
        QTest::addColumn<QByteArray>("hostname");
        // What KDE Connect 26.08.1 produced on macOS before the hostname fix: this must still
        // encode without a pointer loop thanks to the mdns.h string table fix
        QTest::newRow("double .local") << QByteArray("Anthonys-Mac-Mini.local.local.");
        QTest::newRow("normal") << QByteArray("Anthonys-Mac-Mini.local.");
        QTest::newRow("repeated label") << QByteArray("a.b.a.local.");
        QTest::newRow("repeated suffix") << QByteArray("x.local.x.local.");
        QTest::newRow("label equals service label") << QByteArray("_udp.local.");
    }

    void testNoCompressionLoop()
    {
        QFETCH(QByteArray, hostname);
        const QByteArray instance("613e410c9c614ce3ad4480260b733a03._kdeconnect._udp.local.");
        const QByteArray packet = buildAaaaResponse(hostname, instance);
        QVERIFY(!packet.isEmpty());
        const QList<QByteArray> names = recordNames(packet);
        QCOMPARE(names.size(), 3); // AAAA, A, coalesced TXT
        QCOMPARE(names[0], hostname);
        QCOMPARE(names[1], hostname);
        QCOMPARE(names[2], instance);
    }

    // A name must only be compressed into a reference to a name that ends at the same point,
    // not to a longer name that merely starts with the same labels
    void testNoPrefixMatch()
    {
        char buffer[512] = {};
        mdns_string_table_t stringTable = {{0}, 0, 0};
        const QByteArray longName("a.b.c."), shortName("a.b.");
        void *data = MDNS_POINTER_OFFSET(buffer, 12);
        data = mdns_string_make(buffer, sizeof(buffer), data, longName.constData(), longName.size(), &stringTable);
        QVERIFY(data);
        const size_t secondOffset = MDNS_POINTER_DIFF(data, buffer);
        data = mdns_string_make(buffer, sizeof(buffer), data, shortName.constData(), shortName.size(), &stringTable);
        QVERIFY(data);
        const QByteArray packet(buffer, MDNS_POINTER_DIFF(data, buffer));
        QByteArray first, second;
        QVERIFY(walkName(packet, 12, first) > 0);
        QVERIFY(walkName(packet, secondOffset, second) > 0);
        QCOMPARE(first, longName);
        QCOMPARE(second, shortName);
    }
};

QTEST_GUILESS_MAIN(TestMdnsNameCompression)

#include "mdnsnamecompressiontest.moc"
