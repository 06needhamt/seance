<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Codec zip, December 2026: sweep results and fix plan

A new archive of 1,762 Windows DLLs (`codecs/`, 232 MB; a superset of the
1,668-file November zip) was run through `seance` at commit `ae7b439`
(i386 and x86-64 builds). This report says what loads, encodes and
decodes, why the rest doesn't, and what seance itself should change. The
per-file list (codec, FourCC, seance result and FFmpeg 9.1 support for every
codec, and purpose and dependants for every other DLL) is published as an
artifact alongside this report and is not repeated here.

**Status:** plan only. Nothing below is implemented in this commit. "Verified"
means the change was tried in a scratch build and made the named DLLs get
further. It does not mean the change is committed.

## How it was tested

- `seance info` on every file: whether it parses, plus its version strings,
  imports, exports and unimplemented imports.
- `seance sweep <dir> --samples <gen_samples dir> --tsv --keep --timeout 30`
  with a clean `HOME`/`VFW_ROOT`, as in November. The samples are the 67 streams
  from `tests/gen_samples.sh` (system FFmpeg 6.1).
- Each failure was triaged from the sweep's note. New failures were rerun with
  `VFW_TRACE=1`, and under gdb for crashes in seance's own code. Failures
  November had already explained are cited, not re-investigated.
- Dependencies come from static and delay imports matched against the
  archive's file names, plus DLL names found as strings in each binary
  (possible `LoadLibrary`).
- FFmpeg support is checked against the **9.1** release tag (the newest at
  the time): FourCC and wave-format tags from `libavformat/riff.c`,
  `isom_tags.c` and `rm.c`, codec names from `libavcodec/codec_desc.c`, and
  decoders and encoders from `libavcodec/allcodecs.c`. Hardware and
  external-library wrappers are not counted as native support.

## Summary

