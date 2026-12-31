# LMQuest

A free, unofficial fan project that plays your own copy of Luigi's Mansion (GameCube) in VR on the Meta Quest 3 and 3S, with no PC needed while you play.

This is a VR version of **[Luigi's Mansion Recompiled](https://github.com/rob646464/luigis-mansion-recompiled) by rob646464**, shared with his [permission](https://github.com/rob646464/luigis-mansion-recompiled/issues/77). Most of what makes the game run is his work. Thank you!

> **Nothing of the game is included.** You need your own USA copy of Luigi's Mansion (GameCube), as a disc image you made from your own disc. Please don't ask for one here.

## What it does

- Play on a big 3D screen, or in first person, looking through Luigi's eyes
- Aim the flashlight and the vacuum with your hands, right- or left-handed. You choose how the flashlight goes off: hold or press, B or the right grip
- The Game Boy Horror in your hand
- Story scenes on the big screen, or in first person if you like
- A VR menu with comfort options and cheats
- Vibration when you get hit, use the vacuum or meet a ghost, also on bHaptics gear
- Texture packs and mods made for Luigi's Mansion Recompiled

## What you need

- A Meta Quest 3 or 3S with developer mode on
- Your own disc image of the USA version: `.iso`, `.rvz`, `.gcm` or `.ciso`
- [SideQuest](https://sidequestvr.com) on a PC, to install the app and copy the file
- For bHaptics gear: the bHaptics Player app on the headset, with your gear paired in it
- For the European extras (optional): your own disc image of the European version too. The game itself always runs from the USA one

## How to install

1. Download `LMQuest-release.apk` from **Releases** and install it with SideQuest.
2. Start LMQuest once on the headset and close it. This makes its folder.
3. Copy your disc image to this folder on the headset: `Android/data/com.luigiquest/files` (the app had another name at first)
   - For the European extras, copy the European disc image there too. LMQuest makes the extras by itself the next time it starts. They add the European Hidden Mansion, which you can choose in E. Gadd's lab once you have finished the game.
   - For sharper pictures (optional), copy a texture pack there too, as the `.7z` or `.zip` you downloaded. LMQuest unpacks it by itself. A 720p pack such as [this one](https://github.com/FHArchive/LuigisMansion720p) (`LuigisMansion720p.7z` under its Releases, from textures by HenrikoMagnifico) suits the headset. Texture packs are other people's work and are not part of LMQuest.
4. Start LMQuest and choose **Make the game code here**. It takes about 3 minutes, and only once. Keep the headset on.
5. Choose **Play**. The first time, and after some updates, it takes about 2 minutes to prepare the picture before the game starts. After that it is quick.

**Updating:** install the new version over the old one. **Don't uninstall first: that deletes your disc image, your texture packs and your saves.** LMQuest keeps copies of your saves in `Download/LMQuest` on the headset, and **Saves** on the start screen brings them back.

## If something goes wrong

Open an issue and say what you were doing, in which room, and in which view. Add a screenshot if you can, and the file `log.txt` from the same folder. Never attach your disc image or any file of the game.

## Known problems

- Some texture packs put a square around glows and sparks. The app uses the game's own pictures for small glows, sparks and smoke, and wherever a pack picture covers what should be clear. If you still see a square, switch the pack off to check that it is the cause.

## Building it yourself

You need Windows with Android Studio (SDK platform 35 or newer, build tools, NDK 27 or newer). Put this folder inside an empty folder and run:

```
powershell -ExecutionPolicy Bypass -File build.ps1 -Release
```

The script downloads the other tools it needs into a folder next to this one, and makes `LMQuest-release.apk` there.

## Credits

- **rob646464**: Luigi's Mansion Recompiled
- **SomeJakeGuy** and contributors: [lm-decomp](https://github.com/SomeJakeGuy/lm-decomp)
- **Luke Street (encounter)**: [Aurora](https://github.com/encounter/aurora)
- **TwilitRealm**: [Dusklight](https://github.com/TwilitRealm/dusklight)
- **Pulpparty, depende3000** and the SwitchWaker contributors: WakerQuest, for the disc reader
- **Igor Pavlov**: 7-Zip, for unpacking `.7z` files
- **bHaptics Inc.**: the bHaptics Android SDK
- Much of the headset code was written with Claude, an AI by Anthropic

## Licences

There is no single licence for this repository. The code from Luigi's Mansion Recompiled belongs to its author, who allowed this free release. If you want to use his code yourself, ask him. The other parts have open licences, and their full texts are in [`licenses`](licenses). The bHaptics SDK is not open source: it is used under [its own agreement](https://www.bhaptics.com/legals/developer-license/), and the build script gets it from bHaptics.

LMQuest is not made, approved or supported by Nintendo, Meta or bHaptics. Luigi's Mansion and its characters belong to Nintendo.
