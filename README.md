<p align="center">
  <img src=".github/assets/logo.svg" alt="Gregar.io HRM logo" width="240">
</p>

<h1 align="center">Gregar.io HRM</h1>

<p align="center">
  <b>HR gregario for your bike computer.</b><br />
  Relays heart rate from iPhone (such as AirHRM, HeartCast, and other iPhone heart rate apps) to BLE cycling computers.
</p>

<p align="center">
  <a href="https://github.com/okanon/gregario-hrm/actions/workflows/pipeline.yml"><img src="https://img.shields.io/github/actions/workflow/status/okanon/gregario-hrm/pipeline.yml?label=build%20firmware" alt="build firmware"></a>
  <a href="https://github.com/okanon/gregario-hrm/releases/latest"><img src="https://img.shields.io/github/v/release/okanon/gregario-hrm" alt="latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-blue" alt="Apache-2.0"></a>
</p>

---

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
