# Loopah

A loop-based music recording app for Linux. Early work in progress.

Passes the input to the output (Monitor), mirrors the system mixer volumes, shows a live scrolling waveform, and records continuously: while Monitor is on, a noise gate cuts the input into timestamped Opus clips (128 kbps) in `~/Music/Loopah`. Looping and overdubbing come next.

## Build

Needs a C compiler, GTK 3 and PulseAudio development headers:

```
sudo apt install build-essential libgtk-3-dev libpulse-dev libasound2-dev libopusenc-dev
make
./loopah
```

## Licence

MIT, see [LICENSE](LICENSE).
