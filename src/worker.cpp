/* superlame-mt: SuperWorker implementation.
 * Ported from SuperFast worker.cpp, (C) 2007-2018 Robert Kausch, GPL v2+. */
#include "worker.h"
#include <algorithm>
#include <cstring>

SuperWorker::SuperWorker(const EncoderConfig &config, bool parallel) : parallel(parallel) {
    channels    = config.channels;
    useFloat    = config.useFloat;
    sampleBytes = useFloat ? (int) sizeof(float) : (int) sizeof(short);
    eng         = &SelectLameEngine();

    context = eng->init();

    eng->set_in_samplerate(context, config.rate);
    /* Force output rate == input rate so LAME's internal per-frame resampler can
     * NEVER run inside a worker. Any in-worker rate change would break the
     * SuperFast overlap accounting (which assumes 1 input frame == 1 output
     * frame) and silently drop frames. The frontend has already resampled the
     * whole stream to the desired rate with r8brain before chunking. */
    eng->set_out_samplerate(context, config.rate);
    eng->set_num_channels(context, config.channels);

    /* Bitrate / VBR (SuperFast "Preset 0" custom path). */
    if (config.vbrMode == vbr_off) {
        eng->set_brate(context, config.bitrate);
        if (config.cbrKeepBitBudget) eng->set_cbr_keep_bit_budget(context, 1);
    }

    if (config.quality >= 0) eng->set_quality(context, config.quality);

    eng->set_mode(context, config.stereoMode);

    switch (config.vbrMode) {
        default:
        case vbr_off:
            break;
        case vbr_abr:
            eng->set_VBR(context, vbr_abr);
            eng->set_VBR_mean_bitrate_kbps(context, config.abrBitrate);
            break;
        case vbr_mtrh:
            eng->set_VBR(context, vbr_mtrh);
            eng->set_VBR_quality(context, config.vbrQuality);
            eng->set_lowpassfreq(context, config.lowpass);
            break;
    }

    eng->init_params(context);

    frameSize     = eng->get_framesize(context);
    maxPacketSize = (int) (frameSize * 1.25 + 7200);
    encodeScratch.resize(maxPacketSize);
    packetBuffer.reserve(128 * 1024);
    packetSizes.reserve(160);
}

SuperWorker::~SuperWorker() {
    if (thread) {
        /* If the owner never ran Quit()+Wait() (e.g. an exception is unwinding
         * the encoder mid-run), stop and join here first -- deleting a
         * joinable std::thread calls std::terminate, which used to abort the
         * process before the caller's error message could print. */
        Quit();
        if (thread->joinable()) thread->join();
        delete thread; thread = nullptr;
    }
    eng->close(context);
}

void SuperWorker::Start() {
    thread = new std::thread(&SuperWorker::Run, this);
}

void SuperWorker::Run() {
    while (!quit) {
        {
            std::unique_lock<std::mutex> wait(signalMutex);
            signalCV.wait(wait, [this] { return quit.load() || process.load(); });
        }
        if (quit) break;

        workerMutex.lock();

        packetBuffer.clear();
        packetSizes.clear();

        int samplesLeft    = inputSamples;
        int samplesPerFrame = frameSize * channels;
        int framesProcessed = 0;
        unsigned char *mp3out = encodeScratch.data();

        while (flush || samplesLeft >= samplesPerFrame) {
            int dataLength = 0;
            const unsigned char *chunk = inputPtr + (size_t) framesProcessed * samplesPerFrame * sampleBytes;

            if (samplesLeft > 0) {
                if (useFloat) {
                    const float *fc = (const float *) chunk;
                    if (channels == 2)
                        dataLength = eng->encode_buffer_interleaved_ieee_float(
                            context, fc, std::min(samplesLeft / 2, frameSize), mp3out, maxPacketSize);
                    else
                        dataLength = eng->encode_buffer_ieee_float(
                            context, fc, nullptr, std::min(samplesLeft, frameSize), mp3out, maxPacketSize);
                } else {
                    short *sc = (short *) chunk;
                    if (channels == 2)
                        dataLength = eng->encode_buffer_interleaved(
                            context, sc, std::min(samplesLeft / 2, frameSize), mp3out, maxPacketSize);
                    else
                        dataLength = eng->encode_buffer(
                            context, sc, nullptr, std::min(samplesLeft, frameSize), mp3out, maxPacketSize);
                }
            } else {
                dataLength = eng->encode_flush(context, mp3out, maxPacketSize);
            }

            if (dataLength < 0) {
                /* LAME refused the call (4.1 keeps an internal error sticky).
                 * Keep nothing of it; the encoder reports the error and stops. */
                lameError = dataLength;
                break;
            }
            if (samplesLeft < 0 && dataLength == 0) break;
            if (dataLength > 0) {
                packetBuffer.insert(packetBuffer.end(), mp3out, mp3out + dataLength);
                packetSizes.push_back(dataLength);
            }

            framesProcessed++;
            samplesLeft -= samplesPerFrame;
        }

        /* Flush at the end of each block in parallel mode. */
        if (parallel && lameError == 0) {
            int dataLength = eng->encode_flush_nogap(context, mp3out, maxPacketSize);
            if (dataLength < 0) { lameError = dataLength; dataLength = 0; }
            if (dataLength > 0) {
                packetBuffer.insert(packetBuffer.end(), mp3out, mp3out + dataLength);
                packetSizes.push_back(dataLength);
            }
        }

        workerMutex.unlock();

        {
            std::lock_guard<std::mutex> lock(signalMutex);
            process = false;
        }
        signalCV.notify_all();
    }
}

