# Third-party code

| What | Source | License |
|---|---|---|
| `tiny_dng_writer.h` | [syoyo/tinydngloader](https://github.com/syoyo/tinydngloader) @ ce55fd8, `examples/dngwriter` | MIT |
| `TinyMovFileLibrary.hpp` | [storyboardcreativity/tiny-mov-library](https://github.com/storyboardcreativity/tiny-mov-library) @ 03842f1 | MIT |
| `mpv/include/` | [mpv](https://github.com/mpv-player/mpv) client API headers | ISC |
| ReaLTaiizor 3.8.2.1 | [Taiizor/ReaLTaiizor](https://github.com/Taiizor/ReaLTaiizor), downloaded from NuGet by `build.bat` and embedded in the exe | MIT, see `ReaLTaiizor-LICENSE.txt` |
| `cineform-sdk/` | [gopro/cineform-sdk](https://github.com/gopro/cineform-sdk) @ 11574d0, the decoder's folders: `Codec`, `Common`, `ConvertLib`, `DecoderSDK` | Apache 2.0 or MIT; used here under MIT, see `cineform-sdk/LICENSE-MIT` |
| `engine/ticoraw.hpp` (the codestream decoder) | [lukaj99/ticoraw](https://github.com/lukaj99/ticoraw) @ 2cb2ba3, ported from Rust to C++ | MIT or Apache 2.0; used here under MIT, see `ticoraw-LICENSE-MIT.txt` |

Both headers match the versions zraw-parser 0.11.0-alpha uses. `tiny_dng_writer.h` has one addition,
`DNGImage::SetCustomField`, which writes any tag; zrawdng uses it for the CinemaDNG timecode, frame
rate and reel name tags. `TinyMovFileLibrary.hpp` is unmodified.

The CineForm SDK decodes CineForm RAW clips. ZRAW Studio is GPL-2.0, which doesn't mix with Apache 2.0,
so the SDK is used under its MIT license. One file is changed: `Codec/lutpath.cpp` no longer writes to
the registry or to CineForm's "last" file, which the decoder does when GoPro's CineForm software is
installed. `build.bat` builds the decoder once into `obj\cineform.lib`.

`zrawdng play` loads `libmpv-2.dll` at run time. To use it, put `libmpv-2.dll` from a
[shinchiro/mpv-winbuild-cmake](https://github.com/shinchiro/mpv-winbuild-cmake/releases) `mpv-dev-x86_64-v3`
package in `mpv\` and `build.bat` copies it next to the engine. ZRAW Studio doesn't need it.
