SPDX-License-Identifier: GPL-2.0-or-later

MAJKA PORTABLE START

1. Keep Majka.bat and shadPS4.exe in the same folder.
2. Double-click Majka.bat to open the MAJKA Big Picture interface.
3. Add or select your Bloodborne game folder in the interface.

IMPORTANT

MAJKA is integrated into shadPS4.exe. Majka.bat only starts that executable
with the --big-picture option; there is no separate Majka.exe at this stage.

MAJKA does not use Qt. Qt6 DLLs and Qt Launcher support files are not runtime
dependencies of MAJKA. You may keep the Qt Launcher files in the folder if you
still want to use Qt Launcher, but MAJKA does not load them.

Do not delete shadPS4.exe: it contains the emulator and the MAJKA interface.
The launcher changes its working directory to this folder. If a "user" folder
exists beside shadPS4.exe, shadPS4 uses it for portable settings, profiles,
saves and logs. If it does not exist, the normal Windows AppData location is
used: %APPDATA%\shadPS4. To make an existing installation portable, copy that
shadPS4 data folder into a new "user" folder beside the executable.

The package does not include Bloodborne game files, firmware, keys, or
graphics-driver components. Use your own legally obtained game dump and the
required system/Vulkan drivers.
