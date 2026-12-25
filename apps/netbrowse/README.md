# netbrowse

An XBE that lists the images on the xvblade server and mounts one as the
DVD drive. It is the on-console half of [netiso](../../plugins/netiso): the
plugin talks to the server, netbrowse only asks it for the list and tells
Cerbios what to mount.

Planned: netbrowse is to be integrated into UIX Lite 0.6, so browsing the
server becomes part of the dashboard instead of a separate XBE.

## Using it

Needs Cerbios with the plugin loader, `netiso.dll` in `E:\Cerbios\Plugins\`
and a reachable xvblade server.

| Button | Action |
|---|---|
| D-pad / left stick | move |
| L / R trigger | page up / down |
| A | mount the image and quick-reboot into it |
| Y | eject (unmount) |
| X | ask the server for the list again |
| B | quick-reboot back to the dashboard |

"netiso plugin is not loaded" means `\Device\NetIso0` does not exist: the
plugin is missing, was skipped (eject at boot, `.loading` flag) or refused
the Cerbios build. Check `E:\Cerbios\loader.log`.

## How it works

- `netiso_list` opens `\Device\NetIso0` and sends IOCTL `0x4E490001`, which
  returns the server's image names as a list of NUL-terminated strings.
- `netiso_mount` sends Cerbios' vdisk mount IOCTL with one part,
  `\Device\NetIso0\<name>`, linked as `\Device\CdRom0`, the same way Hermes
  mounts a local ISO. The mount survives the quick reboot that follows, so
  the game boots from it.
- Eject is Cerbios' vdisk unmount.

The vdisk structures and IOCTL codes are in
[docs/cerbios-vdisk.md](../../docs/cerbios-vdisk.md).

## Building

With the RXDK toolchain: `~/.local/share/rxdk/tools/Rxdk.Cli build --project-root .`
in this folder (it also wants `xdvdfs` in RXDK's `tools`), which reads
`rxdk.project.json` and writes `out/netbrowse.xbe`.
