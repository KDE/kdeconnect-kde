/**
 * SPDX-FileCopyrightText: 2027 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QBluetoothAddress>
#include <QFuture>
#include <QList>

/**
 * The devices paired in the system settings that Windows is connected to right now and could run KDE Connect (ie: not headphones, mice, etc.)
 */
QFuture<QList<QBluetoothAddress>> windowsPairedDevices();
