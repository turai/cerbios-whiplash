# xdi

The viewer for the [`xdi` plugin](../../README.md#xdi): shows an original Xbox's
picture and sound in a window, over the network. Rust, with winit and wgpu.

**It is for testing a console without a display attached,** not for playing games or
capturing gameplay: the picture is small, compressed and late. Screenshots and
recordings are there to document a test.

```
cargo run --release                   # finds the console by broadcast
cargo run --release -- 192.168.1.50   # or give its address
xdi --shot FILE.png [CONSOLE_IP]      # one picture, no window
```

| Key | Does |
|---|---|
| S | screenshot |
| R | starts and stops a recording (MP4; needs `ffmpeg` in the PATH) |
| M | mute |
| W | 4:3 or 16:9 |
| F, F11 | full screen |
| Q, Esc | quit |

Screenshots and videos (`xdi-DATE-TIME.png`, `.mp4`) go to the folder it was started
in. The title bar shows the picture's size, frames and data a second, the console's
CPU time per frame and its free memory, or why there is no picture.

**Building:** cargo; on Linux also pkg-config and ALSA's headers (`libasound2-dev`).
On NixOS: `nix-shell --run "cargo run --release"`. Only built and tried on Linux so
far.

**No picture?** The console needs `netcore.dll`, `xdi.dll` and
`EnableScreenshots = True` in `cerbios.ini`. If it is not found, give its address,
and let UDP port 28843 through the PC's firewall.

`cargo test` runs the unit tests. `plugins/xdi/test/fake_console.c` is a console to
try the viewer against.
