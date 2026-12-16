# The session log

Loopah writes every playback action to a log, together with the complete state after it.
With the log and the clip files, a session can be played back later, and after a restart
Loopah continues exactly where it left off (the state of the last line is put back).

The log is `~/Music/Loopah/sessions/session_<date>.jsonl`: one JSON object per line, appended as
things happen. Clips are referenced by file name, relative to `~/Music/Loopah`.

## A line

```json
{"seq":6,"time":"2026-12-12 04:26:33.586","unix_us":1797045993586000,"mono_us":10513612345,
 "kind":"mute","detail":{"track":2,"muted":true},"state":{...}}
```

* `seq` counts lines, `time` is local time, `unix_us` is the wall clock in microseconds,
  `mono_us` is `CLOCK_MONOTONIC` in microseconds (it restarts at every boot; use `unix_us` to order
  events across restarts).
* `kind` says what happened, `detail` has the specifics, `state` is the complete playback state
  after the event (not present on `session_stop`).

## Kinds

What you did (the time is when you did it):

| kind | detail |
|------|--------|
| `session_start` | `restored` (state taken from the log), `was_playing` |
| `session_stop` | |
| `transport` | `action`: `play` or `stop` |
| `load` | `track`, `clip`, `t0_s`, `frames` (tracks 2 and up); the tempo giver also has `bpm`, `beats`, `onset_s` |
| `mute` | `track`, `muted` |
| `volume` | `track`, `volume` (percent; logged once, after a drag ends) |
| `monitor` | `on` (the live input, track 0, is muted exactly when this is off) |
| `live_level`, `live_name` | the level and name of track 0 |
| `track_count` | `count` |
| `recording` | `on`: continuous recording switched on or off |
| `clip_recorded` | `clip`, `start_mono_us`, `duration_s`, `input`, `live_name` |

What the audio engine did (the time is when it was **heard**, output latency included):

| kind | detail |
|------|--------|
| `applied_play`, `applied_stop` | the tracks started / stopped sounding |
| `applied_clip_start` | `track`, `audible`: a loaded clip began its first round |
| `applied_mute` | `track`, `audible`: a mute or unmute took effect |

A load, a mute and an unmute never act in the middle of a clip. They take effect where the
track's next round starts, so the applied event comes later than the request that caused it.

## The state

```json
{"transport":{"playing":true},
 "live":{"name":"Synth","monitor":true,"level":100,"input":"USB Audio ...","input_id":"alsa_input...."},
 "track_count":4,
 "tracks":[
  {"n":1,"role":"tempo_giver","clip":"2026-12-12_03-05-03.opus","bpm":83.0,"beats":4,"onset_s":2.96,"muted":false,"volume":100},
  {"n":2,"role":"clip","clip":"2026-12-12_03-56-36.opus","t0_s":0.8176,"frames":248400,"muted":true,"volume":38},
  {"n":3,"role":"empty","clip":"","t0_s":0,"frames":0,"muted":false,"volume":100}]}
```

`n` is the track number; track 0, the live input, is the `live` object. A tempo giver plays the first
bar of its clip, starting at `onset_s`, a bar being `beats` beats at `bpm`. A clip in track 2 and up
plays `frames` frames (48 kHz stereo) of its clip starting at `t0_s`, and loops. Muted and volume
are what was asked for; `applied_mute` says when a mute really began.

## Playing a session back

1. Start at the first `transport` / `applied_play` event; its `mono_us` is when the first loop was
   heard.
2. Every track is a loop: the tempo giver loops one bar, a clip loops `frames` frames. All loops start
   together at `applied_play`.
3. Follow the `applied_clip_start` and `applied_mute` events at their `mono_us` times for what
   changed and when, and the `volume` events for levels.
4. `clip_recorded` places what was played live (track 0) on the same time line.

Continuing a session after a restart needs only the `state` of the last line that has one.
