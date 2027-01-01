# Building the Android app

This is the source for the Android app in v0.2.1-alpha. Windows and Linux are still the v0.2.0-alpha builds, and their source isn't here.

No game files or translated game code are in this repository. The app translates and compiles your own copy on your device.

## What you need

- Bash, `zip` and a JDK (8 or newer)
- Android SDK platform 36 and build tools 36.0.0
- Android NDK r30
- [SDL2 2.30.9](https://github.com/libsdl-org/SDL/releases/tag/release-2.30.9), built for arm64-v8a as `libSDL2.so`, and its `src/main/android/SDL_android_main.c` compiled to `SDL_android_main.o`
- [TinyCC](https://repo.or.cz/tinycc.git), commit `5cef7f3f85b0fbbd4663fd3518ba097d7fe3d738`, built for arm64 as `libtcc.so` with `-DCONFIG_RUNMEM_RO=1`

Link both libraries with `-Wl,-z,max-page-size=16384`.

## Build

```sh
export SDK_PLATFORM=/path/to/sdk/platforms/android-36
export BUILD_TOOLS=/path/to/sdk/build-tools/36.0.0
export NDK=/path/to/android-ndk-r30
export SDL2_DIR=/path/to/SDL2-2.30.9     # the SDL2 source
export SDL2_LIB=/path/to/sdl2-arm64      # libSDL2.so and SDL_android_main.o
export TCC_DIR=/path/to/tinycc           # the TinyCC source
export TCC_LIB=/path/to/tcc-arm64        # libtcc.so
tools/build_android.sh
```

The result is `build/soul-edge-unsigned.apk`. Sign it with your own key before you install it. Android won't install your build over the official app, because the keys differ, and uninstalling the official app can delete your saves. Change the package name to keep both.
