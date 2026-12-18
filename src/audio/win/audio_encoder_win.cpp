#include "audio/audio_codec.h"

#include <windows.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <msacm.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace hoverdict::detail {

namespace {

// Dynamically loads msacm32.dll so Windows Server Core / stripped SKUs never fail static DLL import,
// while standard Windows 10/11 desktops compress 16 kHz mono voice via built-in Fraunhofer MP3 ACM
// (~24-32 kbps = ~3-4 KB/sec, ~10x smaller than raw WAV, accepted natively by Gemini, OpenAI & OpenRouter!).
struct AcmApi {
    HMODULE mod = nullptr;
    decltype(&acmFormatSuggest) pFormatSuggest = nullptr;
    decltype(&acmStreamOpen) pStreamOpen = nullptr;
    decltype(&acmStreamSize) pStreamSize = nullptr;
    decltype(&acmStreamPrepareHeader) pPrepare = nullptr;
    decltype(&acmStreamConvert) pConvert = nullptr;
    decltype(&acmStreamUnprepareHeader) pUnprepare = nullptr;
    decltype(&acmStreamClose) pClose = nullptr;
    bool ok = false;

    AcmApi() {
        mod = LoadLibraryW(L"msacm32.dll");
        if (!mod) return;
        pFormatSuggest = reinterpret_cast<decltype(&acmFormatSuggest)>(GetProcAddress(mod, "acmFormatSuggest"));
        pStreamOpen    = reinterpret_cast<decltype(&acmStreamOpen)>(GetProcAddress(mod, "acmStreamOpen"));
        pStreamSize    = reinterpret_cast<decltype(&acmStreamSize)>(GetProcAddress(mod, "acmStreamSize"));
        pPrepare       = reinterpret_cast<decltype(&acmStreamPrepareHeader)>(GetProcAddress(mod, "acmStreamPrepareHeader"));
        pConvert       = reinterpret_cast<decltype(&acmStreamConvert)>(GetProcAddress(mod, "acmStreamConvert"));
        pUnprepare     = reinterpret_cast<decltype(&acmStreamUnprepareHeader)>(GetProcAddress(mod, "acmStreamUnprepareHeader"));
        pClose         = reinterpret_cast<decltype(&acmStreamClose)>(GetProcAddress(mod, "acmStreamClose"));
        ok = pFormatSuggest && pStreamOpen && pStreamSize && pPrepare && pConvert && pUnprepare && pClose;
    }
};

const AcmApi& getAcmApi() {
    static const AcmApi sApi;
    return sApi;
}

} // namespace