| | Count |
|---|---|
| Files | 1,762 (13 sets of byte-identical files) |
| Codecs (VfW 256, DirectShow 141, DMO 32, Real 15, ACM 5, 16-bit 7, didn't load 42) | 498 |
| Round trip works | 149 |
| Decoder checked against a sample | 26 |
| Decoder loads, no sample to check it | 167 |
| Encodes; nothing here decodes its output | 31 |
| Fails | 115 |
| Crashes | 10 |
| Non-codec DLLs (support libraries, filters, installers, runtimes) | 1,264, of which 1,064 load |

November's counts were 130 / 28 / 162 / 30. No November TSV was kept, so
the two zips can't be compared row by row; only the totals can. One codec
looked like a regression: `vp31vfw.dll`. Its October note gave a 45.7 dB round
trip, but the October 31 build (`93cfec5`) fails on it in the same way as
today's, so it isn't one (see S8). Keep this sweep's TSV for `--compare` next
time.

Why the 125 failing or crashing codecs fail:

| Cause | Codecs |
|---|---|
| Licence, trial or vendor lock (TSCC/TSC2, CineForm HD encode, CoreAVC, VSS H.264, LEAD, On2 VP5, DivX 5.11, Morgan) | 29 |
| Companion DLL not in the archive (Canopus `PAVEDIUS.DLL`, Matrox `MFC80.DLL`, Hikvision, VSS) | 29 |
| Refuses the synthetic formats it is offered and needs a real sample | 16 |
| **seance gap (S1–S5)** | 8 |
| **sweep/probe gap (S6, S7)** | 10 |
| Open investigation (S8, S9, others) | 6 |
| 16-bit (Windows 3.x NE or thunked) | 7 |
| Codec's own behaviour or crash (real-time-only H.261/H.263, Broadway hardware, NULL objects) | 11 |
| Xiph encoders whose output is Ogg-only | 4 |
| Needs vendor setup (Avid resolution key, ffdshow, Matrox DigiVCap) | 3 |

113 codecs that work in seance handle formats that **FFmpeg 9.1 cannot
decode**, for example ADV1, AMV2, ASLC, FRWD/FRWT, LSVX, MVLZ, MWV1, NUB1,
PSIV, PVW2, SIF1, SMSV, SP4X–SP6X, VSSV, WINX, WTVC, XFR1, ZDSV and several
GeoVision and Hikvision formats.

## What seance needs (by priority)

### S1. Missing Win32/CRT functions that are actually called

- `user32!BringWindowToTop` is called by `m3jpeg32.dll`, `m3jp2k32.dll` and
  `M3JP2K322.dll` (Morgan M-JPEG / JPEG 2000) from their trial window. Return
  `IsWindow(hwnd)`, as `SetForegroundWindow` does (`src/win32/u32_window.c`).
  *Verified:* they get past the crash to their own "trial period has expired"
  dialog and then refuse to compress or decompress. That is a licence lock,
  not seance's.
- `MSVCR90!_mbsnbcpy_s` and `wcsncpy_s` are called by MFC 9's DllMain
  (`mfc90.dll`, `mfc90u.dll`, `mfcm90.dll`, `mfcm90u.dll`). Add them to
  `crt_mbcs.c` and `crt_wide.c` beside the other `_s` functions.
- `gdi32!SetMetaFileBitsEx` is called by `ltann12n.dll` (LEAD annotations).
  Return an empty metafile handle (`src/win32/gdi32.c`).
- `shlwapi` ordinal 437 (`IsOS`) is called by `portabledeviceapi.dll`.
  Return FALSE for each OS feature.
- Tests: extend `tests/unit/test_user32.c`, `test_crt*.c` and `test_gdi32.c`
  with the documented return values.

### S2. Packers that resolve imports by name from their entry section (verified)

`cinevfw.dll` (CineForm VfW), `cfencode.ax` and `cfhdenc2.ax` are protected
by Armadillo. Armadillo binds every import with `GetProcAddress` from
`.text2`, the section that holds the entry point. That section is read-execute
only, not RWX, so `in_unpacker()` (`src/win32/k32_module.c`) doesn't treat
the caller as an unpacker. It returns NULL for the first missing name
(`CreateRemoteThread`, then `OpenFileMappingW`, `_lopen`, …), and the packer
shows "Cannot find import" and fails DllMain.

- Treat the caller as an unpacker when it is in the entry point's section and
  that section is RWX **or is not the image's first executable section**. A
  normal CRT startup in `.text` keeps getting NULL for optional APIs.
- Then implement what is actually called: `SetProcessWorkingSetSize` (TRUE),
  `CreateMailslotA` (`INVALID_HANDLE_VALUE`, `ERROR_CALL_NOT_IMPLEMENTED`)
  and `GetMailslotInfo` (FALSE). Also add `OpenFileMappingW` (the wide form of
  the existing A function), `CreateRemoteThread` (NULL,
  `ERROR_ACCESS_DENIED`) and `OpenFile` (`HFILE_ERROR`), which code probes for
  anyway.
- *Verified* in a scratch build: `cinevfw.dll` opens as `CFHD`, encodes
  (10 frames, all key) and decodes its own output at **47.2 dB**. FFmpeg's
  `cfhd` decoder reads that stream at only 18.7 dB, so for this old CineForm
  variant seance is the better decoder. `cfencode.ax` and `cfhdenc2.ax` then
  stop on `inetmib1.dll`, `snmpapi.dll` and `u3dapi10.dll` (their licence
  check), which they don't get.
- Test: a fixture DLL whose entry point sits in a second, non-writable code
  section and binds a missing import through `GetProcAddress`.

### S3. winmm mixer API and `QueueUserAPC` (verified)

`bass.dll` (and `basswma.dll`, which needs it) quits with "Unable to load
function" when `GetProcAddress(winmm, "mixerClose")` and then
`kernel32!QueueUserAPC` come back NULL.

- Add `mixerGetNumDevs` (0) and `mixerOpen`, `Close`, `GetDevCaps{A,W}`,
  `GetLineInfo{A,W}`, `GetLineControls{A,W}`, `GetControlDetails{A,W}`,
  `SetControlDetails`, `GetID` and `Message` (all `MMSYSERR_NODRIVER` or
  `MMSYSERR_BADDEVICEID`) to `src/win32/winmm.c`.
- Add `QueueUserAPC` (0, `ERROR_NOT_SUPPORTED`) to `k32_thread.c`. A real
  APC queue would need alertable waits.
- *Verified:* bass loads (it is a library, not a codec).

### S4. PE loader: a last section cut short at end of file (verified)

`binkw32.dll` (Bink) and `Rvc32.dll` (an "rvc" codec library, imported by
`OLCMOVIE.DLL`) are rejected with "section '.reloc' raw data runs past the end
of the file". Both are short by trailing padding, so the file ends inside
`.reloc`'s `SizeOfRawData`. Windows maps what the file holds and zero-fills the
rest.

- In `src/loader/pe.c`, when `PointerToRawData` lies inside the file, clamp
  the section's raw size to the file's end. Keep the error only when the
  section starts past the end.
- If a data directory that is needed (imports, or relocations when the image
  is relocated) runs past the clamped data, stop reading at the end. Zeroed
  relocation blocks end the walk on their own.
- *Verified:* both load. Test: `tests/unit/test_pe.c` with an image truncated
  inside its last section.

### S5. Stub system DLLs that codecs import

`G2M.dll` (GoToMeeting, FourCCs G2M2–G2M4, which FFmpeg decodes) statically
imports `Secur32.dll` (`GetUserNameExW`), `WTSAPI32.dll` and `USERENV.dll`,
none of which seance provides. Its vendor `AgentWrapper.dll` is only a delay
import, so these stubs should be enough to load it.

- Add built-in `secur32` (`GetUserNameExA/W` from the fake user name,
  `ERROR_NONE_MAPPED` otherwise), `wtsapi32` (`WTSQuerySessionInformation`
  failing, `WTSRegisterSessionNotification` TRUE) and `userenv`
  (`GetUserProfileDirectory` → the fake profile).
- Then decode a G2M sample from samples.ffmpeg.org.
- Lower priority (no codec in this zip needs them): `mswsock` (18 DLLs: APR,
  SVN and the Hikvision network SDK), `avicap32` (7 player components),
  `winhttp`, `mpr`, `lz32`, `imm32` and `uxtheme`. Add one when a codec needs
  it.

### S6. sweep: decode-only VfW codecs are reported as "fails"

`sweep_video()` (`src/cmd_sweep.c`, near the "AJPG.DLL" comment) calls a
codec a decoder only when its compressor gives no output format. A codec that
refuses every input, or whose compressor is licence-locked at
`ICM_COMPRESS_BEGIN`, but decompresses its own FOURCC stays "fails" and is
never given a sample.

- Affected: `zmbv.dll`, `vmnc.dll`, `NUVISION.AX`, `gjpg.dll`, `tr2032.dll`,
  `siaviref.dll`, `ubvmp4d.dll`, `mncmpeg4.dll`, `NUVYUV.DLL`,
  `tsccvid.dll`, `cinevfw3.dll` and `cinevf2w.dll`.
- When `r->decodes_own` is set and the encode failed by refusing the input
  (`refused_input()`), or with `ICERR_INTERNAL`/`ICERR_ERROR` at
  `ICM_COMPRESS_BEGIN`, set `ST_DECODER` with the encode message in the note,
  so the sample stage runs.
- Add ZMBV to `tests/gen_samples.sh` (FFmpeg has a `zmbv` encoder; use pal8).
- Checked by hand: `zmbv.dll` decodes FFmpeg's 8-bit ZMBV at 45.4 dB. Its
  15- and 32-bit streams come out black with `ICERR_OK`, and BGR24 is its only
  output; that is probably this v0.1 build's limit.

### S7. probe: a codec that answers `ICM_GETINFO` with nothing

`SCCodec.dll` (Luminositi) returns 0 from `ICM_GETINFO`, yet compresses
BGR32 and RGB555 to I420 in `probe`. `cmd_probe.c` exits 1 whenever GETINFO
got nothing, so the sweep calls it a failure. Exit 0 with a warning when a
compress or decompress query succeeded, and let the sweep go on to encode.

### S8. VP3 (`vp31vfw.dll`, `vp31vfw.exe.dll`): its own decoder corrupts inter frames (investigate)

- The encoder works: FFmpeg decodes its output at 30.8 dB.
- The codec's own decoder gives the keyframe at 31 dB, then 16–19 dB inter
  frames with spreading block errors, at every size and in every RGB and YUY2
  output.
- YV12 output overruns a heap block (`free(): invalid next size`), and I420
  is refused.
- The October 31 build behaves the same, so this is not a regression. The
  October 45.7 dB note was probably measured differently.
- Suspects, in order:
  1. A CPU-feature code path. Add a `VFW_CPU` override to mask
     MMX/SSE/SSE2 in `IsProcessorFeaturePresent` and CPUID reporting, and
     retry.
  2. The decoder relying on something AVIFile/MCIAVI does: the same
     `lpOutput` every frame, which seance already does, or
     `ICM_DECOMPRESSEX` with source/destination rectangles.
  3. The codec itself.
- Use the H10 overrun guard to size the YV12 overrun.

### S9. WMA encoder DMOs refuse every PCM type (investigate)

`wmadmoe.dll` (WMA 9) and `wmspdmoe.dll` (WMA 9 Speech) answer
`DMO_E_TYPE_NOT_ACCEPTED` to every `SetInputType` the sweep tries. These DMOs
are normally configured through `IPropertyStore` or `IWMCodecPrivateData`
(bit rate, VBR, channels) before types are set, or need the output type set
first.

- In `src/dmo/`: try the output-type-first order, and pass the input type
  with `FORMAT_WaveFormatEx` exactly as `IWMCodecInfo::GetCodecFormat` gives
  it.
- Add `encode --property` so a DMO encoder's properties can be set before
  its types.

### S10. A fault inside seance during `DLL_PROCESS_DETACH` after a failed attach

`_adC59C.dll` (an InstallShield helper) fails DllMain. seance then faults in
its own code (reading `0x7ecf0088`) while sending it `DLL_PROCESS_DETACH`,
catches the fault and carries on. Reproduce under gdb, find the built-in that
dereferences freed module memory, and add a fixture DLL that fails attach and
touches a built-in in detach.

### S11. Cygwin (`ntdll!NtCreateEvent`) — low priority

`cygwin1.dll` 1.7.7 calls `NtCreateEvent` in DllMain, so it and the 59
`cyg*.dll` and `tcl84.dll` that need it don't load. None is a codec. Mapping
`NtCreateEvent`/`NtSetEvent`/`NtOpenEvent` onto the existing event objects is
cheap. Cygwin's next needs (shared sections, `NtQueryInformationProcess`,
fork machinery) probably are not, so stop at the next blocker unless a codec
needs Cygwin.

