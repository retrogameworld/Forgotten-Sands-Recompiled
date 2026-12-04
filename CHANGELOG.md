# Changelog

All releases of Forgotten Sands Recompiled (Windows PC). The newest version is at the top.

## 1.3.3 (2026-12-04)

- Fixed: every checkpoint left an old save behind (about 1 MB each), so the `user\save` folder kept growing. Old
  saves are now deleted again, like on the console, but only after the new save has been written completely, so a
  crash while saving can never lose your progress. Saves left over from earlier versions are cleared at your first
  save on this version; the save the game loads is always kept.
- Fixed: a system function the game uses to compare file paths always answered "equal". It now compares them
  properly.
- Tested: longer play sessions (15-20 minutes of continuous play) without crashes and without memory growth.

## 1.3.2 (2026-12-04)

- Fixed: bought upgrades, XP and level were lost after quitting and restarting the game (reported on GitHub for the
  Android version, the same on the PC). The game keeps them in the Xbox profile, not in the save file, and writes them
  there every time it saves. That data was thrown away, so every restart began again at level 0 with nothing bought.
  It is now kept in the `user` folder (`profile_settings.bin`) and given back to the game at the next start. Progress
  from before this version was never stored, so XP and upgrades are kept from your first save on 1.3.2 onwards.

## 1.3.1 (2026-12-03)

- Fixed: Upgrade Points did not add up (reported on GitHub for the Android version, the same on the PC). Levelling
  up showed the "new Upgrade Points" message, but the Upgrade Menu always said 0 points, so nothing could be bought.
  A piece of the game's code that tells which upgrades are already bought was translated wrongly, so 11 of the
  upgrades counted as bought and used up every point earned. Points earned before this version are not lost: they
  show up in the Upgrade Menu after updating.

## 1.3 (2026-12-01)

- New: Xbox button pictures. `button_style` in `settings.toml` now works on the PC: `"auto"` (the new default) shows
  Xbox buttons with an Xbox / XInput controller and PlayStation buttons with a DualShock / DualSense or any other
  controller; `"xbox"` and `"playstation"` always show those. A `settings.toml` from an older version is switched to
  `"auto"` at the first start (GitHub issue #1).
- Fixed: missing walls, floors and textures on Linux with Proton / Wine, worse at high frame rates. Wine loads the
  program where the game's memory belongs, so the game's memory was set up without the link between two views of
  the same memory that the game relies on; it is now placed elsewhere with that link (GitHub issue #2). Windows
  was not affected.

## 1.2.1 (2026-11-28)

- Sound: the game's own sound-mixing thread now runs at a higher priority, so the sound keeps up when the PC is busy
  (from the Android sound fixes; the PC version had no reported sound problems).
- The source code now includes the Android version's sound fixes (1.4.1 - 1.4.3).

## 1.2 (2026-11-27)

- New: achievements. The game's 40 Xbox 360 achievements now unlock as you play. A notice with the achievement's icon,
  name and gamerscore appears at the top of the screen for a few seconds. Story achievements you passed before this
  version can unlock soon after you continue your save. Unlocks are kept in
  `achievements\unlocked.txt` in your save folder, and the full list (names, descriptions, icons) is in
  `achievements\list.json`. To reset them, set `reset_achievements = true` in `settings.toml` (clears them at the
  next start, then turns back to `false`) or delete `unlocked.txt`. Your game saves are separate and not touched.
- Removed: the "Uplay - Action completed" popup at the top right of the screen (left over from the game's Uplay
  rewards, which no longer exist).

## 1.1 (2026-11-27)

- Fixed: enemies did not attack and jars could not be broken in 1.0 (found through the Android version: the memory
  change in 1.0 placed the game's memory blocks directly one after another, which the game does not expect). The
  memory fix (no more running out of memory) stays.

## 1.0 (2026-11-27)

First numbered release. Releases before it were named by date (the last one: v2026.11.24). Changes since v2026.11.24:

- Fixed: walls, floors and stairs of some rooms were missing (the desert backdrop showed through), for example in the
  corridor after the first save and in the courtyard after the gate.
- Fixed: the game's memory filled up as you played on, which could make level parts go missing or crash the game after
  some minutes in places. It now uses about half as much of the console's memory.
- Fixed: a rare crash or freeze in the sound engine (sound contexts now come from their own pool, like on the console).
- Fixed: a flickering wall where the game reused a buffer for another kind of data.
- Fixed: a white stripe at the left edge after skipping the Ubisoft logo.
- If the graphics card or its driver lacks something the game needs, the error message now says what is missing.
