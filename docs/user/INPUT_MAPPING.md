# Controller, keyboard and mouse input

Ryty accepts SDL-mapped game controllers as well as its built-in keyboard and mouse bindings. Xbox-style controllers and PlayStation controllers recognized by SDL use the standard PS button layout; sticks and analog triggers are passed through, and controllers can be connected or disconnected while the game is running. The first recognized controller is used. Ryty uses its built-in keyboard and mouse bindings when no configuration file is present. To change selected keyboard and mouse bindings, create `ryty-input.ini` beside the generated game executable. Set `RTY_INPUT_CONFIG` (legacy `ANYPS5_INPUT_CONFIG` is still honored) to use a file at another path.

For an Xbox-layout controller, A/B/X/Y map to Cross/Circle/Square/Triangle, LB/RB map to L1/R1, and LT/RT map to analog L2/R2. Start maps to Options. D-pad and stick-click buttons are supported. On a PlayStation controller, the touchpad click button is forwarded; finger touch coordinates are not implemented.

Each non-empty line has the form `Action = Type:Value`. Action names are case-insensitive. A `#` or `;` starts a comment. The first line for an action replaces its built-in bindings; later lines for the same action add alternate inputs. Duplicate entries for the same action are ignored. Actions omitted from the file keep their built-in bindings. UTF-8 files with or without a byte-order mark are supported.

Supported input sources are:

- `KEY:Return`, `KEY:Space`, or another key name accepted by SDL.
- `MOUSE:Left`, `MOUSE:Middle`, `MOUSE:Right`, `MOUSE:X1`, or `MOUSE:X2`.
- `WHEEL:Up` or `WHEEL:Down` for pad buttons.

Game-controller bindings are enabled automatically and are not affected by keyboard or mouse overrides in this file.

Supported actions are `Cross`, `Circle`, `Triangle`, `Square`, `L1`, `R1`, `L2`, `R2`, `L3`, `R3`, `L4`, `R4` (the second pair of paddles, with "Game sees" on a Fanatec), `Options`, `Up`, `Right`, `Down`, `Left`, `LeftStickLeft`, `LeftStickRight`, `LeftStickUp`, `LeftStickDown`, `RightStickLeft`, `RightStickRight`, `RightStickUp`, `RightStickDown`, `TouchLeft`, `TouchRight`, `ToggleMouse`, `ToggleFullscreen`, `Gear1`, `Gear2`, `Gear3`, `Gear4`, `Gear5`, `Gear6`, `Gear7`, `GearR`, and `Handbrake`.

For example, this changes Cross to F or Space, moves the left stick to IJKL, uses the mouse buttons for Square and R2, and keeps all other built-in bindings:

```ini
Cross = KEY:F
Cross = KEY:Space
LeftStickLeft = KEY:J
LeftStickRight = KEY:L
LeftStickUp = KEY:I
LeftStickDown = KEY:K
Square = MOUSE:Left
R2 = MOUSE:Right
ToggleMouse = MOUSE:Middle
```

An invalid line reports the file and line number and stops input initialization. If the configured file does not exist or cannot be read, Ryty reports an error. With no `ryty-input.ini` and no `RTY_INPUT_CONFIG`, the built-in mapping is used.

## Racing wheels and pedals

Racing wheels (Logitech G25/G27/G29/G920/G923/G PRO, Moza, Fanatec, PXN VD4, Thrustmaster (T150, T248, T300, TX, TS-XW, T-GT, T818 and the like; not its gamepads or flight sticks) and any device SDL reports as a wheel) and other joysticks that SDL does not map as game controllers are read by libScePad on their own thread, whichever window or renderer is in use.

The wheel is reported to the game as a native steering wheel: `scePadOpenExt` opens it, `scePadReadExt`/`scePadReadStateExt` read it, and `scePadDeviceClassParseData` reports its position, throttle, brake and clutch through the steering-wheel device class. By default it presents itself as a Fanatec Podium (`0eb7:0e05`), which GT Sport drives through its Fanatec SDK; it can present itself as a Logitech G29 (`046d:c24f`) instead, which GT Sport drives through its `logiWheel.prx`. The wheel's mapped buttons also reach player 1's ordinary pad, so menus can be used with it.

Without any configuration:

- Steering is axis 0 of the wheel.
- The pedals are found automatically: axes that rest at one end of their range, on the wheel first and then on a separately connected pedal set, become the throttle, brake and clutch, in axis order. Pedals that rest high (Logitech) and pedals that rest low (Moza, most others) both work. Windows' Logitech driver can report a pedal at the middle of its range until it is first moved; a Logitech pedal whose rest was read there takes the top of its range as its rest once it reports it released.
- The wheel's D-pad is the pad's D-pad. On Logitech wheels the face buttons map to the matching PlayStation buttons (or A/B/X/Y on Xbox wheels), the right and left paddles to R1 and L1, and Options/Menu to Options. Other wheels have no default button mapping.
- Wheels with force feedback get a centering spring at 30% strength until the game sends its own forces. Set `RTY_WHEEL_SPRING` to a value from 0 to 100 to change it; 0 turns it off.

