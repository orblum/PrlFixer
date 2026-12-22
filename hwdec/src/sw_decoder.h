#pragma once
#include <stdint.h>
#include <vector>

namespace hwdec {

struct Nv12Frame {
    int width = 0, height = 0;   // decoded (macroblock-aligned) size
    int pitch = 0;               // bytes per row, same for Y and UV planes
    std::vector<uint8_t> y;      // pitch * height
    std::vector<uint8_t> uv;     // pitch * height/2, interleaved U/V
};

// Software H.264 decoder returning pictures in decode order (DXVA semantics).
// Backend: the bundled FFmpeg 5.1.6 libavcodec, statically linked.
class SwDecoder {
public:
    SwDecoder();
    ~SwDecoder();
    bool Open();
    // Decodes one Annex-B access unit and returns the picture it produced.
    bool DecodeAccessUnit(const uint8_t* data, size_t size, Nv12Frame& out);
    void Flush();
    static bool BackendAvailable();

    // Used by the get_buffer2 hook.
    void* cur_ = nullptr;        // AVFrame: reference to the newest picture buffer
    unsigned allocated_ = 0;
private:
    void* ctx_ = nullptr;        // AVCodecContext
    void* pkt_ = nullptr;        // AVPacket
    void* frame_ = nullptr;      // AVFrame for draining display-order output
    int64_t counter_ = 0;
};

} // namespace hwdec
