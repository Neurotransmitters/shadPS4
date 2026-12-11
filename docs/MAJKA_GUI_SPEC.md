<!-- SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project -->
<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# Majka GUI — pinned project requirements

## Project role
- **Majka** is its own named launcher project. The next project may build on it later, but Majka screens, branding, window titles, and user-facing text must never mention that other project.
- Majka is the shadPS4 Big Picture launcher experience, not a separate heavy launcher process.
- Keep the existing original branch `test/thd-majka-harness` untouched. Work only on `work/majka-launcher-integration`.

## Product and visual direction
- Preserve the useful shadPS4 Qt Launcher functionality while giving Majka its own identity and layout.
- Brand: **MAJKA** only; Bloodborne / Yharnam inspired, dark charcoal and restrained burgundy, readable ivory text. No slogans or labels referencing another project.
- All Majka UI text, navigation, dialogs, and submenus are English, regardless of the configured console language. Keep the console-language selector itself available for game/emulator compatibility.
- Modern, clear, controller- and keyboard-friendly navigation.
- Keep rendering inexpensive: no mandatory animated backgrounds, blur, translucent stacks, heavy shaders, or large always-running widgets.
- Main navigation: Home, Games, Profiles, Network, Host Override, Settings.
- The Big Picture font and UI are pinned to English (US) while the console language setting remains independently configurable.
- Network and Host Override must be first-class screens, not hidden in an experimental settings list.

## Required first-stage functionality
- Network Connected.
- Enable shadNet.
- Enable UPnP.
- ShadNet server and Web API server settings.
- P2P port setting.
- HTTPS remains enabled; do not recommend disabling HTTPS as a workaround.
- User/profile selection and direct shadNet NPID + password entry, saved with the existing user profile.
- Per-profile shadNet enable toggle.
- Host Override management matching the Qt Launcher's functional surface: global and per-game lists, enabled checkbox per row, match/source host, redirect target, add, edit, remove, import, export, save, reload, and published per-game download where practical.
- For Bloodborne title ID `CUSA03173`, the four known THD override rules must be present and enabled:
  - `https://ss4.scej-network.jp:20443` → `https://thehuntersdream.com:20443`
  - `ss4.scej-network.jp` → `https://thehuntersdream.com:20443`
  - `bb-playlog-test.s3.amazonaws.com` → `https://thehuntersdream.com:20443`
  - `bb-playlog-prod.s3.amazonaws.com` → `https://thehuntersdream.com:20443`
- Per-game overrides replace the global list while that game runs. Empty per-game list removes its file so global rules apply again.
- Provide a network diagnostic that distinguishes DNS/TCP reachability from actual credential authentication. Do not perform a second live login that could conflict with the game's own session.

## Authentication boundaries
- Baseline network path is standard shadNet: profile NPID/password, emulator performs actual authentication.
- Do not require Discord login, device-code flow, or THD website login for the baseline shadNet path.
- THD/bbhost account/device-code integration is deferred and must not block the baseline network path.
- Do not conflate shadNet login with THD Discord authentication.

## Scope order
1. Complete Majka GUI and Qt-equivalent Host Override controls.
2. Verify settings persistence, profile selection, global/per-game override behavior, and launch-time application order.
3. Build and test the launcher and perform a real Bloodborne shadNet network test.
4. Only after Majka is working, resume Fight Club features and mods.

## Current implementation checkpoint
- Initial Majka Big Picture navigation and first-pass Network, Profiles, and Host Override screens were added to `src/imgui/big_picture/big_picture.cpp`.
- A TCP reachability probe was added. It checks DNS/TCP only and deliberately does not authenticate the account.
- Host Override currently supports per-row enable/disable, inline editing, add/remove, JSON import/export, save/reload, global/per-game selection, and Bloodborne defaults. Title ID input is validated.
- Published shad-net override download, final visual polish, build validation, and actual in-game network authentication remain follow-up work.
- Do not mark Majka repaired until the GUI builds, opens, saves settings correctly, and Bloodborne authenticates over the intended network path.
