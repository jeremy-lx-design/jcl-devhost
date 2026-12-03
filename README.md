# jcl-devhost

Manage jcl-devrpc devices from a computer.

Device sessions over BLE (framing, info / auth / adopt handshake) or MQTT (signed requests), the system identity (id + key, created on first run, importable) with its shared network settings, and per-user config paths.

On Windows, with esp-serial-flasher added first (`PORT=WINDOWS`, see [the fork with a Windows port](https://github.com/jeremy-lx-design/esp-serial-flasher/tree/windows-port)), also boards on USB (`jcl_flash.h`, `JCL_DEVHOST_FLASH`): ESP32 boards found on serial ports (identified by the MAC in the USB serial number when on the chip's own USB port), ESP-IDF builds found in a folder, and a background job that probes or flashes a board.

Part of the jcl libraries (category: Desktop). Used by [ble-tracking](https://github.com/jeremy-lx-design/ble-tracking).

## API

- `jcl_node.h`
- `jcl_system.h`
- `jcl_paths.h`
- `jcl_flash.h` (Windows, with esp-serial-flasher)

## Dependencies

- [jcl-blelink](https://github.com/jeremy-lx-design/jcl-blelink), [jcl-mqtt](https://github.com/jeremy-lx-design/jcl-mqtt), [jcl-devrpc](https://github.com/jeremy-lx-design/jcl-devrpc)
- cJSON; bcrypt (Windows)
- optional: [esp-serial-flasher](https://github.com/jeremy-lx-design/esp-serial-flasher/tree/windows-port) (Windows port), setupapi, cfgmgr32

jcl libraries don't include their dependencies as submodules: the project
using them adds every jcl library it needs, once, side by side.

## Use

```
git submodule add https://github.com/jeremy-lx-design/jcl-devhost libs/jcl-devhost
```

CMake (desktop): `add_subdirectory(libs/jcl-devhost)` after its dependencies, then link `jcl_devhost`.

## License

MIT, see LICENSE.
