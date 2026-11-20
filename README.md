# FormatStudio

An Android JNI project originally built for decrypting Kugou `.kgm` encrypted audio, now grown into a multi-functional audio/video toolkit: media inspection, FFmpeg-based re-encoding and editing, and video playback.

[中文](README-CN.md)

## Features

### Decryption

* Decrypt `.kgm` / `.kgm.flac` files → MP3 (via `libkgm_decoder.so`)
* Decrypt `.ncm` files → MP3 / FLAC (via `libncm_dump.so`)

### Inspection & Playback

* Media information parsing — container, video/audio codecs, resolution, bitrate, duration, sample rate, channels, metadata, cover art
* Video / audio playback rendered directly through FFmpeg + ANativeWindow (adaptive portrait/landscape, fullscreen toggle, tap-to-show controls)

### Re-encoding & Editing (FFmpeg)

* **Re-encode with selected encoders** — choose video / audio encoder by name, set bitrate, preset, frame rate and sample rate
* **Remux** — switch container format without re-encoding (fast, lossless path)
* **Compress** — 1–10 level size compression built on the source parameters
* **Trim** — cut out a time range
* **Brightness / Gamma** — adjust brightness and gamma while encoding
* **Metadata** — write title / artist / album / album artist / genre / date / language tags
* **Extract audio** — separate the audio stream from a video file into its own file
* **Replace audio** — encode a video using an external audio file as its soundtrack

### UI

* Console-style main screen with a live progress bar and a cancel button
* Function selection page with per-function parameter panels
* Material 3 theme with automatic dark / light adaptation
* Chinese / English localization, including per-app language selection (Android 13+)

## Requirements

* Android Studio Hedgehog / Iguana or later
* Android SDK 26+ (`minSdk 26`, `targetSdk 34`)
* JDK 17
* C++23 standard (CMake 3.22.1)
* Only `arm64-v8a` architecture is supported (32-bit is not supported)

## Build Instructions

1. `git clone` this repository
2. Open the project root directory with Android Studio
3. Wait for Gradle Sync to complete
4. Click Build → Make Project

> **Note**: This project requires pre-built FFmpeg static libraries and pre-built `.so` libraries. Make sure the required `.a` files are present under `app/src/main/cpp/libs/arm64-v8a/` and the `.so` files under `app/src/main/jniLibs/arm64-v8a/`.

## Project Structure

```
app/src/main/
├── cpp/                          # C++ native code
│   ├── 3rdparty/avcpp/           # avcpp (FFmpeg C++ wrapper)
│   ├── YsPlayer/                 # YsPlayer playback engine (C++)
│   ├── include/                  # FFmpeg / OpenSSL / x264 / x265 / lame headers
│   ├── libs/arm64-v8a/           # Pre-built third-party static libraries (.a)
│   ├── FFmpeg.cpp / .h           # FFmpeg encode/decode wrapper
│   ├── native-lib.cpp            # JNI main entry (command dispatch)
│   ├── functions.cpp / .h        # JNI bridge and enc_par parameter store
│   ├── help.cpp                  # Help-screen JNI functions
│   └── strings.cpp / .h          # C++-side multilingual strings
├── java/com/kgmdecoder/app/      # Java source
│   ├── MainActivity.java         # Main screen (console + playback + JNI callbacks)
│   ├── Selecting.java            # Function selection page and parameter panels
│   ├── Help.java                 # Help page
│   ├── FilePickerButton.java     # SAF file picker helper
│   └── YsPlayer*.java            # Playback view, EGL and shader helpers
├── jniLibs/arm64-v8a/            # Pre-built .so libraries
├── res/                          # Resources (layouts, colors, icons)
└── AndroidManifest.xml           # App manifest
```

## Tech Stack

| Component        | Technology                                              |
| ---------------- | --------------------------------------------------------|
| Language         | Java 17 + C++23 (JNI)                                   |
| Media Processing | FFmpeg (GPL build), including lame, x264, x265          |
| C++ Wrapper      | avcpp (BSD-3)                                           |
| Video Player     | YsPlayer (Apache-2.0)                                   |
| Rendering        | ANativeWindow + OpenGL ES                               |
| Build            | Gradle + CMake                                          |
| UI               | Native Android View, ConstraintLayout, Material 3       |

> The full list of supported encoders is available in [`支持的编码器.txt`](支持的编码器.txt).

## Signing

* This repository does not provide signing keys

* Please create your own keystore when building

## Third-Party Libraries & Licenses

This project uses the following third-party libraries. See [THIRD\_PARTY\_NOTICES.md](THIRD_PARTY_NOTICES.md) for full license information.

| Library           | License                                             | Notes                                                                   |
| ----------------- | --------------------------------------------------- | ----------------------------------------------------------------------- |
| FFmpeg            | GPL-2.0-or-later / GPL-3.0-or-later (combined work) | Statically linked (`.a`) with GPL components enabled (libx264, libx265) |
| avcpp             | BSD-3-Clause                                        | FFmpeg C++ wrapper                                                      |
| YsPlayer          | Apache-2.0                                          | Video player                                                            |
| OpenSSL           | Apache-2.0                                          | Crypto support                                                          |
| kugou-kgm-decoder | Anti 996 License v1.0                               | Generates `libkgm_decoder.so` for `.kgm` decryption                     |
| ncmdump           | MIT                                                 | Generates `libncm_dump.so` for `.ncm` decryption                        |
| TagLib (libtag)   | LGPL-2.1-or-later                                   | Audio metadata reading, dependency of `libncm_dump.so`                   |

## License

Because this project links FFmpeg **statically** (`.a`) with `--enable-gpl`, `--enable-libx264`, `--enable-libx265`, the resulting combined work must be distributed under the GNU General Public License. **This project source code is licensed under GPL-3.0-or-later**. See [LICENSE](LICENSE).

> Note: Individual third-party libraries retain their original respective licenses and must be complied with separately.
> Apache-2.0 components are compatible with GPL-3.0. The `kugou-kgm-decoder` module remains governed by Anti 996 License Version 1.0 and its terms are not overridden by the GPL-3.0-or-later of the overall project.
