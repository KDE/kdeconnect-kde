/**
 * SPDX-FileCopyrightText: 2027 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "bluezpaireddevices.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QMap>
#include <QVariantMap>

#include "core_debug.h"

using InterfaceMap = QMap<QString, QVariantMap>;
using ManagedObjectMap = QMap<QDBusObjectPath, InterfaceMap>;

static bool canRunKdeConnect(const QVariantMap &device)
{
    // LE-only devices don't have a class, and we can't connect to them
    const auto deviceClass = device.constFind(QStringLiteral("Class"));
    if (deviceClass == device.constEnd()) {
        return false;
    }
    switch ((deviceClass->toUInt() >> 8) & 0x1f) {
    case 4: // Audio/video
    case 5: // Peripheral
    case 6: // Imaging
    case 7: // Wearable
    case 8: // Toy
    case 9: // Health
        return false;
    default:
        return true;
    }
}

static QList<QBluetoothAddress> parsePairedDevices(const QDBusPendingCall &call)
{
    const QDBusPendingReply<> reply = call;
    if (reply.isError()) {
        qCDebug(KDECONNECT_CORE) << "Could not list the paired bluetooth devices:" << reply.error().message();
        return {};
    }

    QList<QBluetoothAddress> addresses;
    const auto objects = qdbus_cast<ManagedObjectMap>(reply.reply().arguments().value(0));
    for (const InterfaceMap &interfaces : objects) {
        const QVariantMap device = interfaces.value(QStringLiteral("org.bluez.Device1"));
        if (!device.value(QStringLiteral("Paired")).toBool() || !device.value(QStringLiteral("Connected")).toBool() || !canRunKdeConnect(device)) {
            continue;
        }
        const QBluetoothAddress address(device.value(QStringLiteral("Address")).toString());
        // With several adapters, the same device can be listed more than once
        if (!address.isNull() && !addresses.contains(address)) {
            addresses.append(address);
        }
    }
    return addresses;
}

QFuture<QList<QBluetoothAddress>> bluezPairedDevices()
{
    QDBusMessage message = QDBusMessage::createMethodCall(QStringLiteral("org.bluez"),
                                                          QStringLiteral("/"),
                                                          QStringLiteral("org.freedesktop.DBus.ObjectManager"),
                                                          QStringLiteral("GetManagedObjects"));
    message.setAutoStartService(false);
    auto watcher = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(message));
    return QtFuture::connect(watcher, &QDBusPendingCallWatcher::finished).then([](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        return parsePairedDevices(*watcher);
    });
}
