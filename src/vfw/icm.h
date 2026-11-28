/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The msvfw32 ICM API: opening codecs and talking to them. The ic_*
 * functions with Win32 names in comments are what msvfw32.dll exports
 * (see src/win32/msvfw32.c); the rest is a typed C interface for the CLI,
 * mirroring the vfw.h macros (ICDecompressQuery and so on).
 */
#ifndef VFW_VFW_ICM_H
#define VFW_VFW_ICM_H

#include <stddef.h>

#include "runtime/builtin.h"
#include "win32.h"

#define ICTYPE_VIDEO_UPPER mmioFOURCC('V', 'I', 'D', 'C')

/* ICOpen: the codec registered for type.handler; 0 if none opens. */
HIC STUB_WINAPI ic_open(DWORD type, DWORD handler, UINT mode);
/* ICOpenFunction */
HIC STUB_WINAPI ic_open_function(DWORD type, DWORD handler, UINT mode,
				 FARPROC proc);
/* ICClose */
LRESULT STUB_WINAPI ic_close(HIC hic);
/* ICSendMessage: ICERR_BADHANDLE for a bad handle. */
LRESULT STUB_WINAPI ic_send(HIC hic, UINT msg, DWORD_PTR l1, DWORD_PTR l2);
/*
 * Gives a compressor a status callback (ICM_SET_STATUS_PROC) that answers
 * every ICSTATUS_* with 0, "carry on": some call the one they keep without
 * checking it was set (ADV601.dll, on its first frame).
 */
void ic_set_status_proc(HIC hic);
/*
 * ICSetState, checked: the bytes of state the codec took, or 0 (or an
 * ICERR_*) if it refused them. ICM_SETSTATE should answer with the bytes
 * used, 0 meaning none, but some codecs answer ICERR_OK (also 0) on success;
 * a 0 counts as taken when ICM_GETSTATE (answering with the size or
 * ICERR_OK) then gives back the same bytes.
 */
LRESULT ic_set_state(HIC hic, const void *state, size_t size);
/* ICGetInfo: bytes written, or 0. Fills szDriver if the codec doesn't. */
LRESULT STUB_WINAPI ic_get_info(HIC hic, ICINFO *info, DWORD cb);
/* ICInfo: handler is an index (< 256) or a FOURCC. */
BOOL STUB_WINAPI ic_info(DWORD type, DWORD handler, ICINFO *info);
/* ICLocate */
HIC STUB_WINAPI ic_locate(DWORD type, DWORD handler, BITMAPINFOHEADER *in,
			  BITMAPINFOHEADER *out, WORD flags);
/* ICGetDisplayFormat */
HIC STUB_WINAPI ic_get_display_format(HIC hic, BITMAPINFOHEADER *in,
				      BITMAPINFOHEADER *out, int depth,
				      int dx, int dy);
/* ICInstall / ICRemove (for this process only) */
BOOL STUB_WINAPI ic_install(DWORD type, DWORD handler, LPARAM param,
			    char *desc, UINT flags);
BOOL STUB_WINAPI ic_remove(DWORD type, DWORD handler, UINT flags);
/* ICCompress (cdecl) */
DWORD STUB_CDECL ic_compress(HIC hic, DWORD flags, BITMAPINFOHEADER *out_fmt,
			     void *out, BITMAPINFOHEADER *in_fmt, void *in,
			     DWORD *ckid, DWORD *out_flags, LONG frame,
			     DWORD frame_size, DWORD quality,
			     BITMAPINFOHEADER *prev_fmt, void *prev);
/* ICDecompress (cdecl) */
DWORD STUB_CDECL ic_decompress(HIC hic, DWORD flags,
			       BITMAPINFOHEADER *in_fmt, void *in,
			       BITMAPINFOHEADER *out_fmt, void *out);

/*
 * Opens the codec in a DLL directly (not through the registry), sending
 * type.handler in its ICOPEN. 0 with vfw_error() if it doesn't open.
 */
HIC ic_open_dll(const char *path, DWORD type, DWORD handler, UINT mode);

/* The DLL path or name behind a HIC ("" for a function). */
const char *ic_driver_name(HIC hic);

/*
 * "; it looked for ..., which isn't here" for the DLLs and registry keys
 * the codec looked for and didn't find when it opened, or "": for a
 * failure further on.
 */
const char *ic_open_note(HIC hic);

/* Whether hic is an open codec. */
int ic_valid(HIC hic);

/* A name for an ICERR_* value ("ICERR_BADFORMAT"). */
const char *icerr_name(LRESULT err, char buf[24]);

/* The size of a format: header plus palette or masks. */
size_t vfw_format_size(const BITMAPINFOHEADER *bih);

/* A BITMAPINFOHEADER with room for a palette or masks. */
struct vfw_format {
	BITMAPINFOHEADER bih;
	RGBQUAD colors[256];
};

/*
 * The i-th of the standard uncompressed formats tried when negotiating
 * (I420, YV12, YUY2, UYVY, BGR32, BGR24, RGB565, RGB555, PAL8), at w x h.
 * Returns its name, or NULL past the end.
 */
