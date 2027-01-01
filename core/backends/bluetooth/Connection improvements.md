# Bluetooth connection improvements: pending work for Linux and Windows

This branch changes how KDE Connect finds devices over Bluetooth on macOS. Linux and Windows still use the old method.
This document explains what is wrong with it and what to do on each platform. Read the common part first, then the section
for your platform.

The rule: never do anything that can slow down Bluetooth traffic. Only talk to devices that are already connected.

The goals, in order:

1. Don't scan, and don't contact absent devices. Both slow down our transfers and other connected Bluetooth devices.
2. Reconnect reliably after KDE Connect restarts on either side.
3. Reconnect when a device goes out of range and comes back, without restarting anything.

How sure we are of each claim:

- **Measured**: seen on a real Mac with an Android phone.
- **Qt source**: read in the source of QtBluetooth 6.12.1, not tried. Check it against the Qt version you build with.
- **Unverified**: an assumption. Check it before relying on it.

## The current implementation

`BluetoothLinkProvider` has a 30 second timer that calls `BluetoothLinkProviderImpl::onStartDiscovery()`. On Linux and
Windows that calls `mServiceDiscoveryAgent->start()` with no remote address, which means "scan for every device in range,
then look for our service in each of them". `serviceDiscovered()` then connects to whatever was found.

### Problems on every platform

- **It scans all the time, even while connected.** Transfers over Bluetooth share the radio with the scan. Measured on
  macOS: a median of 88 KB/s when not scanning and 11 KB/s while scanning, and it was scanning for about 17 of every 30
  seconds. The numbers for Linux and Windows are not known.
- **A scan is the wrong tool.** It finds devices in discoverable mode, and phones usually aren't. We only care about
  devices that are already paired, and those can be contacted directly by address.
- **It never reconnects to a device it has already found.** `QBluetoothServiceDiscoveryAgent` remembers the services it
  has reported and doesn't report them again in later `start()` calls (Qt source: `isDuplicatedService()`). After a
  disconnection, `serviceDiscovered()` isn't called again for that device until KDE Connect restarts. Calling `clear()`
  before `start()` fixes it, but it also clears the UUID filter, so the filter has to be set again. `clear()` does nothing
  while the agent is active.
- **The first attempt happens 30 seconds after starting**, because `onStart()` doesn't start a discovery.
- **We can't rely on the phone to retry.** Android doesn't look for devices periodically, see below.

Qt has no API to list the paired devices. `QBluetoothLocalDevice` can only tell the pairing status of an address we already
know, and list the connected devices. That is why each platform needs a bit of native code.

### What is already fixed

- `connectError()` no longer removes the address from `mSockets` (all platforms). A failed attempt used to make us forget a
  working connection to the same device, which matters more now that we retry often.
- There is only one connection attempt per device at a time (all platforms), tracked in `mConnecting`. On macOS, a second
  attempt closed the working connection 20 seconds later, when it timed out (measured).
- macOS only:
  - `macosPairedDevices()` lists the paired devices that the OS has a Bluetooth connection to right now, without the kinds
    that can't run KDE Connect (headphones, keyboards...).
  - When starting and every 30 seconds, `onStartDiscovery()` looks for our service in those devices.
    Getting the phone connected is up to the user and the OS, not us. There is no scan, and nothing is sent to absent
    devices.
  - `queryNextPairedDevice()` does the queries one at a time with `setRemoteAddress()`, skipping the ones in `mSockets`.
  - The service is unregistered on `aboutToQuit`. macOS kept advertising the old service after we exited, so the phone found
    it and its connection was refused, even after we started again (measured).

### What Android does

This is how the Android app works today (`BluetoothLinkProvider.kt` and `BackgroundService.kt`). No changes are planned there.

- It never scans, and it has no timer. It looks for devices when something happens: the app starts, the screen turns on, a
  network other than mobile data connects or disconnects, or the user opens the app or some of its screens.
- Each time, it asks every paired device for its services (`fetchUuidsWithSdp()`) and connects to the ones that have ours. It
  skips the devices it's already connected to, and the kinds that can't run KDE Connect.
- It doesn't check whether the device is there, so absent devices are contacted every time. Each one keeps the radio busy for
  around 5 seconds, according to a comment in the code.
