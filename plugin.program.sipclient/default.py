# -*- coding: utf-8 -*-
import os
import sys

import xbmcaddon

ADDON_DIR = xbmcaddon.Addon().getAddonInfo("path")
sys.path.insert(0, os.path.join(ADDON_DIR, "resources", "lib"))

import ui  # noqa: E402


if __name__ == "__main__":
    ui.GridWindow("script-sip-main.xml", ADDON_DIR, "Default", "1080i").doModal()
