# Running RyGTS on Linux (Steam Proton)

RyGTS is a Windows build. On Linux it runs through Proton, Steam's version of Wine, or through Wine
itself. It needs **Proton 10 or newer** (or Wine 10 or newer): older versions lack Windows
functions that RyGTS's libraries use, and the game does not start.

> **Status:** RyGTS is checked against Proton 10 and 11: every program and library in a release
> loads there, and the game reads its files straight from your game folders. The
> first test under Proton got through Set up, the menus and into a race. Please report what works
> and what doesn't.

## What you need

- A GPU with a Vulkan 1.3 driver: Mesa RADV (AMD), NVIDIA's driver, or Mesa ANV (Intel Arc).
- Steam with Proton 10.0 or newer (Proton Experimental and GE-Proton 10 or newer work too).
- The same files as on Windows: your own GT Sport dump (CUSA03220) with update 1.69, and the
  system modules and fonts from your own PS4 firmware.

## Setting up with Steam

1. Unzip the release into a folder in your home folder, for example `~/Games/RyGTS`. Keep the
   game dump in your home folder or on a Steam library drive too, since Proton may not see other
   places. The game reads its files from the game and update folders you pick; nothing is copied or
   linked into the RyGTS folder.
2. In Steam, choose **Games > Add a Non-Steam Game to My Library > Browse**, pick `RyGTLauncher.exe`,
   then **Add Selected Programs**.
3. Right-click the new entry, open **Properties > Compatibility**, tick **Force the use of a
   specific Steam Play compatibility tool** and pick **Proton 10.0** or newer.
4. Start it from Steam. In the launcher, pick your game, update, system modules and fonts
   folders. Linux folders are under drive `Z:`, for example `Z:\home\you\Games\CUSA03220`.
   Press **Set up**, then **Play**.

The first boot builds shaders on the splash screen, as on Windows.

## Where things are

- Logs: the `logs` folder in the RyGTS folder, as on Windows.
- Shaders: the `shaders` folder in the RyGTS folder. Everything RyGTS makes stays in its folder; only the
  game files are linked from where they are.

## Controllers and wheels

- Steam Input turns controllers into a virtual Xbox pad. For a DualSense or DualShock 4 with
  adaptive triggers, touchpad and motion, turn it off for this entry: **Properties > Controller >
  Disable Steam Input**.
- Racing wheels reach the game through Proton. Force feedback depends on the Linux driver for the
  wheel, for example `hid-fanatecff` for Fanatec or `universal-pidff` for Moza. This is untested.

## Upscaling

- AMD FSR works on any Vulkan driver.
- DLSS under Proton is untested. Add NVIDIA's DLSS files as on Windows, and set the entry's launch
  options to `PROTON_ENABLE_NVAPI=1 %command%`.

## HDR

HDR output needs a desktop in HDR and Wine's Wayland driver. Wine's usual X11 driver offers no HDR10
surface: the game then runs in SDR even with **HDR output** ticked, and its log says so
(`FEAT-SGT-358`). Under Wine the launcher's HDR section says which driver runs.

- **Steam:** pick GE-Proton or Proton-CachyOS and set the launch options to
  `PROTON_ENABLE_WAYLAND=1 %command%`. Proton Experimental has no Wayland driver: the game stays
  in SDR.
- **Wine:** start it without `DISPLAY`: `env -u DISPLAY wine RyGTLauncher.exe`.
- **GT7:** tick **HDR output** and set **Display peak brightness** to your display's peak. Wine's
  own DXGI cannot report the peak, so 0 gives 1000 there. **GT Sport:** set the peak in the
  game's **Options > Video Output**.
- **KDE Plasma:** turn on HDR in **Display Configuration**, press **Calibrate**, set the maximum
  brightness to the same peak and tick **Assume Windows HDR applications are calibrated for this
  screen**. KWin shows Wine's windows with these values and cuts what is above its peak.

Checked with Wine 11.23, GE-Proton 11, Proton-CachyOS 11 and Proton Experimental 11, on KDE
Plasma 6.8 with an NVIDIA GPU. GT7 played in HDR with Wine 11.23.

## Without Steam (Wine, Lutris, Bottles)

Use Wine 10 or newer with a 64-bit prefix and a Vulkan driver, and run `wine RyGTLauncher.exe` from the
RyGTS folder. In Lutris or Bottles, add `RyGTLauncher.exe` with a Wine 10 or newer runner.

## If something goes wrong

- The game closes at once: look at `logs\stderr.log`. For Proton's own log, set the launch options
  to `PROTON_LOG=1 %command%`; Proton writes `steam-<number>.log` to your home folder.
- Errors that mention `msvcp140` or `vcruntime140`: install Microsoft's Visual C++ runtime into the
  prefix with protontricks: `protontricks <number> vcrun2022`.
- "Could not link ..." during Set up: move the RyGTS folder and the game dump into your home folder.

On a Steam Deck the steps are the same, in Desktop Mode. Expect lower frame rates than on a
desktop PC: GT Sport is heavy on the CPU.

## What RyGTS does differently under Wine

- `GTSport.exe` keeps Wine's default program icon; the icon only matters to Windows' Explorer.
- libkernel converts local time with the time zone's rules for the year when Windows' `...Ex` time
  zone functions are missing, which gives the same results.
