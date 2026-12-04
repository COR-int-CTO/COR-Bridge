# COR OTA over WebSocket protocol v1

This protocol transfers the combined FW_LNK package contents over the already authenticated device WebSocket: LittleFS first, firmware second.
It does not replace or modify the legacy HTTPS pull transport (ota_pull.c).

## FW_LNK container

The server receives the existing post-build package without changing its format:

```text
uint32 little-endian filesystem_size
filesystem_size bytes of storage.bin
uint32 little-endian firmware_size
firmware_size bytes of application .bin
```

The server validates both lengths against the exact package size and computes a separate SHA-256 for each image. It streams each range from the package file; it does not read the entire package into RAM.

## Scope

- Two images are transferred sequentially under the same transfer_id: `filesystem`, then `firmware`.
- The existing partition table is unchanged. LittleFS is written to the existing `storage` partition; firmware is written to the inactive OTA app slot.
- The device unmounts LittleFS before erasing/writing it and remounts it after the filesystem image has been verified. Power loss during this write can corrupt LittleFS (accepted project trade-off).
- One binary WebSocket message carries one data block.
- Maximum payload is 1024 bytes.
- Stop-and-wait flow control: the server MUST wait for the device ACK before sending the next block.
- The device writes blocks in a dedicated OTA writer task, not in the WebSocket event callback.
- The server must keep its receive loop active while sending, because it must receive ACKs.

## Start (text JSON)

```json
{
  "command_type": "update_firmware",
  "transport": "websocket",
  "protocol_version": 1,
  "transfer_id": 305419896,
  "image_type": "filesystem",
  "filename": "FW_LNK_release.bin",
  "size_bytes": 917504,
  "chunk_size": 1024,
  "sha256": "<64 lowercase hexadecimal characters>"
}
```

For `filesystem`, the device validates the existing `storage` partition, unmounts LittleFS, erases the rounded-up image range, and sends `ota_ws_ready`. For `firmware`, it validates the inactive OTA slot and calls `esp_ota_begin()`. Firmware start is accepted only after a successful filesystem image with the same transfer_id.
The server must not send data before receiving this response.

## Binary DATA message

Each binary WebSocket message has a 28-byte header followed by payload bytes.

| Offset | Size | Field | Encoding |
|---:|---:|---|---|
| 0 | 4 | Magic COR1 | ASCII |
| 4 | 1 | Protocol version | unsigned byte, 1 |
| 5 | 1 | Message type | unsigned byte, 1 = DATA |
| 6 | 2 | Flags | big-endian, must be 0 |
| 8 | 4 | Transfer ID | unsigned big-endian |
| 12 | 4 | Sequence | unsigned big-endian, starts at 0 |
| 16 | 4 | Offset | unsigned big-endian, starts at 0 |
| 20 | 2 | Payload length | unsigned big-endian |
| 22 | 2 | Reserved | big-endian, must be 0 |
| 24 | 4 | CRC32 | unsigned big-endian, IEEE CRC-32 of payload only |
| 28 | N | Payload | raw image bytes |

payload_length must be between 1 and chunk_size; the full message length must equal
28 + payload_length. Every block must use the expected transfer ID, sequence and offset.
The final block may be shorter than chunk_size.

The device supports WebSocket frame fragmentation by reassembling the binary message before
validating its 28-byte application header.

## ACK (text JSON)

After a block has been successfully written to the target partition (LittleFS via esp_partition_write(), firmware via esp_ota_write()) and included in the
running SHA-256 digest, the device sends:

```json
{
  "command_type": "ota_ws_ack",
  "protocol_version": 1,
  "transfer_id": 305419896,
  "sequence": 0,
  "next_sequence": 1,
  "next_offset": 1024,
  "status": "ok"
}
```

The server must send exactly one block and wait for the matching ACK before sending the next.
A missing ACK must be treated as a transfer timeout; do not send the next block speculatively.

## Finish (text JSON)

After the ACK for the final block of each image, the server sends:

```json
{
  "command_type": "ota_ws_finish",
  "protocol_version": 1,
  "transfer_id": 305419896,
  "size_bytes": 1339264,
  "sha256": "<same 64-character SHA-256>"
}
```

The device checks exact byte count and SHA-256. For `filesystem`, it remounts LittleFS and sends `ota_ws_image_complete`; the server must then start the `firmware` image using the same transfer_id. For `firmware`, the device calls esp_ota_end() and esp_ota_set_boot_partition(), sends ota_ws_complete, and reboots.

## Abort

If the server-side sender times out or encounters an I/O error, it sends
`command_type: "ota_ws_abort"` with the active `transfer_id`. The device aborts
the current image, attempts to remount LittleFS if it was unmounted, and re-enables
WebSocket reconnect.

## Errors and compatibility

The device sends ota_ws_error on validation, sequence, Flash or digest errors and aborts
the in-progress OTA handle. The current boot partition is not changed on failure.

Legacy commands containing firmware_url without transport=websocket continue to use
the existing HTTPS pull task and ota_pull.c unchanged.

## Server behavior

The server streams the LittleFS range first and waits for `ota_ws_image_complete`.
Only then does it stream the firmware range under the same transfer_id and wait for
`ota_ws_complete`. The device receive loop remains active in a separate task while the
sender waits for READY/ACK/completion messages, preventing the old receive-loop deadlock.
