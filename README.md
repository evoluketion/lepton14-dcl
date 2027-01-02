# Lepton 14 (DCL-Armada)

A Steam compatibility tool that runs Android apps on [Armada](https://github.com/armada-os/armada)
with Steam's Lepton 14 (app 5181730) instead of the Android 11 Lepton that Armada's own
`Lepton (Armada)` wraps. It is maintained alongside
[Decky Compat Loader](https://github.com/evoluketion/decky-compat-loader) (DCL) and is not part of
Armada or made by its developers.

It is Armada's `lepton-armada` wrapper, pointed at Lepton 14: controllers, phone density, the home
folder and SD cards, split APKs and keeping app data between launches all carry over. Armada's
own file picker build does not, because Armada builds it for Android 11.

Lepton 14's Android ignores a controller's real stick ranges, which pins the sticks and drops the
right stick and triggers. The tool fixes this by patching a copy of `libinputreader.so` using
`lepton14_dcl/libinputreader.patch`. Steam's install is left untouched. The patch is found by the
code around it, not by a fixed offset, so it survives Lepton 14 updates that only rebuild the library.
If an update changes that code, the tool logs a warning and leaves the library as it is, and the
sticks stop working until the patch file is updated.

On a dual-screen device in game mode, Android gets the bottom screen as a second display, with touch, so
apps made for two screens use both. See [Second screen](#second-screen).

Lepton 14 normally shows only the app's own windows, and the screen freezes when another app's window
covers them, such as Android's file picker or Settings. The tool shows all of Android instead, as Valve's
development containers do, so Android's status and navigation bars can appear over an app.

Some screens, such as an emulator's shader progress, froze until Steam's menu was opened: Lepton 14 sends
no frames while the first thing on screen is a plain color. The tool patches a copy of
`hwcomposer.waydroid.so` the same way, using `lepton14_dcl/hwcomposer.patch`.

Lepton 14 delivers an app's frames unevenly, some a screen refresh early or late. The tool turns off the
timing feedback that causes this, so a steady 30 or 60 fps game reaches the screen evenly.

Lepton 14 refuses an app whose launcher entry is an `activity-alias`, calling the APK malformed. The tool
finds the alias itself, with `lepton14_dcl/launcher-alias.py`, and starts the app by it.

Every app can read and change the folders in your home folder and everything on your SD cards, even if you only
pick one folder in the app, so only install apps you trust. Hidden folders, where keys and logins are kept, and
`homebrew` are left out, but Lepton itself shares Steam's folder with every app. Apps that request All files access
get it at every launch, and turning it off in Android only lasts until the next one.

Android's home screen shows for a moment while an app loads. The tool gives it Lepton's logo
as its wallpaper. Decky Compat Loader can change it for the next time an app starts, by putting one of
these in `~/.local/share/lepton14-dcl/wallpaper`: `armada` for Armada's logo, `steamos` for the startup
image in your own Steam install, or `android` for Android's own wallpaper.

Each release names the Lepton 14 build it was tested with in `lepton14_dcl/tested-lepton`. When
Steam has that build fully installed, the tool keeps a copy of it in
`~/.local/share/lepton14-dcl/lepton/` and runs the copy from then on, so a Lepton 14 update from
Steam, or its removal, does not change what apps run on. On a btrfs drive such as SteamOS's or
Armada's home, the copy shares its data with Steam's install. If Steam only has another build, the
tool runs that one, untested, and says so in `~/.local/share/lepton14-dcl/launch.log`.

## Second screen

Lepton 14's display HAL knows one screen, and Armada's fix for that is a HAL built for Android 11. So the
tool starts a small program inside Android instead (`lepton14_dcl/second-screen.jar`, source in
`second-screen/`). It makes a virtual display that apps can present on or start activities on, shows it in a
window on the bottom screen's gamescope, and passes touches back. The window is only there while an app uses
the display, so the bottom screen's desktop is back when it doesn't. Nothing in Lepton 14 is patched for it.

- Android calls such a display virtual, and some apps, such as Peanuts Native, leave those alone. So a small
  system app (`lepton14_dcl/second-screen-system.apk`) has Android call it built-in. If that fails, it stays
  virtual, and the log below says so.
- If an app such as PokeDaisy has its screens the wrong way round, change Swap Screens in its settings.
- It is 60 Hz and 320 dpi.
- What happened in the last launch is in `~/.local/share/lepton14-dcl/second-screen.log`.
  If that is empty, the program didn't start; Lepton's own log or `logcat` says why.
- If the bottom screen stays black or shows garbage, set the app's launch options to `DCL_SECOND_SCREEN=copy %command%`, which
  copies each frame instead of sharing Android's memory with gamescope.
- If gamescope restarts on the bottom screen, the app goes back to one screen until it is started again.
- Decky Compat Loader can turn it off per app, by listing the APK's path in
  `~/.local/share/lepton14-dcl/second-screen-off`, one per line. For any other app,
  `ARMADA_EXT_WAYLAND_DISPLAY= %command%` in its launch options does the same.

`second-screen/build.sh` builds the jar and the system app, on Debian or Ubuntu with `aapt`,
`android-framework-res`, `apksigner`, `dalvik-exchange`, `default-jdk-headless`, `libandroid-23-java`, `zip` and
`zipalign`. CI checks that both match their source, so commit them together; other JDKs than 21 may pack them
differently. The system app is signed with the test key Android publishes, as Lepton 14 is.

## Vulkan drivers

Experimental. An app can run on a Vulkan driver of its own instead of Lepton's. `lepton14_dcl/tested-drivers.json`
lists the drivers this version was tested with, with their download and checksums: for now
[TurnipZ](https://github.com/AlexSanz0902/turnip-sd865-z) by AlexSanz0902, a Turnip for Android phones aimed at
emulators. It is faster in some games and slower in others. This repository doesn't contain it: Decky Compat Loader
downloads it from its author's release into `~/.local/share/lepton14-dcl/drivers/turnipz/driver.so` once an app is
given it, and keeps the picks in `~/.local/share/lepton14-dcl/vulkan-drivers`, one per line: the driver's id, a space
and the APK's path.

Android's Vulkan loader then gets `lepton14_dcl/vulkan-dispatcher.so` (source in `vulkan-driver/`). It opens the
picked driver in that app's processes and the system's in all others.

- Turnip builds for phones only know Qualcomm's KGSL kernel driver. The dispatcher translates its requests for the
  upstream msm driver that Armada uses.
- A driver that doesn't load, or doesn't support the GPU, is skipped and the app gets the system's. In `logcat`, the
  tags `dcl-vulkan` and `dcl-kgsl` say what happened. After a GPU fault the app has to be restarted.
- OpenGL ES stays on the system's driver, as drivers for phones lack what Lepton's OpenGL needs.
- The picked driver also takes the place of drivers the app keeps itself in `files/gpu_drivers`. Until it is set back
  to the system's, the app can't delete those.

`scripts/update-turnipz.py <version>` lists another TurnipZ release. Try it on a device before releasing that. The
script also finds the one byte that Decky Compat Loader changes in its copy, and says why.

`vulkan-driver/build.sh <folder of Android NDK r28c>` builds the dispatcher. CI checks that it matches its source, so
commit them together.

## Install

1. Install Lepton 14 from a desktop terminal: `steam steam://install/5181730`
2. Copy the `lepton14_dcl` folder to `~/.local/share/Steam/compatibilitytools.d/`
3. Restart Steam, then set an app's compatibility tool to "Lepton 14 (DCL-Armada)"

Decky Compat Loader does step 2 with a button, offers the Steam restart, and keeps the tool updated.

Releases before 0.2.0 were named "Lepton 14 (Armada)", with the folder `lepton14_armada` and data in
`~/.local/share/lepton14-armada`. Decky Compat Loader moves games set to the old name over to the new
one after the Steam restart and then removes the old folder; the tool moves the old data on its first
launch.

## Tests

    bash tests/wrapper-test.sh
    bash second-screen/tests/run.sh
    bash vulkan-driver/tests/run.sh

The second needs a JDK, a C compiler, `libwayland-dev` and `wayland-protocols`, and also tests against `sway`
(with `grim`) and `weston` if they are installed. The third needs `gcc`, and `gcc-aarch64-linux-gnu` and
`qemu-user` for its last part.

## Releases

Publish a GitHub release tagged `v<version>` and CI attaches `lepton14_dcl-<version>.tar.gz` and its
`.sha256sum`. To build the same archive locally: `./scripts/package.sh <version>`.

Experimental versions come from the `experimental` branch, without merging it: publish a pre-release tagged
`v<next version>-experimental.<number>` with that branch as its target. CI refuses such a tag on a normal release.
Decky Compat Loader only offers it where "Allow pre-releases" is on for Lepton 14.

## Upstream

`lepton14_dcl/` and `tests/wrapper-test.sh` started as copies of Armada's files at the commit in
`UPSTREAM`. Like those files, this repository is licensed GPL-2.0-or-later (see `LICENSE`).
Split APK installation on Lepton 14 v3.3.11 follows Armada's Lepton 3.3 support,
[armada-os/armada#1163](https://github.com/armada-os/armada/pull/1163).

`lepton14_dcl/wallpapers/armada.webp` is the logo from Armada's `armada-logos` package on a dark background,
and is licensed [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/) like the logo.
`lepton.webp` there is the Lepton logo from its Steam library artwork. That logo is Valve's, not covered by this
repository's license.