When a wheel connects, the log lists it with its axis, button and hat counts and shows which axes became steering, throttle, brake and clutch. The first time each axis is moved and each button is pressed, the log names it, so the numbers for the settings below can be found by moving each control once.

### ryty-input.ini

Wheel inputs can be set with these sources:

- `JOYAXIS:<n>` for `Steering`, `Throttle`, `Brake`, `Clutch` or `Handbrake`. Add `:INVERT` to reverse the steering direction, or the direction of an axis that rests in the middle of its range. Axes that rest at one end find their direction automatically.
- `JOYBUTTON:<n>` for any pad button or stick direction, or for `Gear1` through `Gear7`, `GearR` and `Handbrake`.
- `JOYHAT:Up`, `JOYHAT:Down`, `JOYHAT:Left` or `JOYHAT:Right` for any pad button or stick direction, or for a gear action or `Handbrake`.

Any of them can end with `@<name>` to pick a device whose name contains `<name>` (case-insensitive), for example a pedal set connected by its own USB cable. Without it, the wheel is used. A joystick line replaces only the built-in wheel binding for that action; keyboard and mouse bindings for the same action stay. For example, for a Moza R3:

```ini
Cross = JOYBUTTON:0
Circle = JOYBUTTON:1
Square = JOYBUTTON:2
Triangle = JOYBUTTON:3
Up = JOYBUTTON:4
Right = JOYBUTTON:5
Down = JOYBUTTON:6
Left = JOYBUTTON:7
Options = JOYBUTTON:36
R1 = JOYBUTTON:13
L1 = JOYBUTTON:12
Throttle = JOYAXIS:1
Brake = JOYAXIS:4
```

The numbers above are an example; use the numbers your log shows.

An H-shifter is mapped with the same lines. Gear actions are joystick-only; holding one reports its bit in the Fanatec gear byte (1-7 as bits 0-6, R as bit 7), and letting go reports neutral. `@<name>` can select a shifter connected separately from the wheel:

```ini
Gear1 = JOYBUTTON:16@Shifter
Gear2 = JOYBUTTON:17@Shifter
Gear3 = JOYBUTTON:18@Shifter
Gear4 = JOYBUTTON:19@Shifter
Gear5 = JOYBUTTON:20@Shifter
Gear6 = JOYBUTTON:21@Shifter
Gear7 = JOYBUTTON:22@Shifter
GearR = JOYBUTTON:23@Shifter
```

`Handbrake` uses the same joystick sources as the other wheel inputs. It is joystick-only in RyGT:

- `JOYAXIS:<n>[:INVERT][@<devicename>]` is analog. It uses the same rest-position and deadzone logic as the pedals: released reports `0xff`, fully pulled reports `0x00`, keeping the existing polarity. `:INVERT` and `@<name>` work as above.
- `JOYBUTTON:<n>[@<devicename>]` and `JOYHAT:<direction>[@<devicename>]` are digital: held reports `0x00`, released reports `0xff`.

`KEY`, `MOUSE` and `WHEEL` handbrake bindings are not supported yet. RyGT logs when one is ignored. Use one of the joystick bindings above.

As with other actions, the first `Handbrake` line replaces any built-in binding and later lines add alternates. If several are active, the one showing the most pull wins. Clutch and handbrake are reported separately; RyGT chooses the Fanatec byte order for the running game. This is a config-only binding; the launcher has no handbrake row.

```ini
Handbrake = JOYAXIS:2@Handbrake
Handbrake = JOYBUTTON:24@Shifter
```

### Picking your wheel, pedals and shifter

Which wheel the game then sees, and why you may want another one: [Which wheel does the game see?](WHEEL_MODELS.md)

RyGT gives force feedback to the wheels it knows. If yours only steers, or the force goes to another device (a shifter with motors, for example), pick your wheel base in the launcher: **Wheel & Pedals > Wheel > My wheel is**. The choice is saved in `<serial>.ryty-wheel.ini` on your PC, for each game, and counts from the next start of the game. It needs a wheel whose Windows driver offers DirectInput force feedback; the launcher says so when it does not.

**Wheel & Pedals > Pedals** and **Wheel & Pedals > Shifter** have the same list. Picked pedals are used alone, whatever else is connected; without a pick RyGT looks on the wheel first and then on other devices. Pedals and shifters need no force feedback. **Detect all** asks for each pedal, or each gear, in turn and saves them in `ryty-input.ini`. A picked shifter or pedal set is not taken for the wheel, and with the wheel picked too it gets no centering spring.

A wheel whose force stops now and then (its own software ends an endless force): turn on **Wheel & Pedals > Wheel > Fix a force that drops out**. It is off by default, because on other wheels the force can feel rougher with it.

### ryty-wheel.ini

Optional, beside the game executable, with `Key = Value` lines:

