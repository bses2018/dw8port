# Changelog

All releases are on the [Releases page](https://github.com/bses2018/dw8port/releases).

## 0.2.0 (2026-12-27)

**Added**
- DLSS and FSR 3.1 upscaling in five steps (77 % to 33 %), with a sharpness slider. The HUD and text stay at full size. Off by default.
- Frame generation with FSR 3.1 (any graphics card) or DLSS (RTX 40 or newer), up to half your display's refresh rate.
- 30 FPS mode at full game speed, with menus at 60.
- New launcher in the game's own style, with DLC and Saves pages.
- New in-game menu in the game's own style, with drop-downs and a field of view slider.
- Import of the Dynasty Warriors 3 to 6 costume packs and the free Japanese voices from your own Steam copy.
- Import of Steam saves, with a backup of the current saves.
- Weapon affinity can be turned off (Mods page), after zmod by Fragonite.

**Changed**
- The Rage aura is on by default.
- Cutscenes run at 60 FPS at most and use the game's own field of view.
- The game keeps its own process priority slightly above normal.
- Heat haze no longer splits the scene into many small passes, after dw8xl-pc-port by worrycloud23.

**Fixed**
- White flashes in fire attacks.
- A late frame held back the frames after it.
- Cutscenes that sometimes played too fast.
- Stage timers that never started, which could leave a stage stuck (He Jin in Lu Bu's story).
- Strand hair, such as Red Hare's tail, drawn wrong on some starts.
- Smearing behind moving characters.

## 0.1.2 (2026-12-22)

**Fixed**
- AI and story events above 60 FPS run at the PS4's pace. This fixes *Escape from Luoyang* in the Wei story.
- Cutscenes no longer pick their characters from a frame step of 0 at high frame rates.
- The first minute of a fire attack no longer drops to about 50 FPS.

## 0.1.1 (2026-12-21)

**Added**
- V-Sync switch, off by default.

**Changed**
- Fire attacks run about twice as fast: about 40 to 80-90 FPS at 4K on an RTX 4090. Ported from dw8xl-pc-port by worrycloud23.

## 0.1.0 (2026-12-07)

First public build (early and experimental).
