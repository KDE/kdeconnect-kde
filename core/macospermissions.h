/**
 * SPDX-FileCopyrightText: 2026 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include "kdeconnectcore_export.h"

namespace MacOSPermissions
{
/**
 * Whether we can send input events to all the apps in the system.
 */
KDECONNECTCORE_EXPORT bool canControlSystem();

/**
 * Asks the user for permission to control the system, if we don't have it yet. Only asks once per run.
 *
 * @returns true if the permission is already granted. Doesn't wait for the user to respond.
 */
KDECONNECTCORE_EXPORT bool requestControlSystem();
}
