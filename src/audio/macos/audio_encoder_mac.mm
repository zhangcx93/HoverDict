#include "audio/audio_codec.h"

#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace hoverdict::detail {

namespace {

void appendAdtsHeader(std::vector<uint8_t>& dst, size_t aacFrameLen, uint32_t sampleRate) {
    // MPEG-4 Audio frequency index for ADTS header (16000 Hz -> index 8; 24000 -> 6; 44100 -> 4; 48000 -> 3)
    uint8_t freqIdx = 8;
    if (sampleRate == 48000) freqIdx = 3;
    else if (sampleRate == 44100) freqIdx = 4;
    else if (sampleRate == 32000) freqIdx = 5;
    else if (sampleRate == 24000) freqIdx = 6;
    else if (sampleRate == 22050) freqIdx = 7;
    else if (sampleRate == 16000) freqIdx = 8;
    else if (sampleRate == 12000) freqIdx = 9;
    else if (sampleRate == 8000)  freqIdx = 11;

    const size_t fullLen = aacFrameLen + 7u;
    const uint8_t profile = 1; // AAC-LC (Audio Object Type 2 minus 1)
    const uint8_t chanCfg = 1; // Mono

    uint8_t h[7];
    h[0] = 0xFF;
    h[1] = 0xF1; // MPEG-4, Layer 0, no CRC
    h[2] = static_cast<uint8_t>(((profile & 0x3u) << 6) | ((freqIdx & 0xFu) << 2) | ((chanCfg >> 2) & 0x1u));
    h[3] = static_cast<uint8_t>(((chanCfg & 0x3u) << 6) | ((fullLen >> 11) & 0x3u));
    h[4] = static_cast<uint8_t>((fullLen >> 3) & 0xFFu);
    h[5] = static_cast<uint8_t>(((fullLen & 0x7u) << 5) | 0x1Fu);
    h[6] = 0xFC;
    dst.insert(dst.end(), h, h + 7);
}

struct PcmFeedCtx {
    const int16_t* data = nullptr;
    size_t totalSamples = 0;
    size_t offset = 0;
    std::vector<int16_t> scratch;
};

OSStatus aacInputDataProc(AudioConverterRef /*conv*/,
                          UInt32* ioNumberDataPackets,
                          AudioBufferList* ioData,
                          AudioStreamPacketDescription** /*outDesc*/,
                          void* inUserData) {
    auto* ctx = static_cast<PcmFeedCtx*>(inUserData);
    if (!ctx || ctx->offset >= ctx->totalSamples) {
        *ioNumberDataPackets = 0;
        ioData->mBuffers[0].mData = nullptr;
        ioData->mBuffers[0].mDataByteSize = 0;
        return noErr;
    }
    const size_t avail = ctx->totalSamples - ctx->offset;
    const size_t n = std::min<size_t>(avail, *ioNumberDataPackets);
    ctx->scratch.assign(ctx->data + ctx->offset, ctx->data + ctx->offset + n);
    ctx->offset += n;

    *ioNumberDataPackets = static_cast<UInt32>(n);
    ioData->mBuffers[0].mNumberChannels = 1;
    ioData->mBuffers[0].mDataByteSize = static_cast<UInt32>(n * sizeof(int16_t));
    ioData->mBuffers[0].mData = ctx->scratch.data();
    return noErr;
}

} // namespace

bool tryEncodeNativeCompressedAudio(const int16_t* samples,
                                    size_t sampleCount,
                                    uint32_t sampleRate,
                                    bool allowAac,
                                    EncodedAudioChunk& out) {
    if (!allowAac || !samples || sampleCount < 320) return false;
    if (sampleRate != 16000 && sampleRate != 24000 && sampleRate != 44100 && sampleRate != 48000) {
        return false;
    }

    AudioStreamBasicDescription inFmt{};
    inFmt.mSampleRate = static_cast<Float64>(sampleRate);
    inFmt.mFormatID = kAudioFormatLinearPCM;
    inFmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    inFmt.mBytesPerPacket = 2;
    inFmt.mFramesPerPacket = 1;
    inFmt.mBytesPerFrame = 2;
    inFmt.mChannelsPerFrame = 1;
    inFmt.mBitsPerChannel = 16;

    AudioStreamBasicDescription outFmt{};
    outFmt.mSampleRate = static_cast<Float64>(sampleRate);
    outFmt.mFormatID = kAudioFormatMPEG4AAC;
    outFmt.mChannelsPerFrame = 1;
    outFmt.mFramesPerPacket = 1024;

    AudioConverterRef conv = nullptr;
    if (AudioConverterNew(&inFmt, &outFmt, &conv) != noErr || !conv) return false;

    UInt32 bitRate = 24000; // 24 kbps mono AAC-LC
    AudioConverterSetProperty(conv, kAudioConverterEncodeBitRate, sizeof(bitRate), &bitRate);

    std::vector<int16_t> padded(sampleCount + 1024u, 0);
    std::memcpy(padded.data(), samples, sampleCount * sizeof(int16_t));

    PcmFeedCtx feed{ padded.data(), padded.size(), 0, {} };
    std::vector<uint8_t> adtsStream;
    adtsStream.reserve((sampleCount / 4) + 256);
    std::vector<uint8_t> pktBuf(2048);

    while (true) {
        AudioBufferList outAbl{};
        outAbl.mNumberBuffers = 1;
        outAbl.mBuffers[0].mNumberChannels = 1;
        outAbl.mBuffers[0].mDataByteSize = static_cast<UInt32>(pktBuf.size());
        outAbl.mBuffers[0].mData = pktBuf.data();

        AudioStreamPacketDescription pktDesc{};
        UInt32 numPkts = 1;
        OSStatus st = AudioConverterFillComplexBuffer(conv, aacInputDataProc, &feed, &numPkts, &outAbl, &pktDesc);
        if (st != noErr || numPkts == 0 || outAbl.mBuffers[0].mDataByteSize == 0) break;

        const size_t frameBytes = pktDesc.mDataByteSize > 0 ? pktDesc.mDataByteSize : outAbl.mBuffers[0].mDataByteSize;
        const size_t startOff = pktDesc.mStartOffset > 0 ? static_cast<size_t>(pktDesc.mStartOffset) : 0;
        if (startOff + frameBytes <= pktBuf.size() && frameBytes > 0 && frameBytes <= 8184) {
            appendAdtsHeader(adtsStream, frameBytes, sampleRate);
            adtsStream.insert(adtsStream.end(), pktBuf.data() + startOff, pktBuf.data() + startOff + frameBytes);
        }
    }

    AudioConverterDispose(conv);
    if (adtsStream.size() < 16) return false;

    out.bytes = std::move(adtsStream);
    out.mimeType = "audio/aac";
    out.formatTag = "aac";
    out.fileExt = "aac";
    return true;
}

} // namespace hoverdict::detail