### S12. `rpcrt4!NdrDllRegisterProxy` — low priority

Ten COM proxy/stub DLLs (`*ps.dll`, `laprxy.dll`, `wmdmps.dll`, …) crash in
`DllRegisterServer`. Implement it by walking the `ProxyFileInfo` list and
writing `Interface\{iid}\ProxyStubClsid32` into the fake registry.

### S13. Optional: pace encoders that rate-control in real time

Intel `h261_32.ax` and `h263_32.ax` refuse a delta frame that arrives sooner
than the frame interval (November notes). Add `encode --realtime` to sleep to
the stream's frame interval between `ICM_COMPRESS` calls, or a virtual
`timeGetTime` that advances one frame interval per call.

### S14. sweep hardening: codecs write into their own directory

While the sweep ran:
- `Namespc2.dll`'s `DllRegisterServer` wrote `Desktop.txt`;
- `capavi32.dll` wrote `capdisk.ini`;
- `scmctrl.dll` deleted itself, from the codec directory.

Windows would allow the same, so this is not a bug. A sweep should still work
on a copy: copy each DLL into a per-run temporary directory, or `--keep` it,
and say which files a codec created or removed.

## Not seance's to fix

- **Licence, trial or vendor lock:** TechSmith TSCC/TSC2, CineForm HD encode
  (`cinevfw3`, `cinevf2w`), CoreAVC (Licenturion), VSS H.264 (trial
  expired), LEAD (`LEnc*`, `LCodcScr2*`), On2 VP5, DivX 5.11, Insignis,
  DVFilm RAYL, `fjht264` and Morgan (after S1).
