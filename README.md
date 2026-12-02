# bm-proxy

ESP32-S3 dongle that plugs into a Blackmagic camera's USB-C port, shows up as a USB
network adapter, and exposes the camera's REST API (`/control/api/v1/...`) on WiFi.

```
client ──WiFi──▶ ESP32-S3 :80/:443 ──TCP relay──▶ 192.168.7.2:80/443 (camera, via USB ECM/RNDIS)
```

- **USB:** the camera is the USB host. The ESP is a USB NIC (TinyUSB) at `192.168.7.1/24`, and its
  DHCP server hands the camera `192.168.7.2`. The USB class is a runtime *profile* that
  auto-probes (see "USB profiles").
- **Relay:** an L4 TCP splice on every WiFi interface, served by a fixed pool of 12 workers. HTTP,
  HTTPS (TLS stays end-to-end with the camera's cert) and WebSockets pass through untouched. The
  camera only ever sees `192.168.7.1` as its peer, so it needs no gateway. NAPT is also enabled, so
  the camera can reach the internet through the ESP (e.g. for streaming).
- **No half-close:** the relay never sends FIN on a socket it keeps. Under pool or heap pressure, lwIP
  frees TIME_WAIT pcbs without telling the owning socket (see `relay_conn()`). So a client's FIN isn't
  forwarded; instead the camera's reply is drained until the camera closes or is idle for 5 s.
- **Full pool:** when all 12 workers are busy, a new client evicts the connection that has been idle
  longest (at least 10 s). Active streams are never evicted; otherwise new clients wait in the backlog.
- **Memory:** the 8 MB octal PSRAM backs WiFi/lwIP buffers, frame copies and relay buffers. Internal
  RAM stays for stacks and DMA (`free_internal` / `min_free_internal` in `/status`). TCP windows are
  32 KB; 64 KB gained only ~8 % because WiFi is the limit (~370 KB/s at RSSI −76).
- **WiFi:** APSTA. The AP `bm-proxy-XXXX` (pw `blackmagic`, `192.168.4.1`) is always on.
  The STA knows several networks and joins the strongest one in range. It rescans on every
  disconnect, so the same device works on the bench and onsite. Networks come from two places:
  up to 4 saved at runtime (`POST /wifi`, stored in NVS), and up to 2 built into the firmware via
  `CONFIG_BMP_STA_*` / `CONFIG_BMP_STA2_*`.

## Build / flash (ESP-IDF v6.1 from nixpkgs-unstable)

Site credentials go into a gitignored `sdkconfig.local`. Every build appends it to its sdkconfig
defaults:

```
CONFIG_BMP_STA2_SSID="..."
CONFIG_BMP_STA2_PASS="..."
```

Defaults only fill keys that are missing from the build's `sdkconfig`, so after editing
`sdkconfig.local`, delete `sdkconfig` (or `build-*/sdkconfig`).

```fish
direnv allow           # or `nix develop`; first run builds .venv-idf for the IDF python tools
just build             # variants: just build ncm|heapdebug|usbtrace
just flash             # CH343 "COM" port (/dev/ttyACM0); native USB port = the NIC
just ota               # BMP_HOST (default bmcam.local), e.g. BMP_HOST=192.168.4.1 just ota ncm
just                   # list all recipes (check, stress, mockcam, lint, status, log, coredump…)
```

## Lint / static analysis

```fish
go run ./tools/lint                 # format, tidy, analyzer, go — non-zero exit on findings
go run ./tools/lint tidy analyzer   # pick checks
go run ./tools/lint -fix format go  # apply clang-format / gofmt
```

| check | what |
|---|---|
| `format` | clang-format (`.clang-format`) on `main/*.{c,h}` |
| `tidy` | clang-tidy (`.clang-tidy`) from Espressif's esp-clang (Xtensa target, picolibc headers), on a translated copy of `build/compile_commands.json` in `build/lint/` |
| `analyzer` | GCC `-fanalyzer` (double free, leaks, NULL deref…): re-runs the real build command per `main/*.c` |
| `go` | gofmt, go vet, staticcheck for every module in `go.work` |

`tidy` and `analyzer` need a configured build dir (`idf.py build` or `idf.py reconfigure`).
`main/` also compiles with `-Wextra -Wshadow -Wformat=2 …` on top of IDF's `-Werror=all` (see
`main/CMakeLists.txt`). CI (`.github/workflows/ci.yml`) runs `just build`, `just build ncm` and
`just lint` in the flake shell on every push and PR.
Suppress a single false positive with `// NOLINT(check): reason`.

## Field setup

1. Join `bm-proxy-XXXX`, then open `http://192.168.4.1:8080`.
2. Add the SSID, password and (optional) hostname. The network is added to the saved list and the
   device reboots. The list and the forget buttons are on the same page.
   Or with curl:
   - add: `curl -d 'ssid=X&pass=Y' :8080/wifi`
   - forget: `curl -d forget=X :8080/wifi`
   - list: `curl :8080/wifi`
3. The camera API is at `http://<hostname>.local/control/api/v1/system`, or on the AP at `http://192.168.4.1/...`.

## Debugging (no cable needed)

