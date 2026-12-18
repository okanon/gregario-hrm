# Boards

This folder has one document per supported board. The [requirements](../requirements.md) and the [architecture](../architecture.md) do not depend on a particular board; everything that does is here.

## Board matrix

| Board                   | Zephyr board name | Role        | Document                               |
|-------------------------|-------------------|-------------|----------------------------------------|
| SenseCAP MeshTracker X1 | `meshtracker_x1`  | Product     | [meshtracker_x1.md](meshtracker_x1.md) |
| Seeed XIAO nRF52840     | `xiao_ble`        | Development | [xiao_ble.md](xiao_ble.md)             |

Roles:

| Role        | Meaning                                                                                                                                                          |
|-------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Product     | The board riders use. Release acceptance (requirements, section 2) is checked on it.                                                                             |
| Development | A board with a reset button and an easy recovery. New drivers and configuration are tried on it first, and tests that hang the device on purpose run only on it. |

## Capabilities

Capabilities are defined in the [architecture](../architecture.md#22-capabilities).

| Capability          | MeshTracker X1  | XIAO nRF52840 |
|---------------------|-----------------|---------------|
| RGB LED             | Yes             | Yes           |
| User button         | Yes             | No            |
| Buzzer              | Yes             | No            |
| Built-in battery    | Yes             | No            |
| Battery measurement | Yes *(planned)* | No            |
| Parts to keep off   | Yes             | No            |
| Reset button        | No              | Yes           |
| Debug port (SWD)    | Not reachable   | Pads          |

## Adding a board

Follow the steps in the [architecture](../architecture.md#23-adding-a-board). Copy the template below to `<board>.md`, fill in every section, and add the board to both tables above. Write "not checked" rather than leaving a section out.

## Template

```markdown
# <Board name>

Zephyr board name: `<board>`. Role: <product | development>.
Board definition: <in NCS | boards/<vendor>/<board>/ (source, license)>.

## Summary

<One paragraph: what the board is, what makes it easy or risky to work with.>

## Platform check

| Item              | Value                                 |
|-------------------|---------------------------------------|
| SoC               | nRF52840                              |
| Bootloader        | <name and version>                    |
| Board-ID          | `<INFO_UF2.TXT Board-ID>`             |
| SoftDevice        | S140 <version>                        |
| Partition file    | `nrf52840_partition_uf2_sdv7.dtsi`    |
| Hardware recovery | <reset button \| button + USB \| ...> |
| UICR items set    | <list, or none>                       |

## Capabilities and pins

| Capability | Devicetree name | Pin | Notes |
|------------|-----------------|-----|-------|

## Parts kept off

| Part | Devicetree name | How it is kept off | Pin |
|------|-----------------|--------------------|-----|

## Bootloader behavior

<DFU triggers at boot, DFU timeouts, LED indication.>

## Recovery paths

| Path | Available | Checked on hardware |
|------|-----------|---------------------|

## Known issues and constraints

## Hardware checks

| Date | Firmware | What was checked | Result |
|------|----------|------------------|--------|

## References
```
