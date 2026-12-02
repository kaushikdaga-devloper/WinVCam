# WinVCam project instructions

## Project goal

Build WinVCam as a lightweight, GPU-accelerated Windows 11 desktop virtual-camera application in C++20, targeting an AMD Ryzen 5 PRO 3500U with Vega 8 integrated graphics and Direct3D 11.

## Product requirements

- Ship a lightweight native Windows desktop GUI as `WinVCam.exe`, with a custom `.ico` icon and System Tray support.
- Support four input modes:
  - Photo upload: PNG, JPG, BMP, and WebP.
  - Video file upload with seamless looping: MP4, MKV, MOV, and AVI.
  - Screen or specific-window capture, with window selection or region cropping.
  - Media URL/web video playback: direct streams and YouTube/web links using `yt-dlp.exe`.
- The virtual camera must appear as a camera in the Windows Camera app, Chrome, Edge, Zoom, Teams, and Discord.

## Architecture and implementation constraints

- Do not write a Windows virtual-camera driver from scratch. Reuse and adapt the MIT-licensed sample in `third_party/VCamSample`.
- Build two x64 C++20 binaries using CMake and vcpkg; run all CMake/MSVC builds through GitHub Actions, not local `cmake`:
  - `VCamSource.dll`: adapt `third_party/VCamSample/VCamSampleSource`. Preserve its COM, Media Foundation MediaSource/MediaStream, and D3D/WIC plumbing. Replace only `FrameGenerator` so it reads frames from shared memory, with a dark “WinVCam Standby” fallback while the app is closed.
  - `WinVCam.exe`: a Win32, Direct3D 11, and Dear ImGui desktop app. It registers the camera using `MFCreateVirtualCamera`, decodes media on worker threads (using D3D11VA hardware decode when available), renders a zero-copy DX11 live preview, and writes frames to shared memory.
- Use vcpkg dependencies `cppwinrt`, `wil`, `imgui[win32-binding,dx11-binding]`, and `stb`. Stage 3 will download prebuilt FFmpeg binaries instead of building FFmpeg from source.
- Keep the sample’s existing COM/media-source implementation intact except for the explicitly scoped `FrameGenerator` replacement.

## Deployment constraint

- Windows 11 Frame Server services run as Local Service/Local System and cannot load a DLL from a user-profile path such as `C:\Users\...`.
- Deployment scripts must copy `VCamSource.dll` to `C:\ProgramData\WinVCam\` before registering it with `regsvr32`.

## Cloud build verification

- Commit and push build changes to `origin` to run the GitHub Actions Windows build; do not run CMake/MSVC builds locally.
- Verify the build with `gh run watch` and inspect compiler or linker failures with `gh run view --log-failed`.
