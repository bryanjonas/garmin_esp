# Garmin ESP

Garmin ESP is an unofficial Bluetooth LE companion for Garmin watches. It stores activity FIT files on an ESP32 and can send them to RunClub or another HTTP endpoint. Pairing and FIT sync have been tested with the Forerunner 935 and the newer Forerunner 70 GPS smartwatch; the older ANT-only FR70 is not supported.

## Hardware and firmware

`main` targets the **ESP32-S3-DevKitC-1-N16R8** (16 MB flash, 8 MB octal PSRAM). It stores FIT files in an 11 MB internal SPIFFS partition and does not need an SD card. The classic 4 MB ESP32 also builds from `main`; use the `cardputer-adv-launcher` branch for the M5Stack Cardputer ADV and its M5 Launcher app.

### Build and flash the DevKit

Use ESP-IDF v5.4.1, or build with Docker:

```sh
tools/build-devkitc1-docker.sh
```

The Docker build writes the merged flash image, individual binaries and SHA-256 checksums to `dist/`. GitHub Actions also builds DevKit and classic ESP32 firmware; download the matching workflow artifact or release asset.

For a first-time DevKit installation, replace `PORT` with the USB Serial/JTAG device (for example `/dev/cu.usbmodem…` on macOS or `/dev/ttyACM0` on Linux):

```sh
python -m esptool --chip esp32s3 --port PORT write_flash \
  0x0 dist/garmin_esp-esp32s3-devkitc1-n16r8-merged.bin
```

To update an existing DevKit installation with the same partition table, flash only the app at `0x10000`. This keeps saved Wi-Fi settings, bonds and FIT files:

```sh
python -m esptool --chip esp32s3 --port PORT write_flash \
  0x10000 dist/garmin_esp-esp32s3-devkitc1-n16r8-app.bin
```

For a native build from a fresh checkout, run `idf.py set-target esp32s3` then `idf.py build`. Use `esp32` for the classic board; use a separate build directory and `sdkconfig` when switching boards.

## Pair a watch and sync

1. Join the `GarminESP-XXXX` setup hotspot and open `http://192.168.4.1/` if the captive portal does not open. Select your Wi-Fi network on the **Wi-Fi** tab.
2. Open the bridge at its new LAN address. You can find it in the serial console with `wifi info`.
3. Put the watch in **Pair Phone** mode. Select it on the **Watch** tab and enter the PIN shown on the watch. Repeat for a second watch if needed. Garmin Connect or watch Wi-Fi can pick up new files before the bridge, so disable those sync paths while testing.
4. The bridge checks for new FIT files after connecting. Use the watch's **Sync** button for a manual check and **Files** to download the results.

On the DevKit, blue means scanning, blinking green means a sync is running, and solid green or red briefly indicates sync success or failure. The bridge disconnects after a sync and resumes scanning. The LED reports **watch-to-bridge sync**; RunClub delivery happens separately over Wi-Fi.

The bridge validates downloads, retains two watch bonds, and uses a persistent Watch ID and `.wid` owner record to keep files associated with the correct watch. The web UI has no authentication; use it on a trusted network.

## Deliver FIT files

In **Settings → FIT delivery**, configure a raw FIT upload URL, an optional JSON notification webhook, or both. Raw uploads use `Content-Type: application/vnd.ant.fit`, `X-FIT-Filename`, `X-Watch-ID`, and an optional bearer token. Delivery retries can happen after network failures or reboot; receivers should deduplicate.

For RunClub:

1. Set the upload URL to your RunClub base URL plus `/api/v1/hub/activities`. Enter your hub token and leave the webhook blank.
2. In RunClub, map each full **Watch ID** to the appropriate runner. Older FIT files may need **Set owner** in the bridge's **Files** tab. Assign an owner only if you know which watch produced the file.
3. Enable **Download sleep FIT files** if you want sleep imports. Other monitoring FITs are held on the bridge.

RunClub's HTTP `202` means the server accepted a new import; `200` means it already had the file. Import processing is tracked separately. Look in **Files** or **Settings** for pending or rejected deliveries, and use **Retry rejected files** after correcting a token or watch mapping. The optional [RunClub Bridge Connect IQ widget](connectiq/runclub-bridge/README.md) shows the watch owner's weekly goal.

## Network diagnostics over USB

Open the DevKit's USB Serial/JTAG console at 115200 baud (the classic ESP32 uses UART0 at 460800 baud). Enter one command per line:

| Command | Purpose |
| --- | --- |
| `wifi info` | Show Wi-Fi state, IP address, DNS server and DHCP mode |
| `wifi static IP NETMASK GATEWAY DNS` | Save a static IPv4 configuration for the saved Wi-Fi network and reboot |
| `wifi dhcp` | Restore DHCP and reboot |
| `wifi dnscheck HOSTNAME` | Resolve a hostname through the system resolver |
| `wifi dnswire HOSTNAME` | Send a DNS query directly to the configured resolver |
| `wifi tcpcheck IP PORT` | Test a TCP connection without DNS |
| `wifi host HOSTNAME IP` | On DevKit, save one local hostname-to-IPv4 mapping and reboot |
| `wifi host clear` | Remove the local mapping and reboot |
| `status`, `ls` | Show BLE/sync state and list local files |

A router-side DHCP reservation does not disable the ESP's DHCP client. Use `wifi static` only with an address reserved for this board or excluded from the DHCP pool. If the RunClub IP is reachable but DNS is unreliable, `wifi host` can pin your RunClub hostname to its server IP while preserving the HTTP hostname used by a reverse proxy. Use a stable server address and update or clear the mapping if it changes.

## Experimental features

The bridge proxies supported Connect IQ web requests. It does not install Connect IQ apps over BLE or replace Garmin Connect setup. The weather integration uses a fixed example location; change the location settings in [`main/weather.h`](main/weather.h) before building if you use it. A watch acknowledging a FIT weather message does not guarantee its Weather glance can display it.

## Credits and licence

Garmin protocol support draws on [Gadgetbridge](https://codeberg.org/Freeyourgadget/Gadgetbridge). This project is licensed under the [GNU Affero General Public License v3.0](LICENSE) and is not affiliated with Garmin.
