<!-- SPDX-License-Identifier: GPL-2.0-only -->
# seance

[![CI](https://github.com/06needhamt/seance/actions/workflows/ci.yml/badge.svg)](https://github.com/06needhamt/seance/actions/workflows/ci.yml)

seance is a harness for loading and running 32-bit Video for Windows
(VfW / ICM) codec DLLs natively on Linux, without Wine. It maps the PE image
itself, provides a small Win32 runtime, and drives the codec's `DriverProc`
through a minimal reimplementation of the msvfw32 ICM API. The goal is to test
codecs and to decode or encode real AVI files with them. Its command-line
tool is `seance`.

It is generic: nothing in it depends on a particular codec.

## Status

Work is split into phases; see [docs/IMPLEMENTATION_PLAN.md](docs/IMPLEMENTATION_PLAN.md).

| Phase | Scope | State |
|---|---|---|
| 0 | Build skeleton, Win32 headers, ABI cross-check, CLI skeleton | done |
| 1 | PE loader and `info` | done |
| 2 | Win32 runtime (TEB, SEH, threads, stub DLLs) | done: TEB, built-in DLLs, kernel32 (including SRW locks, condition variables, `InitOnce`, interlocked lists and thread-pool timers, waits and work), ntdll, SEH dispatch, delay-load binding, the msvcrt-family CRT (math, string, stdio, low-level I/O, `_findfirst`, `_stat`, startup, 64-bit helpers, `__try`/`__except`, setjmp/longjmp, C++ exceptions and RTTI, printf dialect), headless user32, gdi32 and advapi32 (registry, security), version, ole32, oleaut32, shell32, comctl32, comdlg32, ws2_32 over host sockets, and offline crtdll, psapi, bcrypt, ncrypt, crypt32, d3d9, dxva2, d3d11 and dxgi; ddraw, dsound, dinput and dinput8 with no hardware behind them, an offline wininet (which still parses URLs) and urlmon, gdiplus without drawing, iphlpapi with no network adapters and msimg32, secur32, wtsapi32 and userenv as a standalone machine has them; 3DNow! emulated for codecs that use it without asking the CPU |
| 3 | VfW layer and `probe` | done: driver lifecycle, ICM API (including ICSeqCompressFrame*, ICImageCompress/ICImageDecompress and DrawDib*), winmm/msvfw32 built-ins, `probe`, `list` |
| 4 | AVI / Y4M I/O, `decode` and `encode` | done: AVI reader and writer, Y4M/BMP/raw input and output, `avi`, `convert`, `decode`, `encode` |
| 5 | Hardening and CI | done: DLL memory below 2 GB, crash and hang reports, SSE/FPU fixture, fuzzing, samples run, CI |

64-bit (x86-64) codecs run in `seance64`, which the default build makes
beside `seance` ([docs/X64_PLAN.md](docs/X64_PLAN.md)).
The 64-bit test codecs (VfW, ACM, DirectShow and DMO) work there;
SEH and C++ exceptions (`__CxxFrameHandler3`/`4`, RTTI) work too; try
blocks inside catch funclets, exception specifications and the SE
translator are still to come. Either
binary runs either kind of codec: given one of the other architecture,
by path or by a FOURCC or CLSID that names one, `probe`, `decode`,
`encode`, `register` and `unregister` run in the other binary, so
`sweep` takes a directory of both, and `list` names each codec's
architecture. `seance info` reads 64-bit DLLs in either build.

DirectShow video decoders and encoders (`.ax`) have phases of their own; see
[docs/DIRECT_SHOW_PLAN.md](docs/DIRECT_SHOW_PLAN.md). They are done: the headers
and their ABI check, a built-in quartz.dll (filter mappers, device enumerator,
`AMGetErrorText`), finding and registering filters (`register`, `list`), the
minimal source/sink graph, and `probe`, `decode` and `encode` for filters,
including dynamic format changes, `ICodecAPI` and `IAMVideoCompression`
encoder controls, persisted filter state and MPEG-1/MPEG-2 media types.

DMOs are found, registered and run for video decoding and encoding as well,
and audio decoders and encoders, DirectShow filters and DMOs, run through
`decode` and `encode` (see [docs/DMO_AUDIO_PLAN.md](docs/DMO_AUDIO_PLAN.md)).
Audio files are read and written without a codec: WAV (and RF64), raw PCM
and AVI audio streams, through `avi` and `convert`.

ACM audio drivers (`.acm`) decode and encode through the same commands
([docs/ACM_PLAN.md](docs/ACM_PLAN.md)), through a built-in msacm32.dll with
its own PCM converter; `probe`, `list` and `decode auto` know them too.
Wine 9.0's five drivers run: MP3 and MP2 (`l3codeca.acm`), IMA and MS
ADPCM, A-law, mu-law and GSM 6.10 decode, MS ADPCM, G.711 and GSM
identically to FFmpeg, and IMA ADPCM and G.711 encode (results in
[MISSING_FEATURES.md](MISSING_FEATURES.md)).

RealPlayer's codecs decode RealMedia files (`.rm`, `.ra`) through their
own entry points: RealVideo's `RV20toYUV420`/`RV40toYUV420` sets
(`drv2.dll`, `drvc.dll`, the `drv*3260.dll`) and RealAudio's
`RAOpenCodec2`/`RAInitDecoder`/`RADecode` (`cook.dll`, `sipr.dll`,
`14_43260.dll`, ...). seance reads the file itself: it puts video frames
back together from their slices and undoes the audio interleaving
(`genr`, `Int4`, `sipr`). RealPlayer's older `PNCodec_` plug-ins
(`rv10.dll`), its Helix decoders (`RACreateDecoderInstance`) and its
renderer plug-ins are named for what they are and not run. The results
are in [MISSING_FEATURES.md](MISSING_FEATURES.md).

Codecs that use AMD's 3DNow! without asking the CPU whether it has it
(ARVI's `_arvic.dll`, for one) still run: no current CPU has 3DNow!, so
each such instruction faults, and seance carries it out in software and
carries on (`src/runtime/amd3dnow.c`). That is a signal per instruction,
so slow, but `IsProcessorFeaturePresent` keeps saying what the CPU says,
so codecs that do ask take their MMX or SSE code instead.

`VFW_CPU` goes the other way, hiding extensions the CPU has, to run the
code a codec takes on an older CPU: `VFW_CPU=nosse2` hides SSE2 and every
extension after it (SSE3, SSSE3, SSE4, AVX), `nommx` everything from MMX
up, `no3dnow` 3DNow!. `IsProcessorFeaturePresent` answers from the mask,
and so does the `CPUID` instruction a codec runs itself: seance turns on
the kernel's CPUID faulting (Intel since Ivy Bridge, AMD since Zen 2) and
answers each `CPUID` in its fault handler (`src/runtime/cpumask.c`).
Where the CPU or kernel (before Linux 4.12, or a hypervisor that doesn't
pass it on) can't fault on `CPUID`, seance warns, and only
`IsProcessorFeaturePresent` is masked: a codec running `CPUID` itself
still sees every extension. On VP3 (`vp31vfw.dll`), whose own SSE2 code corrupts inter frames,
`VFW_CPU=nosse2` brings every frame to FFmpeg's quality.

A zip of 1,668 old codec DLLs is the widest check. `seance sweep` finds
507 codecs in it. 130 do a full round trip, 28 decode a test stream
correctly, 162 more load as decoders with no stream to check them on, and
30 encode but have nothing here to decode their output. 157 don't work.
Their reasons are in [MISSING_FEATURES.md](MISSING_FEATURES.md): mostly
vendor DLLs not in the zip, 16-bit drivers and licence checks, which
seance doesn't work around.

The real-world check is the LAV Filters 0.83 package (32-bit): LAV Video
loads, registers, connects and decodes 18 codecs identically to FFmpeg; LAV
Audio decodes MP3, FLAC, MS ADPCM and A-law identically and AC-3, E-AC-3,
AAC, Vorbis, Opus and WMA to within float rounding, in stereo and 5.1; and
the whole package loads with no unimplemented imports. The results, and what
is not supported or not yet exercised, are in
[MISSING_FEATURES.md](MISSING_FEATURES.md). Out of scope: splitter and
renderer filters, capture devices, a real Filter Graph Manager, Media
Foundation transforms, network access and hardware decoding.

## Prerequisites

Most codecs are i386 code, so `seance` is built as a 32-bit Linux program
(`seance64`, for x86-64 codecs, is a 64-bit one). On a 64-bit x86 host the kernel must support running 32-bit programs, which
most distributions enable by default.

- A C compiler that builds i386 programs, one of:
  - GCC with 32-bit support (`gcc-multilib` on Debian and Ubuntu);
  - an i686 Linux cross compiler (`gcc-i686-linux-gnu`, with
    `libc6-dev-i386-cross`). On Debian and Ubuntu it conflicts with
    `gcc-multilib`, so install one or the other;
  - clang with an i386 sysroot.

  On a host that isn't x86 (aarch64, say) only the last two work, and the
  tests need qemu-user (`qemu-i386`) to run.
- CMake 3.20 or later (3.25 for the presets) and Ninja or make
- Optional: the mingw-w64 i686 cross compiler (`mingw-w64`). It builds the
  test fixture DLLs and runs the ABI cross-check; without it those tests are
  skipped. Its x86_64 compiler (in the same Debian/Ubuntu package) builds
  the 64-bit fixture DLLs.
- Optional: FFmpeg (`ffmpeg`, `ffprobe`) for the media cross-checks.

```sh
sudo apt install build-essential gcc-multilib cmake ninja-build mingw-w64 ffmpeg
```

## Building and testing

```sh
cmake --preset default        # configure build/ (or: cmake -B build)
cmake --build --preset default  # build/seance and build/seance64
ctest --preset default        # unit tests, ABI cross-check, CLI smoke test,
                              # FFmpeg media checks; seance64's as the
                              # one test x86_64

cmake --preset asan && cmake --build --preset asan && ctest --preset asan
                              # the same under AddressSanitizer and UBSan,
                              # in build-asan/
```

`seance` is always built as an i386 program (`seance64`, built alongside it,
is the x86-64 one; see `VFW_ARCH`). Before anything else, configuring picks a
compiler for the i386 build ([`cmake/i386.cmake`](cmake/i386.cmake)),
trying each until one links a 32-bit program with the headers the harness
needs:

1. With a toolchain file, the toolchain file decides.
2. A compiler you give with `-DCMAKE_C_COMPILER=...` or `$CC` is used with
   `-m32`.
3. On an x86 host (x86_64 or i386), the default compiler with `-m32`.
4. An i686 cross compiler: `i686-linux-gnu-gcc` or another of its usual
   names.
5. `clang --target=i686-linux-gnu`.

Configuring fails early, saying what to install, if none of them works. The
choice is kept in the cache (delete the build directory to choose again),
and the configure output names it.

On a host that isn't x86 this is a cross build. The tests then run through
`qemu-i386` when it is installed (or binfmt_misc, if it runs i386 programs
directly). If neither is available, `BUILD_TESTING` defaults to off, since
nothing built could run. Under qemu-user all the tests pass, except that
`test_lowmem` skips: the guest's memory is all below 2 GB anyway.

Useful CMake options:

| Option | Effect |
| --- | --- |
| `VFW_REQUIRE_MINGW=ON` | fail instead of skipping what needs mingw-w64 |
| `VFW_REQUIRE_FFMPEG=ON` | fail instead of skipping the FFmpeg checks |
| `VFW_SANITIZE=ON` | build with ASan and UBSan |
| `VFW_MINGW_PREFIX=...` | the cross tools' prefix (`i686-w64-mingw32-`) |
| `VFW_REQUIRE_MINGW64=ON` | fail instead of skipping the 64-bit fixture DLLs |
| `VFW_MINGW64_PREFIX=...` | the 64-bit cross tools' prefix (`x86_64-w64-mingw32-`) |
| `VFW_SAMPLES_DIR=<dir>` | add a `samples` test: `info` and `probe` over the codec DLLs in `<dir>` |
| `VFW_HOST_ARCH=...` | the host architecture as `uname -m` spells it, if detecting it goes wrong |
| `VFW_BUILD_X86_64=OFF` | build only the i386 `seance`, not `seance64` too (on by default on an x86-64 host; elsewhere it needs an x86_64 Linux cross compiler) |
| `VFW_ARCH=x86_64` | make this build directory build `seance64` alone |

The `ci` preset turns on all three `REQUIRE` options. Tests carry the CTest
labels `unit`, `abi`, `cli`, `media` and `samples`, so `ctest --preset default -L unit`
runs only the unit tests and `-LE media` leaves out the FFmpeg checks.

The media checks (`validate_media`) need `ffmpeg` and `ffprobe`. FFmpeg
reads the AVI, Y4M and BMP files the harness writes, and
`seance convert` has to reproduce FFmpeg's own decoding of AVIs FFmpeg
wrote in each uncompressed format. Setting `VFW_KEEP_TEST_FILES=<dir>` when
running `test_avi` or `test_image` keeps the files they write.

The loader and codec tests use small DLLs from `tests/fixtures/`, which
has its own CMake project: the top-level build cross-compiles it with
`cmake/mingw-i686.cmake` as an external project, into `build/fixtures/`.
The DLLs are built without a C runtime, so each imports only what it names.

CI ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) runs on every
push and pull request: the `ci` preset with nothing skipped, the `asan`
preset, and a build with only `gcc-multilib` installed to check that the
fixture tests skip cleanly.

The `check_abi` test compiles every struct size, field offset and constant
in `include/win32/` against the mingw-w64 Windows headers and fails if any
of them differ.

## Usage

```sh
build/seance --help
build/seance info some-codec.dll
```

`info` parses a DLL without loading or running it. It prints the headers,
sections, exports (including ordinal-only exports and forwarders), imports
and delay imports, TLS callbacks, resources and version information.
`info --typelib` lists the type library in a `.tlb` file or a DLL's
`TYPELIB` resource instead (`file.dll\2` for its second), read by seance's
own oleaut32: each type, its GUID and flags, and its functions with their
parameters, as `ITypeInfo` reports them.
When a DLL is loaded, its delay-load imports are bound straight away, like
its other imports; one whose DLL or function can't be found is bound to a
trap that says why if the codec ever calls it.

```sh
build/seance avi clip.avi [--chunks]
build/seance convert clip.avi -o clip.y4m
build/seance convert clip.avi -o 'frame%05d.bmp' --start 100 --frames 10
build/seance convert clip.avi -o - --format y4m | ffplay -
```

`avi` shows an AVI file's main header, its streams and formats, and which
index was used, with `--chunks` listing every chunk. The reader handles AVI
1.0 files and OpenDML (AVI 2.0, over 1 GB) files. It builds the index from
the OpenDML `indx`/`ix##` indexes, then `idx1`, then a scan of the `movi`
lists. It checks every offset and size, so damaged or truncated files give
whatever frames can be recovered.

`convert` writes a stream of uncompressed video without a codec. The output
is chosen by extension or `--format`:

| Output | Contents |
|---|---|
| `.y4m` | YUV4MPEG2, 8-bit 4:2:0; with `--native`, the frames' own chroma subsampling and depth |
| `.bmp` | one 24-bit BMP per frame; the name needs a frame number: `%d`, `%u` or `%0Nd` (`%%` for a `%`) |
| `.yuv` | raw I420 frames; with `--native`, planes as the `.y4m` has them |
| `.bgr` | raw top-down BGR24 frames |
| `.raw` | the frames exactly as stored |

It accepts these inputs:
- BI_RGB at 1, 4 and 8 bits with a palette (including AVI palette changes), and at 16 (RGB555), 24 and 32 bits.
- BI_BITFIELDS at 16 and 32 bits.
- BI_RLE8 and BI_RLE4.
- YUY2, UYVY, YVYU, I420/IYUV, YV12, NV12, NV21 and Y800.
- Deeper or less subsampled YUV: P010 and P016 (4:2:0), P210 and P216
  (4:2:2), YV16 (4:2:2), YV24, AYUV, Y410, Y416 and v410 (4:4:4), and v210
  (4:2:2, 10 bits).

YUV is BT.601 limited range, and empty (dropped) frames repeat the previous one.
By default every frame becomes 8-bit 4:2:0, deeper samples rounded. With
`--native`, `.y4m` and `.yuv` keep the frames' own chroma subsampling and
bit depth instead: YUY2 becomes `C422`, P010 `C420p10`, Y410 `C444p10`,
P016 or Y416 `C420p16` or `C444p16`, Y800 `Cmono`, and RGB 8-bit 4:4:4
(`C444`). 4:2:0 at 8 bits stays `C420jpeg`, as without it.
Compressed streams need a codec: see `decode`.

`-o /dev/null` (or another name for the null device) discards the output,
for timing a decoder or checking that it gets through a file. With no
`--format` it is raw frames, video, or raw PCM, audio, so nothing is
converted; `encode` still writes an AVI. As the name then says nothing of
audio, an AVI with both video and audio goes to `decode` for its audio
when the codec handles only audio (an ACM driver, or a DLL whose filters
or DMOs decode audio and not video), and likewise to `encode` whatever
the output. `--audio` or `--stream` chooses otherwise.

`--start` takes a frame number or a time (`2.5s`, `1500ms`, `1:02.5`), and
`--duration`, like `--frames`, limits the output, as frames or a time.

#### Audio

```sh
build/seance convert clip.avi -o clip.wav            # its audio stream
build/seance convert clip.avi -o part.pcm --start 1:30 --duration 10s
build/seance convert music.wav -o music.avi --sample-format s24
build/seance convert --raw s16 --rate 48000 --channels 2 in.pcm -o in.wav
build/seance convert music.wav -o - | ffplay -
```

`convert` copies audio when the input has no video (a WAV, raw PCM, or an
AVI with only audio), the output is `.wav`, `.pcm` or `.avi`, or `--audio`
or a `--stream` that is audio is given:

| Output | Contents |
|---|---|
| `.wav` | a WAV file, becoming RF64 past 4 GB; on stdout (`-`) a WAV whose sizes say "to the end" |
| `.pcm` | the audio data alone |
| `.avi` | an AVI file with the one audio stream |

The input is a WAV file (RIFF, RF64 or BW64; from stdin with `-`), an AVI
file's audio stream, or raw PCM described by `--raw <sample format>`,
`--rate` and `--channels`. PCM is any of `u8`, `s16`, `s24`, `s32`, `f32`
and `f64`, plain or `WAVE_FORMAT_EXTENSIBLE`, and `--sample-format` converts
it (as FFmpeg does). Compressed audio (MP3, AC-3, ADPCM, ...) is copied as
it is, with its format, and an AVI keeps its stream's timing. `--start` and
`--duration` take a sample count or a time, and cut PCM to the sample and
compressed audio to the chunk.

`avi` describes an audio stream's format ("PCM s16, 2 channels, 44100 Hz",
"MP3 (0x0055), 2 channels, 44100 Hz, 128 kb/s"), its speaker mask, and
every stream's duration; with `--chunks`, each chunk's time.

### Codecs: `probe` and `list`

```sh
build/seance probe codec.dll         # what the codec is and accepts
build/seance probe codec.dll clip.avi # can it decode this file, and to what
build/seance probe XVID              # a codec registered in vfw.ini
build/seance probe codec.dll --fourccs # the FOURCCs in it, and what it does under each
build/seance list
```

`probe` opens a codec the way msvfw32's `ICOpen` does. It loads the DLL,
sends `DRV_LOAD`, `DRV_ENABLE` and `DRV_OPEN` with an `ICOPEN` to its
`DriverProc`, then asks it about itself:
- `ICM_GETINFO`: the name, description, version and flags.
- The size of its state, its default quality and keyframe rate.
- Whether it has configure and about dialogs.

It then checks decompression. With an AVI, it uses the file's video format;
without one, it uses the codec's own FOURCC. It prints the codec's suggested
output, which of the standard formats it accepts (I420, YV12, YUY2, UYVY,
BGR32, BGR24, RGB565, RGB555, PAL8), and the output the harness would pick.

For compression, it opens the codec as `encode` does (`ICMODE_COMPRESS`;
it says so if the codec refuses, as decode-only codecs do) and tries each
standard format as input, at `--size` (default 320x240). For each accepted
input it shows the compressed format (flagged if it isn't compressed at
all), whether the codec takes that format back with the input, the largest
frame size, and whether the codec decodes that format again.

Some codecs only open under their own FOURCC. `probe`, `encode` and
`decode` find it for a DLL named by its file alone:

- They retry with the handler the codec reports.
- A DLL that answers nothing, or reports no FOURCC, is tried under the
  FOURCCs found in it. The first under which it names itself is used, with
  a note.
- So is a DLL that opens but takes nothing: no input format to compress,
  or not the file's format to decompress. The first FOURCC under which it
  does is used.

The FOURCCs are looked for in these places, the likelier first:

1. those its code compares with;
2. words standing alone in its data, and upper and lower case pairs;
3. four-character words in its version resource;
4. strings, or the first word of one;
5. those its code stores or pushes.

Uncompressed formats it checks its input against (`YUY2`, `I420`, ...)
come last. `probe <dll> --fourccs` lists them all, where each was found,
and what the codec does under each. A FOURCC found this way is remembered
in `vfw.ini` (`vidc.XXXX=<the DLL>`) once `encode` or `decode` has used it,
so the next run opens the codec at once; an entry the file has for that
FOURCC and another DLL is left as it is, and `VFW_REMEMBER=0` keeps
nothing. `--fourcc XXXX` sets the FOURCC
explicitly.

Names and descriptions a codec writes into `ICINFO` as ANSI, not UTF-16,
are read as such.
`VFW_TRACE=1` logs every driver message and its result.

Codecs are registered for opening by FOURCC (and for codecs that open other
codecs through msvfw32) in `vfw.ini`, in a `[drivers32]` section like
Windows' `system.ini`:

```ini
[drivers32]
vidc.XVID=/opt/codecs/xvidvfw.dll
vidc.CVID=C:\windows\system32\iccvid.dll
```

The file is `$VFW_INI`, else `$VFW_ROOT/vfw.ini` (default
`~/.seance/vfw.ini`). Relative paths are taken from the file's
directory, and Windows paths go through the drive mapping (`C:` is
`$VFW_ROOT/drive_c`, `Z:` is `/`). `list` shows the entries and opens each
one to show its name.

DLLs have a current directory of their own, as a Windows program does:
`C:\` to begin with (`VFW_CWD` sets another, a Windows or Unix directory),
changed by `SetCurrentDirectory` without moving the harness. Relative paths a
DLL uses, and rooted ones without a drive such as the `\Windows\codec.ini`
some codecs write, are taken from it, so a codec's settings, logs and scratch
files land in `drive_c` rather than in `/` or the directory you run from. The
files named on the command line are the harness's, relative to where you are.

Codecs usually import more than kernel32, winmm and msvfw32. The msvcrt
family (msvcrt.dll, msvcr70-140, msvcp*, ucrtbase, api-ms-win-crt-*) is a
real built-in: math, string/memory, stdio, CRT startup and the 64-bit
arithmetic helpers a codec calls whatever CRT it links, with ucrtbase's
`__stdio_common_*` functions behind its `printf` and `scanf` families; a
native DLL of the same name on the search path takes precedence over it.
kernelbase.dll is kernel32's functions and shlwapi's, as on Windows 7.

user32, gdi32, advapi32, version, ole32, oleaut32, shell32, comctl32 and
comdlg32 are built in too, headless:

- **user32:** window classes and windows exist and get the messages
  Windows would send them, each thread has a message queue with timers,
  and LoadString, wsprintf and the `Char*` functions work; nothing is drawn
  and no input arrives. A message box prints to stderr and answers with
  its default button, as if someone pressed Enter. Dialogs are real
  windows built from their templates (`DLGTEMPLATE` or `DLGTEMPLATEEX`,
  from resources or memory), with the standard controls (static, button,
  edit, list box, combo box) keeping their state and sending the
  notifications Windows sends, keyboard navigation through
  `IsDialogMessage`, and `DefDlgProc`. A modeless dialog stays until the
  codec destroys it, so it can be driven by messages; a modal one
  (`DialogBox*`) has no one to answer it, so once its queue is empty
  Cancel is pressed (or the default button, with `VFW_DIALOG=ok`) and it
  says so on stderr. msvfw32's
  compressor dialog, `ICCompressorChoose`, answers as if OK were pressed
  on its initial selection (the compressor chosen last time, else Full
  Frames), or as `$VFW_COMPRESSOR` says: a FOURCC, `uncompressed` or
  `cancel`. DrawDib draws DIBs, compressed or not, onto a memory DC as on
  Windows; drawing to a window's DC is discarded.
- **gdi32:** memory DCs, device-dependent bitmaps and DIB sections, with
  conversion between every DIB format and blits between them (`BitBlt`,
  `StretchBlt`, `StretchDIBits`, `GetDIBits`, ...), palettes, brushes,
  pens and fonts. The display is a 1024x768 32-bit device that discards
  what is drawn on it. Text (`TextOut`, `ExtTextOut`, user32's `DrawText`)
  is drawn into memory DCs with one built-in font, X11's public-domain
  misc-fixed 8x13 scaled to each `LOGFONT` (bold, italic, underline and
  strikeout synthesised), and measured the same way, so the captions and
  banners codecs draw into frames appear.
- **advapi32:** the registry, kept in a `.reg` file (see below), with
  change notification; `Drivers32` there shows the codecs and ACM
  drivers `vfw.ini` registers. Security answers as for an administrator on XP: tokens,
  privileges, SIDs and account names, ACLs and security descriptors, with
  nothing enforced. `CryptGenRandom` gives random numbers.
- **msacm32:** the Audio Compression Manager, after Wine's: the drivers
  `vfw.ini` names (`msacm.imaadpcm=imaadp32.acm`, also shown under
  `Drivers32`), those added with `acmDriverAdd`, and a PCM converter of
  its own (8, 16, 24 and 32 bits, mono and stereo, without resampling);
  their details, metrics and priorities, format and filter tags, formats
  and their enumeration, `acmFormatSuggest`, and streams
  (`acmStreamOpen`, `acmStreamConvert` and the rest). `acmFormatChoose`
  answers as `$VFW_ACM_FORMAT` says, or with the format it starts with, or
  cancels; `acmFilterChoose` answers with the filter it starts with, or
  cancels.
- **version:** `GetFileVersionInfo*` and `VerQueryValue` read a DLL's
  version resource. The built-in DLLs answer with a version block of their
  own, versioned like Windows XP SP3's (5.1.2600.5512), for codecs that
  check a system DLL's version.
- **ole32:** `CoInitialize` and the rest of the apartment calls (counted,
  with no other effect), task memory, GUID strings and ProgIDs, and
  in-process servers: `CoCreateInstance` finds a class registered with
  `CoRegisterClassObject`, or loads the DLL named by the registry's
  `HKEY_CLASSES_ROOT\CLSID\{...}\InprocServer32` and calls its
  `DllGetClassObject`. There are no out-of-process servers or marshalling.
- **oleaut32:** BSTRs, VARIANTs with `VariantChangeType` and the whole
  `Var*From*` family (Windows' rounding and overflow rules, strings read
  and written as in US English), SAFEARRAYs, date conversions and error
  information, with Windows' ordinals, since code built with MSVC imports
  oleaut32 by ordinal. A property frame (`OleCreatePropertyFrame`) is
  closed as if with Cancel and says so on stderr; there are no type
  libraries, OLE pictures or fonts.
- **shell32:** special folders (`SHGetFolderPath` and friends) laid out
  as on Windows XP under drive C:, with the profile named after `$USER`
  (`C:\Documents and Settings\<user>\Application Data`, ...) and each
  created when first asked for; item ID lists for them;
  `CommandLineToArgvW`; `SHFileOperation` (copy, move, rename and delete,
  with wildcards and whole trees, answering every confirmation "Yes to
  all"), `SHCreateDirectoryEx` and `SHGetFileInfo`; shortcuts with their
  extra data blocks; icons from PE resources and .ico files and the
  system image lists; folder items' data objects, context menus, drop
  targets and a list-view shell view; and dropped files (`HDROP`). With
  no desktop, `ShellExecute` has nothing to open anything with,
  and `SHBrowseForFolder` is cancelled; each says so on stderr. Rename
  from a view's context menu edits the item's label in the view's list
  (the new name renames the file), and properties opens a modeless
  property sheet with a General page (name, type, location, size, times,
  read-only) whose OK and Apply rename and set the attribute.

- **comctl32:** `InitCommonControls(Ex)` registers the control classes.
  Nothing is drawn, so a control is its state: every class (trackbars,
  progress bars, up-down controls, status bars, headers, list and tree
  views, toolbars, tooltips, tabs, rebars, hot keys, animations, IP
  addresses, pagers, month calendars, date pickers, ComboBoxEx and
  SysLink) keeps and answers its messages, with a simple geometry model
  and the notifications Windows sends; there are no timers, so tooltips
  show and animations end at once. Window
  subclassing (`SetWindowSubclass`), the DPA and DSA arrays, `Alloc` and
  `Str_SetPtr`, and image lists (kept at 32 bits, drawn through gdi32
  with their masks) work, with Windows' ordinals, since much of comctl32
  is imported by ordinal. List views edit labels in an edit control
  (`LVM_EDITLABEL`, `LVN_BEGINLABELEDIT`/`ENDLABELEDIT`). `PropertySheet`
  builds a real sheet: a dialog with a tab control, OK, Cancel, Apply and
  Help (or a wizard's Back, Next and Finish), whose pages are child
  dialogs told `PSN_SETACTIVE`, `KILLACTIVE`, `APPLY`, `RESET` and the
  rest, driven through the `PSM_*` messages; a modal sheet ends as a
  modal dialog does, with Cancel unless `VFW_DIALOG=ok`. `TaskDialog`
  answers with its default button, as `MessageBox` does.
- **comdlg32:** `GetOpenFileName` and `GetSaveFileName` answer with the
  file `$VFW_OPEN_FILE` or `$VFW_SAVE_FILE` names (a Windows path, or an
  absolute Unix one; relative ones are in the dialog's initial folder),
  checked as the dialog would and with the default extension added;
  unset or `cancel`, they are cancelled. `ChooseColor` and `ChooseFont`
  answer OK with what they start with, there are no printers
  (`PrintDlg` fails with `PDERR_NODEFAULTPRN`), and the find and replace
  dialogs fail. Each says so on stderr.
- **winspool.drv:** there are no printers. `OpenPrinter` fails with
  `ERROR_INVALID_PRINTER_NAME`; `DocumentProperties` and `ClosePrinter` fail
  with `ERROR_INVALID_HANDLE`. This lets codecs that import the spooler for a
  configuration page load and continue to use their non-printing paths.
- **setupapi:** device-information sets are empty: codecs can enumerate for
  capture hardware, find none, and continue with file-based operation.
- **oleacc:** Microsoft Active Accessibility has no visible controls to expose;
  creating or marshalling an `IAccessible` proxy reports `E_NOTIMPL`.
- **avifil32:** the legacy COM-based AVIFile library is present so codecs with
  optional AVI utilities can load. Those utilities report
  `AVIERR_UNSUPPORTED`; seance commands use the native AVI reader instead.

- **d3d9:** there is no adapter. `Direct3DCreate9` returns NULL and
  `Direct3DCreate9Ex` fails with `D3DERR_NOTAVAILABLE`, which video filters
  take as "decode in software".
- **bcrypt:** just the `RNG` provider and `BCryptGenRandom`; other algorithms
  are not found.
- **crypt32:** certificate stores that are always empty.
- **ws2_32, wsock32:** Winsock over the host's sockets: TCP, UDP and raw
  sockets over IPv4 and IPv6, blocking or not, `select`, `WSAPoll` and the
  synchronous `WSASend`/`WSARecv` family, with Windows' option numbers,
  flags and error codes. Names, services and protocols (`getaddrinfo`,
  `GetAddrInfoW`, `getnameinfo`, `gethostbyname` and the rest) go to the
  host's resolver; the machine's own name stands for the host's. There is
  no overlapped I/O or `WSAEventSelect`.
- **ncrypt:** bcrypt's random numbers; there is no key storage provider.
- **crtdll:** the C runtime of Windows NT 3.x and 4.0 (msvidc32.dll and
  mcmjpg32.dll use it): msvcrt's functions, and its data under crtdll's own
  `_dll` names. A real crtdll.dll on the search path wins, as for msvcrt.
- **psapi:** the one process's modules (`EnumProcessModules`,
  `GetModuleBaseName`, `GetModuleFileNameEx`, `GetModuleInformation`) and
  memory (`GetProcessMemoryInfo`, from the host's); kernel32 has them too,
  as `K32EnumProcessModules` and so on.
- **dxva2, d3d11, dxgi:** no adapter, like d3d9, so decoders fall back to
  software.
- **kernel32, newer calls:** slim reader/writer locks, condition variables,
  `InitOnce` and interlocked lists work (built on one process-wide lock, so
  they are correct but not fast). Thread-pool timers, waits and work items
  run on a thread each.
- **Memory:** `malloc`, `operator new` and `HeapAlloc` return zeroed memory by
  default, as a fresh Windows heap usually does, since code that was only ever
  run there can depend on it. (This also makes a codec's output repeatable.)
  `VFW_ZERO_MEMORY=0` turns it off, to find reads of uninitialised memory
  (`HEAP_ZERO_MEMORY` is still honoured).
- **CryptoAPI:** the random numbers work; hashes and keys can't be created.

A function a built-in DLL doesn't implement still lets a codec load:
`info` shows which of its imports those are, and calling one stops the
harness with a message naming it.

#### Codec dependency DLLs

Not every DLL imported by a codec is part of Windows. Codec distributions
often contain private companion DLLs, and seance does not reimplement those.
For example, an error such as

```
MultiCodec.dll: SImageLib.dll: not found (searched the importer's directory, $VFW_PATH and the current directory)
```

means that `MultiCodec.dll` has a normal PE import for `SImageLib.dll`, but no
file by that name was found. Obtain the **32-bit** companion DLL from the same
codec installation or distribution, then either place it beside
`MultiCodec.dll` or add its directory to the colon-separated `VFW_PATH`:

```sh
VFW_PATH=/path/to/codec-dependencies build/seance probe /path/to/MultiCodec.dll
```

Use the companion from the exact product and version that supplied the codec.
Do not substitute a same-named file from a generic DLL-download site: private
DLL names do not identify a stable public ABI, so a different build may have
incompatible exports or behaviour. If the original installer is unavailable,
record the codec's version information and checksum before looking for an
archived copy.

Name matching is case-insensitive, as it is on Windows. The codec's own
directory is searched first, followed by each directory in `VFW_PATH`, then
the current directory. A missing private library is therefore a packaging or
search-path issue, not a Win32 API stub that should be added to seance. By
contrast, if the missing name is a Windows system DLL, it may indicate that
seance needs another built-in DLL; `info` can be used to inspect the import
without loading the codec.

Some dependencies fall between those two cases: they are vendor runtimes,
not Windows API DLLs and not private parts of the codec. `MFC42.DLL`, for
example, is the 32-bit Microsoft Foundation Classes runtime used by programs
built with older Visual C++ toolsets. It should not be reimplemented as a
seance built-in. Supply the matching retail runtime DLL from a licensed
Visual C++ redistributable, the codec's original installer, or a 32-bit
Windows installation, and put it beside the codec or on `VFW_PATH`. Do not
use `mfc42d.dll`, which is the non-redistributable debug build. A current
Visual C++ redistributable does not replace this versioned legacy runtime.

### The registry

Codecs that keep their settings in the registry get one that persists
between runs, in `$VFW_REGISTRY`, else `$VFW_ROOT/registry.reg` (default
`~/.seance/registry.reg`). It is saved after every change, in the
format regedit exports, so it can be read, edited or seeded by hand, and a
`.reg` file exported from Windows (UTF-16 or REGEDIT4) can be dropped in:

```
Windows Registry Editor Version 5.00

[HKEY_CURRENT_USER\Software\SomeCodec]
"Quality"=dword:0000004b
"Mode"="fast"
```

`HKEY_CLASSES_ROOT` is `HKEY_LOCAL_MACHINE\Software\Classes`. Setting
`VFW_REGISTRY=` (empty) keeps the registry in memory only, starting empty
each run.

### DirectShow filters and DMOs: `register` and `unregister`

```sh
build/seance register --dry-run filter.ax  # what it would register
build/seance probe filter.ax               # filters, roles, pins and types
build/seance probe filter.ax clip.avi      # dynamically accepted outputs
build/seance register filter.ax
build/seance list                          # ... then DirectShow filters
build/seance unregister filter.ax
```

A DirectShow filter server (usually an `.ax` file, which `info` calls a COM
server) registers its filters itself, from its `DllRegisterServer`, with
quartz's filter mappers. `register` runs it, as `regsvr32` would, into the
registry above; `unregister` runs `DllUnregisterServer`. Both print the
filters registered: CLSID, name, whether it looks like a video decoder or
encoder (from its pins' media types), merit, category and pins. With
`--dry-run` it runs in a copy of the registry that is thrown away
afterwards, so nothing changes.

`probe` also discovers filters in a server without registering it and prints
the same CLSID, role, merit, pin and media-type metadata. Servers containing
several classes can be narrowed with `--clsid {GUID}`. With an AVI argument,
`probe` also builds the minimal graph and reports the standard output formats
to which each decoder actually connects.

`list` shows the video decoders and encoders registered, from the
filter categories and the older `HKCR\Filter` keys, with the DLL that
serves each; `--all` shows every filter.

DirectX Media Objects (DMOs) are found the same way. A DMO's DLL registers
it from its `DllRegisterServer`, through the built-in msdmo.dll's
`DMORegister` or by writing `HKCR\DirectShow\MediaObjects` itself, and
`register`, `unregister` and `probe` show each DMO's CLSID, name, role,
category and registered input and output types, and `probe` the interfaces
a DMO decoder or encoder has and, given an AVI, the output formats a decoder
takes for it. `list` adds the DMO decoders and encoders registered
(`--all`: every DMO). `decode` and `encode` drive DMOs as they drive filters
(below); audio is still to come, see
[docs/DMO_AUDIO_PLAN.md](docs/DMO_AUDIO_PLAN.md). A `.reg` file exported from
Windows with filters in it can be dropped in as the registry; the
filters' DLLs are then found through the drive mapping.

### Decoding and encoding: `decode` and `encode`

```sh
build/seance decode codec.dll clip.avi -o clip.y4m
build/seance decode filter.ax clip.avi -o clip.y4m --clsid '{GUID}'
build/seance decode dmo.dll clip.avi -o clip.y4m
build/seance decode auto clip.avi -o 'frame%05d.bmp' --start 250 --frames 10
build/seance decode XVID clip.avi -o clip.yuv --output-format YV12
build/seance decode LAVVideo.ax hevc10.avi -o hevc10.y4m --native
build/seance decode drvc.dll clip.rm -o clip.y4m
build/seance decode cook.dll clip.rm -o clip.wav

build/seance encode codec.dll in.y4m -o out.avi --keyint 30 --quality 8000
build/seance encode filter.ax in.y4m -o out.avi --clsid '{GUID}'
build/seance encode TST0 'shot%04d.bmp' -o out.avi --rate 30000/1001
build/seance encode codec.dll in.yuv -o out.avi --input-format I420 --size 720x576
ffmpeg -i any.mkv -f yuv4mpegpipe - | build/seance encode codec.dll - -o out.avi
```

A RealMedia file goes to one of RealPlayer's codecs: its first video
stream to a RealVideo decoder, its first audio stream to a RealAudio one
(or the stream `--stream` names), with `-o`, `--format`, `--frames` and
`--keep-going`.

`decode` runs an AVI's video stream through a codec's decompressor
(`ICM_DECOMPRESS_BEGIN`, then `ICDecompress` per frame) and writes the
frames with the same writers as `convert`. The codec is a DLL, a FOURCC
from `vfw.ini`, or `auto` for whichever registered codec accepts the
stream (`ICLocate`). A DLL is opened as the stream's handler unless
`--fourcc` says otherwise. The output format is `--output-format` if
given; otherwise YUV for Y4M and YUV output (I420, YV12, then YUY2 or
UYVY) and BGR24 for BMP and BGR, if the codec offers them, then what the
codec suggests, then the first standard format it accepts. YUV output is
checked against the same first frame decoded to BGR24: a codec that writes
it upside down (vp4vfw.dll) is decoded to BGR24 instead, or, with
`--output-format`, its pictures are turned over. `--start` begins decoding at the keyframe
before that frame, feeding the frames in between with
`ICDECOMPRESS_PREROLL`; frames that aren't keyframes get
`ICDECOMPRESS_NOTKEYFRAME`. A frame the codec rejects stops the decode,
or with `--keep-going` repeats the previous picture. `--size WxH` tells
the decoder the picture the stream really holds where its header says
otherwise: ADV601.dll codes a 240-line picture as a 243-line NTSC field
(and 480 lines as 486) but labels it 240, so
`decode wavelet.dll adv601.avi --size 320x243 -o decoded.y4m` reads it, as does
ADV601.dll itself. `.raw` output keeps
the codec's output exactly, in whatever format it is. A DirectShow `.ax`
server is loaded without registration, its decoder is connected between the
built-in source and sink pins, and compressed AVI chunks are delivered as
timestamped media samples. `--clsid` selects a class when necessary.
A stream's format is offered to the filter as `VideoInfo`, then
`VideoInfo2`, then, for MPEG-1 and MPEG-2 video, as the `MPEG1Video` or
`MPEG2_VIDEO` subtype that decoders register for; the first the filter accepts
is used. A sample that carries a new media type is followed when only the pixel
format changes. For `--start`, the DirectShow graph is flushed and given a new
segment before frames are preroll-fed from the preceding keyframe; frames
before the start (by time stamp) or past `--frames` are dropped even if the
filter doesn't flag them as preroll. A filter whose output type is
interlaced (`VIDEOINFOHEADER2`) says how each frame is: a Y4M file takes
the first frame's field order (`It`, `Ib`, or `Ip` for progressive). A
filter that makes several frames of each, such as LAV Video's deinterlacer
giving a frame per field, is followed by its first frame's length: the Y4M
rate is multiplied, and `--frames` counts the stream's frames.

`--native` keeps the decoder's own format, as `convert --native` does: a
10-bit, 4:2:2 or 4:4:4 stream comes out as `C420p10`, `C422p10`,
`C444p10` and so on, rather than 8-bit 4:2:0. The format is the one the
decoder prefers: a VfW codec's suggestion, or a filter's first type. A
filter that reconnects once it has seen the stream, as LAV Video does
(it connects as NV12, then calls the sink's `ReceiveConnection` with
P010 for a 10-bit stream), is let change to any format the output
converts, as a video renderer would; without `--native`, only to the
same format (LAV Video does this to pad v210's rows), so the format
asked for stays. `--output-format` takes the deeper formats too (NV12,
YV16, YV24, P010, P016, P210, P216, AYUV, Y410, Y416, v210, v410); with
`--native` the file then has that format's sampling. A filter type wider
than its picture, the picture in `rcTarget`, is cropped to it, for
formats stored in whole rows. Frames a filter sends that the output can't
take, or a filter that sends none at all, now fail the decode rather than
ending it quietly. Output and EOS may arrive
from a filter worker thread; EOS waits are bounded by `VFW_TIMEOUT` (five
seconds by default).

`encode` compresses video into an AVI through the msvfw32 sequence API
(`ICSeqCompressFrameStart`, `ICSeqCompressFrame`, `ICSeqCompressFrameEnd`),
which the harness also exports to codecs. It reads:
- Y4M, 4:2:0 (any chroma siting) or mono, from a file or `-` for stdin.
- An uncompressed AVI stream; RLE and palette-changing streams are turned
  into BGR24.
- A BMP file, or numbered files (`shot%04d.bmp`, from 0 or 1).
- Raw frames with `--input-format` (I420, YV12, YUY2, UYVY, BGR32, BGR24,
  RGB565, RGB555) and `--size`; raw RGB is top-down with unpadded rows,
  as FFmpeg's `rawvideo` and our `.bgr` output are.

Many codecs only take sizes that are multiples of 8 or 16, which 640x360
isn't. When a codec takes no format at the input's size, `encode` says
which nearby size it does take, and `--pad <n>` (repeating the last row
and column) or `--crop <n>` (dropping the bottom and right edges) makes
the picture a multiple of n wide and high (2, 4, ... 256). For a codec
that only takes certain sizes (ADV601 at 640x480, say) it names one, and
`--scale <WxH>` resizes the picture to it: each pixel is a weighted
average of the input around it, linear when enlarging and over the whole
area it covers when shrinking (up to 30 times smaller).

Frames go to the codec as they are if it takes them
(`ICM_COMPRESS_QUERY`); otherwise they are converted to the first standard
format it takes, or to `--codec-input`. Top-down RGB (raw frames, FFmpeg's
`rawvideo` AVIs) is first turned over into bottom-up RGB of its depth, as
Windows hosts give codecs: some say they take top-down and then write its
negative height into the format they make, which nothing decodes. A codec that takes an input when
asked but won't begin with it (`ICM_COMPRESS_BEGIN`) is given another it
takes, RGB first; one that begins with none at the picture's size is said
to, with the `--pad` or `--crop` that helps. PAL8, the last tried, gets each
pixel's nearest colour of a 6x6x6 cube (and 40 greys) if the codec takes
that palette, else of the grey ramp, by brightness. `--keyint` (default: the codec's
`ICM_GETDEFAULTKEYFRAMERATE`), `--quality` (0 to 10000) and `--bitrate`
(kbit/s, for codecs that can aim for one) set the sequence, and
`ICM_COMPRESS_FRAMES_INFO` tells the codec about them and the frame rate.
The keyframe flags in the AVI index are the codec's, except that the
first frame is always one (some codecs flag none). `--state` sets a
codec state saved earlier with `--save-state` (`ICM_SETSTATE` /
`ICM_GETSTATE`), and `--odml` writes OpenDML indexes even for small
files; files over 1 GB always get them. `--realtime` gives a VfW codec
its frames no faster than the frame rate (a frame interval and 2 ms
apart), for codecs whose rate control times frames against the clock:
Intel's H.261 refuses a delta frame that comes early.

For a DirectShow `.ax` server, `encode` selects its video encoder (or the
class named by `--clsid`), negotiates the source or a converted standard raw
format on the input pin, and writes each compressed output sample to AVI. Its
sync-point flag becomes the AVI keyframe flag. Quality, keyframe interval and
bitrate use `IAMVideoCompression` and `ICodecAPI`, whichever the filter has
(an option neither takes is an error); `--state` and `--save-state` use
`IPersistStream`.

A DMO is driven the same way, without a graph. The DLL's video decoder (or
encoder) DMO is created from its `DllGetClassObject`, its input type set
(each form tried, as for a filter) and then its output type, each first with
`DMO_SET_TYPEF_TEST_ONLY`. Each AVI chunk goes in with `ProcessInput` as a
buffer marked as a sync point and stamped with its time. Everything the DMO
has comes out with `ProcessOutput`, asked again while it says
`DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE`. A DMO that answers
`DMO_E_NOTACCEPTING` is drained first, and at the end `Discontinuity` lets
out what it still holds. DMOs know no preroll and needn't stamp their output,
so the harness gives each output the preroll flag and, if unstamped, the times
of the input it came from. A change in `GetOutputCurrentType` is handled like
a filter's new media type. For `--start`, the DMO is flushed. An encoder with
`IWMCodecPrivateData` has its codec data appended to the stream header.
Encoder options and state go through `ICodecAPI`/`IAMVideoCompression` and
`IPersistStream`, as for filters. `decode auto` also tries the DMOs
registered as video decoders, after the filters.

Both commands print the frame count, the formats on each side and the time
spent in the codec per frame. With `testcodec.dll`, encoding a clip and
decoding it again gives the input back byte for byte, which the unit tests
and `validate_media` check for Y4M, BMP, raw and AVI input.

#### Audio

```sh
build/seance decode decoder.ax music.avi -o music.wav
build/seance decode decoder.ax music.avi -o part.pcm --start 1:00 --duration 5s
build/seance decode auto clip.avi -o clip.wav --sample-format f32
build/seance encode encoder.ax music.wav -o music.avi --bitrate 192
build/seance encode encoder.ax clip.avi -o sound.wav --audio
build/seance decode wmadmod.dll music.avi -o music.wav --clsid '{GUID}'
build/seance decode decoder.ax music.avi -o music.wav --subtype alac
build/seance encode imaadp32.acm music.wav -o music.avi
build/seance encode codecs.acm music.wav -o music.avi --format-tag 0x55
```

`decode` and `encode` work on audio when the input is a WAV file (or raw
PCM, for `encode`), an AVI without video, the output is `.wav` or `.pcm`,
or `--audio` (the first audio stream) or a `--stream` that is audio is
given. The codec is a DirectShow filter server or a DMO server: its audio
decoder (or encoder), judged from a filter's pins (compressed audio in,
PCM or float out, or the reverse) or category
(`CLSID_AudioCompressorCategory`), or a DMO's category
(`DMOCATEGORY_AUDIO_DECODER`/`_ENCODER`) or types; `list` and `probe`
name these roles. Or it is an ACM driver (a DLL exporting `DriverProc`
that answers as one): a decoder of a format tag it suggests PCM for, or an
encoder of one it suggests from PCM. An encoder of several tags is chosen
from with `--format-tag`.

A decoder is offered the stream's format as `FORMAT_WaveFormatEx` and PCM
at the stream's channels and rate: 16-bit, then 24- and 32-bit, float and
8-bit, each as a `WAVEFORMATEX` and a `WAVEFORMATEXTENSIBLE` (extensible
first above two channels), or only `--sample-format` when given (converted
to it, if the decoder takes none of that kind). Each AVI chunk, or each
block of a WAV, goes in as a sample stamped with its time. Outputs may
come in pieces of any size and the last only at the end of the stream. A
decoder that changes to other PCM of the same channels and rate mid-stream
is followed, converting back; a change of rate or channels stops with a
message, since the file can't follow it. `--start` and `--duration` take
sample counts or times and cut to the sample.

A format no wave format tag stands for (ALAC, TrueHD, MLP: decoders know
them by a subtype of their own) is named with `--subtype`, a FOURCC
(`alac`, `'MLP '`) or a `{GUID}`: the stream's format is then offered
under that subtype and no other. `probe` takes it too, for the outputs a
decoder accepts for the file.

An encoder is given the PCM as it is, else the same samples in the other
form (plain `WAVEFORMATEX` or extensible), else the first other sample
format it takes, and an output type of only `MEDIATYPE_Audio` and its format
tag's subtype, which it completes: a filter as `IPin::Connect` lets it, a
DMO with the first of its `GetOutputType` types that fits (`probe
encoder.ax in.wav` shows what it makes). An AVI stream takes its timing from the encoder's first packet
(variable rate, a packet a chunk, as MP3 in AVI is), or counts blocks when
packets aren't timed; a WAV gets the packets back to back and a `fact`
chunk. `--bitrate` and `--quality` reach the encoder through `ICodecAPI`
(`CODECAPI_AVEncCommonMeanBitRate` and `_Quality`), and `--state`/
`--save-state` through `IPersistStream`. `decode auto` looks for a
registered audio decoder of the stream's format tag: a filter, by merit,
else a DMO, else an ACM driver `vfw.ini` names
(`msacm.<name>=/path/driver.acm`).

An ACM driver is driven through msacm32 as an application would drive it:
a stream from the input's format to the output's (the encoder's suggested
with `acmFormatSuggest`, or with `--bitrate` the one of its formats for the
input's rate and channels with the nearest data rate), converted a whole
block at a time with what is left given again, and flushed at the end. Its
blocks have no times, so an encoder's AVI stream counts blocks of a
constant size (`dwSampleSize`), as ACM-made AVIs do; a decoder's PCM is
timed by the samples it makes. ACM drivers keep their settings in the
registry, so `--quality`, `--state` and `--save-state` are refused. An
encoder's last part block is padded with silence to a whole one, since
drivers convert only whole blocks; small blocks (G.711's are a sample) go
into the AVI a kilobyte at a time.

`testfilter.ax` and `testdmo.dll` each have an audio pair for this: a
lossless codec, `TSTA` (tag 0x7354), whose decoder can give its PCM in
pieces, hold it back to the end of the stream, switch to float, or claim
another sample rate (and the DMOs refuse every other input when asked). A
WAV encoded and decoded through either comes back byte for byte in each of
those modes, and the filter and the DMO make the same file and decode each
other's. `testacm.acm` is the same codec as an ACM driver, with modes of
its own (stream sizes too small to trust, its own header preparation,
non-realtime streams only, pointers below 2 GB, only whole packets, no
encoding, a crash or a hang); its packets are the filter's, and each
decodes the other's AVI. `test_msacm32` also sends it, the PCM converter
and the backend thousands of fuzzed formats.

### Real codecs: the samples run

```sh
tests/samples.sh build/seance ~/codecs   # or -DVFW_SAMPLES_DIR=~/codecs
```

`tests/samples.sh` runs `info` and `probe` over every DLL in a directory
you supply. For each it reports how many of its imports the harness
doesn't implement yet, how many DLLs it needs from disk, and whether it
opens and under which FOURCC, or for a DirectShow or DMO server, its
filters and DMOs and what they are (video or audio decoders and encoders),
or for an ACM driver, its name and what it does with each format tag.
It asserts nothing about any particular codec; it fails only when the
harness can't parse a file, or crashes or hangs on one.

```sh
build/seance sweep ~/codecs --markdown report.md --tsv today.tsv
build/seance sweep ~/codecs --compare yesterday.tsv   # exit 1 if worse
```

`sweep` goes further: it probes each codec in the directories (or files)
given, encodes a test clip with it and decodes the result back, each
step in a process of its own, so a codec that crashes or hangs takes
only that step with it. The clip is a 320x240 test pattern (`--size`,
`--frames`) drawn in RGB, so RGB codecs can hold its colours too, or a
video given with `-i`. It reports for each DLL what it is (VfW, DirectShow,
DMO or ACM, and its FOURCC or roles), how far it got (`round-trip`,
`encodes`, `decodes` for a decoder a sample checks out, `decoder` for one
nothing here verifies, `fails`,
`not-codec`, `crash` or `hang`), the PSNR of the round trip against what
the codec was given, its bit rate, and the message it stopped with:
- A codec that names a size it takes (`add --pad 16`, `add --scale
  640x480`) is tried again at that size, and the PSNR is measured at it.
- An ACM driver is given 16-bit PCM, in each layout from 8 kHz mono to
  48 kHz stereo until it takes one, for each format tag it encodes to
  until one works.
- A DLL of several video encoders is tried with each (`--clsid`) until one
  works. A DirectShow or DMO encoder that takes nothing at the clip's size
  is tried at 352x288, 640x480, 720x480, 720x576, 1280x720 and 1920x1080.
- An encoder whose DLL can't decode its own output is decoded by
  whatever codec here does (`decode auto`).
- A decoder that pads its output (352x288 for 320x240) is measured on the
  top-left of it. A round trip below 10 dB is decoded again to BGR24,
  as a decoder's own choice of output can be the broken one. If that
  doesn't help, the codec "encodes" but doesn't round-trip.
- A VfW codec that decompresses its own FOURCC but compresses to
  nothing, takes no input to compress, or fails `ICM_COMPRESS_BEGIN` with
  `ICERR_ERROR` or `ICERR_INTERNAL` (a licence-locked compressor) is a
  `decoder`.
- A decoder is then given streams of what it takes, and what it makes is
  measured against what they should decode to: those `--samples <dir>`
  lists, and what the sweep's own encoders made (each FOURCC or format
  tag's first round trip of 30 dB or more, against that encoder's own
  decode). Up to four are tried: its VfW handler's, the types its pins or
  DMO register or the tags its ACM driver decodes, then for a VfW codec
  the FOURCCs its DLL holds. One within 25 dB PSNR (video) or 15 dB SNR
  (audio, at the lag that fits best) makes it `decodes`; otherwise the
  note says what each gave.

`tests/gen_samples.sh <dir>` makes those samples with the system's
ffmpeg, about 60 of them in ten seconds: short AVIs under the FOURCCs
decoders register (MJPG, HFYU, XVID, DIVX, DX50, DIV3, MP42, MP43, WMV1,
WMV2, H263, H264, dvsd, cvid, CRAM, ASV1, CFHD, YUY2, ...) with ffmpeg's
decode of each as a Y4M, and WAVs under the format tags (mu-law, A-law,
MS and IMA ADPCM, GSM 6.10, G.726, G.723.1, G.722, MP2, MP3, AC-3, WMA
1 and 2, FLAC, float) with ffmpeg's decode as 16-bit PCM, listed in
`<dir>/index.tsv` (name, `video` or `audio`, FOURCC or `0x` tag, file,
reference). An encoder that ffmpeg lacks is left out; without ffmpeg it
exits 77. The samples aren't committed: make them when they're wanted.

```sh
tests/gen_samples.sh /tmp/samples
build/seance sweep ~/codecs --samples /tmp/samples --tsv today.tsv
```

`--markdown` writes the results as a table and `--tsv` as tab-separated
values; `--compare` with an earlier sweep's TSV lists what changed, and
the sweep exits 1 if any codec got worse (a worse result, or 0.5 dB less).
Each step gets `VFW_TIMEOUT` (`--timeout`, 30 seconds), and the rest of
the environment (`VFW_ROOT`, the registry) as it is. `--keep <dir>` keeps
the files made.

The codecs run from a copy of their directories (subdirectories are
linked, not copied), as some write files beside themselves or even delete
them. A codec's note says what it wrote, changed or deleted there, and
the copy is put back as it was before the next codec runs, and a FOURCC
found in a copy isn't remembered in `vfw.ini`. `--in-place` runs them where
they are instead.

```sh
tests/audio_codecs.sh build/seance LAVAudio.ax /tmp/work
```

`tests/audio_codecs.sh` runs an audio decoder you supply (a filter, DMO
server or ACM driver) over streams FFmpeg makes in AVI files (MP3, MP2,
AC-3, E-AC-3, AAC, FLAC, Vorbis, Opus, WMA, ADPCM, A-law, mu-law; stereo
and 5.1; GSM, mono), and reports for each how close it comes
to FFmpeg's own decoding (the signal-to-distortion ratio) and whether the
lengths agree. It fails when the harness crashes or hangs, or a stream
decodes below 40 dB.

### Robustness

- **Memory below 2 GB.** Windows gives programs that aren't large-address
  aware the low 2 GB, and codec code may treat pointers as signed. At
  startup the harness reserves the free address space from 2 GB up, and
  runs each command on a thread with a low stack, so every heap block,
  frame buffer, stack, TEB and DLL image a codec sees is below 2 GB.
  `VFW_LOW_MEMORY=0` turns this off; sanitizer builds leave it off.
- **Crashes.** A fault in DLL code is reported with the signal, the
  faulting `module+offset`, the address touched, and the call in progress,
  and the process then dies of the signal:

  ```
  seance: crash: SIGSEGV at testcodec.dll+0x178e, accessing (nil)
  seance:   in DriverProc(DRV_USER+0x64) of testcodec.dll
  ```

  One crash is survived: in `ICM_COMPRESS_END` or `ICM_DECOMPRESS_END`,
  once every frame is done. It is reported the same way, then `encode` or
  `decode` finishes its file with a warning and sends the codec nothing
  more.
- **Buffer overruns.** Each buffer a codec compresses or decompresses into
  has its own pages, with an inaccessible page after the last one (the
  rest of that page, and at least 32 bytes, is slack, as heap blocks have
  on Windows). A codec
  that writes past it faults there, and the crash report says which
  buffer and how far past its end, instead of the heap being found
  corrupt later.
- **Input padding.** Compressed input (decode's frames, and the samples
  given to DirectShow filters, DMOs and ACM drivers) is followed by 64
  zeroed bytes, as FFmpeg does, for codecs whose bit readers read ahead.
- **Hangs.** With `VFW_TIMEOUT=<seconds>`, a single call into a DLL that
  takes longer is reported the same way, and the harness exits with 124.
- **Exit status.** After a crash report, or an unimplemented function's,
  the harness exits with 128 + the signal (139 for SIGSEGV, 134 for a
  trap), the status a shell gives a process the signal killed, but no core
  is dumped (`VFW_CORE=1` dies by the signal instead). A crash while a DLL
  is unloaded (`DLL_PROCESS_DETACH`) is reported and survived.
- **Console output.** What a DLL writes to its standard output goes to
  stderr, so it can't mix with the harness's own output on stdout.
- **Code in data.** Windows ran programs without DEP (data execution
  prevention) unless they opted in, and some codecs build or unpack code in
  heap memory or on the stack and run it there (`pvwv220.dll` has its own PE
  loader for the DLLs it carries). As in Wine, when that faults, the page is
  made executable and the code continues; `VFW_TRACE=1` logs each page.
- **The date.** Some DLLs behave differently depending on the date (time
  limited evaluation builds stop working after a date). `VFW_DATE` sets the
  date DLLs see through `GetSystemTime`, `GetLocalTime`,
  `GetSystemTimeAsFileTime` and the CRT's `time`; tick counts, the
  performance counter and file times stay the host's.

### Environment variables

| Variable | Effect |
|---|---|
| `VFW_PATH` | `:`-separated directories to search for DLLs, after the importing DLL's own directory |
| `VFW_FORCE_RELOC=1` | Load every image away from its preferred base, to exercise relocations |
| `VFW_ROOT` | The harness's Windows world: `drive_c`, `vfw.ini` and `registry.reg` (default `~/.seance`) |
| `VFW_INI` | The codec registry file (default `$VFW_ROOT/vfw.ini`) |
| `VFW_REMEMBER=0` | Don't add a FOURCC found in a codec DLL to `vfw.ini` |
| `VFW_REGISTRY` | The Windows registry file (default `$VFW_ROOT/registry.reg`); empty keeps it in memory only |
| `VFW_TRACE=1` | Log calls into the built-in DLLs and every driver message to stderr |
| `VFW_TIMEOUT=<s>` | Report and stop (exit 124) when one call into a DLL takes longer |
| `VFW_CORE=1` | End a crash or an unimplemented-function trap by its signal (dumping core where enabled) rather than with exit status 128 + the signal |
| `VFW_CWD` | The current directory DLLs start in, a Windows (`C:\work`) or Unix directory (default `C:\`) |
| `VFW_DATE` | The date and time (UTC) DLLs see at startup, `YYYY-MM-DD` or `YYYY-MM-DDTHH:MM[:SS]`; the clock runs on from there (default: the host's) |
| `VFW_COMPRESSOR` | What `ICCompressorChoose` answers: a FOURCC (`TST0`), `uncompressed` or `cancel` |
| `VFW_DIALOG` | `ok` makes modal dialogs and property sheets end with their default button (OK) instead of Cancel |
| `VFW_ACM_FORMAT` | What `acmFormatChoose` answers: a format tag and, optionally, rate, channels and bits (`1,22050,1,8`), or `cancel` |
| `VFW_OPEN_FILE`, `VFW_SAVE_FILE` | What `GetOpenFileName` and `GetSaveFileName` answer: a file, or `cancel` (the default) |
| `VFW_CPU=no<ext>,...` | Hide CPU extensions (`mmx`, `sse`, `sse2`, `sse3`, `ssse3`, `sse4.1`, `sse4.2`, `avx`, `avx2`, each with those after it, and `3dnow`) from `IsProcessorFeaturePresent` and, where the CPU and kernel can fault on it, `CPUID` |
| `VFW_ZERO_MEMORY=0` | Don't zero memory from `malloc`, `operator new` and `HeapAlloc` (zeroed by default) |
| `VFW_LOW_MEMORY=0` | Don't keep DLL-visible memory below 2 GB |
| `VFW_ENV_<NAME>=<value>` | Put `NAME=value` in the Windows environment codecs see |
| `VFW_SEANCE64`, `VFW_SEANCE32` | The binary that runs a codec of the other architecture (default: `seance64`, or `seance`, beside this one) |
| `VFW_EMULATOR64`, `VFW_EMULATOR32` | What runs that binary, on a host that can't (`qemu-x86_64`, `qemu-i386`) |

## Layout

| Path | Contents |
|---|---|
| `include/win32/` | Win32 types, PE image structures, GDI, window-manager and registry definitions, driver and ICM definitions, laid out to match 32-bit Windows |
| `src/loader/` | PE parsing, mapping and relocation (`pe.c`); the module table and dependency loading (`modules.c`) |
| `src/runtime/` | TEB and `%fs`, implicit TLS, the built-in DLL registry, trap thunks for unimplemented imports, the 2 GB limit (`lowmem.c`), crash and hang reports (`crash.c`) |
| `src/win32/` | Built-in kernel32 (`k32_*.c`) and kernelbase, ntdll, the msvcrt family (`crt_*.c`), user32 (`user32.c`, `u32_*.c`), gdi32 (`gdi32.c`, `gdi_bitmap.c`, `gdi_text.c`), advapi32 (`advapi32.c`, `adv_security.c`) and its registry (`reg.c`), version, ole32, oleaut32 (`oleaut32.c`, `oleaut_conv.c`, `oleaut_array.c`, `errinfo.c`), shell32 (`shell32.c`, `shell_*.c`), comctl32 (`comctl32.c`, `comctl_dpa.c`, `comctl_imagelist.c`, `comctl_sheet.c`), comdlg32, winmm, msvfw32 and quartz (`quartz.c`) |
| `src/dshow/` | DirectShow: finding and registering filters (`discover.c`) |
| `src/vfw/` | Installable drivers (`driver.c`), the codec registry (`registry.c`), the ICM API (`icm.c`), sequence compression (`seq.c`) |
| `src/avi/` | AVI reader (AVI 1.0 and OpenDML) and writer |
| `src/in/` | Frame sources for `encode`: Y4M, uncompressed AVI, BMP files, raw frames |
| `src/out/` | DIB to and from BGR24 / I420; Y4M, BMP and raw writers |
| `src/common/` | Error reporting, file, UTF-16 and FOURCC helpers |
| `src/` | CLI entry point and commands (`main.c`, `cmd_*.c`, shared helpers in `cmd_util.c`) |
| `tests/unit/` | Unit tests (`test_*.c`, each a standalone program) |
| `tests/fixtures/` | Sources of the test DLLs, including `testcodec.c`, a lossless VfW codec (`TST0`), and `testfilter.c`, a DirectShow filter server |
| `tests/abi/` | ABI cross-check against the mingw-w64 headers |
| `tests/validate_media.sh` | Cross-check of the AVI and image code against FFmpeg |
| `tests/smoke.sh` | A quick run of every CLI command |
| `tests/samples.sh` | `info` and `probe` over a directory of codec DLLs (`seance sweep` also encodes and decodes) |
| `tests/gen_samples.sh` | short AVI and WAV streams per FOURCC and format tag, with ffmpeg's decode of each, for `seance sweep --samples` |
| `cmake/` | The mingw-w64 toolchain file for the fixtures, and build helpers |
| `docs/` | Implementation plan |

## License

GPL v2; see [LICENSE](LICENSE).
