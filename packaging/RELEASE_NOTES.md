## What's new in v1.1.0

- **Still softening: easy on the eyes on LED/LCD monitors** (new, on by
  default). On a sharp monitor, scrolling pixel art looks slightly soft and
  snaps to razor sharp the instant it stops: a flash at every start and
  stop. Now, when the camera is still, the playfield is softened very
  slightly, and the softening fades out as the camera speeds up and back in
  as it slows, so the sharpness never jumps. The status bar stays sharp
  (also in boss rooms). Menu Picture -> Still softening: Off / Light /
  Medium (default) / Strong. Needs 120-240 pictures a second.
- **Camera easing** (new, menu Smooth motion -> Camera easing; Softest by
  default): the scenery speeds up and slows down over 8 frames at every
  start and stop, and scrolls perfectly evenly while running - the train's
  fast layers included.
- **Steadier 240 on the graphics card.** In-between pictures are now put
  together by the graphics card (GPU layers): 99.8% of frames get all their
  pictures, and each in-between picture costs a tenth of what it did.
- **Starts at 240.** A new install opens at 240 pictures a second with VSync
  off, so all of the above is on from the first launch (60 Hz monitor:
  menu Smooth motion -> Pictures per second -> 60).
- **The item icon** in the status bar stays in its box when you run.
- **Controllers:** PS3 pads and other pads SDL doesn't know get a working
  layout. The mouse pointer hides itself while you play.
- Newer engine (NESRecomp fork, the same as Ninja Gaiden's and Mega Man 2's).

## Download and play (Linux)

You need your own dump of **Ninja Gaiden II - The Dark Sword of Chaos (USA)**.
This download contains no game data; the game asks for your ROM the first
time it starts and checks that it is the right one.

1. Download **NinjaGaiden2Recomp-x86_64.AppImage** into a folder of its own
   (the game keeps `config.ini` and your settings next to it).
2. Make it executable: right-click, *Properties*, *Permissions*, tick
   *Allow executing as program* (or `chmod +x NinjaGaiden2Recomp-x86_64.AppImage`).
3. Double-click it and pick your ROM when asked.

The AppImage is built on CachyOS with SDL inside and needs a current Linux
(CachyOS, Arch, the latest Fedora). On older systems (Ubuntu 22.04/24.04,
Mint), build it yourself - see the README.

**No Windows build** for this version: it could not be tested. v1.0.0's
Windows zip stays available, and the code builds on Windows if you'd like
to try (see the README).

### Controls
Escape (or the right shoulder button) opens the menu. F11 fullscreen,
F7 save states, F8 rewind, Tab fast forward.
