# Spider-Man for Android

An unofficial "native" Android port of the PC versions of *Spider-Man* (2018). It should run on any arm64 phone with Vulkan 1.1 and is tested on a Snapdragon device with an Adreno 610 GPU (Retroid Pocket Duo Lite, if anyone is curious).

> [!IMPORTANT]
> **You need your own copy of the PC game.** This repository contains no game code, assets or other game files, and there are no links to any.

Youtube link below:
<div align="center">
  <a href="https://www.youtube.com/watch?v=Mskgt_UaT-E">
    <img src="https://img.youtube.com/vi/Mskgt_UaT-E/maxresdefault.jpg"  width="75%">
  </a>
</div>

## What it is

This is not an emulator or a streaming app. A tool translates the code in your `Spider-Man.exe` to C ahead of time, and
that C is compiled for 64-bit ARM. The rest of the port stands in for Windows: it handles files, threads, sound and
controllers, and turns the game's Direct3D 12 calls into Vulkan with vkd3d-proton.

## Status

Experimental. Expect crashes, slowdowns and visual glitches.

Picture quality is deliberately very low: the game renders at 480x270, textures are reduced to almost nothing, shadows
and fog are off, and models use low detail. The frame rate is capped at 60, and a small counter shows FPS, CPU, GPU and
RAM.

## Requirements

| | |
|---|---|
| **Phone** | 64-bit ARM, Android 9 or later |
| **GPU** | Vulkan 1.3, from the phone's own driver or a driver zip (for Adreno, a Turnip driver) |
| **Storage** | Room for the full game, plus up to 8 GB of internal storage that the app uses as extra memory |
| **Controller** | Any controller Android recognises, or built-in buttons |
| **Game** | The PC version, with the exact `Spider-Man.exe` listed below |

## Setup

1. **Copy the game to the phone.** The folder needs at least:

   ```
   Marvel's Spider-Man Remastered/
   ├── Spider-Man.exe
   ├── bink2w64.dll
   ├── asset_archive/        toc and every g00s... file
   └── your-driver.zip       only if the phone's own driver lacks Vulkan 1.3
   ```

   The supported `Spider-Man.exe` has the SHA-1 `ce47681b0fe8fbe1e10147c5e37de2248b341a22`.

2. **Install the app** you built (see [Building](#building)) and open it.
3. **Allow storage access**, then choose the game folder.

The first start takes longer than later ones, because the app prepares models and shaders.

To use another folder later, hold the app icon and pick **Change game folder**.

Saves, the game's settings and the log are kept in `port/` inside the game folder. Back that folder up to keep your
progress.

## Troubleshooting

| Problem | What to do |
|---|---|
| "The game needs Vulkan 1.3" | Put a driver zip for your GPU next to `Spider-Man.exe` and press **Try again**. The zip needs a `meta.json` that names the driver library. If there are several, the newest file is used. |
| "Spider-Man.exe is not the supported version" | The app only works with the exact file whose SHA-1 is given above. |
| A file or folder is reported missing | Check that you chose the folder that holds `Spider-Man.exe` itself, not the one above it. |
| Android won't let the game write to the folder | Follow the button to turn on access to all files, or move the game to internal storage. |
| "This copy has been modified" | The APK is not signed with the author's key. See the note under Building. |
| It crashes or closes | Open an issue with your phone model, its GPU, the driver you used and `port/log.txt`. |

## Building

You need Linux and:

- JDK 17
- Android SDK 34, NDK 26.3.11579264 and CMake 3.22.1
- Python 3 with `capstone` and `pefile`
- MinGW-w64 and Wine, to compile the game's quad shaders
- meson, ninja, glslang and widl, for vkd3d-proton
- from your own game: `Spider-Man.exe` and `bink2w64.dll`, plus `D3DCompiler_47.dll`

Run these from the top of the repository:

```sh
# 1. Build vkd3d-proton for Android
sh tools/vkd3d/build.sh

# 2. Translate your copy of the game to C (written to gen64/)
python3 tools/lift64/liftall.py Spider-Man.exe gen64/fn
python3 tools/lift64/hand_edits.py gen64/fn
python3 tools/lift64/liftall.py bink2w64.dll gen64/bink --prefix bink
sh tools/dll64/bake_quad.sh Spider-Man.exe D3DCompiler_47.dll

# 3. Build the APK, with the signing key at android/app/skyrim.keystore
cd android
./gradlew :app:assembleRelease
```

The APK is written to `android/app/build/outputs/apk/release/`. There are about 1,800 large C files to compile, so the
first build takes a while. With 16 GB of RAM, `-PgenJobs=4` compiles four at once instead of two.

### Where things are

| Path | |
|---|---|
| `tools/lift64/` | translates x86-64 code to C |
| `runtime/win64/` | stands in for Windows: files, threads, memory, input, sound and Direct3D |
| `runtime/win64/core/port_settings.c` | the fixed settings; edit and rebuild to change them |
| `runtime/startup/` | checks before the game starts: signature, game files, Vulkan |
| `android/app/src/main/java/` | the start screen, driver loading and the game's window |
| `tools/vkd3d/` | the vkd3d-proton patch and build script |

## Credits

Built with [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton),
[DXVK](https://github.com/doitsujin/dxvk), [SDL2](https://github.com/libsdl-org/SDL),
[FAudio](https://github.com/FNA-XNA/FAudio) and
[libadrenotools](https://github.com/bylaws/libadrenotools). Each keeps its own licence. Forks are welcome but must contain credit as per the conditions of the [License](https://github.com/ttom795/Spiderman_Android/blob/main/LICENSE.md).

## Legal

This is a fan project. It is not affiliated with or endorsed by Marvel, Sony Interactive Entertainment, Insomniac Games
or Nixxes Software. Marvel's Spider-Man and all related names belong to their owners.