| what | how |
|---|---|
| status, USB counters, DHCP lease, reset reason | `curl bmcam.local:8080/status` |
| log ring (survives panic/WDT/soft reset) | `curl bmcam.local:8080/log` |
| live log | `nc bmcam.local 2323` |
| per-frame USB trace | `curl 'bmcam.local:8080/loglevel?tag=usb_net&level=debug'` |
| camera reachable over USB? | `curl bmcam.local:8080/probe` |
| USB profile state / switch | `curl bmcam.local:8080/usb`, `curl 'bmcam.local:8080/usb?profile=1&pin=1'`, `?auto=1` |
| crash dump | `curl -o core.elf bmcam.local:8080/coredump`, then `esp-coredump info_corefile -c core.elf build/bm-proxy.elf` |
| USB enumeration trace (TinyUSB) | build with `sdkconfig.usbtrace` (see file), then OTA it |
| task stack headroom (low-stack warnings land in `/log`) | `curl bmcam.local:8080/tasks` |
| heap corruption hunt (poisoning, lwIP thread check; needs lots of RAM) | build with `sdkconfig.heapdebug` (see file), then OTA it |
| UART | CH343 port, 115200 |

## OTA

```fish
build/bmtool ota -host bmcam.local build/bm-proxy.bin
# or: curl --data-binary @build/bm-proxy.bin http://bmcam.local:8080/ota
```

The image goes into the inactive slot. Rollback is enabled: a new image that doesn't
come up (network stack + servers) is reverted on the next reset. `partitions.csv` is frozen
once devices are deployed, because OTA can't change it.

## Dry run without a camera

The PC plays the camera on the ESP's native USB port and the client on its WiFi:

```fish
go build -o build/bmtool ./tools/bmtool
# 1. plug in the native USB port; the PC gets 192.168.7.2 via DHCP on the new usb NIC
#    (set it never-default so it doesn't steal your default route)
# 2. fake camera, bound to the USB NIC address
sudo build/bmtool mockcam -addr 192.168.7.2
# 3. join WiFi bm-proxy-XXXX (never-default), then:
build/bmtool check -host 192.168.4.1
# 4. abuse: RST mid-stream, half-close, 30 streams > 12 slots, idle slot hogs, mixed soak;
#    fails on reboot, coredump or leaked relay slots
build/bmtool stress -host 192.168.4.1 -soak 120s
```

## USB profiles

The default build (`CONFIG_TINYUSB_NET_MODE_ECM_RNDIS`) presents one profile per boot:

| # | name | class | host MAC | Linux iface | mimics |
|---|---|---|---|---|---|
| 0 | `ecm-adapter` | CDC-ECM | universal (`ESP_MAC_ETH`) | `ethX` | USB Ethernet adapter |
| 1 | `rndis-phone` | RNDIS | local | `usbX` | Android USB tethering |
| 2 | `ecm-local` | CDC-ECM | local | `usbX` | CDC-ECM phones/gadgets |

**Auto-probe:** once the host has configured the device, if no frame arrives within
`CONFIG_BMP_USB_PROBE_S` (45 s) the next untried profile is saved and the chip restarts. That's one
round per power-on, then it falls back to profile 0. A profile that ever carried traffic is remembered
as *known good* and isn't abandoned automatically. `/usb?profile=N&pin=1` pins one, and `/usb?auto=1`
resets to auto. Every transition is logged, so `/log` after a session at the camera shows exactly
what happened. `lsusb` shows the profile as `bcdDevice` 1.0N.

**NCM** is a separate build (esp_tinyusb's glue, single profile) to load over OTA:

```fish
idf.py -B build-ncm -DSDKCONFIG=build-ncm/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ncm" build
build/bmtool ota -host bmcam.local build-ncm/bm-proxy.bin
```

**Bench test per profile** (Linux host on the native USB port): `readlink /sys/class/net/<if>/device/driver`
should end in `cdc_ether` (0, 2) or `rndis_host` (1). The interface is named `ethX` for 0 and `usbX` for 1/2.

## USB class notes (researched 2026-12-01, not yet verified on a camera)

Blackmagic doesn't say which USB network classes the camera accepts. What we know:

- **Officially supported:** "USB-C to Ethernet adapter" for REST control, and smartphone USB tethering
  for streaming (Studio Camera 4K Plus/Pro G2 manual: Android "USB tethering", iPhone Personal Hotspot).
  There's no official adapter or phone list. Third-party guidance: RTL8153 / AX88179 adapters work.
- **Android tethering is mostly RNDIS.** Linux `USB_NET_RNDIS_HOST` *selects* `USB_NET_CDCETHER`,
  so a kernel that can tether those phones almost certainly has the CDC-ECM driver (`cdc_ether`) too.
- **NCM is doubtful.** Pixel 6+/7a tether over NCM only, and an ATEM Mini Pro user reports Pixel 7 Pro
  tethering failing on Android 13/14 (anecdotal, and a different product on presumably the same platform).
- **Interface naming:** usbnet calls an ECM/RNDIS/NCM link `ethX` when its MAC is universally administered
  and `usbX` when it's locally administered (`usbnet_needs_usb_name_format`). Real adapters look like `ethX`,
  phones like `usb0`. Camera userspace might treat the two paths differently (adapter = network settings
  and REST API; tether = DHCP client for streaming).
- **Can't emulate:** RTL8153/AX88179 (vendor register protocols) or iPhone `ipheth` (Apple VID, vendor class).
- **esp_tinyusb 3.0.1:** NCM only has glue (`tinyusb_net.c`) and default descriptors. `ECM_RNDIS` mode
  compiles just the TinyUSB class driver (link fails without our own `tud_network_*` glue). It also
  supports only one configuration, so the classic RNDIS+ECM dual-config device needs either a fork
  or picking ECM vs RNDIS per boot via a custom descriptor.