| Key | Default | Meaning |
| --- | --- | --- |
| `Device` | (empty) | The wheel you use, by its own USB vendor:product, for example `36e6:400d`. Empty: RyGT looks for it itself. The launcher writes it when you pick your wheel (FEAT-RT-176). |
| `Pedals` | (empty) | The pedals you use, in the same way. The throttle, brake and clutch that you have not mapped come from this device alone while it is connected. |
| `Shifter` | (empty) | The shifter you use, in the same way. Its gears are set in `ryty-input.ini`. |
| `Rotation` | 900 | Lock-to-lock degrees, as set in the wheel's own software. |
| `PedalMax` | 65535 | Pedal value reported at full press. |
| `PedalDeadzone` | 2 | Percent of pedal travel ignored at the released end (0-20), so a noisy pedal rests at 0. |
| `AngleUnit` | `deg` | Unit of the reported steering angle (`deg` or `rad`). |
| `Present` | `0eb7:0e05` | USB vendor:product the wheel is presented as: `0eb7:0e05` a Fanatec Podium (DD1, DD2), `046d:c24f` a Logitech G29, `044f:b66d` a Thrustmaster T300RS; GT7 only: `0eb7:0e07` a Fanatec GT DD Pro and `0eb7:0e07:0c` a GT DD Extreme (the game then sends its vibration too), `0eb7:0e04` a Fanatec CSL Elite, `046d:c269` a Logitech G PRO, `046d:c274` an RS50, `044f:b684` a Thrustmaster T-GT, `044f:b6a1` a T598, `044f:b677` a T150; GT7 1.73 only: `346e:0004` a MOZA (R5 or R16). The launcher sets it when you pick your wheel: a base the game knows is itself, except that an RS50 begins as a G29 and a T150, a T-GT and a T598 as a T300RS; another wheel of a make GT7 knows is the nearest base of that make, and every other make is a Fanatec Podium. |
| `Capability` | 0 | Steering-wheel capability bits reported to the game. |
| `FfbGain` | 100 | Force feedback strength in percent (0-200). |
| `FfbInvert` | 0 | 1 reverses the direction of constant forces. |
| `FfbDamping` | 10 | Damping against the wheel's speed, in percent (0-100), added to the constant force; raise it if the wheel oscillates on straights or when parked. With the smooth force (a Fanatec wheel, and MOZA), FfbGain above 100 does not raise it. |
| `FfbDetail` | 0 | Extra force for quick changes such as kerbs and bumps, in percent (0-200); the steady force is unchanged. |
| `FfbVibration` | 200 | GT7 with a GT DD Pro or (1.73) a MOZA in `Present`: strength of the game's vibration (road, kerbs, grass), in percent (0-400; the launcher's slider ends at 100 for a GT DD Pro); 200 is gain 2, 0 turns it off. The launcher sets 200 for a MOZA, 20 for a GT DD Pro (the game sends it about ten times as strong) and 0 for any other. |
| `FfbRestart` | 0 | 1 starts the constant force again 20 times a second, for wheels that stop an endless force by themselves. |
| `FfbSmoothing` | 50 | GT7 only: joins the steps in the game's force, in percent (0-100). 50 runs to each new force over one step of the game, about a hundredth of a second; 0 plays the forces as they come. |
| `FfbFeel` | 0 | GT7 only, with a Fanatec wheel in `Present`: lets the end of the grip be felt, in percent (0-100). When the rear begins to slide the wheel pulls into the slide, when the front runs out of grip it goes light. 0 is the game's force alone. |
| `FfbMenuSpring` | 0 | GT7 only, with a Fanatec wheel in `Present`: 1 keeps the spring to the middle that the game plays in menus and pauses. It is left out at 0, as a strong direct drive wheel can swing to and fro on it. |
| `RevLeds` | 1 | Logitech wheels with rev lights, on Windows: they show the game's own shift lights. 0 leaves them alone. |
| `PadIsWheel` | 0 | 1 makes player 1's pad report itself as the steering wheel too. Leave it at 0: with it on, GT Sport sends no driving forces through logiWheel and ignores the wheel in a race. |

### Force feedback

`logiWheel.prx` sends a G29's force feedback as output report 0x30 through `scePadOutputReport`: a report-id byte followed by Logitech classic 8-byte commands. libScePad tracks the four effect slots (constant, variable, spring with its force cap, damper, friction, play/stop, autocenter) and plays them on the wheel as SDL haptic effects. logiWheel's report thread runs on a kernel timer event (`sceKernelAddTimerEvent`). With `Present = 046d:c24f` (and `PadIsWheel = 0`, `Capability = 0`) GT Sport drives the wheel through logiWheel and sends its road forces, in 8-bit steps.

### Presenting a Fanatec wheel (default)

With `Present = 0eb7:0e05` GT Sport uses its Fanatec SDK. The SDK opens the wheel with `scePadOpenExt`, reads its configuration (feature report 0x31: rim, pedals, firmware) and rim inputs (feature report 0x33), and sends one 7-byte slot command per output report 0x30 (constant force in 16 bits, spring, damper, friction), which libScePad decodes into the wheel's forces. In a race the game's Fanatec port reads the wheel from the pad data's device-unique block, which libScePad fills: steering, accelerator and brake as 16-bit values (pedals released at 0xffff), handbrake and clutch bytes, and the H-shifter gear. Keep `PadIsWheel = 0`.
