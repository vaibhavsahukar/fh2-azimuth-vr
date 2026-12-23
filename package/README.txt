FH2VR 1.0 - Forza Horizon 2 in VR
=================================

This is an unofficial fan mod. It lets you play Forza Horizon 2 (the Xbox One
version, running in the Azimuth launcher on a PC) in a Quest headset: real 3D,
head tracking, and steering with your hands on the wheel.

It contains no game files and no Azimuth files. You need your own copy of both.
It is not made or supported by Microsoft, Playground Games, Turn 10, Meta or
the makers of Azimuth.


WHAT YOU NEED
-------------
- A Windows PC on which Forza Horizon 2 already runs well in Azimuth 1.0.4.
  The game must be the Xbox One version, build 1.0.0.64.
- A Meta Quest headset, connected with Quest Link (cable) or Air Link.
- The free "Meta Quest Link" app from meta.com on the PC.
No paid software is needed.


FIRST START
-----------
1. Unpack the whole zip into a normal folder, for example in Documents.
   Not into Program Files, and not into the Azimuth or game folder.
2. In the Meta Quest Link app: Settings > General > OpenXR Runtime. It must
   say that Meta Quest Link is the active one.
3. Close Azimuth if it is open. Always let FH2VR start it.
4. Double-click FH2VR.exe. The first time, it may ask for the folder that
   contains azimuth.exe. It remembers it.
   Windows may warn about an unknown publisher: the mod is not signed.
5. Put on the headset and start Quest Link in it.
6. Start the game in Azimuth as usual.

VR starts by itself once the game shows its 3D world. Before that, the game is
only on your monitor. After that, menus and loading screens appear on a flat
screen in the headset and driving is in 3D. Use the cockpit camera.

Sit comfortably, look straight ahead and keep still for a second: the mod then
sets "straight ahead" by itself. You can redo it at any time (see below).

If the headset connection drops, the mod keeps trying to reconnect. You do not
have to restart the game.

The small FH2VR window tells you what the mod is waiting for.
Keep the GAME window in front (click it once). Azimuth ignores all controllers,
the Quest ones too, while another window is in front.


CONTROLS OF THE MOD
-------------------
                        Keyboard     Quest controllers (press and hold)
Recentre the view       F7           both stick clicks, 1 second
VR on / off             F8           -
3D / flat screen        -            Y + B, 1.5 seconds
Calibrate the wheel     F9           grip at 9 and 3 o'clock, then
                                     X + A, 1.5 seconds

- The keys work while the game window is in front.
- Y + B does not end VR. It puts the game on a flat screen inside the headset,
  and back. To really switch VR off, press F8.
- The controllers buzz shortly when a combination is accepted. One long buzz
  after X + A means: calibration refused, try again.
- The first of the two buttons can still reach the game for a moment.


DRIVING WITH THE QUEST CONTROLLERS
----------------------------------
- Put your hands on the steering wheel you see in the car and squeeze the grip
  buttons. Turn it like a real wheel. One hand is enough.
- Let go and the wheel returns to the middle. Without a hand on the wheel the
  car does not steer.
- Right trigger: throttle. Left trigger: brake.
- A, B, X, Y: as on the Xbox pad.  Stick clicks: LB and RB.
- Right stick: look.  Left stick: D-pad while driving, normal in menus.
- Menu button: short = Menu, hold for about half a second = View.
- Your normal gamepad still works. Let go of the wheel and use it: it takes
  over. Grab the wheel and your hands take over again.

If your hands do not match the wheel in the car: recentre first, then hold both
hands on the visible wheel at 9 and 3 o'clock, squeeze both grips and hold X + A
(or press F9). One position is remembered, so do it again when a very different
car feels wrong.


SETTINGS WORTH CHANGING
-----------------------
Click "Settings" in the FH2VR window (this opens settings.ini). Useful ones:
- stereo=0     if the 3D picture flickers or feels uncomfortable
- hud=         bigger or smaller speedometer and map
- wheellock=   how far you have to turn the wheel
- wide=0       if your PC is too slow for the wide view
Lower graphics settings in Azimuth also help if VR is not smooth.


KNOWN PROBLEMS
--------------
- Each eye gets a new picture only every second frame (that is how stereo=alt
  works), about 10 to 30 times a second depending on your PC. Head movement stays
  smooth, but fast things close to you can look doubled or shimmer.
- Freezes: the picture in the headset has frozen several times while playing
  over Quest Link, and sometimes Quest Link itself then behaved strangely (for
  example passthrough could not be left). The cause is NOT known. What to try:
  wait 10 seconds; press F8 twice; restart Quest Link in the headset; restart
  the headset.
- Lights and the name tags over other cars: earlier versions showed them in the
  wrong place when you moved your head. Fixes are included, but no player has
  confirmed yet that they work everywhere.
- Tunnels: an earlier version switched to the flat screen in tunnels. This was
  changed, but is not confirmed for every tunnel. If it happens, set menu=0 in
  settings.ini (menus are then shown in 3D too).
- The wheel position is a standard guess until you calibrate it.
- Tested on ONE PC only (Quest 2, GeForce RTX 2060, Windows 11). Other headsets
  and graphics cards may or may not work.
- VR can make you feel sick, above all in a fast car. Stop when you feel unwell.


IF SOMETHING DOES NOT WORK
--------------------------
- Read the text in the FH2VR window first.
- "Azimuth is already running": close it, then start FH2VR.exe again.
- Nothing in the headset: is Quest Link really running in the headset? Are you
  in the car (not in a menu)? Then press F8 once or twice.
- Controllers do nothing: click the game window once.
- The folder "logs" holds small text files about the last starts. They stay on
  your PC. The mod itself sends nothing anywhere.


ANTIVIRUS
---------
FH2VR loads its own file (bin\FH2VR.dll) into Azimuth while it is starting. That
is how such mods work, but some malware does it too, so an antivirus program may
warn or delete the file. If that happens, only you can decide whether you trust
this mod. If you do, restore the file and add an exception for the FH2VR folder
only. Do not switch your antivirus off. Do not use FH2VR if you got it from
someone you do not trust.

Nothing is installed. Nothing is changed in Azimuth's or the game's files: the
mod only changes the running game in memory, and that is gone when it closes.
Do not use it online if you are unsure whether mods are allowed there.


REMOVING IT
-----------
Close the game and delete the FH2VR folder. That is all. To play without VR,
start Azimuth directly.


LICENCES
--------
See the folder LICENSES.
