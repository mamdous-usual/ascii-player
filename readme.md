# Ascii Player

A terminal video player that renders frames as ASCII art instead of pixels, with synced audio and live playback controls. Uses `ffmpeg`/`ffprobe` for decoding and SDL2 for audio.

```
             i[]]]]]]]-?)vY|||//////////l,:;;;;;;;;;^n8*#########MaYYYYYYYYYYYYU
             i[?]]]]-?/UOwC(////////////l,:::::::::;`n8*#########MaYYYYYYYYYYYXY
             i[?]]-?/UmmOZJ(////////////l,:::::::::;`n8*#########MaYYYYYYYYYYYXY
PLAYING | vol 100% | 00:12 / 03:41 | [space]pause [q]quit [m]mute [up/down]vol
```

## Requirements

- C++17 compiler (`g++` or `clang++`)
- `ffmpeg` and `ffprobe` on `PATH`
- SDL2 dev libraries

```bash
sudo apt-get install libsdl2-dev   # Debian/Ubuntu
sudo dnf install SDL2-devel        # Fedora
sudo pacman -S sdl2                # Arch
brew install sdl2                  # macOS
```

## Build

```bash
g++ -O2 -std=c++17 ascii_player.cpp -o ascii_player -lSDL2 -lpthread
```

On macOS, Homebrew installs SDL2 outside the default include path:

```bash
g++ -O2 -std=c++17 ascii_player.cpp -o ascii_player \
  -I$(brew --prefix sdl2)/include -L$(brew --prefix sdl2)/lib -lSDL2 -lpthread
```

## Usage

```bash
./ascii_player video.mp4                  # auto-fit terminal
./ascii_player video.mp4 native           # exact source resolution
./ascii_player video.mp4 120 40           # fit within 120x40
./ascii_player video.mp4 120 40 --color   # colored ASCII
./ascii_player video.mp4 200 60 --detailed  # force the 69-char ramp
./ascii_player video.mp4 200 60 --simple    # force the 10-char ramp
```

By default the character ramp is chosen automatically: the fine 69-char
ramp (smoother shading) once rendered width hits 100+ columns, the bold
10-char ramp below that, since the extra tonal steps just look like noise
at small sizes.

Aspect ratio is preserved by default — the source is scaled to fit your
terminal, correcting for monospace cells being about twice as tall as
wide.

## Controls

| Key | Action |
|---|---|
| `space` / `p` | pause / resume |
| `q` | quit |
| `m` | mute / unmute |
| `↑` / `↓` | volume up / down |
| `←` / `→` | seek back / forward 5s |

## Notes

- Audio is fully decoded into memory as raw PCM before playback starts, so long files use more RAM.
- Seeking restarts the ffmpeg pipe at the new timestamp; audio repositions instantly since it's already in memory.
- If the source has no audio track, video still plays silently.
- If stdin isn't a real terminal, interactive controls are disabled and the video just plays to completion (Ctrl+C still quits).

## License

MIT — see [LICENSE](LICENSE).
