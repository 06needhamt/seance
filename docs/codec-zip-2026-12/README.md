<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Codec zip, December 2026: sweep data

Results of `seance sweep` and `seance info` over the 1,762 DLLs of the
December 2026 codec archive, at commit `ae7b439` (before the fixes in
[`../CODEC_ZIP_2026_12_REPORT.md`](../CODEC_ZIP_2026_12_REPORT.md)).

| File | Contents |
|---|---|
| `codecs.csv` | One row per codec (498): kind, codec name, FourCC/format tags, whether seance loads, encodes and decodes it, round-trip PSNR, why it fails, FFmpeg 9.1 support, archive DLLs it depends on. |
| `support_dlls.csv` | One row per other DLL (1,264): purpose, group, whether it loads, which codecs import it or name it. |
| `sweep.tsv` | The raw `seance sweep --tsv` output. |
| `sweep_after_fixes.tsv` | The same sweep after S1–S14 and the truncated-relocation check (`--compare sweep.tsv` gives the changes). |
| `data.json`, `summary.json` | The same data for `index.html`. |
| `index.html` | A sortable, filterable view of both lists. It loads `data.json`, so serve the directory (`python3 -m http.server`) rather than opening the file directly. |

FFmpeg support is taken from the n9.1 sources: `riff.c`, `isom_tags.c` and
`rm.c` for tags, `allcodecs.c` for decoders. "Partial" means FFmpeg decodes
some of the codec's formats. FourCCs marked as inferred come from the product
name or file name, not from the DLL itself (it didn't load, or didn't say).
