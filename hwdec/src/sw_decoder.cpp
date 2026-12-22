// Software H.264 backend: the FFmpeg 5.1.6 libavcodec bundled in
// third_party\ffmpeg (LGPL), built as ARM64EC static libraries containing only
// the H.264 decoder (third_party\build_ffmpeg.ps1) and linked into this DLL.
//
// DXVA semantics: after EndFrame the picture just submitted must be in its
// output surface, independent of display order. libavcodec returns frames in
// display order, so instead of receive_frame we capture the buffer libavcodec
// allocates for each picture (get_buffer2) and read it right after
// send_packet, when that picture is completely decoded.
#define __STDC_CONSTANT_MACROS
#include <windows.h>
#include <string.h>
extern "C" {
#include <libavcodec/avcodec.h>
}
#include "sw_decoder.h"

namespace hwdec {

bool SwDecoder::BackendAvailable() { return true; }

SwDecoder::SwDecoder() {}

SwDecoder::~SwDecoder() {
    AVFrame* cur = (AVFrame*)cur_;
    if (cur) ::av_frame_free(&cur);
    AVFrame* fr = (AVFrame*)frame_;
    if (fr) ::av_frame_free(&fr);
    AVPacket* pkt = (AVPacket*)pkt_;
    if (pkt) ::av_packet_free(&pkt);
    AVCodecContext* ctx = (AVCodecContext*)ctx_;
    if (ctx) ::avcodec_free_context(&ctx);
}

// Allocates through libavcodec's default allocator and keeps a reference to
// the newest picture buffer: that is the picture the current packet decodes.
static int CaptureGetBuffer(AVCodecContext* c, AVFrame* f, int flags) {
    int r = ::avcodec_default_get_buffer2(c, f, flags);
    if (r >= 0) {
        SwDecoder* self = (SwDecoder*)c->opaque;
        AVFrame* cur = (AVFrame*)self->cur_;
        ::av_frame_unref(cur);
        if (::av_frame_ref(cur, f) >= 0) self->allocated_++;
    }
    return r;
}

bool SwDecoder::Open() {
    const AVCodec* codec = ::avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) return false;
    AVCodecContext* ctx = ::avcodec_alloc_context3(codec);
    if (!ctx) return false;
    ctx_ = ctx;
    cur_ = ::av_frame_alloc();
    frame_ = ::av_frame_alloc();
    pkt_ = ::av_packet_alloc();
    if (!cur_ || !frame_ || !pkt_) return false;
    ctx->opaque = this;
    ctx->get_buffer2 = CaptureGetBuffer;
    // Frame threading would finish pictures after send_packet returns; slice
    // threading keeps decoding synchronous.
    ctx->thread_type = FF_THREAD_SLICE;
    ctx->thread_count = 0;
    int r = ::avcodec_open2(ctx, codec, nullptr);
    if (r < 0) return false;
    return true;
}

void SwDecoder::Flush() {
    if (ctx_) ::avcodec_flush_buffers((AVCodecContext*)ctx_);
}

static void ToNv12(const AVFrame* f, int w, int h, Nv12Frame& out) {
    const int pitch = (w + 63) & ~63;
    out.width = w; out.height = h; out.pitch = pitch;
    out.y.resize((size_t)pitch * h);
    out.uv.resize((size_t)pitch * ((h + 1) / 2));
    for (int r = 0; r < h; ++r)
        memcpy(&out.y[(size_t)r * pitch], f->data[0] + (size_t)r * f->linesize[0], w);
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (f->format == AV_PIX_FMT_NV12) {
        for (int r = 0; r < ch; ++r)
            memcpy(&out.uv[(size_t)r * pitch], f->data[1] + (size_t)r * f->linesize[1], cw * 2);
    } else {
        for (int r = 0; r < ch; ++r) {
            const uint8_t* u = f->data[1] + (size_t)r * f->linesize[1];
            const uint8_t* v = f->data[2] + (size_t)r * f->linesize[2];
            uint8_t* d = &out.uv[(size_t)r * pitch];
            for (int c = 0; c < cw; ++c) { d[2 * c] = u[c]; d[2 * c + 1] = v[c]; }
        }
    }
}

bool SwDecoder::DecodeAccessUnit(const uint8_t* data, size_t size, Nv12Frame& out) {
    if (!ctx_) return false;
    AVCodecContext* ctx = (AVCodecContext*)ctx_;
    AVPacket* p = (AVPacket*)pkt_;
    AVFrame* cur = (AVFrame*)cur_;
    p->data = const_cast<uint8_t*>(data);
    p->size = (int)size;
    p->pts = p->dts = counter_++;
    const unsigned before = allocated_;
    int r = ::avcodec_send_packet(ctx, p);
    p->data = nullptr; p->size = 0;
    // Discard display-order output; we only need it to keep the queue empty.
    while (::avcodec_receive_frame(ctx, (AVFrame*)frame_) >= 0) ::av_frame_unref((AVFrame*)frame_);
    if (r < 0 && r != AVERROR(EAGAIN)) return false;
    if (allocated_ == before || !cur->data[0]) return false;   // no new picture started
    const int fmt = cur->format;
    if (fmt != AV_PIX_FMT_YUV420P && fmt != AV_PIX_FMT_YUVJ420P && fmt != AV_PIX_FMT_NV12) return false;
    // Coded (macroblock-aligned) size: DXVA surfaces hold the uncropped picture.
    const int w = ctx->coded_width > 0 ? ctx->coded_width : cur->width;
    const int h = ctx->coded_height > 0 ? ctx->coded_height : cur->height;
    ToNv12(cur, w < cur->width ? w : cur->width, h < cur->height ? h : cur->height, out);
    return true;
}

} // namespace hwdec