- **Companions missing from the archive:**
  - Canopus `PAVEDIUS.DLL` and `PAVAPI.DLL` (CLLC, CUVC, CDV5/CDVC/CDVH and
    `csDShowcodc`);
  - Matrox `MFC80.DLL` and `mvCommonMechanisms.dll` (the 14 `mvcVfw*`);
  - Hikvision `H264VDEC.dll` and `G722ADEC.dll`;
  - VSS `vssh264enc.dll` and `vsswltconf.dll`;
  - `ATL90.DLL` (G.729 DMO), `SHSMP.dll`, `DataBroker.dll` and `ENC263.dll`;
  - a `3ivxVfWCodec.dll` that exports `SetFourCC` (for `DivXVfWCodec` and
    `SamsungVfWCodec`).
- **Corrupt or not a PE:** `vp5ra.dll`, `vp5rfile.dll` and `vp5rv.dll` have
  one byte missing before the PE header. `msvss.dll` is not a PE, and
  `IGDI.dll` and `Setup.dll` are empty.
- **16-bit:** 31 Windows 3.x DLLs, including codecs `420CODEC` (CYUV),
  `Movwpy2` (WPY2), `almsvc` (MSVC), `ativcr1` (VCR1), `ir21_r` (RT21) and
  `mvicodec` (MVI1/2), plus thunked `Mvicod32` and Bt848 tools.
- **Codec crashes and bugs:** `MPEG4V.DLL` (`EnterCriticalSection` on a NULL
  object's field in `ICM_COMPRESS_BEGIN`), `vfwbw.dll` (divide by zero),
  `BHA_XVDVEnc.dll`, `diavc.ax`, `scmpack.dll` and `3ivxDSVideoEncoder.ax`
  (all as in November).

## Reproducing

```sh
cmake --preset default && cmake --build --preset default
tests/gen_samples.sh /tmp/samples
HOME=/tmp/sweephome VFW_ROOT=/tmp/sweephome/.seance \
  build/seance sweep /path/to/codecs --samples /tmp/samples \
  --tsv sweep.tsv --markdown sweep.md --keep keep --timeout 30
```

Sweep a copy of the codec directory (S14).
