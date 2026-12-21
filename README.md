<p align="center">
  <img src=".github/assets/logo.svg" alt="Gregar.io HRM logo" width="240">
</p>

<h1 align="center">Gregar.io HRM</h1>

<p align="center"><b>HR gregario for your bike computer</b></p>

<p align="center">
  <a href="https://github.com/okanon/gregario-hrm/actions/workflows/pipeline.yml?query=branch%3Amain+event%3Apush"><img src="https://img.shields.io/github/actions/workflow/status/okanon/gregario-hrm/pipeline.yml?branch=main&event=push&label=build%20firmware" alt="build firmware"></a>
  <a href="https://github.com/okanon/gregario-hrm/releases"><img src="https://img.shields.io/github/v/release/okanon/gregario-hrm?include_prereleases&sort=semver" alt="latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-blue" alt="Apache-2.0"></a>
</p>

---

Gregar.io HRM is firmware for a small BLE relay that carries your heart rate from a phone to a cycling computer. A phone app (such as AirHRM or HeartCast on iPhone) reads your heart rate from a wearable like AirPods Pro 3 or Apple Watch and broadcasts it over BLE. Gregar.io HRM picks it up and passes it on, so the bike computer sees an ordinary heart rate sensor.

It exists because some bike computers, while connected to a phone (for example, to its companion app), cannot also connect to a heart rate sensor that the same phone broadcasts. Gregar.io HRM sits in between, connecting to the phone on one side and to the bike computer on the other.

The data is forwarded unchanged, except notifications that report no sensor contact, which are dropped. Gregar.io HRM is built on Zephyr RTOS (nRF Connect SDK) and targets the Seeed XIAO nRF52840 and the SenseCAP MeshTracker X1.

> [!NOTE]
> Work in progress. The relay, LED patterns, button clicks and sounds for relay events work (checked on the SenseCAP MeshTracker X1). Auto power off and battery handling (low battery warning and cut-off) work as well, and the device reports its battery level and firmware version through the standard Battery and Device Information services.

## Compatibility

The tables list combinations that have been tried. Anything not listed is untested, not unsupported.
What the tested phone apps and bike computers were seen to do is in [docs/peers.md](docs/peers.md).
Reports of other combinations are welcome via [issues](https://github.com/okanon/gregario-hrm/issues) or pull requests.

Status: **Works** — tested end to end; **Partial** — works with limitations (see notes); **Not working**; **Not tested yet**.

### Phones and apps

Any phone app that broadcasts the standard BLE Heart Rate Service should work, so Android apps are expected to work as well.

| Phone  | App       | Heart rate source | Status | Firmware | Reported by |
|--------|-----------|-------------------|--------|----------|-------------|
| iPhone | AirHRM    | AirPods Pro 3     | Works  | v0.3.1   | maintainer  |
| iPhone | HeartCast | AirPods Pro 3     | Works  | v0.3.1   | maintainer  |

### Bike computers

Bike computers that support standard BLE heart rate sensors should work.

| Bike computer      | Status | Firmware | Reported by |
|--------------------|--------|----------|-------------|
| iGPSPORT BSC100Max | Works  | v0.3.1   | maintainer  |

BSC100Max: after about 90 s without heart rate (for example while switching phone apps), it can show 0 for a while before it shows heart rate again.

## Boards

| Board                   | Zephyr board name | Notes                                                                         |
|-------------------------|-------------------|-------------------------------------------------------------------------------|
| Seeed XIAO nRF52840     | `xiao_ble`        | Included in nRF Connect SDK                                                   |
| SenseCAP MeshTracker X1 | `meshtracker_x1`  | Defined in this repository ([details](boards/seeed/meshtracker_x1/README.md)) |

The MeshTracker X1 board definition is ported from [ZephCore](https://github.com/liquidraver/ZephCore/tree/master/zephcore/boards/nrf52840/meshtracker_x1) (MIT).

## License

Apache-2.0, except for files that state another license in their SPDX header. See [the MeshTracker X1 board README](boards/seeed/meshtracker_x1/README.md#origin-and-license) for the files ported from ZephCore.
