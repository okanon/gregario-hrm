# Power on and power off melodies

The power on, power off and low battery melodies can be replaced at build time without changing the firmware code. Event sounds (relay started, heart rate lost, and so on) are fixed in `app/src/ui.c` ([design, 6.3](design.md#63-buzzer-boards-with-a-buzzer)).

## Melody file

A melody file is a C header that defines two arrays of `struct buzzer_tone` (`{ frequency in Hz, length in ms }`, frequency `REST` for silence):

```c
#include "notes.h"

static const struct buzzer_tone melody_power_on[] = {
	{ NOTE_C5, 100 }, { REST, 20 },
	{ NOTE_G5, 200 },
};

static const struct buzzer_tone melody_power_off[] = {
	{ NOTE_G5, 100 }, { REST, 20 },
	{ NOTE_C5, 200 },
};
```

- The default is `app/src/ui/melodies/default.h`. Copy it to start a new one.
- Optionally, `melody_low_battery[]` replaces the power off melody when the battery is empty (cut-off, [design, 7.3](design.md#73-low-battery-boards-with-battery-measurement)). Define `MELODY_HAS_LOW_BATTERY` with it; without it the cut-off plays the low battery warning sound (three low tones).

  ```c
  #define MELODY_HAS_LOW_BATTERY
  static const struct buzzer_tone melody_low_battery[] = {
  	{ NOTE_C5, 200 }, { REST, 100 }, { NOTE_G4, 400 },
  };
  ```
- `app/src/ui/melodies/notes.h` defines the note names `NOTE_C4` to `NOTE_C8` (equal temperament, A4 = 440 Hz). `S` means sharp: `NOTE_CS5` is C#5. It is found from any directory.
- For notes on a fixed grid, `notes.h` also gives lengths from a tempo:

  | Macro                             | Result                                                                                       |
  |-----------------------------------|----------------------------------------------------------------------------------------------|
  | `MELODY_STEP_MS(bpm, div)`        | One step in ms, `div` steps per whole note (16 = 16th notes), `bpm` quarter notes per minute |
  | `MELODY_ON_MS(step_ms, pct)`      | The sounding part of a step, `pct` %                                                         |
  | `MELODY_NOTE(note, step_ms, pct)` | Two tones: the note for `pct` % of the step, then a rest for the remainder                   |

  ```c
  #define STEP_MS    MELODY_STEP_MS(420, 16) /* 16th notes at 420 bpm: 36 ms */
  #define STEP(note) MELODY_NOTE(note, STEP_MS, 70)

  static const struct buzzer_tone melody_power_on[] = {
  	STEP(NOTE_C5), STEP(NOTE_E5), STEP(NOTE_G5), STEP(NOTE_C6),
  };
  ```

  Results are rounded to whole milliseconds, so a long melody drifts a little from the exact tempo.
- Put melodies that must not be committed (for example ones copied from other works) in `app/src/ui/melodies/local/`, which git ignores, or anywhere outside the repository. Never include them in a release.

## Selecting a file

`CONFIG_APP_MELODY_FILE` names the file, relative to `app/` or as an absolute path. Build with `-p` (pristine) after changing it, so that no earlier setting stays in the build directory. The build stops with `CONFIG_APP_MELODY_FILE not found` if the file does not exist.

### With a configuration file (recommended for local melodies)

1. Put the melody in `app/src/ui/melodies/local/`, for example `my.h`.
2. Create `app/src/ui/melodies/local/melody.conf` with one line:

    ```
    CONFIG_APP_MELODY_FILE="src/ui/melodies/local/my.h"
    ```

3. Build with that file added to the configuration (`EXTRA_CONF_FILE` is relative to `app/`):

    ```sh
    west build -b meshtracker_x1 app -d build/meshtracker_x1 -p -- \
      -DEXTRA_CONF_FILE=src/ui/melodies/local/melody.conf
    ```

4. Check that the build used it: `grep CONFIG_APP_MELODY_FILE build/meshtracker_x1/app/zephyr/.config`.

Both files stay out of git, and the same command works for every later build.

### On the command line, for one build

```sh
west build -b meshtracker_x1 app -d build/meshtracker_x1 -p -- \
  -DCONFIG_APP_MELODY_FILE=\"src/ui/melodies/local/my.h\"
```

The value is a Kconfig string, so the quotes are part of it and must be escaped in the shell.

### A new default for the project

Change `app/src/ui/melodies/default.h` itself and commit it. Do not point `app/prj.conf` at a file in `local/`: other clones do not have it, and their builds would stop.

## Limits

`app/src/buzzer.c` applies these whatever the file contains:

| Limit      | Value                                                           | Reason                                                                                                                           |
|------------|-----------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------|
| Duty cycle | 50 %                                                            | Buzzer rating                                                                                                                    |
| One tone   | 1 s at most                                                     | Buzzer rating; a guard timer stops the buzzer                                                                                    |
| One melody | Power on 2 s, power off and low battery 2.5 s at most, then cut | The melodies block the main thread. Power on plays before the first feed of the 4 s watchdog; power off plays right after a feed |
| Frequency  | 100 Hz–10 kHz, else rest                                        | Guard against typos                                                                                                              |

On the MeshTracker X1, tones from about 392 Hz to 4.2 kHz are clearly audible ([board checks](boards/meshtracker_x1.md#hardware-checks)). Boards without a buzzer ignore the melody file.
