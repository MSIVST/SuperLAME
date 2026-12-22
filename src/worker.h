/* superlame-mt: SuperWorker -- one LAME encoder instance on its own thread.
 * Ported from SuperFast worker.{h,cpp}, (C) 2007-2018 Robert Kausch, GPL v2+. */
#ifndef SUPERLAME_WORKER_H
#define SUPERLAME_WORKER_H

#include <lame.h>
#include "lame_dispatch.h"
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

/* Minimal encoder configuration for the standalone CLI. Mirrors the subset of
 * SuperFast's "Preset 0" custom settings we expose. */
struct EncoderConfig {
    int  rate     = 44100;
    int  channels = 2;
    int  vbrMode  = vbr_off; // vbr_off / vbr_abr / vbr_mtrh
    int  bitrate  = 192;     // CBR kbps
    int  abrBitrate = 192;   // ABR kbps
    float vbrQuality = 4.0f;
    int  lowpass = 0;        // resolved auto-VBR filter (0 = LAME default)
    int  quality  = -1;      // -q; -1 = leave at preset default
    bool cbrKeepBitBudget = true;  // off with --no-cbr-keep-bit-budget (CBR only)
    MPEG_mode stereoMode = NOT_SET;
    bool useFloat = false;   // true: samples are normalized +/-1.0 float (>16-bit sources)
};

class SuperWorker {
private:
    /* Recursive: matches smooth's Threads::Mutex (Win32 CRITICAL_SECTION).
     * The orchestrator calls Lock() then Encode() which locks again on the
     * same thread -- a std::mutex would deadlock/fault on the re-entry. */
    std::recursive_mutex    workerMutex;
    std::thread            *thread = nullptr;

    const LameEngine       *eng = nullptr;
    lame_t                  context = nullptr;
    int                     channels;
    bool                    useFloat;        // float (>16-bit) vs short (16-bit) path
    int                     sampleBytes;     // 4 if float, else 2

    int                     frameSize;
    int                     maxPacketSize;

    /* Interleaved samples as raw bytes (short or float per sampleBytes).
     * EncodeRef() borrows the caller's immutable input directly (zero-copy);
     * Encode() / LoadBlock() own a mutable copy in samplesBuffer (for ReEncode). */
    const unsigned char       *inputPtr = nullptr;
    int                        inputSamples = 0;
    std::vector<unsigned char> samplesBuffer;
    /* The block's audio before samplesBuffer, dropped by earlier ReEncode()
     * calls on this block: the lead-in for the next one. */
    std::vector<unsigned char> leadBuffer;
    std::vector<unsigned char> encodeScratch;
    std::vector<unsigned char> packetBuffer;
    std::vector<int>        packetSizes;

    bool                    parallel;

    /* Handoff signalling. `process`/`quit` transitions are made under
     * signalMutex and announced on signalCV, so both directions of the
     * handoff (dispatcher -> worker "go", worker -> dispatcher "done") are
     * event waits, not 1 ms sleep-polls. At high thread counts a 128-frame
     * chunk encodes in well under 1 ms, so a polled wait could cost more
     * than the work itself. The flags stay atomic for the lock-free readers
     * (IsReady(), the encode loop's flush check). */
    std::mutex              signalMutex;
    std::condition_variable signalCV;

    std::atomic<bool>       process{false};
    std::atomic<bool>       flush{false};
    std::atomic<bool>       quit{false};
    std::atomic<int>        lameError{0};   // first negative LAME result, 0 if none

    void Run();

public:
    SuperWorker(const EncoderConfig &config, bool parallel);
    ~SuperWorker();

    void Start();

    /* offset/size are in SAMPLES (not bytes); buffer is raw interleaved samples
     * of the worker's element type (short or float). EncodeRef() borrows buffer
     * without copying (caller must keep it alive until the worker finishes). */
    void Encode(const unsigned char *buffer, int offset, int size, bool last);
    void EncodeRef(const unsigned char *buffer, int offset, int size, bool last);
    /* Re-encode the current block from frame skipFrames, after dummyFrames of
     * a dummy signal and then leadFrames of the block's audio before that
     * frame, both discarded. Encodes whole frames only: once the last block
     * fits, FinishBlock() encodes its remaining samples and ends the stream. */
    void ReEncode(int skipFrames, int dummyFrames, int leadFrames);
    void FinishBlock();

    /* Hand the finished block's encoded packets to the caller by swapping
     * buffers, so this worker can take the next block while the result waits
     * to be repacked. The caller's buffers are recycled. */
    void TakeResults(std::vector<unsigned char> &packets, std::vector<int> &sizes);
    /* Make a block encoded elsewhere this worker's current block, for ReEncode(). */
    void LoadBlock(const unsigned char *samples, size_t sampleBytesLen);

    void GetInfoTag(std::vector<unsigned char> &buffer) const;

    void Quit();
    void Wait();

    bool Lock()    { workerMutex.lock(); return true; }
    bool Release() { workerMutex.unlock(); return true; }

    bool IsReady() const { return !process.load(); }
    std::thread::native_handle_type NativeHandle() { return thread->native_handle(); }   // after Start()
    int GetFrameSize() const { return frameSize; }
    bool IsFinalResult() const { return flush.load(); }
    /* The negative result of a LAME encode or flush call that stopped this
     * worker, or 0. Check it once the worker is ready. */
    int LameError() const { return lameError.load(); }

    /* Block (event wait, no polling) until this worker has finished its
     * current chunk and can accept the next one. */
    void WaitUntilReady();

    const std::vector<unsigned char> &GetPackets() const    { return packetBuffer; }
    const std::vector<int>           &GetPacketSizes() const { return packetSizes; }
};

#endif
