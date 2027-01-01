/**
 * SPDX-FileCopyrightText: 2027 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "windowspaireddevices.h"

#include <QPromise>

#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

#include "core_debug.h"

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Enumeration;

static bool canRunKdeConnect(const BluetoothDevice &device)
{
    switch (device.ClassOfDevice().MajorClass()) {
    case BluetoothMajorClass::AudioVideo:
    case BluetoothMajorClass::Peripheral:
    case BluetoothMajorClass::Imaging:
    case BluetoothMajorClass::Wearable:
    case BluetoothMajorClass::Toy:
    case BluetoothMajorClass::Health:
        return false;
    default:
        return true;
    }
}

static winrt::fire_and_forget findPairedDevices(QPromise<QList<QBluetoothAddress>> promise)
{
    QList<QBluetoothAddress> addresses;
    try {
        // Otherwise we would go back to the main thread after each co_await
        co_await winrt::resume_background();

        const auto devices = co_await DeviceInformation::FindAllAsync(BluetoothDevice::GetDeviceSelectorFromPairingState(true));
        for (const DeviceInformation &deviceInformation : devices) {
            try {
                const BluetoothDevice device = co_await BluetoothDevice::FromIdAsync(deviceInformation.Id());
                if (!device || device.ConnectionStatus() != BluetoothConnectionStatus::Connected || !canRunKdeConnect(device)) {
                    continue;
                }
                addresses.append(QBluetoothAddress(device.BluetoothAddress()));
            } catch (const winrt::hresult_error &e) {
                qCDebug(KDECONNECT_CORE) << "Could not open a paired bluetooth device:" << QString::fromWCharArray(e.message().c_str());
            }
        }
    } catch (const winrt::hresult_error &e) {
        qCDebug(KDECONNECT_CORE) << "Could not list the paired bluetooth devices:" << QString::fromWCharArray(e.message().c_str());
    }
    promise.addResult(addresses);
    promise.finish();
}

QFuture<QList<QBluetoothAddress>> windowsPairedDevices()
{
    QPromise<QList<QBluetoothAddress>> promise;
    promise.start();
    QFuture<QList<QBluetoothAddress>> future = promise.future();
    findPairedDevices(std::move(promise));
    return future;
}
