# Loopah

A loop-based music recording app for Linux. Early work in progress.

Right now it passes an audio input through to an audio output (pick both devices in the window). Looping and overdubbing come next.

## Build

Needs a C compiler, GTK 3 and PulseAudio development headers:

```
sudo apt install build-essential libgtk-3-dev libpulse-dev
make
./loopah
```

## Licence

MIT, see [LICENSE](LICENSE).
