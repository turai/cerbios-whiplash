# uixlite

A "Network" category in [UIX Lite](https://github.com/OfficialTeamUIX/UIX-Lite)'s
Launcher: it lists the images on the [xvblade](../xvblade) server, and A
boots the one picked. It does what [netbrowse](../netbrowse) does, from
inside the dashboard.

Made for UIX Lite **0.6.261204** (the offline update package of the
v0.6-testing release). Every piece checks for that build and leaves any
other alone.

## Installing

1. `netcore.dll` and `netiso.dll` in `E:\Cerbios\Plugins\` (netiso adds the
   dashboard's `NetIsoList` / `NetIsoMount` functions, see
   [plugins/netiso](../../plugins/netiso)).
2. Patch the dashboard's Launcher script, on a PC, from your console's
   `C:\xboxdashdata.185ead00\default.xip`:

   ```sh
   ./patch_xap.py default.xip default_netiso.xip
   ```

   Copy `default_netiso.xip` back as `C:\xboxdashdata.185ead00\default.xip`.
   Keep the original: copying it back undoes this.
3. Add a Launcher category with the path `netiso:`, in
   `E:\TDATA\fffe0000\UIXLite\config.ini` (any free `TitleN`/`PathN` pair):

   ```ini
   [LauncherMenu]
   Title5=Network
   Path5=netiso:
   ```

   or in the dashboard: Settings > UIX Settings > Launcher.

Opening the category shows the list netiso fetched in the background
(when the dashboard started, and again after each visit), so it opens at
once; an image added on the server shows up from the next visit. Images
show as the game's title when the server knows it (sorted by title; two
images of one game show as `Title (file name)`), and as the file name
otherwise. A
mounts the image as the DVD drive and quick-reboots into it, the same way
netbrowse does. Without netiso.dll, opening the category fails.

A UIX Lite update replaces `default.xip`; run `patch_xap.py` on the new one.
It refuses a script it does not know, and netiso leaves a dashboard it
does not know alone.

## Turning off the update check

UIX Lite checks for updates at startup and offers to open its updater. A
[titlepatch](../../plugins/titlepatch) line in `E:\Cerbios\titlepatches.txt`
turns the check off for this build (`theConfig.CheckForUpdateAsync`, at
`0x20a590`, returns 0 at once; a manual check in Settings then says it could
not start):

```
FFFE0000 20A590 B901000000870D6082230031C083F901 : 31C0C30000870D6082230031C083F901  # UIX Lite 0.6.261204: no update check
```

The 16 original bytes occur once in that build's XBE, so another build is
left alone.

## Tools

- `xip.py`: lists, extracts and repacks the dashboard's XIP archives
  (`list`, `extract`, `replace NAME=FILE`). The format is in its header
  comment. Repacking an archive with its own files gives the same bytes;
  that holds for every XIP in UIX Lite 0.6.261204.
- `patch_xap.py`: the Launcher change above. It edits `harddrive.xap`
  (`GetTitleList` and `LaunchItem`) and nothing else in the archive.