- It also accepts connections from the computer at any time.

So a phone that is not being used won't reconnect by itself. The computer has to do it.

### Going out of range and coming back

The desktop can only reconnect if the lost connection was removed from `mSockets`, because addresses in there are skipped.
The chain is: the OS closes the channel -> `QBluetoothSocket::disconnected` -> `ConnectionMultiplexer::disconnected()` ->
`MultiplexChannel::aboutToClose` -> `socketDisconnected()` -> `mSockets.remove()`. Once the OS is connected to the device again,
the next round finds it.

On macOS this follows from reading the code, but it has not been tested with a real device. On Linux and Windows, check that
the first step happens: that Qt emits `disconnected` when the other device disappears, not only when it closes the connection.

### Known limits of the new approach

- Devices have to be paired in the system settings. Unpaired devices are no longer found.
- When a device comes back into range, we don't reconnect until the OS is connected to it: because the device did it, or
  because the user did it from the Bluetooth menu. This is on purpose. Contacting an absent device uses the radio until it
  times out (up to 20 seconds per device on macOS), so we don't do it periodically.
- Both sides can connect at the same time, and each drop the other's connection as a duplicate. The next round fixes it.

## Linux

### Specific problems (Qt source)

- **It scans most of the time.** The BlueZ backend lists the devices BlueZ knows and then does a real scan. The scan lasts
  40 seconds by default (`lowEnergySearchTimeout`), and the services are only looked up when it ends. With a 30 second timer
  the next scan starts shortly after.
- **The lookup doesn't contact the device.** `start()` defaults to `MinimalDiscovery`, which only reads the `UUIDs` property
  that BlueZ has cached. It can be out of date, for example if KDE Connect was installed on the phone after pairing.
- **`FullDiscovery` is not a good replacement.** It runs an external program, `sdpscanner`, from Qt's libexec directory, and
  fails if it isn't installed. So don't copy the macOS loop as it is.

### Proposed solution

Ask BlueZ for the paired devices, and connect to our service UUID directly, without any discovery:

1. Call `GetManagedObjects` (`org.freedesktop.DBus.ObjectManager`) on service `org.bluez`, path `/`, in the system bus. Make
   the call asynchronous: `BluetoothLinkProvider` goes out of its way to not block on BlueZ.
2. Keep the objects with an `org.bluez.Device1` interface where `Paired` and `Connected` are true. Discard the same kinds of device as
   `canRunKdeConnect()` in `macospaireddevices.mm`, using the major class: `(Class >> 8) & 0x1f`, discarding 4 to 9. `Class`
   is optional, so decide what to do when it's missing (probably LE-only devices, unverified).
3. Skip the addresses in `mSockets` and in `mConnecting`, which has the attempts in progress. Add the address to `mConnecting`
   before connecting, like `serviceDiscovered()` does, and remove it both on success and on error.
4. Connect with `socket->connectToService(address, mServiceUuid)`. Move the part of `serviceDiscovered()` that creates the
   socket to a function that both can use, so the security flags, the 500 ms delay and the error handling stay the same.
5. Run a round from `onStart()` too, and stop calling `mServiceDiscoveryAgent->start()`.

With bluetoothd 5.46 or newer, Qt implements step 4 with BlueZ's `Device1.ConnectProfile` (Qt source), so there is no scan and
no `sdpscanner`. With older versions it falls back to `FullDiscovery`, which needs `sdpscanner`.

Optionally, listen to `PropertiesChanged` and start a round when a paired device's `Connected` becomes true, to not have to
wait for the timer. Keep the timer, because the first attempt can fail or KDE Connect may not be running on the phone yet.

### To check

- `ConnectProfile` works when the cached `UUIDs` doesn't include our service, and what happens with a stale list.
- Connecting to an absent device fails in a reasonable time, doesn't block the main thread, and doesn't disturb other
  connected devices. Qt's `RegisterProfile` call is blocking, but it only talks to bluetoothd.
- BlueZ removes our service when the process exits. This is expected because it's tied to our D-Bus connection
  (unverified). Kill KDE Connect and run `sdptool browse` from another computer. If it stays, unregister on `aboutToQuit`
  like on macOS.
