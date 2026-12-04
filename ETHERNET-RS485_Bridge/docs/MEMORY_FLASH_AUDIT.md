# COR-Bridge ESP32-WROOM32 — RAM / Flash audit

**Scope:** `ETHERNET-RS485_Bridge`, ESP32 target, ESP-IDF 5.5.3 configuration currently committed on `main`.
**Audit branch:** `feature/wroom32-memory-flash-optimization`
**Baseline:** `main` at audit start. No changes to the production branch.

## 1. Architecture and dependencies

`main/main.c` is the composition root. Startup order is NVS/settings/event log → netif/event loop → settings load → GPIO/LittleFS → RS485 → Wi-Fi → RMII Ethernet → OTA/local HTTP → Wi-Fi manager task → SNTP → cloud WebSocket reconnect → failover/watchdog.

Functional dependency groups:

- Network: `ethernet_manager` (ESP32 EMAC + RMII PHY), `wifi_manager`, `network_state`, `network_failover`, DNS.
- Cloud transport: `websocket_client`, `websocket_events`, `ws_settings_manager`, `ws_device_settings`.
- Local management: `web_server`, `web_auth`, `server_handlers`, `littlefs_manager`, `main/data/*`.
- Industrial protocols: `rs485_master`, `modbus_tcp_client`, PI30 handling in WebSocket events.
- Lifecycle/diagnostics: `ota_update`, `ota_pull`, `event_log`, `system_watchdog`, `traceroute`.
- Pairing: `pairing_manager` coordinates stopping network services, starting BLE pairing, saving credentials and rebooting; `ble_manager` implements the NimBLE GATT pairing service.

## 2. Confirmed high-impact findings

### P0 — Flash-size mismatch

The tracked `sdkconfig` selects `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` and `CONFIG_ESPTOOLPY_FLASHSIZE="16MB"`, although the target module is specified as 4 MB. The custom partition table itself ends at 0x400000 (4 MiB). This is a configuration/header mismatch, not evidence that the partition table writes beyond the chip.

Current partition map:

| Partition | Offset | Size | End |
|---|---:|---:|---:|
| NVS | 0x009000 | 0x011000 | 0x01A000 |
| PHY init | 0x01A000 | 0x001000 | 0x01B000 |
| OTA data | 0x01B000 | 0x002000 | 0x01D000 |
| app0 | 0x020000 | 0x180000 | 0x1A0000 |
| app1 | 0x1A0000 | 0x180000 | 0x320000 |
| LittleFS | 0x320000 | 0x0E0000 | 0x400000 |

The partition map is internally contiguous and fits exactly in 4 MiB. Each OTA slot is 1.5 MiB; LittleFS is 896 KiB. Do not enlarge partitions or move offsets without checking the actual app binary, filesystem image, bootloader and OTA upload constraints.

This branch changes the generated `sdkconfig` flash header selection to 4 MB and adds the same default to `sdkconfig.defaults`. A clean `idf.py reconfigure` and full flash-size/partition validation are still required.

### P0 — OTA upload handler allocates the whole HTTP request

In `main/ota_update.c`, `ota_post_handler()` rejects requests above 8192 bytes but then allocates `malloc(req->content_len)` and reads the complete multipart body before parsing it. This creates a variable-size transient heap allocation on the HTTP server path, followed by additional allocations for multipart boundary strings. Under concurrent Wi-Fi/Ethernet/TLS activity this can fail due to lack of a sufficiently large contiguous block even when total free heap looks adequate.

**Recommended fix:** parse multipart data incrementally with a bounded reusable receive buffer (e.g. 1–2 KiB, selected after measuring header/boundary sizes), preserve parser state across receives, and stream firmware payload directly to `esp_ota_write()`. Never assume a TCP receive aligns to a multipart field or firmware chunk. Validate token, total size, chunk sequence, MD5 and boundary completion before committing the OTA partition. Keep OTA mutually exclusive with other memory-intensive operations if required by measured peak memory.

Do not blindly replace this handler with a fixed buffer without a stateful multipart parser: a boundary/header can cross receive boundaries.

### P1 — Wi-Fi buffer pools are provisioned generously

The current `sdkconfig` has 10 static RX buffers, 32 dynamic RX buffers, 32 dynamic TX buffers, management buffer count 32, and AMPDU RX/TX windows of 6. These pools are a significant baseline RAM cost. The defaults file says Wi-Fi disabled, but the tracked `sdkconfig` has Wi-Fi enabled and `main.c` unconditionally starts `wifi_manager_init()`.

