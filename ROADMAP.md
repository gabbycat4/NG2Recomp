# Ninja Gaiden II recomp: roadmap

Already checked (2026-11-14): `ninjagaiden2.nes` is **mapper 4 (MMC3)**,
128 KB PRG + 128 KB CHR ROM, SHA-1 `b1796660e4a4cefc72181d4bf4f97999bc048a77`.
Same mapper as DD2, so the engine supports it. Still compare the SHA-1 with
the No-Intro entry for "Ninja Gaiden II - The Dark Sword of Chaos (USA)".

## Ground rules (from DD2 + Blades of Steel, see ../RecompLab)

1. **Ship a plain version first.** Milestone 1 is a playable, 100% native
   port with nothing fancy. Every feature after that is optional and can be
   switched off.
2. **One feature at a time, play-tested** against the last good build.
   MangoHud's line is a hint, not the verdict.
3. **Start from DD2 v1's way of pacing**: no emulation thread, in-between
   pictures positioned from the moment they're drawn. Only add the emulation
   thread if Milestone 2's timing shows NG2 needs it.
4. **Measure before building.** NG2's tricks (below) are guesses until the
   logs show them.

## Milestone 1: boots and runs native (playbook phases 1-4)

- Project from the BOSRecomp template. Engine pinned at `1f57896` (it has
  the pacing log) with the emulation thread **off** (no
  `present_from_snapshot`), which plays the DD2 v1 way; recomp-ui `1fb529b`.
  `src/ng2_extras.c` starts as measurement only (`--scroll-log` with scroll
  bands, `--oam-log`, `--ppu-log`).
- Route through the **opening cinema scene into Act 1 gameplay**, then a
  random-play tail. Check screenshots that it's really in gameplay.
- Harvest from real play with the diagnostics replay, especially cinema
  scenes, bosses and the ending.
- Done when: `native ... (100.0%)` and it plays at 60 like the original.

## Milestone 2: measure (phase 5)

- **Emulation cost per frame**: headless replay with `CYC_EMU_LOG` (from the
  DD2 experiment's engine patch). Tells us right away whether 120/180 will be
  easy (DD2: ~6.5 ms) or tight (BOS: ~8 ms).
- **HUD**: at the top, with a scanline-IRQ split, so the playfield is *below*
  it (the opposite of DD2). Find the split line and whether it shakes.
- **CHR bank switches mid-frame**: NG2 likely animates backgrounds and
  effects by swapping CHR banks. Log when and on which lines. This decides
  whether the snapshot needs per-line CHR.
- **Flashes**: lightning, full-screen flashes, bosses flashing when hit. List
  them with frame numbers (a phone video helps).
- **Sprites**: busiest line (shadow clones = heavy flicker), whether OAM
  rotates, and Ryu's **invincibility blink** (sprites hidden on alternate
  frames).
- **Camera and Ryu**: 30 or 60 Hz, step rhythm, vertical stages, wind.
- Write every finding in `notes.txt`.

## The train stage (Act 2-1)

The likely hardest level. Expected (to be measured, not assumed): the screen
split into horizontal **bands** that scroll at different speeds (scenery
racing past, the train itself, maybe ground), using several mid-frame scroll
writes. The scroll log lists every band per frame.

- Harvest it from real play (diagnostics replay); the route won't get there.
- Measure: how many bands, which lines, each band's speed and rhythm, whether
  the split lines shake, and whether CHR banks change mid-frame there.
- Eased camera and in-between pictures must move **each band on its own**,
  with its own speed. A band we can't follow is drawn as the game drew it.
- Fallback if that gets messy: easing off on multi-band screens only (still
  120/180 pictures a second, just no extra glide there).

## Milestone 3: the basics

- Edge crop (the top HUD split line may need its own fix, like DD2's).
- No sprite flicker with a stable overlap order (clones!).
- Sprite mask from OAM, never from colours.

## Milestone 4: eye-friendly (new territory)

- **Flash limiter**: soften sudden full-screen bright palette changes
  (lightning). New work, and the most useful thing in this game for comfort.
- **Steady Ryu while invincible**: always drawn, maybe semi-transparent,
  instead of blinking.
- Boss hit flashes: soften like BOS's steady glow, keeping their meaning.
- Every effect gets Off as an option.

## Milestone 5: smooth motion

- 120/180 pictures a second, **the DD2 v1 way first**.
- Eased camera that never touches the HUD rows.
- Character glide if Ryu/enemies move at 30 Hz.
- Cinema scenes: features switch off or behave (letterboxing, raster effects).

## Milestone 6: release

- Playbook phase 8 (defaults, fresh-config test) and phase 9 (README, stranger
  test, release workflow, `v1.0.0`).

## What I expect to be hard

1. The train stage's scroll bands with in-between pictures and easing.
2. Mid-frame CHR switching vs. the snapshot for in-between pictures.
3. The top HUD split with the eased camera.
4. The flash limiter (new), getting it gentle without hiding information.
5. Cinema scenes, which use tricks gameplay doesn't.