void SuperWorker::Encode(const unsigned char *buffer, int offset, int size, bool last) {
    workerMutex.lock();
    samplesBuffer.resize((size_t) size * sampleBytes);
    if (size > 0)
        memcpy(samplesBuffer.data(), buffer + (size_t) offset * sampleBytes, (size_t) size * sampleBytes);
    inputPtr     = samplesBuffer.data();
    inputSamples = size;
    workerMutex.unlock();

    {
        std::lock_guard<std::mutex> lock(signalMutex);
        flush   = last;
        process = true;
    }
    signalCV.notify_all();
}

void SuperWorker::EncodeRef(const unsigned char *buffer, int offset, int size, bool last) {
    workerMutex.lock();
    inputPtr     = buffer + (size_t) offset * sampleBytes;
    inputSamples = size;
    workerMutex.unlock();

    {
        std::lock_guard<std::mutex> lock(signalMutex);
        flush   = last;
        process = true;
    }
    signalCV.notify_all();
}

void SuperWorker::TakeResults(std::vector<unsigned char> &packets, std::vector<int> &sizes) {
    std::lock_guard<std::recursive_mutex> lock(workerMutex);
    packetBuffer.swap(packets);
    packetSizes.swap(sizes);
    packetBuffer.clear();
    packetSizes.clear();
}

void SuperWorker::LoadBlock(const unsigned char *samples, size_t sampleBytesLen) {
    std::lock_guard<std::recursive_mutex> lock(workerMutex);
    samplesBuffer.assign(samples, samples + sampleBytesLen);
    leadBuffer.clear();
}

void SuperWorker::ReEncode(int skipFrames, int dummyFrames, int leadFrames) {
    int skipSamples  = skipFrames  * frameSize * channels;
    int dummySamples = dummyFrames * frameSize * channels;

    /* Backup remaining samples (raw bytes). */
    size_t skipBytes   = (size_t) skipSamples * sampleBytes;
    std::vector<unsigned char> backupBuffer(samplesBuffer.size() - skipBytes);
    memcpy(backupBuffer.data(), samplesBuffer.data() + skipBytes, backupBuffer.size());
    leadBuffer.insert(leadBuffer.end(), samplesBuffer.begin(), samplesBuffer.begin() + skipBytes);
    size_t leadBytes = std::min(leadBuffer.size(), (size_t) leadFrames * frameSize * channels * sampleBytes);

    /* Build dummy data to pressure the reservoir (same pattern as the short
     * path; for float, scale the i*147 pattern into normalized range). */
    std::vector<unsigned char> dummyBuffer((size_t) dummySamples * sampleBytes + leadBytes);
    if (useFloat) {
        float *d = (float *) dummyBuffer.data();
        for (int i = 0; i < dummySamples; i++) d[i] = (float) (short) (i * 147) / 32768.0f;
    } else {
        short *d = (short *) dummyBuffer.data();
        for (int i = 0; i < dummySamples; i++) d[i] = (short) (i * 147);
    }

    /* Then the audio before the restart. The flush at the end of this encode
     * empties the bit reservoir but keeps LAME's look-ahead samples and
     * psychoacoustic state, so the block's first frames are encoded hearing
     * what came before them in the music, not the end of the dummy signal. */
    if (leadBytes > 0)
        memcpy(dummyBuffer.data() + (size_t) dummySamples * sampleBytes,
               leadBuffer.data() + leadBuffer.size() - leadBytes, leadBytes);

    /* Encode the dummy frames and the lead-in. Never with the end-of-file flush,
     * even for the last block: it leaves fewer samples in LAME's buffer, and
     * whatever is encoded next comes out that much early. */
    Encode(dummyBuffer.data(), 0, (int) (dummyBuffer.size() / sampleBytes), false);

    workerMutex.unlock();
    WaitUntilReady();
    workerMutex.lock();

    /* Re-encode previous samples. */
    Encode(backupBuffer.data(), 0, (int) (backupBuffer.size() / sampleBytes), false);

    workerMutex.unlock();
    WaitUntilReady();
    workerMutex.lock();
}

void SuperWorker::FinishBlock() {
    size_t restBytes = samplesBuffer.size() % ((size_t) frameSize * channels * sampleBytes);
    std::vector<unsigned char> rest(samplesBuffer.end() - restBytes, samplesBuffer.end());
    Encode(rest.data(), 0, (int) (rest.size() / sampleBytes), true);

    workerMutex.unlock();
    WaitUntilReady();
    workerMutex.lock();
}

void SuperWorker::WaitUntilReady() {
    std::unique_lock<std::mutex> wait(signalMutex);
    signalCV.wait(wait, [this] { return !process.load(); });
}

void SuperWorker::GetInfoTag(std::vector<unsigned char> &buffer) const {
    buffer.resize(2880);
    int size = eng->get_lametag_frame(context, buffer.data(), buffer.size());
    buffer.resize(size);
}

void SuperWorker::Quit() {
    {
        std::lock_guard<std::mutex> lock(signalMutex);
        quit = true;
    }
    signalCV.notify_all();
}

void SuperWorker::Wait() {
    if (thread && thread->joinable()) thread->join();
}