bool tryEncodeNativeCompressedAudio(const int16_t* samples,
                                    size_t sampleCount,
                                    uint32_t sampleRate,
                                    bool /*allowAac*/,
                                    EncodedAudioChunk& out) {
    const AcmApi& acm = getAcmApi();
    if (!acm.ok || !samples || sampleCount < 320) return false;

    WAVEFORMATEX srcWfx{};
    srcWfx.wFormatTag = WAVE_FORMAT_PCM;
    srcWfx.nChannels = 1;
    srcWfx.nSamplesPerSec = sampleRate;
    srcWfx.wBitsPerSample = 16;
    srcWfx.nBlockAlign = 2;
    srcWfx.nAvgBytesPerSec = sampleRate * 2u;

    MPEGLAYER3WAVEFORMAT mp3Wfx{};
    mp3Wfx.wfx.wFormatTag = WAVE_FORMAT_MPEGLAYER3;
    mp3Wfx.wfx.nChannels = 1;
    mp3Wfx.wfx.nSamplesPerSec = sampleRate;
    mp3Wfx.wfx.wBitsPerSample = 0;
    mp3Wfx.wfx.nBlockAlign = 1;
    mp3Wfx.wfx.nAvgBytesPerSec = 3000; // 24 kbps mono voice target
    mp3Wfx.wfx.cbSize = MPEGLAYER3_WFX_EXTRA_BYTES;
    mp3Wfx.wID = MPEGLAYER3_ID_MPEG;
    mp3Wfx.fdwFlags = MPEGLAYER3_FLAG_PADDING_OFF;
    // MPEG-1 (>= 32 kHz) uses 144 * bitrate / sampleRate; MPEG-2/2.5 (< 32 kHz) uses 72 * bitrate / sampleRate
    const uint32_t frameCoeff = (sampleRate >= 32000u) ? 144u : 72u;
    mp3Wfx.nBlockSize = static_cast<WORD>((frameCoeff * 24000u) / std::max<uint32_t>(8000u, sampleRate));
    mp3Wfx.nFramesPerBlock = 1;
    mp3Wfx.nCodecDelay = 1393;

    HACMSTREAM has = nullptr;
    MMRESULT mr = acm.pStreamOpen(&has, nullptr, &srcWfx, &mp3Wfx.wfx, nullptr, 0, 0, ACM_STREAMOPENF_NONREALTIME);
    if (mr != MMSYSERR_NOERROR || !has) {
        // Ask ACM driver to suggest its closest supported mono MP3 bitrate for `sampleRate`
        MPEGLAYER3WAVEFORMAT suggested{};
        suggested.wfx.wFormatTag = WAVE_FORMAT_MPEGLAYER3;
        suggested.wfx.nChannels = 1;
        suggested.wfx.nSamplesPerSec = sampleRate;
        suggested.wfx.cbSize = MPEGLAYER3_WFX_EXTRA_BYTES;
        if (acm.pFormatSuggest(nullptr, &srcWfx, &suggested.wfx, sizeof(suggested),
                               ACM_FORMATSUGGESTF_WFORMATTAG | ACM_FORMATSUGGESTF_NCHANNELS | ACM_FORMATSUGGESTF_NSAMPLESPERSEC) != MMSYSERR_NOERROR) {
            return false;
        }
        mr = acm.pStreamOpen(&has, nullptr, &srcWfx, &suggested.wfx, nullptr, 0, 0, ACM_STREAMOPENF_NONREALTIME);
        if (mr != MMSYSERR_NOERROR || !has) return false;
    }

    // Pad with 1152 zero samples (~72ms) at tail so MP3 encoder flushes final MDCT frame cleanly
    std::vector<int16_t> padded(sampleCount + 1152u, 0);
    std::memcpy(padded.data(), samples, sampleCount * sizeof(int16_t));
    const DWORD srcBytes = static_cast<DWORD>(padded.size() * sizeof(int16_t));

    DWORD maxDstBytes = 0;
    if (acm.pStreamSize(has, srcBytes, &maxDstBytes, ACM_STREAMSIZEF_SOURCE) != MMSYSERR_NOERROR || maxDstBytes == 0) {
        maxDstBytes = std::max<DWORD>(4096u, srcBytes / 2u);
    }

    std::vector<uint8_t> dstBuf(maxDstBytes + 1024u);
    ACMSTREAMHEADER hdr{};
    hdr.cbStruct = sizeof(hdr);
    hdr.pbSrc = reinterpret_cast<LPBYTE>(padded.data());
    hdr.cbSrcLength = srcBytes;
    hdr.pbDst = dstBuf.data();
    hdr.cbDstLength = static_cast<DWORD>(dstBuf.size());

    bool ok = false;
    if (acm.pPrepare(has, &hdr, 0) == MMSYSERR_NOERROR) {
        if (acm.pConvert(has, &hdr, ACM_STREAMCONVERTF_START | ACM_STREAMCONVERTF_END) == MMSYSERR_NOERROR &&
            hdr.cbDstLengthUsed >= 32) {
            dstBuf.resize(hdr.cbDstLengthUsed);
            ok = true;
        }
        acm.pUnprepare(has, &hdr, 0);
    }
    acm.pClose(has, 0);

    if (!ok) return false;
    out.bytes = std::move(dstBuf);
    out.mimeType = "audio/mp3";
    out.formatTag = "mp3";
    out.fileExt = "mp3";
    return true;
}

} // namespace hoverdict::detail