const char *vfw_std_format(unsigned i, LONG w, LONG h, struct vfw_format *f);

/*
 * The same, then the formats a decoder may also give and the output
 * converts (NV12, YV16, YV24, P010, P016, P210, P216, AYUV, Y410, Y416,
 * v210, v410): what decode tries and --output-format names.
 */
const char *vfw_out_format(unsigned i, LONG w, LONG h, struct vfw_format *f);

/*
 * Picks a decompressed format for input `in`: the codec's own suggestion
 * if it accepts it, else the first standard format it accepts. Returns a
 * malloc()ed format, or NULL with *err set to an ICERR_* value.
 */
BITMAPINFOHEADER *ic_negotiate_output(HIC hic, const BITMAPINFOHEADER *in,
				      LRESULT *err);

/*
 * ICM_COMPRESS_END or ICM_DECOMPRESS_END (msg) once every frame is done. A
 * codec that crashes there (WavCWAIP.dll divides by a count its I420 path
 * never adds to) has done its work: the crash is reported, then a warning,
 * and the codec is left alone (ic_close sends it nothing more). ICERR_OK
 * then, else the codec's answer.
 */
LRESULT ic_end(HIC hic, UINT msg);

/*
 * ICM_DECOMPRESS_BEGIN from in to out, asking the codec for the format it
 * would choose first (ICM_DECOMPRESS_GET_FORMAT), as players do whatever
 * output they then pick: some codecs set themselves up only then
 * (wv32vfw.dll otherwise "decodes" every frame to nothing).
 */
LRESULT ic_decompress_begin(HIC hic, const BITMAPINFOHEADER *in,
			    const BITMAPINFOHEADER *out);

/*
 * ICM_DECOMPRESS_GET_FORMAT and ICM_COMPRESS_GET_FORMAT: the size query,
 * then the format, malloc()ed; NULL with *err set on failure.
 */
BITMAPINFOHEADER *ic_decompress_get_format(HIC hic, const BITMAPINFOHEADER *in,
					   LRESULT *err);
/*
 * The same for either message, also giving the format's size in bytes (the
 * codec's answer to the size query, or more if the header needs it).
 */
BITMAPINFOHEADER *ic_get_format(HIC hic, UINT msg, const BITMAPINFOHEADER *in,
				 size_t *size, LRESULT *err);
BITMAPINFOHEADER *ic_compress_get_format(HIC hic, const BITMAPINFOHEADER *in,
					 LRESULT *err);

/*
 * ICImageCompress and ICImageDecompress (src/vfw/image.c): a packed DIB in
 * a GMEM_MOVEABLE block, or NULL with vfw_error().
 */
HANDLE STUB_WINAPI ic_image_compress(HIC hic, UINT flags, BITMAPINFO *in,
				     void *bits, BITMAPINFO *out_fmt,
				     LONG quality, LONG *size);
HANDLE STUB_WINAPI ic_image_decompress(HIC hic, UINT flags, BITMAPINFO *in,
				       void *bits, BITMAPINFO *out_fmt);

/*
 * Sequence compression through a COMPVARS (src/vfw/seq.c). The caller
 * fills cbSize, hic, lKey (keyframe interval, 0 for only the first),
 * lDataRate (KB/s, 0 for none) and lQ (0..10000 or ICQUALITY_DEFAULT),
 * and optionally lpState / cbState with ICMF_COMPVARS_VALID.
 */
/* ICSeqCompressFrameStart */
BOOL STUB_WINAPI ic_seq_start(COMPVARS *pc, BITMAPINFO *in);
/* ICSeqCompressFrame: the compressed frame (valid until the next call). */
LPVOID STUB_WINAPI ic_seq_frame(COMPVARS *pc, UINT flags, LPVOID bits,
				BOOL *key, LONG *size);
/* ICSeqCompressFrameEnd */
void STUB_WINAPI ic_seq_end(COMPVARS *pc);
/* ICCompressorFree */
void STUB_WINAPI ic_compressor_free(COMPVARS *pc);
/*
 * ICCompressorChoose, answering as the dialog would on OK
 * (src/vfw/choose.c); $VFW_COMPRESSOR picks the answer.
 */
BOOL STUB_WINAPI ic_compressor_choose(HWND hwnd, UINT flags, LPVOID in,
				      LPVOID data, COMPVARS *pc, LPSTR title);

/*
 * ic_seq_start with the stream's frame rate and length, which go to the
 * codec in ICM_COMPRESS_FRAMES_INFO (frames may be 0 if not known).
 * FALSE with vfw_error() on failure.
 */
BOOL ic_seq_start_ex(COMPVARS *pc, const BITMAPINFO *in, DWORD rate,
		     DWORD scale, LONG frames);

/* The size in bytes of pc->lpbiOut, for writing it to a file. */
size_t ic_seq_format_size(const COMPVARS *pc);

#endif /* VFW_VFW_ICM_H */
