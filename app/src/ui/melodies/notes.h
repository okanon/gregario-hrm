/*
 * Note frequencies (Hz, equal temperament, A4 = 440 Hz, rounded) for the
 * melody files. S means sharp: NOTE_CS5 is C#5.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef MELODY_NOTES_H_
#define MELODY_NOTES_H_

/* Silence for the given length. */
#define REST 0

/*
 * Note lengths from a tempo, for notes on a fixed grid. All arguments are
 * integer constants; results are rounded to whole milliseconds.
 *
 * MELODY_STEP_MS(bpm, div): one step of a grid with `div` steps per whole
 * note (4 = quarter notes, 16 = 16th notes) at `bpm` quarter notes per
 * minute. Example: MELODY_STEP_MS(420, 16) is 36 (35.7 ms).
 *
 * MELODY_ON_MS(step_ms, pct): the part of a step that sounds, `pct` %.
 *
 * MELODY_NOTE(note, step_ms, pct): one step as two tones, the note for
 * pct % of the step, then a rest for the remainder, so that repeated
 * notes stand out. Use it inside a melody array.
 */
#define MELODY_STEP_MS(bpm, div) \
	((240000 + ((bpm) * (div)) / 2) / ((bpm) * (div)))
#define MELODY_ON_MS(step_ms, pct) (((step_ms) * (pct) + 50) / 100)
#define MELODY_NOTE(note, step_ms, pct) \
	{ (note), MELODY_ON_MS(step_ms, pct) }, \
	{ REST, (step_ms) - MELODY_ON_MS(step_ms, pct) }

#define NOTE_C4 262
#define NOTE_CS4 277
#define NOTE_D4 294
#define NOTE_DS4 311
#define NOTE_E4 330
#define NOTE_F4 349
#define NOTE_FS4 370
#define NOTE_G4 392
#define NOTE_GS4 415
#define NOTE_A4 440
#define NOTE_AS4 466
#define NOTE_B4 494
#define NOTE_C5 523
#define NOTE_CS5 554
#define NOTE_D5 587
#define NOTE_DS5 622
#define NOTE_E5 659
#define NOTE_F5 698
#define NOTE_FS5 740
#define NOTE_G5 784
#define NOTE_GS5 831
#define NOTE_A5 880
#define NOTE_AS5 932
#define NOTE_B5 988
#define NOTE_C6 1047
#define NOTE_CS6 1109
#define NOTE_D6 1175
#define NOTE_DS6 1245
#define NOTE_E6 1319
#define NOTE_F6 1397
#define NOTE_FS6 1480
#define NOTE_G6 1568
#define NOTE_GS6 1661
#define NOTE_A6 1760
#define NOTE_AS6 1865
#define NOTE_B6 1976
#define NOTE_C7 2093
#define NOTE_CS7 2217
#define NOTE_D7 2349
#define NOTE_DS7 2489
#define NOTE_E7 2637
#define NOTE_F7 2794
#define NOTE_FS7 2960
#define NOTE_G7 3136
#define NOTE_GS7 3322
#define NOTE_A7 3520
#define NOTE_AS7 3729
#define NOTE_B7 3951
#define NOTE_C8 4186

#endif /* MELODY_NOTES_H_ */
