# ESP32 UniFi Protect Bluetooth Privacy Toggle

Automatically enables and disables **Full-Screen Privacy Mode** (full-frame blackout + microphone mute) on a UniFi Protect camera based on the proximity of a smartphone's Classic Bluetooth radio.

Designed for remote sites (such as a caravan, camper, or cabin) linked to a home UniFi Protect console over **Ubiquiti Site Magic SD-WAN**, running on an **ESP32 (`NodeMCU-32S` / `ESP32-WROOM-32`)** with zero SD cards or companion phone apps required.

## How It Works

1. **Classic Bluetooth Proximity (`esp_bt_gap_read_remote_name`):** Every 20 seconds, the ESP32 queries the target phone's static Classic Bluetooth MAC address directly. No pairing or background mobile app is needed, and the callback verifies the responding Bluetooth Device Address (`BDA`) to prevent false triggers.
2. **Hysteresis:**
   - **Arrival (1 hit):** Immediately enables full-screen privacy when the phone is detected nearby and turns on the onboard blue LED (`GPIO 2`).
   - **Departure (4 consecutive misses / ~80–100s):** Disables privacy mode and restores normal recording and audio once the phone leaves range.
3. **Direct UniFi Protect API over SD-WAN:** Authenticates locally against the UniFi OS console (`/api/auth/login`) and patches the camera's `privacyZones` and `micVolume` (`/proxy/protect/api/cameras/<CAMERA_ID>`).
4. **Resilience:** Includes a 30-second Wi-Fi startup timeout (restarting cleanly if the router boots slowly after a power cut) and a 30-second hardware watchdog (`esp_task_wdt`).

## Hardware Requirements

- **Original ESP32 board** with Classic Bluetooth + Wi-Fi (e.g., `NodeMCU-32S`, `ESP32S`, `ESP32-WROOM-32`, `ESP32-DevKitC`).
  > **Note:** BLE-only chips such as `ESP32-S3` or `ESP32-C3` do **not** support Classic Bluetooth remote name queries.
- **Android smartphone** (or any phone with Classic Bluetooth enabled and a static Bluetooth MAC address).
- **UniFi Protect console** reachable over local LAN or Site Magic SD-WAN.

## UniFi Protect Prerequisites

### 1. Create a Local-Only Admin User
1. Open your UniFi OS console (`Settings > Admins & Users > Add Admin`).
2. Check **Restrict to Local Access Only** (bypasses cloud 2FA/SSO prompts).
3. Set **Protect** permissions to **Full Management** and leave other apps (`Network`, `Management & People`) set to **None**.

### 2. Find Your Camera ID
1. Open the UniFi Protect web interface and select your camera under **Devices**.
2. Look at the browser URL or inspect the camera details—the 24-character hexadecimal string in the URL (e.g., `6af5fa5101e75603e4182256`) is your `CAMERA_ID`.

### 3. Find Your Phone's Bluetooth MAC Address
1. Ensure Bluetooth is turned **on** on your phone.
2. Open **Settings > About phone > Status** (or **All specs > Status**) and note the **Bluetooth address** (`AA:BB:CC:DD:EE:FF`).

## Setup & Flashing (VS Code + PlatformIO / pioarduino)

1. Clone this repository and open it in **VS Code** with the **PlatformIO** (or **pioarduino**) extension installed.
2. Copy the example secrets template to `include/secrets.h`:
   ```bash
   cp include/secrets.example.h include/secrets.h
   ```
   *(On Windows PowerShell: `Copy-Item include\secrets.example.h include\secrets.h`)*
3. Edit `include/secrets.h` with your Wi-Fi credentials, UniFi OS gateway IP, local Protect user credentials, Camera ID, and phone Bluetooth MAC address:
   ```cpp
   #pragma once

   #define SECRET_WIFI_SSID      "YOUR_WIFI_SSID"
   #define SECRET_WIFI_PASS      "YOUR_WIFI_PASSWORD"

   #define SECRET_PROTECT_HOST   "192.168.1.1"
   #define SECRET_PROTECT_USER   "protect_local_user"
   #define SECRET_PROTECT_PASS   "YOUR_PROTECT_PASSWORD"
   #define SECRET_CAMERA_ID      "YOUR_CAMERA_ID"

   // Format AA:BB:CC:DD:EE:FF as {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF}
   #define SECRET_PHONE_BT_MAC   {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF}
   ```
4. Connect your ESP32 board via USB and click **Upload** (`→`) in VS Code.
5. Open the **Serial Monitor** (`115200` baud) to verify Wi-Fi connection, Bluetooth detection, and API responses.

## Security Notes

- `include/secrets.h` is listed in `.gitignore` so credentials are never committed to version control.
- `WiFiClientSecure::setInsecure()` is used by default because UniFi OS consoles serve a self-signed TLS certificate on their local LAN IP over private WireGuard SD-WAN tunnels.

## License

MIT
