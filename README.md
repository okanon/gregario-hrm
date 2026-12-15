# gregario-hrm
HR gregario for your bike computer — relays heart rate from iPhone (such as AirHRM, HeartCast, and other iPhone heart rate apps) to BLE cycling computers.

> [!NOTE]
> Work in progress. The relay is not implemented yet. The repository currently contains the board definition for the SenseCAP MeshTracker X1 and a bring-up app (blinky with a safety net).

## Boards

| Board                   | Zephyr board name | Notes                                                                         |
|-------------------------|-------------------|-------------------------------------------------------------------------------|
| Seeed XIAO nRF52840     | `xiao_ble`        | Included in nRF Connect SDK                                                   |
| SenseCAP MeshTracker X1 | `meshtracker_x1`  | Defined in this repository ([details](boards/seeed/meshtracker_x1/README.md)) |

The MeshTracker X1 board definition is ported from [ZephCore](https://github.com/liquidraver/ZephCore/tree/master/zephcore/boards/nrf52840/meshtracker_x1) (MIT).

## License

Apache-2.0, except for files that state another license in their SPDX header. See [the MeshTracker X1 board README](boards/seeed/meshtracker_x1/README.md#origin-and-license) for the files ported from ZephCore.