**Recommended fix:** measure required concurrency, then test staged reductions (dynamic RX 32→16, dynamic TX 32→16, management buffers 32→16; validate AMPDU windows separately). Do not apply all reductions at once. Preserve AP+STA/STA/AP use cases and test roaming, reconnect, local web access, captive portal/DNS, cloud WebSocket and OTA under load. Keep Ethernet DMA buffers in internal DMA-capable memory.

### P1 — TLS input record buffer and certificate bundle

The configuration selects a 16 KiB MbedTLS input content length, 2 KiB output length, dynamic TLS buffers, and the full default certificate bundle (up to 200 certificates). Dynamic buffers help outside the active handshake, but peak TLS handshake/record memory can still be high.

**Recommended fix:** establish the actual cloud TLS server requirements. If supported by the server/certificate chain, use a dedicated CA certificate (already embedded as `main/ca_cert.pem`) or a narrowly scoped certificate bundle rather than the full public bundle. Evaluate a smaller TLS input content length (e.g. 8 KiB) only after testing the server's maximum TLS record/certificate chain. Keep certificate verification enabled. Measure peak internal heap during cold TLS connect and reconnect.

### P1 — BLE is only needed for pairing, but the configuration includes a broad NimBLE feature set

`main/main.c` does not start BLE in the normal startup path; `pairing_manager.c` starts BLE after stopping network services and reboots after pairing. `sdkconfig` nevertheless enables NimBLE with an 8192-byte host stack, 3 connections, large ATT prepare-entry capacity, 24 ACL buffers, 30 event buffers, and numerous standard GATT services (heart-rate, temperature, alert, time, etc.) although `ble_manager.c` implements a custom pairing service using GAP/GATT.

**Recommended fix:** first identify which optional services are pulled in by NimBLE configuration and remove unused standard services, retaining GAP/GATT, the custom 128-bit pairing service, security and the required pairing protocol. Reduce max connections to 1 and ATT prepare entries / event / ACL pools to the minimum compatible with the mobile pairing client. Test pairing with the actual mobile app and reconnect/timeout/error cases. Keep BLE disabled/stopped outside pairing as the current runtime design intends. The 8192-byte stack should only be reduced after stack high-water measurements.

### P1 — Task stacks should be sized from measured high-water marks

Explicit task stacks include WebSocket client 7168 bytes, local HTTP server 8192 bytes, Wi-Fi scan result worker 8192 bytes, pairing task 8192 bytes, RS485 request task 4096 bytes, Ethernet traffic task 4096 bytes, and several 3–4 KiB background tasks. These are potential savings, but reducing them by guesswork risks rare stack corruption.

**Recommended fix:** record `uxTaskGetStackHighWaterMark()` for each task after worst-case scenarios (TLS connect/reconnect, large WebSocket JSON, Wi-Fi scan, OTA, traceroute, RS485 bursts, pairing). Reduce only stacks with documented margin, in small increments; retain extra margin for error/logging paths.

### P2 — WebSocket and JSON transient allocations

`websocket_client.c` uses a 512-byte global RX buffer, 320-byte auth JSON stack buffer, 384-byte URI buffer and 7168-byte WebSocket task stack. `websocket_events.c` parses cJSON and builds/prints JSON for reports; traceroute serializes a result with multiple hop objects. `web_server.c` creates JSON trees for settings and prints a response string.

**Recommended fix:** keep the current protocol contract but avoid building large intermediate JSON trees where the payload is fixed/simple; use bounded serialization or a reusable scratch buffer with a clear single-owner rule. Check every cJSON allocation/add/print failure. For larger messages, enforce explicit maximum payload length and reject oversized inputs before parsing. Avoid sharing one scratch buffer between tasks without a mutex/ownership transfer.

### P2 — Event log snapshot duplicates data temporarily

`event_log.c` allocates a snapshot of the ring buffer and a second output buffer during flush/serialization. It already checks free heap, but the two allocations can fail from fragmentation.

**Recommended fix:** serialize records one at a time into bounded chunks, or use a single preallocated buffer / queue-based flush. Preserve ordering and avoid holding the event-log lock while doing NVS/flash writes. Measure peak memory at full ring capacity.

### P2 — Network/socket and lwIP limits

The tracked config sets 16 lwIP sockets, 16 active TCP PCBs, 16 listening TCP PCBs, TCP send and receive buffers of 5760 bytes, TCP out-of-order queues, TCP/IP mailbox size 32 and TCP/IP task stack 3072 bytes. The local HTTP server sets max_open_sockets=10. These values may be overprovisioned for the expected number of local clients plus cloud WS and OTA.

