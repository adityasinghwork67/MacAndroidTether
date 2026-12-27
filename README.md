# MacAndroidTether

High-speed, crash-isolated USB tethering app for **Android → macOS** (Apple Silicon & SIP-enabled macOS, zero kernel extensions).

## Why This Architecture?
- **No kernel extensions (kexts):** Uses macOS built-in **IOKit USB** + **`utun`** Layer-3 virtual interface.
- **No Android app required:** Just plug in via USB and toggle **USB Tethering** in Android Settings.
- **Crash-isolated for stability:** The packet engine (`engine/rndis_tether.c`) runs separately from the native SwiftUI menu bar app (`app/MacAndroidTetherApp.swift`), using bounded static buffers and automatic USB reconnect.
- **Non-destructive routing:** Uses split default routes (`0.0.0.0/1` and `128.0.0.0/1`) so disconnecting or unplugging instantly restores Wi-Fi/Ethernet.
- **Zero external dependencies:** Builds directly with macOS Command Line Tools (`clang` + `swiftc`).

## Is It the Same as USB Tethering on Windows?
- **On your Android phone:** Yes — identical. Plug in via a data-capable USB cable and toggle **USB tethering**.
- **On the wire (protocol):** Yes — same **USB RNDIS** Ethernet-over-USB protocol used by Windows.
- **On macOS:** Windows includes a built-in kernel RNDIS driver, whereas macOS does not. MacAndroidTether bridges RNDIS in **userspace** to a macOS `utun` virtual network interface (no legacy kexts or SIP changes).
- **One difference:** macOS asks for your administrator password once when clicking **Start USB Tethering** so it can create `utun` and configure routes.

## What Happens After a Reboot?
- **You do NOT need to reinstall or rebuild** — `MacAndroidTether.app` stays in `/Applications`.
- **Android automatically turns off USB tethering** when you unplug or reboot (for security), so you'll need to toggle **USB tethering** back on on your phone.
- **On your Mac:** Open `MacAndroidTether` from `/Applications` (or add it to **System Settings → General → Login Items** to launch automatically), then click **Start USB Tethering**.
- Your Wi-Fi/Ethernet is never broken by a reboot or crash because the split default routes are temporary and cleaned up automatically.

## Build & Self-Test

```bash
make all
make test
```

## Install & Run

```bash
make install
open -a MacAndroidTether
```

Or run the engine directly from Terminal:

```bash
./build/rndis_tether --list
sudo ./build/rndis_tether
```

## Android Setup
1. Connect your Android phone to your Mac via a **data-capable USB cable** (not charge-only).
2. Enable USB tethering:
   - **Realme UI / OPPO / OnePlus (e.g., Realme P4 5G, VID `0x22d9`):** **Settings → Connection & sharing → USB tethering**
   - **Stock Android / Pixel:** **Settings → Network & internet → Hotspot & tethering → USB tethering**
   - **Samsung:** **Settings → Connections → Mobile Hotspot and Tethering → USB tethering**
3. In the **MacAndroidTether** menu bar icon, verify your phone shows up as `RNDIS` (or `NCM (Native)`, in which case macOS handles it natively!) and click **Start USB Tethering**.
