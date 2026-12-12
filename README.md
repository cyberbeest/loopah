# Loopah

A loop-based music recording app for Linux. Early work in progress.

Passes the input to the output (Monitor), mirrors the system mixer volumes, shows a live scrolling waveform, and records continuously: a noise gate cuts the input into timestamped Opus clips (128 kbps) in `~/Music/Loopah`, with a switch for it in the sidebar. Select a clip to name it and get a tempo guess with a confidence value (analysed on demand); hold a clip's play button to preview it. One clip can be the tempo giver: track 1 loops its first bar. Looping and overdubbing of the other tracks come next.

## Build

Needs a C compiler, GTK 3 and PulseAudio development headers:

```
sudo apt install build-essential libgtk-3-dev libpulse-dev libasound2-dev libopusenc-dev libopusfile-dev
make
./loopah
```

## Licence

MIT, see [LICENSE](LICENSE).