- BlueZ restarting while an attempt or a D-Bus call is in progress. `wrappedInstance` is deleted in that case.

FreeBSD doesn't define `Q_OS_LINUX`. Keep the current behaviour there unless you can test it.

## Windows

**First check that Bluetooth works at all**: that KDE Connect starts with it enabled, that a phone can connect to it, and that
it can connect to a phone. We haven't verified it, and there's no point in improving the discovery if something else is broken.

### Specific problems (Qt source)

- **It scans most of the time.** Every `start()` runs a classic Bluetooth search (paired and unpaired devices), a search for
  paired LE devices and an LE advertisement scan. It only finishes when all of them have, and the LE one takes 40 seconds.
- **Paired devices are always reported, even when they aren't there.** And `MinimalDiscovery`, the default, looks up their
  services with `BluetoothCacheMode_Cached`, so we can get a service from a device that is absent or no longer offers it.

### Proposed solution

The same loop as macOS, with a Windows function to list the paired devices:

1. Add `windowspaireddevices.h/.cpp`, with a function equivalent to `macosPairedDevices()`. With C++/WinRT: get the selector
   from `BluetoothDevice::GetDeviceSelectorFromPairingState(true)`, pass it to `DeviceInformation::FindAllAsync()`, open each
   result with `BluetoothDevice::FromIdAsync()`, and read `BluetoothAddress()` and `ClassOfDevice().MajorClass()`. Discard
   the same kinds of device as macOS, and the ones where `ConnectionStatus()` isn't `Connected`.
2. These calls are asynchronous. Don't wait for them in the main thread: deliver the list to it when it's ready, and ignore it
   if `BluetoothLinkProviderImpl` has been deleted in the meantime.
3. Use `queryNextPairedDevice()` on Windows too. Extend the `#ifdef Q_OS_MACOS` blocks in `bluetoothlinkproviderimpl.h/.cpp`
   instead of duplicating the code. `setRemoteAddress()` with `FullDiscovery` uses `BluetoothCacheMode_Uncached`, so it asks the
   device and doesn't scan.
4. Add the new file, and the library it needs (probably `WindowsApp` or `runtimeobject`, unverified), to `core/CMakeLists.txt`
   like the macOS ones.

If the native code turns out to be a problem, there is a smaller improvement: don't call `start()` while `mSockets` isn't empty.
Transfers would no longer compete with scans. The catch is that a second device isn't found while the first one is connected,
unless it connects to us. Call `clear()` and set the filter again before each `start()` in this case too.

### To check

- It builds with both MSVC and the Qt version that CI uses. Windows CI builds the code, but doesn't require the tests to pass.
- Whether the service is still advertised after KDE Connect exits, normally and killed. If it is, unregister on `aboutToQuit`
  like on macOS.
- How long an uncached query takes for an absent device, and that the agent always emits `finished`. The loop stops for good if
  it doesn't.

## How to test, on both platforms

The automated tests don't cover any of this, so it needs a real phone paired in the system settings. Enable the
`kdeconnect.core` debug category to follow what happens.

1. **Start**: with KDE Connect running on the phone, start it on the computer. It should connect in a few seconds.
2. **Restart the computer side**: quit, start again, and check that it reconnects. Repeat it killing the process.
3. **Restart the phone side**: force stop the app, open it again, and check that it reconnects.
4. **Out of range**: walk away with the phone until it shows as disconnected, wait a few minutes, and come back. If the OS
   doesn't connect to it by itself, do it from the system's Bluetooth menu. KDE Connect should follow within 30 seconds or
   so, without restarting anything. Keep Wi-Fi and the screen off on the phone until it reconnects, because both make
   Android search too, and hide whether the computer did it.
   Also check that the connection stays up for several minutes: repeated disconnections every 30 seconds mean that our own
   attempts are breaking it.
5. **No scans**: check with `btmon` on Linux that there are no inquiries or LE scans from us. On Windows, compare transfer
   speeds over a few minutes: there should be no periodic drops.
6. **Other devices**: play music on Bluetooth headphones, both with the phone connected and with the phone away.
7. **Nothing to find**: with no paired devices, or with the adapter off or missing, there should be no errors every 30 seconds.
   Turning the adapter on later should work at least as well as before.

Delete this document once both platforms are done.
