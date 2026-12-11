MAJKA PORTABLE PACKAGE

PACKAGE FILES
- shadPS4.exe: the emulator core with the integrated Majka Big Picture interface.
- Majka.exe: a small Windows bridge for launching Majka through QtLauncher.
- Majka.bat: a standalone launch shortcut.
- MAJKA_PORTABLE_README.txt: this guide.

STANDALONE USE
Keep Majka.exe, shadPS4.exe and Majka.bat together in one folder.
Run Majka.exe or Majka.bat. If a "user" folder exists in the working folder,
shadPS4 stores its configuration and data there; otherwise it uses the normal
Windows application-data location.

USE WITH THE OFFICIAL QTLAUNCHER PORTABLE PACKAGE
Do not replace or delete QtLauncher.exe, its Qt DLLs, or your existing emulator
versions. QtLauncher is a frontend and stores its portable data in the root
"user" and "launcher" folders. Its emulator versions are stored below
"launcher\versions".

1. In the QtLauncher portable root, create:
   launcher\versions\Majka
2. Copy BOTH Majka.exe and shadPS4.exe from this package into that Majka folder.
3. Open QtLauncher > Version Manager > Add Custom Version.
4. Select launcher\versions\Majka\Majka.exe and name the version "Majka".
5. Select "Majka" in the version selector and launch Bloodborne.

Majka.exe starts its sibling shadPS4.exe with --big-picture and --same-process,
forwards the standard input/output handles used by QtLauncher IPC, and preserves
QtLauncher's working directory. This lets the emulator continue to use the
portable root "user" folder instead of creating a second profile folder beside
the version executable.

Keep your original shadPS4 version as a fallback. Do not remove it until the
Majka build has been tested on your machine.

RUNTIME REQUIREMENTS
Majka does not use Qt DLLs. Do not copy QtLauncher DLLs or Lantern/Supermedo DLLs
into the Majka version folder. Keep the Microsoft Visual C++ 2022 runtime and
a current Vulkan-capable graphics driver installed.

NETWORK MODES
- Classic shadNet + Host Override: enable shadNet for the primary profile and
  leave the THD backend disabled. Use the four Bloodborne Host Override rules.
- THD backend: this is a separate NP/sceNet backend using the THD Online ID and
  token. It replaces the game's shadNet NP path; it is not a second shadNet login.
