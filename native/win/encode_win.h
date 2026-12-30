// How the recorder and the trimmer ask Media Foundation for H.264.
#pragma once
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

// A fixed bitrate smudges text that scrolls fast, so the encoder is asked for a constant quality of
// 0 to 100. Measured with NVIDIA's encoder and Windows' own; see PLAN.md. NVIDIA's makes files four
// times as large at exactly 70, and no better.
#define KLIQ_WIN_QUALITY 80u

// Says what goes into a video stream. An encoder that knows no constant quality uses the bitrate.
static inline HRESULT kliq_win_video_input(IMFSinkWriter *writer, DWORD stream, IMFMediaType *in) {
    static const GUID CONTROL = { 0x1c0608e9, 0x370c, 0x4710, { 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23 } };  // CODECAPI_AVEncCommonRateControlMode
    static const GUID QUALITY = { 0xfcbf57a3, 0x7ea5, 0x4b0c, { 0x96, 0x44, 0x69, 0xb4, 0x0c, 0x39, 0xc3, 0x91 } };  // CODECAPI_AVEncCommonQuality
    IMFAttributes *a = NULL;
    HRESULT hr = MFCreateAttributes(&a, 2);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &CONTROL, 3);  // eAVEncCommonRateControlMode_Quality
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &QUALITY, KLIQ_WIN_QUALITY);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(writer, stream, in, a);
    if (a) IMFAttributes_Release(a);
    return SUCCEEDED(hr) ? hr : IMFSinkWriter_SetInputMediaType(writer, stream, in, NULL);
}
