# Stock firmware backup — ESP32-D0WD-V3 board (built-in LCD)

> Template: fill in the values for your own board after you take its full-flash
> backup (`python3 -m esptool --port YOUR_SERIAL_PORT read_flash 0x0 0x400000 esp32-stock-firmware-4MB.bin`).

- Chip: ESP32-D0WD-V3 rev v3.1, 4MB flash (mfr 0x68, dev 0x4016), MAC `YOUR_BOARD_MAC`
- USB bridge: CH340 (`YOUR_SERIAL_PORT`)
- Dumped: YOUR_DUMP_DATE, full 0x000000–0x400000
- SHA-256: `YOUR_BACKUP_SHA256`
- Firmware: Arduino core / esp-idf v4.4.5, built Jun 12 2023. SPIFFS empty, app1 and coredump unused.

Partition table (from 0x8000):

| name     | type | subtype | offset   | size     |
|----------|------|---------|----------|----------|
| nvs      | 0x01 | 0x02    | 0x009000 | 0x005000 |
| otadata  | 0x01 | 0x00    | 0x00e000 | 0x002000 |
| app0     | 0x00 | 0x10    | 0x010000 | 0x140000 |
| app1     | 0x00 | 0x11    | 0x150000 | 0x140000 |
| spiffs   | 0x01 | 0x82    | 0x290000 | 0x160000 |
| coredump | 0x01 | 0x03    | 0x3f0000 | 0x010000 |

## Restore

```sh
python3 -m esptool --port YOUR_SERIAL_PORT --baud 115200 \
  write_flash 0x0 esp32-stock-firmware-4MB.bin
```

Baud rates above 115200 failed on this CH340 cable ("Invalid head of packet"). Keep 115200.
Restoring also rewrites NVS, so WiFi credentials return to the dump's state.
