/**
 * SPDX-FileCopyrightText: 2023 Fushan Wen <qydwhotmail@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "notificationslistener.h"

#include <atomic>
#include <memory>

#include <QPointer>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Notifications.Management.h>
#include <winrt/Windows.UI.Notifications.h>

class WindowsNotificationsListener : public NotificationsListener
{
    Q_OBJECT

public:
    explicit WindowsNotificationsListener(KdeConnectPlugin *aPlugin);
    ~WindowsNotificationsListener() override;

private:
    struct Settings {
        std::atomic<bool> includeBody = true;
        std::atomic<bool> synchronizeIcons = true;
    };

    void loadSettings();
    void setupWindowsUserNotificationListener();

    // Runs in another thread and can outlive the listener, so listener must only be dereferenced in the main thread
    static void onNotificationChanged(const QPointer<WindowsNotificationsListener> &listener,
                                      const Settings &settings,
                                      const winrt::Windows::UI::Notifications::Management::UserNotificationListener &sender,
                                      const winrt::Windows::UI::Notifications::UserNotificationChangedEventArgs &args);

    winrt::event_token m_notificationEventToken;

    // Copy of the plugin settings for onNotificationChanged, which can't use the plugin config from another thread.
    // It's a shared_ptr because the callback can still be running after the listener is deleted.
    const std::shared_ptr<Settings> m_settings = std::make_shared<Settings>();
};
