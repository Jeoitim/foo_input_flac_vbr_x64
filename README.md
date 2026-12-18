# foo_input_flac_vbr (x64)

Native 64-bit FLAC input component with **real-time dynamic VBR bitrate reporting** for **foobar2000 v2.x**, built with the official foobar2000 SDK and `libFLAC` 1.5.0.

## Why This Component Exists

foobar2000's built-in `foo_input_std` reports only a static average bitrate for `.flac` files. This component decodes `.flac` streams natively using `libFLAC` 1.5.0 and reports live instantaneous VBR bitrates via `decode_get_dynamic_info()` / `info_set_bitrate_vbr()`.

## Features

- Native 64-bit lossless FLAC decoding (8/16/24/32-bit, mono/stereo/multichannel, hi-res sample rates)
- Real-time dynamic VBR bitrate updates (~0.25s smoothing window, automatically reset on seek)
- Full Vorbis Comment tag and ReplayGain reading
- Embedded FLAC `METADATA_BLOCK_PICTURE` artwork extraction (`album_art_extractor_v2`)
- Sample-accurate seeking (`FLAC__stream_decoder_seek_absolute`)
- Full Unicode path support through foobar2000's `file::ptr` stream callbacks

> **Note on tag/artwork editing**: This component is focused on read-only playback with live VBR bitrate display. If you need to edit FLAC tags or embedded artwork, temporarily move **Standard inputs** above **FLAC Dynamic Bitrate Decoder** in `Preferences → Playback → Decoding`.

## Prerequisites

- Visual Studio 2022 (or Build Tools 2022) with **MSVC v143 x64** C++ toolset and Windows 10/11 SDK
- Official **foobar2000 SDK** extracted to `deps\fb2k_sdk\` (<https://www.foobar2000.org/SDK>)
- Official **FLAC 1.5.0** C headers in `deps\libflac_inc\FLAC\` and x64 `libFLAC.lib` / `libFLAC.dll` in `deps\libflac_bin\`

## Build

```powershell
$vsDev = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\VsDevCmd.bat"
cmd.exe /c "`"$vsDev`" -arch=x64 -host_arch=x64 && msbuild foo_input_flac_vbr.vcxproj /p:Configuration=Release /p:Platform=x64 /m /v:minimal"
```

Output binary: `build\Release_x64\foo_input_flac_vbr.dll`

## Installation & Priority Setup

1. Copy `build\Release_x64\foo_input_flac_vbr.dll` and `deps\libflac_bin\libFLAC.dll` into `<profile>\user-components-x64\foo_input_flac_vbr\`.
2. Restart foobar2000.
3. Open **File → Preferences → Playback → Decoding** and drag **FLAC Dynamic Bitrate Decoder** **above** **Standard inputs** so it takes priority for `.flac` playback.

## License

- Component wrapper source (`foo_input_flac_vbr.cpp`): MIT License
- `libFLAC`: BSD-3-Clause License (Xiph.Org Foundation)
- foobar2000 SDK: subject to the foobar2000 SDK License
