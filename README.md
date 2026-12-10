# ESP32 UniFi Protect Bluetooth Privacy Toggle

Automatically enables and disables **Full-Screen Privacy Mode** (full-frame blackout + microphone mute) on UniFi Protect cameras based on the proximity of selected Classic Bluetooth devices and BLE advertisers.

Designed for remote sites (such as a caravan, camper, or cabin) linked to a home UniFi Protect console over **Ubiquiti Site Magic SD-WAN**, running on an **ESP32 (`NodeMCU-32S` / `ESP32-WROOM-32`)** with zero SD cards or companion phone apps required.

## How It Works

1. **Bluetooth Proximity:** The ESP32 can scan for configured Classic Bluetooth devices and BLE advertisers. Classic devices must respond to inquiry; BLE devices must advertise a stable address. No pairing or background mobile app is needed.
2. **Hysteresis:**
   - **Arrival (1 hit):** Enables full-screen privacy when any selected device is detected nearby and turns on the onboard blue LED (`GPIO 2`).
   - **Departure (4 consecutive misses):** Disables privacy mode and restores normal recording and audio once all selected devices are missed by their respective scans.
3. **Direct UniFi Protect API over SD-WAN:** Authenticates locally against the UniFi OS console (`/api/auth/login`) and patches the camera's `privacyZones` and `micVolume` (`/proxy/protect/api/cameras/<CAMERA_ID>`).
4. **Resilience:** Includes a 30-second Wi-Fi startup timeout (restarting cleanly if the router boots slowly after a power cut) and a 30-second hardware watchdog (`esp_task_wdt`).

## Hardware Requirements

- **Original ESP32 board** with Classic Bluetooth, BLE, and Wi-Fi (e.g., `NodeMCU-32S`, `ESP32S`, `ESP32-WROOM-32`, `ESP32-DevKitC`).
  > **Note:** BLE-only chips such as `ESP32-S3` or `ESP32-C3` do **not** support Classic Bluetooth remote name queries.
- One or more **Classic Bluetooth devices** with static Bluetooth MAC addresses and/or BLE advertisers with stable Bluetooth addresses (for example, a BLE sensor or beacon).
- **UniFi Protect console** reachable over local LAN or Site Magic SD-WAN.

## UniFi Protect Prerequisites

### 1. Create a Local-Only Admin User
1. Open your UniFi OS console (`Settings > Admins & Users > Add Admin`).
2. Check **Restrict to Local Access Only** (bypasses cloud 2FA/SSO prompts).
3. Set **Protect** permissions to **Full Management** and leave other apps (`Network`, `Management & People`) set to **None**.

## Setup & Flashing (VS Code + PlatformIO / pioarduino)

1. Clone this repository and open it in **VS Code** with the **PlatformIO** (or **pioarduino**) extension installed.
2. Connect your ESP32 board via USB and click **Upload** (`→`) in VS Code.
3. On first boot, connect to the open setup access point and use its page to configure Wi-Fi. After the ESP32 joins your network, open the settings page to enter your Protect host and account.
4. Open the **Serial Monitor** (`115200` baud) to verify Wi-Fi connection, Bluetooth detection, and API responses.

## Web Settings

### First-Boot Wi-Fi Setup

If no Wi-Fi settings are saved, the ESP32 starts an open setup access point. The serial monitor prints its network name. Connect to that network, open `http://192.168.4.1/`, scan available Wi-Fi networks, select one (or enter its name), enter its password, and save. The ESP32 stores the credentials in NVS and restarts into normal operation. Leave the password blank only for an open Wi-Fi network. Because the setup AP is open and its page is not encrypted, use it only in a trusted location and configure it promptly.

After connecting to Wi-Fi, the ESP32 prints its settings URL in the serial monitor, for example `http://192.168.1.50/`. Open that address from a device on the same trusted LAN to edit the Wi-Fi SSID/password, Protect host and account, selected cameras, and monitored devices. Use **Scan available Wi-Fi networks** to find and select a network; its name fills the SSID field before you save. Camera and proximity selections are optional; leave them empty to save only Wi-Fi and Protect settings. The page requests Protect's bootstrap data and provides camera checkboxes; select discovered cameras to apply privacy mode to them. If Protect camera discovery fails, check the Protect connection and reload the page; camera IDs cannot be entered manually. Use **Scan nearby Bluetooth devices** for Classic Bluetooth and **Scan nearby BLE devices** for BLE advertisers; BLE results include signal strength to help identify devices. The shared **Hide scan results without a name** option filters unnamed entries from both scans. Devices must respond to the relevant scan to be added. Previously selected Bluetooth and BLE devices remain checked when you reopen settings. Optionally enter the monitored device's reserved IPv4 address to track its presence over Wi-Fi; the address is saved in ESP32 NVS and restored after reboot. A ping reply counts the same as a detected Bluetooth or BLE device. While the IP responds, the entire monitoring cycle (including BT/BLE checks) runs every 30 seconds; after a missed ping it returns to 5 seconds, then the delay drops to 2 seconds when privacy is off and no device is detected. Bluetooth and BLE scan durations can make the actual time between checks longer. Reserve the device's address in your router, since the setting uses a fixed IP. Some devices may stop responding to ping while asleep or when ICMP is blocked, so ping alone may not reliably detect presence. Saved selections and remembered device names are stored in ESP32 NVS and remain available after restart. Detection messages in the serial monitor include a device name when one is available. BLE devices that rotate their Bluetooth addresses may not be reliably identifiable. Privacy is enabled when the configured device IP responds or any selected Classic Bluetooth or BLE device is detected, and disabled after all configured sources miss four consecutive checks.

- Deselecting a camera clears its privacy zones and restores its microphone volume. If Protect is unavailable, the cleanup is saved and retried after restart.
- The settings portal initially uses `admin` / `admin`. After saving Protect credentials, those credentials are also used to sign in to the portal.
- Password fields are intentionally blank; leave one blank to keep its current password. Enter the Protect username and its password together when changing accounts.
- Choose **Save and restart** to store the settings in ESP32 NVS and reboot. After changing Protect credentials, use the new credentials to sign in.
- The device must be able to connect using its current Wi-Fi settings to reach the page. If Wi-Fi credentials need changing, connect it to the old network first; the new credentials apply after saving and reboot.
- The page uses HTTP Basic Authentication over plain HTTP. Keep it on a trusted LAN and do not expose port 80 to the internet.

## Factory Reset

To reset the unit, hold the board's **BOOT** button (GPIO 0 on the NodeMCU-32S) for at least five seconds. The ESP32 first clears privacy zones and restores microphone volume on selected or pending Protect cameras, then clears its saved NVS settings (including Wi-Fi, Protect credentials, cameras, and monitored Classic Bluetooth and BLE devices) and restarts into the open Wi-Fi setup access point. If Protect cannot be reached to clear a configured camera, the reset is aborted and the saved IDs are retained; check the serial log and retry when Protect is reachable.

## Manual Privacy Toggle

Double-click the board's **BOOT** button (GPIO 0) to enable privacy manually. Double-click it again to disable privacy. A successful manual toggle overrides automatic Bluetooth presence control until the next manual double-click or device restart.

## Security Notes

- Site-specific Wi-Fi and Protect credentials are not compiled into the firmware; settings entered through the web page are stored in ESP32 NVS.
- `WiFiClientSecure::setInsecure()` is used by default because UniFi OS consoles serve a self-signed TLS certificate on their local LAN IP over private WireGuard SD-WAN tunnels.

## License

MIT
