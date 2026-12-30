# Serious Sam 2 VR

Serious Sam 2 VR is an OpenXR mod for the Steam version of Serious Sam 2, for PC VR
(Windows or Linux) and the **Steam Frame standalone**.

[Install](#installation)
<p>
  <img src="docs/media/vr-combat.gif" width="360" height="360" alt="VR combat with tracked dual weapons">
  <img src="docs/media/vr-outdoors.gif" width="360" height="360" alt="VR gameplay outdoors">
</p>

## Stable release 1.0

Tested in a headset on Windows, Linux and Steam Frame. In **VR options → Movement → Player body**,
choose **Standard** for tracked hands or **Full body** to see Sam’s arms, torso and legs.
Full body estimates leg movement from your motion and switches to seated poses in vehicles.
Use the same release on every co-op client and the server.

## Features

- OpenXR head and controller tracking with stereo rendering of the original game
- Tracked weapons, dual wielding, and a weapon wheel on each hand
- Throwable grenades, grabbing and throwing objects, and arm-stroke swimming
- Sniper scopes you look through; the scoped shot is live while your eye is behind the scope
- Vehicles and turrets with a virtual steering wheel and grabbable handles
- Aircraft cockpits from the aircraft's own model, a grabbable flight stick and a fighter-helmet style see-through window
- Menus, cutscenes, and movies on a floating screen; wrist or head HUD
- Co-op with VR and desktop players together, voice chat, and level cutscenes for everyone
- Steam Frame support

## Installation

Download the installer for your system from
[Releases](https://github.com/ObeseCatLord/Serious-Sam-2-VR/releases/latest) and run it:

- **Windows:** `ss2vr-installer-windows-x86_64.exe`
- **Linux:** `ss2vr-installer-linux-x86_64` (`chmod +x` it first)
- **Steam Frame:** `ss2vr-installer-linux-arm64`

It finds Serious Sam 2 through Steam and installs the mod. Run it again to update
(your settings are kept) or to uninstall. On Linux it also sets the game's Steam
launch options (keeping any you have; Steam closes and restarts briefly for it).

Run the game **windowed** with MSAA off, and start your OpenXR runtime (SteamVR,
Monado, WiVRn...) before the game.

On Linux the installer sets the game's Steam launch options to (or add them yourself):

```
WINEDLLOVERRIDES="d3d9=n,b" PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES=1 %command%
```
On the Steam Frame I recommend:

```
STEAM_COMPAT_FEX_CONFIG=TSOEnabled:0,Multiblock:1 WINEDLLOVERRIDES="d3d9=n,b" PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES=1 %command%
```

## Co-op

Every player and the server need the same mod version. Desktop players can join VR
players. Run the dedicated server with `+mod SS2VR`. Turn on **USE COMBO WEAPONS**
in the co-op settings for independent dual weapons.

A dedicated server whose main loop freezes for two minutes ends itself. Run it under
something that restarts it, such as Docker's `--restart unless-stopped`.

## Settings

In VR, open **VR options** from the weapon wheel's options bubble or the button under
the game's menus. Every setting is listed and explained in `Bin/SS2VR/SS2VR.ini`
in the game folder. To change one by hand, put it (with its `[Section]`) in
`Bin/SS2VR/SS2VR.user.ini`: that file wins and is kept by updates.

On the Steam Frame, set SteamVR's refresh rate to 144 or 72 Hz: the mod shows an
even 72 images a second at either.

### VR controllers

Every control is its own named action, and nothing is tied to a button in the
mod: SteamVR's controller binding screen (Serious Sam 2 VR) can move any of
them, and your binding wins. The tables below are only the suggested defaults.
No action triggers another. Actions for different situations (play, aircraft,
menus) may share a button by default, and each acts only in its own situation.
The grip only grabs.

| Action (SteamVR name) | What it does | Index default |
| --- | --- | --- |
| Fire | Fire that hand's weapon; throw a held grenade or carried object; click in menus | Trigger |
| Move | Move (relative to where you look); navigate menus | Left stick |
| Turn | Smooth or snap turn; steer and aim rides | Right stick |
| Grab, Grab (analog) | Objects (let go while swinging to throw), a second weapon hand, the steering wheel, the flight stick | Grip |
| Weapon wheel (hold), (press, analog) | That hand's weapon wheel | Trackpad press |
| Jump | Jump | Right A |
| Use | Use, enter/leave vehicles and turrets | Right B |
| Pause menu | Pause menu | Left B |
| Reload | Reload | Left A |
| Sprint (toggle) | Sprint | Left stick click |
| Grenade | Take or put away a grenade (its trigger or a swing throws it) | Right stick click |
| Sniper zoom | Zoom the sniper in that hand (or look through its scope) | Either stick click |
| Recenter | Recenter; held 2 s also levels the view | None (wheel bubble) |
| Netricsa | Open or close Netricsa | None (wheel bubble) |
| Aircraft: climb | Climb (helicopter, air fighter) | Right A |
| Aircraft: descend | Descend | Left trigger |
| Aircraft: see-through window | Toggle the see-through cockpit window | Left A |
| Menus: select (A), back (B) | The game's menus, the VR options panel, Netricsa | Right A, right B |
| Menus: X function, Y function | The menus' X and Y prompts; Y also turns Netricsa's page | Left A, left B |

**Throwing.** Press Grenade to take one in the right hand (or the left:
**VR options → Movement → Grenade hand**). Pull that hand's trigger
to throw it where the hand points, or swing the hand to throw it that way. Without
a Grenade button (Touch and Vive by default) the weapon wheel has a grenade bubble,
for the hand that opened the wheel.
An object picked up with the grip is thrown by letting go during a swing. Any
carried object is thrown where the hand points by the trigger, and Use puts it down.

Choose **VR options → Movement → Player body** to switch views during play.

- **Standard** keeps the original hands on weapons that have them. Sam’s
  rigged gloves hold the remaining weapons and appear on free controllers.
- **Full body** adds Sam’s torso, arms and legs in first person. His upper
  body follows headset movement, his arms reach for the grips and his knees
  bend when crouching or seated. Foot placement is estimated from movement.
  Bikes and creature mounts use a wider riding stance.

Both modes use the same OpenXR finger tracking with controller touch, trigger
and grip fallback. The original weapon hands keep their native animations.
In Standard, `EmptyHands` and `VehicleHands` under `[Vehicles]` control free
and vehicle hands separately. The body mode is saved as `[Comfort] FullBody`.
Other players’ views are unchanged.

A sniper zooms while your eye is close behind its scope. With **Scope by eye** off
it zooms on the Sniper zoom button instead: the hand holding the sniper then takes
that press, even where the button is shared with another action. A translucent amber ring fills clockwise around the scope as the
shot charges. The lens pulses gently at full charge.

On the Air Fighter, ground hover-bike and saucer, squeeze to take the handles, then
tilt your hands or push one forward and pull the other back. The position at
grab is neutral. Push the left hand forward to turn right. Squeeze again to
release. The thumbstick still turns, and you aim the Air Fighter up and down by
looking.
On a steering wheel, hold both sides of the rim to use push-pull steering.
You can still rotate the rim with one or both hands. The rolling ball keeps its
existing head-relative movement and thumbstick controls.

The Air Fighter, ground hover-bike and saucer show vehicle hull health on
their existing consoles. Vehicles without a recognized display use a small
gauge below the view. The gauge uses the vehicle's health only.

In the helicopter, grip the flight stick to strafe with sideways tilt and
turn with twist. Tilt forward or back to move. The Move and Turn thumbsticks
stay active while holding the stick. The helicopter uses a fitted Tripo interior.
The mod loads the aircraft models and material atlases from the installed game.
From left to right the panels show vehicle ammo and rockets, hull health,
and speed in km/h with world altitude in metres. Dashes indicate unavailable
vehicle data. The helicopter compass below the health display points to the
registered boss in orange, with the aircraft nose at the top. Set
`BossRadar=0` to hide it. The hover-bike retains its native handles.

When you open a weapon wheel while moving, the held movement stick keeps driving
your movement. Point to select, or centre the stick and push it again to select.

The canopy is always clear from the pilot seat. The optional oval cutout
through the airframe follows the headset and defaults to off. The crosshair works
with or without the cutout and shares the
aircraft laser's world-space endpoint. It shows the initial line of flight.
Guided rounds may turn after launch. Set `SeeThroughCrosshair=0` to hide it.
The marker shows viewing direction and does not predict projectile impact.
The right trigger fires. The weapon wheel's bubbles open
Netricsa, the game menu, VR options, quick save/load and recenter. They are
also there on a ride, without the weapons.

The hover-bike and the saucer shoot straight ahead, as in the flat game: the turn
stick or their handles aim them sideways and looking aims them up and down. Either
trigger shoots. **VR options → Vehicles** has two options for them. *Aim* set to
*Head* shoots where you look in every direction while the stick or handles only
steer, and *Hand* shoots where your hand points. *Steer with your head* turns the
vehicle to where you look.

Dinosaurs shoot where your hand points; a laser shows where. Either trigger shoots
and makes its hand the aiming one. The left stick
walks and the right stick turns.

Other controllers (defaults):

| Profile | Jump, climb, select | Use, back | Weapon wheel (left / right) | Pause | Reload, see-through, menu X | Menu Y | Recenter |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Valve Index | Right A | Right B | Trackpad press | Left B | Left A | Left B | Wheel bubble |
| Steam Frame | Right A | Right B | Left D-pad left / right Y | Left view, right menu | Left D-pad down, right X | Left D-pad left, right Y | Left D-pad up |
| Oculus Touch and alike (Rift, Rift S, Quest, Pico 4, HP Reverb G2, Vive Cosmos / Focus 3) | Right A | Right B | Left Y / right stick click | Left menu | Left X | Left Y | Wheel bubble |
| HTC Vive | Right menu | Left menu | Trackpad click | Wheel bubble | — | — | Wheel bubble |
| Windows Mixed Reality (and Samsung Odyssey) | Right menu | Left menu | Trackpad click | Wheel bubble | — | — | Wheel bubble |

On every controller the left trigger descends in an aircraft, the left stick
moves and the right stick turns. Sprint is the left stick click, grenade the right
stick click (Touch and Vive: the wheel's grenade bubble), and the sniper zoom either stick click (Touch:
the left one only; Vive: the left pad click and the right menu button). The menu prompts show the button
each menu action is bound to, and the game's "Press ..." prompts name the bound
button.

## Credits

Developed by ObeseCatLord with assistance from Claude and OpenAI Codex.
The VR glove mesh was developed with Tripo Studio and Blender. The mod loads
the original glove texture from your installed copy of Serious Sam 2.

## License

GNU General Public License version 3 (GPL-3.0-only); see [LICENSE](LICENSE).
Third-party components are listed in [THIRD_PARTY.md](THIRD_PARTY.md). Serious Sam 2
and its assets belong to their rights holders and are not included.
