# asfdmx
This filter demultiplexes ASF, the container of Windows Media files (.wmv, .wma, .asf): VC-1, WMV 7 to 9 and MPEG-4 version 2 and 3 of Microsoft, Windows Media Audio, for the filters that decode them.

## How to use it

| What the file holds | `with` |
|---|---|
| VC-1 or WMV 9 (`WVC1`, `WMVA`, `WMV3`) | `asfdmx_1;ffmpeg-vc1_1` |
| WMV 7 or 8, Microsoft MPEG-4 (`WMV1`, `WMV2`, `MP42`, `MP43`) | `asfdmx_1;ffmpeg-msmpeg4_1` |
| WMA 1 or 2, the usual sound | `asfdmx_1;libwma_1` |
| WMA Pro, Lossless or Voice | `asfdmx_1;ffmpeg-wmapro_1` |

A video takes its picture filter and its sound filter, then an encoder to be shown in a
`<video>`: `asfdmx_1;ffmpeg-vc1_1;libwma_1;mp4mx_1;libx264_1`.

## What is read

- Every stream in one of these codecs. The file is read as it comes, packet by packet.
- Sound whose pieces were shuffled against losses ("audio spread").
- Files protected by DRM are refused. The indexes are not read.

Windows Media is a trademark of Microsoft.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute asfdmx_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
