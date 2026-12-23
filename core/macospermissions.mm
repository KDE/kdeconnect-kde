/**
 * SPDX-FileCopyrightText: 2026 Albert Vaca Cintora <albertvaka@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "macospermissions.h"

#include <QApplication>
#include <QDesktopServices>
#include <QMessageBox>
#include <QPushButton>
#include <QUrl>

#include <KLocalizedString>

#include <ApplicationServices/ApplicationServices.h>
#import <AppKit/AppKit.h>

#include <dlfcn.h>

namespace
{
void showPermissionDialog()
{
    QMessageBox *dialog = new QMessageBox(QMessageBox::Warning,
                                          i18n("KDE Connect needs your permission"),
                                          i18n("KDE Connect needs your permission"),
                                          QMessageBox::Close);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setInformativeText(i18nc("'System & App Protection Override' and 'Override System Protections' are options in the macOS System Settings",
                                     "To control this Mac from your other devices, add KDE Connect to the list of 'System & App Protection Override' "
                                     "and choose 'Override System Protections'."));

    QPushButton *openSettingsButton = dialog->addButton(i18n("Open Settings"), QMessageBox::AcceptRole);
    dialog->setDefaultButton(openSettingsButton);
    QObject::connect(openSettingsButton, &QPushButton::clicked, dialog, [] {
        // On macOS 27.3 this opens the "System & App Protection Override" page
        QDesktopServices::openUrl(QUrl(QStringLiteral("x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility")));
    });

    // We run in the background, so the dialog would open behind other windows otherwise
    [NSApp activateIgnoringOtherApps:YES];
    dialog->show();
}
}

bool MacOSPermissions::canControlSystem()
{
    // Since macOS 27.3 AXIsProcessTrusted() is also true if we can only control some apps, which is not enough to send input events.
    // Look up the constants at runtime so this works when building with an older SDK.
    auto targetKey = (CFStringRef *)dlsym(RTLD_DEFAULT, "kAXTrustedCheckOptionTargetBundleIdentifier");
    auto allApps = (CFStringRef *)dlsym(RTLD_DEFAULT, "kAXTrustedCheckTargetAllApplications");
    if (targetKey && allApps) {
        NSDictionary *options = @{(id)*targetKey: (id)*allApps};
        return AXIsProcessTrustedWithOptions((CFDictionaryRef)options);
    }
    return AXIsProcessTrusted();
}

bool MacOSPermissions::requestControlSystem()
{
    if (canControlSystem()) {
        return true;
    }

    // Several plugins request this every time a device connects, ask only once per run
    static bool alreadyRequested = false;
    if (alreadyRequested) {
        return false;
    }
    alreadyRequested = true;

    // Since macOS 27.3 this doesn't show a prompt, but it lists us in System Settings as an app that requested the permission
    NSDictionary *options = @{(id)kAXTrustedCheckOptionPrompt: @YES};
    AXIsProcessTrustedWithOptions((CFDictionaryRef)options);

    if (@available(macOS 27.3, *)) {
        // Tests don't run in a QApplication, so they can't show dialogs
        if (qobject_cast<QApplication *>(QCoreApplication::instance())) {
            showPermissionDialog();
        }
    }

    return false;
}