**Recommended fix:** map actual simultaneous sockets first (HTTP keep-alive, WebSocket local clients, cloud WebSocket, OTA, Modbus TCP, DNS/UDP). Then reduce socket/PCB/mailbox/queue sizes only to a documented upper bound plus headroom. Do not reduce TCP buffers/OOO queues until throughput, retransmission and OTA behavior have been tested on poor links.

### P2 — Flash image contents and build artifacts

LittleFS image source is `main/data`; tracked assets include background.jpg (~127 KB), crypto-js.min.js (~63 KB), JS/CSS/HTML and favicon. These are stored in the 896 KiB LittleFS partition, not the app partition. Remove or compress assets only after checking browser UI behavior and update packaging. The repository also contains a large generated `build/` tree and vendored `components/` sources; these inflate repository/clone/build maintenance costs but do not directly consume the ESP32's 4 MiB flash unless linked into the firmware or included in LittleFS.

## 3. Security and reliability observations adjacent to the memory audit

- `main.c` logs account login/password, Wi-Fi SSIDs/passwords and session tokens. Remove secrets from production logs and redact identifiers where possible. This does not materially reduce RAM, but it is an important release-hardening correction.
- The OTA multipart handler has repeated cleanup paths and dynamically allocated boundary strings. Refactor to one cleanup path after the streaming parser is covered by tests.
- `sdkconfig.defaults` contained the legacy/incorrect symbol `CONFIG_ESP32_WIFI_ENABLED=n`, while the checked-in `sdkconfig` uses `CONFIG_ESP_WIFI_ENABLED=y` and runtime code initializes Wi-Fi. The defaults are now aligned to Wi-Fi enabled. The defaults also differed from the checked-in configuration on FreeRTOS tick rate (100 vs 1000 Hz) and lwIP socket count (10 vs 16); this branch aligns those values to the current generated configuration so clean builds do not silently change runtime behavior. These are consistency fixes, not memory reductions.

## 4. Recommended implementation order

1. **Baseline measurements (no behavior change):** log free and largest internal 8-bit heap, DMA heap, minimum-ever free heap, task stack high-water marks, and heap fragmentation at boot, after Wi-Fi+Ethernet up, after TLS/WS connect, during scan, during OTA, and after repeated reconnects.
2. **Flash correctness:** set physical flash size to 4 MB (done in this branch); clean reconfigure, verify image header, partition table, app0/app1 fit, LittleFS image fit, and OTA target.
3. **OTA bounded-memory parser:** remove whole-request allocation; add multipart boundary/chunk regression tests and interrupted-upload tests.
4. **BLE config trim:** remove unused standard services and reduce pools only with mobile pairing regression coverage.
5. **Wi-Fi/lwIP tuning:** staged pool/queue reductions with AP+STA, cloud and local access stress tests.
6. **JSON/event-log allocation cleanup:** bound payload sizes and remove avoidable duplicate buffers.
7. **Task stack tuning:** only after high-water telemetry under worst-case scenarios.

## 5. Required acceptance tests

- Cold boot and 72-hour soak with Ethernet + Wi-Fi modes used by product, cloud WebSocket reconnect and RS485 polling.
- Repeated Wi-Fi scan/reconnect while local HTTP and cloud WebSocket are active.
- OTA upload via local browser and OTA pull, including bad token, wrong MD5, interrupted transfer, duplicate/out-of-order chunks, and repeated update attempts.
- BLE pairing from the supported mobile app, including timeout, malformed JSON and already-paired behavior.
- Traceroute while RS485 polling and cloud WebSocket are active.
- Record minimum-ever internal heap and largest free internal block; require no monotonic heap loss after repeated operations and sufficient largest-block margin before TLS/OTA.
- Verify all three flash consumers independently: bootloader/partition table, each OTA app slot, and LittleFS image.

## 6. Important limitations of this audit

This is a source/configuration audit, not a measured memory profile. No exact RAM savings are claimed. Actual savings depend on IDF build configuration, link-time elimination, runtime modes and peak concurrency. The repository's committed build outputs should be rebuilt cleanly with the intended ESP-IDF 5.5.3 toolchain before comparing `idf.py size`, `idf.py size-components`, map files and runtime heap telemetry.

**Current branch changes:** only the 4 MB flash-size configuration correction plus this audit report. High-risk runtime changes are documented as staged recommendations and are not silently applied.
