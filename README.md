# Chalkline Cam for OBS

Shows the Chalkline Cam phone camera in OBS over Wi-Fi with almost no delay and no typing.

- Finds the phone by itself: over the USB cable first (USB debugging on, through adb, like DroidCam), else on the
  same Wi-Fi (the phone answers on port 9001).
- Receives the phone's frames over a direct TCP connection (port 9002) and shows each one as soon as it is decoded,
  like a webcam. Older phone apps are received over SRT (port 9000).

## Install (Windows, OBS 33)

1. Download `chalkline-cam-obs-plugin.zip` from the latest build and unzip it.
2. Close OBS, then run `install.cmd`.
3. Open OBS: **Sources › + › Chalkline Cam (phone)**.

## Build

Codemagic builds it (`codemagic.yaml`, MinGW-w64 on a cloud Mac: `sh build-mingw.sh`). GitHub Actions can too
(`.github/workflows/build.yml`). By hand on Windows: from a Visual Studio developer
shell, `./build.ps1 -ObsSrc <obs-studio 33.0.0> -FfmpegDev <FFmpeg 8.1 shared dev build>`.

## License

GPL-2.0-or-later, as it links to OBS (libobs).
