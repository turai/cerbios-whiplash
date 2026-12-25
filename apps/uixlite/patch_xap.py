#!/usr/bin/env python3
"""Adds netiso's network category to UIX Lite's Launcher.

    patch_xap.py default.xip default_netiso.xip

Takes default.xip from C:\\xboxdashdata.185ead00\\ (UIX Lite 0.6.261204;
anything else is refused) and writes a copy whose Launcher script
(harddrive.xap) lists the xvblade server's images for any Launcher category
whose path is "netiso:", and mounts the one picked with A. Add the
category in config.ini:

    [LauncherMenu]
    Title5=Network
    Path5=netiso:

(any free TitleN/PathN pair), or in the dashboard: Settings > UIX Settings
> Launcher. The functions it calls come from netiso.dll
(plugins/netiso/dash.c); without the plugin, opening that category fails.
The input file is not changed.
"""
import hashlib
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from xip import Xip  # noqa: E402

SCRIPT = "harddrive.xap"
SCRIPT_SHA256 = "8103353ab7e3cc5ff3553e75da704f1184c94bdda6b09765ff253f3f04b583ee"  # UIX Lite 0.6.261204
CATEGORY = "netiso:"

# (anchor, replacement): each anchor must occur exactly once.
EDITS = [
    # The category's list: the server's images instead of the folder cache.
    ("function GetTitleList(mnuName)\r\n{\r\n",
     "function GetTitleList(mnuName)\r\n{\r\n"
     "\tvar nNetIso = GetMenuIndex(mnuName);\r\n"
     "\tif(nNetIso >= 0) { if(arrMenuPaths[nNetIso] == \"" + CATEGORY + "\") return GetNetIsoList(); }\r\n"),
    # Launching from it: mount and quick-reboot (netiso), nothing to look up on disk.
    # An entry is "<title>;<file>" when the server knows the game (shown: the title).
    ("function LaunchItem(x,y)\r\n{\r\n",
     "function GetNetIsoList()\r\n{\r\n"
     "\tvar sNames = theConfig.NetIsoList();\r\n"
     "\tif(sNames == \"\") return new Array;\r\n"
     "\treturn Split(sNames,\"|\").sort();\r\n"
     "}\r\n\r\n"
     "function LaunchItem(x,y)\r\n{\r\n"
     "\tif(x == \"" + CATEGORY + "\")\r\n\t{\r\n"
     "\t\tif(theConfig.NetIsoMount(y.substr(y.indexOf(\";\") + 1)) == 0) TellUser(Translate(\"Could not mount the network image.\"), \"\");\r\n"
     "\t\treturn;\r\n\t}\r\n"),
]


def patch(script):
    if hashlib.sha256(script).hexdigest() != SCRIPT_SHA256:
        raise ValueError(f"{SCRIPT} is not UIX Lite 0.6.261204's (already patched, or another version)")
    text = script.decode("latin-1")
    for anchor, replacement in EDITS:
        if text.count(anchor) != 1:
            raise ValueError(f"anchor found {text.count(anchor)} times: {anchor.splitlines()[0]}")
        text = text.replace(anchor, replacement)
    return text.encode("latin-1")


def main(argv):
    if len(argv) != 3:
        sys.exit(__doc__)
    if os.path.abspath(argv[1]) == os.path.abspath(argv[2]):
        sys.exit("patch_xap.py: write to a new file; the input is left alone")
    archive = Xip(open(argv[1], "rb").read())
    if SCRIPT not in archive.names:
        raise ValueError(f"no {SCRIPT} in {argv[1]}: not the dashboard's default.xip")
    out = archive.replace({SCRIPT: patch(archive.contents(SCRIPT))})
    with open(argv[2], "wb") as f:
        f.write(out)
    print(f"{argv[2]}: Launcher categories with path {CATEGORY} list netiso images")


if __name__ == "__main__":
    try:
        main(sys.argv)
    except (ValueError, OSError) as error:
        sys.exit(f"patch_xap.py: {error}")
