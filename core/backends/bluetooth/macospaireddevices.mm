/**
 * SPDX-FileCopyrightText: 2027 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "macospaireddevices.h"

#import <IOBluetooth/IOBluetooth.h>

static bool canRunKdeConnect(IOBluetoothDevice *device)
{
    switch (device.deviceClassMajor) {
    case kBluetoothDeviceClassMajorAudio:
    case kBluetoothDeviceClassMajorPeripheral:
    case kBluetoothDeviceClassMajorImaging:
    case kBluetoothDeviceClassMajorWearable:
    case kBluetoothDeviceClassMajorToy:
    case kBluetoothDeviceClassMajorHealth:
        return false;
    default:
        return true;
    }
}

QList<QBluetoothAddress> macosPairedDevices()
{
    QList<QBluetoothAddress> addresses;
    @autoreleasepool {
        for (IOBluetoothDevice *device in [IOBluetoothDevice pairedDevices]) {
            const BluetoothDeviceAddress *deviceAddress = [device getAddress];
            if (!deviceAddress || ![device isConnected] || !canRunKdeConnect(device)) {
                continue;
            }
            quint64 value = 0;
            for (const UInt8 byte : deviceAddress->data) {
                value = (value << 8) | byte;
            }
            const QBluetoothAddress address(value);
            // macOS can list the same device more than once
            if (!address.isNull() && !addresses.contains(address)) {
                addresses.append(address);
            }
        }
    }
    return addresses;
}
