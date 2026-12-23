# FH2 VR for Azimuth

An unofficial fan mod that puts **Forza Horizon 2** (the Xbox One version, running in the Azimuth launcher on a PC) into a
Meta Quest headset: stereo 3D, head tracking, and steering with your hands on the wheel.

It contains **no game files and no Azimuth files**. You need your own copy of both.
It is not made or supported by Microsoft, Playground Games, Turn 10, Meta or the makers of Azimuth.

## Status

Early and experimental. Tried on one PC only (Quest 2 over Quest Link, RTX 2060, Windows 11). The VR code has been played in
the headset during development; **the packaged launcher in the release has so far only been tested against stand-ins, not
with the real game.**

Known problems:

- The headset picture has frozen several times over Quest Link. The cause is not known.
- Each eye gets a new picture every second frame (`stereo=alt`), so fast nearby objects can shimmer. `stereo=1` in
  `settings.ini` is a smoother depth-warp mode with smearing at the edges of near objects.
- Fixes for misplaced lamp lights, name tags and tunnels are not yet confirmed in the headset.
- Cabin shadows can look jagged.
- Not built: getting in and out through the door, and VR multiplayer.

## Requirements

- Forza Horizon 2, Xbox One build 1.0.0.64, already running well in Azimuth 1.0.4
- A Meta Quest headset with Quest Link or Air Link, and the free Meta Quest Link app set as the active OpenXR runtime

## Play

1. Download `FH2VR-mod.zip` from [Releases](../../releases) and unpack it into a normal folder.
2. Close Azimuth, then double-click `FH2VR.exe`.
3. Start Quest Link, start the game, and use the cockpit camera. VR starts by itself.

| Action | Keyboard | Quest controllers (hold) |
|---|---|---|
| Recentre | F7 | both stick clicks, 1 s |
| VR on / off | F8 | - |
| 3D / flat screen | - | Y + B, 1.5 s |
| Calibrate the wheel | F9 | grips at 9 and 3 o'clock, then X + A, 1.5 s |

The full instructions are in `README.txt` inside the zip.

The mod loads its own DLL into the game process and changes it in memory only. Antivirus programs may warn about that.
Nothing in Azimuth's or the game's folders is modified.

## Build from source

Needs Visual Studio with the C++ workload, the Windows SDK and Python 3.

```bat
git clone --recurse-submodules https://github.com/vaibhavsahukar/fh2-azimuth-vr
cd fh2-azimuth-vr
build_tests.bat
build_mod.bat
python tools\pack.py
```

The finished package appears in `dist\`.

## Credits

- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu
- [OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK) by the Khronos Group
- [FH2VR](https://github.com/Refilewski/FH2VR) by Refilewski, for the menu detection approach (MIT)

Licence notices are in `package/LICENSES`.

## Licence

The code in this repository is under the [MIT licence](LICENSE). The libraries in `third_party/` keep their own licences.
