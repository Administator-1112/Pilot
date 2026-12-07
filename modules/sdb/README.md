# pilot_sdb (Sony Debug Bridge)

A Pilot module for Sony A6700 that brings up Wi-Fi (`wlan0`) silently at boot and runs a lightweight TCP debug server on port `5555`.

![Pilot SDB Example](Pilot_SDB_ample.png)

> [!WARNING]
> **Security Notice**: Port `5555` exposes an unauthenticated plaintext TCP debug server with remote shell execution and SD card read/write access. **Use only on a trusted private LAN or dedicated debugging hotspot.** Do not enable this module on public or untrusted Wi-Fi networks.

## Features
- **Auto Wi-Fi Bring-up**: Invokes `libWlanResource.so` (`startWlan(0, 0, 0)`), starts `wpa_supplicant`, and runs `dhcpcd` without needing camera menu / WPS prompts.
- **UI Status**: Displays `<SSID> | <IP>:5555` in the Pilot module description.
- **Remote Shell**: Execute non-destructive shell commands (`SHELL <cmd>`), blocking dangerous commands (`rm`, `rmdir`, `unlink`, `dd`, `mkfs`, etc.).
- **Direct SD Card I/O (`Fsys`)**: `GET` / `PUT` with `sd:/...` paths read and write directly to the SD card via `Fsys_Open` / `Fsys_Read` / `Fsys_Write` / `Fsys_Flush` / `Fsys_Close`.
- **CP memory access (`CPMEM`)**: `READ` / `WRITE` / `PATCH` against the camera processor through `PilotCpMemApi`, so a remote session can inspect or patch CP memory the same way an on-camera module does. `PATCH` verifies the expected bytes before writing, which makes repeated probes idempotent and safe to re-run.

## Configuration
Create `wifi.conf` inside `pilot/modules/pilot_sdb/` on the SD card:
```ini
ssid=YOUR_WIFI_SSID
psk=YOUR_WIFI_PASSWORD
```

## Client Usage (`tools/sdb.py`)
```bash
python tools/sdb.py <camera_ip> ping
python tools/sdb.py <camera_ip> shell "df -h"
python tools/sdb.py <camera_ip> pull sd:/pilot/log.txt log.txt
python tools/sdb.py <camera_ip> push local.so sd:/pilot/local.so
python tools/sdb.py <camera_ip> cpmem read 0x011C6964 64
python tools/sdb.py <camera_ip> cpmem write 0x011C6964 deadbeef
python tools/sdb.py <camera_ip> cpmem patch 0x011C6964 deadbeef cafebabe
```

## CP Memory Protocol
`CPMEM READ <address> <length>`, `CPMEM WRITE <address> <length>` (followed by `length` raw bytes), and `CPMEM PATCH <address> <length> <expected-hex> <replacement-hex>`. Addresses accept `0x` hex or decimal, `length` is 1..512, and requests are split into framework-sized chunks internally.

`CPMEM` needs the CP v4 route, which comes from the CP patch (`pilot.py flash cp-install`, or `--cp-install` on the branch scripts). Without it every call returns `status=-7` (`PILOT_STATUS_UNSUPPORTED`) with a hint in the error text.

## Known Issues
- **Crash-reboot after power-off**: When `pilot_sdb.so` is enabled, flipping the power switch to OFF will cause the camera to crash-reboot once ~10–15 seconds later (and then power off again upon detecting the OFF switch). This happens because `pilot_sdb` brings up `wlan0` (`startWlan`) along with standalone `wpa_supplicant` / `dhcpcd` processes outside the stock shutdown lifecycle. Disable `pilot_sdb.so` in `modules.json` when not actively debugging.
