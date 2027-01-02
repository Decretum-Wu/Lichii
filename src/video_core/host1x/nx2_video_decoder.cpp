// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <thread>
#include <utility>

#if defined(ARCHITECTURE_x86_64)
#include <emmintrin.h>
#elif defined(ARCHITECTURE_arm64)
#include <arm_neon.h>
#endif

#include "common/alignment.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/thread.h"
#include "video_core/host1x/ffmpeg.h"
#include "video_core/host1x/h264_packet.h"
#include "video_core/host1x/nx2_video_decoder.h"

extern "C" {
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif

#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

namespace Tegra::Host1x {

namespace {

constexpr std::size_t Padding = AV_INPUT_BUFFER_PADDING_SIZE;

std::optional<NvdecCommon::VideoCodec> CodecFromMime(std::string_view mime) {
    if (mime.find("vp9") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::VP9;
    }
    if (mime.find("vp8") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::VP8;
    }
    // "video/av01" or "video/av1". FFmpeg decodes AV1 with libdav1d.
    if (mime.find("av01") != std::string_view::npos || mime.find("av1") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::AV1;
    }
    if (mime.find("avc") != std::string_view::npos || mime.find("264") != std::string_view::npos) {
        return NvdecCommon::VideoCodec::H264;
    }
    return std::nullopt;
}

} // namespace

bool IsH264Stream(std::span<const u8> data) {
    if (data.size() >= 4) {
        // Annex-B 3-byte start code: 00 00 01 <nal_header>
        if (data[0] == 0 && data[1] == 0 && data[2] == 1) {
            const u8 nal_type = data[3] & 0x1F;
            if ((data[3] & 0x80) == 0 && nal_type >= 1 && nal_type <= 23) {
                return true;
            }
        }
    }
    if (data.size() >= 5) {
        // Annex-B 4-byte start code: 00 00 00 01 <nal_header>
        if (data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1) {
            const u8 nal_type = data[4] & 0x1F;
            if ((data[4] & 0x80) == 0 && nal_type >= 1 && nal_type <= 23) {
                return true;
            }
        }
        // avcC / MP4 length-prefixed NAL unit: [u32 be length] <nal_header>
        const u32 nalu_len = (static_cast<u32>(data[0]) << 24) |
                             (static_cast<u32>(data[1]) << 16) |
                             (static_cast<u32>(data[2]) << 8) |
                             static_cast<u32>(data[3]);
        if (nalu_len > 0 && nalu_len <= data.size() - 4) {
            const u8 nal_type = data[4] & 0x1F;
            if ((data[4] & 0x80) == 0 && nal_type >= 1 && nal_type <= 23) {
                return true;
            }
        }
    }
    if (data.size() >= 7) {
        // avcC configuration record: version=1, profile, compat, level, lengthSizeMinusOne | 0xFC, numSPS | 0xE0
        if (data[0] == 1 && (data[4] & 0xFC) == 0xFC && (data[5] & 0xE0) == 0xE0 && (data[5] & 0x1F) > 0) {
            return true;
        }
    }
    return false;
}

namespace {

std::unique_ptr<FFmpeg::DecoderContext> OpenHostGpuDecoder(const FFmpeg::Decoder& decoder) {
    auto context = std::make_unique<FFmpeg::DecoderContext>(decoder);
    FFmpeg::HardwareContext hardware;
    if (!hardware.InitializeForDecoder(*context, decoder) || !context->OpenContext(decoder)) {
        return nullptr;
    }
    return context;
}

/// Whether this FFmpeg decoder has no CPU code: FFmpeg's own AV1 decoder and Android's MediaCodec.
bool NeedsGpu(std::string_view decoder_name) {
    return decoder_name == "av1" || decoder_name.ends_with("_mediacodec");
}

std::string DeviceName(const FFmpeg::DecoderContext& context) {
    const AVBufferRef* const ref = context.GetCodecContext()->hw_device_ctx;
    if (ref == nullptr) {
        return "no device";
    }
    return av_hwdevice_get_type_name(reinterpret_cast<const AVHWDeviceContext*>(ref->data)->type);
}

s64 MillisecondsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start)
        .count();
}

/// Splits a row of NV12 chroma into its U and V.
void SplitChroma(const u8* uv, u8* u, u8* v, std::size_t width) {
    std::size_t x = 0;
#if defined(ARCHITECTURE_x86_64)
    const __m128i low = _mm_set1_epi16(0xff);
    for (; x + 16 <= width; x += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + x * 2));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + x * 2 + 16));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(u + x),
                         _mm_packus_epi16(_mm_and_si128(a, low), _mm_and_si128(b, low)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + x),
                         _mm_packus_epi16(_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8)));
    }
#elif defined(ARCHITECTURE_arm64)
    for (; x + 16 <= width; x += 16) {
        const uint8x16x2_t pair = vld2q_u8(uv + x * 2);
        vst1q_u8(u + x, pair.val[0]);
        vst1q_u8(v + x, pair.val[1]);
    }
#endif
    for (; x < width; ++x) {
        u[x] = uv[x * 2];
        v[x] = uv[x * 2 + 1];
    }
}

/// A decoder and what it has made of the stream since its start or last flush.
struct Stream {
    std::unique_ptr<FFmpeg::DecoderContext> context;
    /// Timestamps of submitted frames not yet output, for pictures that come without one.
    std::multiset<u64> pending_pts;
    u64 pictures{};

    bool Send(std::span<const u8> data, u64 pts) {
        FFmpeg::Packet packet{data};
        packet.GetPacket()->pts = static_cast<s64>(pts);
        // Hidden VP9 frames never come out: keep the set from growing over a long movie.
        if (pending_pts.size() >= 64) {
            pending_pts.erase(pending_pts.begin());
        }
        pending_pts.insert(pts);
        return context->SendPacket(packet);
    }

    u64 TakePts(const AVFrame& frame) {
        const s64 stamp =
            frame.best_effort_timestamp != AV_NOPTS_VALUE ? frame.best_effort_timestamp : frame.pts;
        u64 pts{};
        if (stamp != AV_NOPTS_VALUE) {
            pts = static_cast<u64>(stamp);
            if (const auto it = pending_pts.find(pts); it != pending_pts.end()) {
                pending_pts.erase(it);
            }
        } else if (!pending_pts.empty()) {
            pts = *pending_pts.begin();
            pending_pts.erase(pending_pts.begin());
        }
        return pts;
    }

    void Receive(std::vector<Nx2Picture>& out) {
        while (auto frame = context->ReceiveFrame()) {
            const AVFrame* f = frame->GetFrame();
            const u64 pts = TakePts(*f);
            out.push_back(
                {static_cast<u32>(f->width), static_cast<u32>(f->height), pts, std::move(frame)});
            ++pictures;
        }
    }

    void Flush() {
        avcodec_flush_buffers(context->GetCodecContext());
        pending_pts.clear();
        pictures = 0;
    }
};

/// Opens the GPU decoder on a thread of its own and has it decode what the CPU decodes meanwhile,
/// until it has given out as many pictures as the CPU and can go on from there.
class GpuStart {
public:
    GpuStart(const FFmpeg::Decoder& decoder_, std::string name_,
             Nx2VideoDecoder::OpenGpuDecoder open_)
        : decoder{decoder_}, name{std::move(name_)}, open{std::move(open_)},
          thread{[this](std::stop_token stop) { Run(stop); }} {}

    /// A packet the CPU decodes too.
    void Queue(std::span<const u8> data, u64 pts) {
        {
            std::scoped_lock lk{mutex};
            if (given_up) {
                return;
            }
            if (++queued > MaxQueued) {
                LOG_WARNING(HW_GPU,
                            "nx2 video: \"{}\" stays on the CPU: the GPU decoder fell behind",
                            name);
                given_up = true;
                items.clear();
            } else {
                items.push_back({{data.begin(), data.end()}, pts, false});
            }
        }
        cv.notify_one();
    }

    void Flush() {
        {
            std::scoped_lock lk{mutex};
            if (given_up) {
                return;
            }
            items.clear();
            items.push_back({{}, 0, true});
        }
        cv.notify_one();
    }

    /// The GPU's decoder, once it stands where the CPU's does after `pictures` pictures.
    std::optional<Stream> Take(u64 pictures) {
        {
            std::scoped_lock lk{mutex};
            if (given_up || busy || !items.empty() || !gave_picture ||
                stream.pictures != pictures) {
                return std::nullopt;
            }
        }
        // Only the caller adds packets, so the thread stays idle.
        thread.request_stop();
        thread.join();
        return std::move(stream);
    }

    s64 OpenedIn() const {
        return opened_in;
    }

private:
    struct Item {
        std::vector<u8> data;
        u64 pts;
        bool flush;
    };

    /// 10 s of a 60 fps video: by then the GPU decoder is not going to catch up.
    static constexpr u32 MaxQueued = 600;

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("nx2:vdec GPU");
        const auto start = std::chrono::steady_clock::now();
        stream.context = open(decoder);
        opened_in = MillisecondsSince(start);
        std::unique_lock lk{mutex};
        if (stream.context == nullptr) {
            LOG_INFO(HW_GPU, "nx2 video: \"{}\" stays on the CPU: no usable GPU decoder", name);
            given_up = true;
        }
        while (!given_up) {
            busy = false;
            cv.wait(lk, stop, [this] { return given_up || !items.empty(); });
            if (stop.stop_requested()) {
                return;
            }
            if (given_up) {
                break;
            }
            const Item item = std::move(items.front());
            items.pop_front();
            busy = true;
            lk.unlock();
            bool decoded = true;
            if (item.flush) {
                stream.Flush();
            } else {
                decoded = Skip(item);
            }
            lk.lock();
            if (!decoded) {
                LOG_WARNING(HW_GPU, "nx2 video: \"{}\" stays on the CPU: the GPU can't decode it",
                            name);
                given_up = true;
            }
        }
        items.clear();
        lk.unlock();
        stream.context.reset();
    }

    /// Decodes a packet whose pictures the CPU gives out.
    bool Skip(const Item& item) {
        AVCodecContext* const context = stream.context->GetCodecContext();
        const bool on_device = context->hw_device_ctx != nullptr;
        if (!stream.Send(std::span{item.data}.first(item.data.size() - Padding), item.pts)) {
            return false;
        }
        while (true) {
            const FFmpeg::Frame frame;
            const int ret = avcodec_receive_frame(context, frame.GetFrame());
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                return true;
            }
            if (ret < 0 || (on_device && !frame.IsHardwareDecoded())) {
                return false;
            }
            if (on_device && !gave_picture) {
                FFmpeg::Frame copy;
                copy.SetFormat(AV_PIX_FMT_NV12);
                if (av_hwframe_transfer_data(copy.GetFrame(), frame.GetFrame(), 0) < 0) {
                    return false;
                }
            }
            stream.TakePts(*frame.GetFrame());
            ++stream.pictures;
            gave_picture = true;
        }
    }

    const FFmpeg::Decoder& decoder;
    const std::string name;
    const Nx2VideoDecoder::OpenGpuDecoder open;
    std::mutex mutex;
    std::condition_variable_any cv;
    std::deque<Item> items;
    u32 queued{};
    bool given_up{};
    bool busy{true}; ///< The thread is opening the decoder or decoding
    // The thread's own while it is busy
    Stream stream;
    bool gave_picture{};
    s64 opened_in{};
    std::jthread thread;
};

} // namespace

struct Nx2VideoDecoder::Impl {
    std::string name;
    std::optional<FFmpeg::Decoder> decoder;
    Stream stream;
    std::unique_ptr<GpuStart> gpu_start; ///< Until the GPU decoder has taken over
    SwsContext* scaler{};
    bool open{};
    bool on_gpu{};
    H264PacketConverter h264_packets;
    std::vector<u8> chroma; ///< An NV12 picture's chroma, split into planes
    std::vector<u8> packet; ///< FFmpeg reads up to AV_INPUT_BUFFER_PADDING_SIZE past the data

    ~Impl() {
        sws_freeContext(scaler);
    }
};

Nx2VideoDecoder::Nx2VideoDecoder(std::string_view mime)
    : Nx2VideoDecoder{mime, OpenHostGpuDecoder} {}

Nx2VideoDecoder::Nx2VideoDecoder(std::string_view mime, OpenGpuDecoder open_gpu)
    : impl{std::make_unique<Impl>()} {
    impl->name = std::string{mime};
    const auto start = std::chrono::steady_clock::now();
    const auto codec = CodecFromMime(mime);
    if (!codec) {
        LOG_ERROR(HW_GPU, "nx2 video: no decoder for codec \"{}\"", mime);
        return;
    }
    impl->decoder.emplace(*codec);
    if (impl->decoder->GetCodec() == nullptr) {
        LOG_ERROR(HW_GPU, "nx2 video: FFmpeg has no decoder for \"{}\"", mime);
        return;
    }
    const std::string_view decoder_name = impl->decoder->GetCodec()->name;
    const bool gpu = Settings::values.nvdec_emulation.GetValue() == Settings::NvdecEmulation::Gpu;
    const bool gpu_codec = gpu && avcodec_get_hw_config(impl->decoder->GetCodec(), 0) != nullptr;
    // Without a CPU decoder to start on, the GPU's has to open first.
    if (gpu_codec && NeedsGpu(decoder_name)) {
        impl->stream.context = open_gpu(*impl->decoder);
        impl->on_gpu = impl->stream.context != nullptr;
    }
    if (impl->stream.context == nullptr) {
        impl->stream.context = std::make_unique<FFmpeg::DecoderContext>(*impl->decoder);
        if (!impl->stream.context->OpenContext(*impl->decoder)) {
            LOG_ERROR(HW_GPU, "nx2 video: {} failed to open for \"{}\"", decoder_name, mime);
            return;
        }
    }
    impl->open = true;
    const AVCodecContext* const context = impl->stream.context->GetCodecContext();
    if (impl->on_gpu) {
        LOG_INFO(HW_GPU, "nx2 video: \"{}\" decodes on the GPU ({}) with {}, opened in {} ms", mime,
                 DeviceName(*impl->stream.context), decoder_name, MillisecondsSince(start));
        return;
    }
    LOG_INFO(HW_GPU,
             "nx2 video: \"{}\" decodes on the CPU with {}, {} threads ({}), opened in {} ms", mime,
             decoder_name,
             context->thread_count ? std::to_string(context->thread_count) : "default",
             !gpu                     ? "NVDEC emulation is CPU"
             : !gpu_codec             ? "no GPU decoder for this codec"
             : NeedsGpu(decoder_name) ? "no usable GPU decoder"
                                      : "until the GPU decoder is ready",
             MillisecondsSince(start));
    if (gpu_codec && !NeedsGpu(decoder_name)) {
        impl->gpu_start =
            std::make_unique<GpuStart>(*impl->decoder, impl->name, std::move(open_gpu));
    }
}

Nx2VideoDecoder::~Nx2VideoDecoder() = default;

bool Nx2VideoDecoder::IsOpen() const {
    return impl->open;
}

bool Nx2VideoDecoder::UsesGpu() const {
    return impl->on_gpu;
}

const std::string& Nx2VideoDecoder::Name() const {
    return impl->name;
}

void Nx2VideoDecoder::Decode(std::span<const u8> data, u64 pts, std::vector<Nx2Picture>& pictures,
                             std::span<const u8> prefix) {
    if (!impl->open || data.empty()) {
        return;
    }
    const std::size_t total_size = prefix.size() + data.size();
    impl->packet.assign(total_size + Padding, 0);
    if (!prefix.empty()) {
        std::memcpy(impl->packet.data(), prefix.data(), prefix.size());
    }
    std::memcpy(impl->packet.data() + prefix.size(), data.data(), data.size());

    // Convert MP4/avcC length-prefixed NALUs to Annex-B start codes for FFmpeg if needed.
    // Inspect only `data` so an Annex-B config prefix cannot mask length-prefixed samples.
    if (impl->name.find("avc") != std::string::npos || impl->name.find("264") != std::string::npos) {
        impl->h264_packets.Convert(std::span<u8>{impl->packet.data() + prefix.size(), data.size()});
    }

    if (impl->gpu_start) {
        if (auto stream = impl->gpu_start->Take(impl->stream.pictures)) {
            impl->stream = std::move(*stream);
            impl->on_gpu = true;
            LOG_INFO(
                HW_GPU,
                "nx2 video: \"{}\" decodes on the GPU ({}) with {} from pts {} us on, opened in "
                "{} ms",
                impl->name, DeviceName(*impl->stream.context), impl->decoder->GetCodec()->name, pts,
                impl->gpu_start->OpenedIn());
            impl->gpu_start.reset();
        } else {
            impl->gpu_start->Queue(impl->packet, pts);
        }
    }
    impl->stream.Send(std::span<const u8>{impl->packet.data(), total_size}, pts);
    impl->stream.Receive(pictures);
}

void Nx2VideoDecoder::Drain(std::vector<Nx2Picture>& pictures) {
    if (!impl->open) {
        return;
    }
    avcodec_send_packet(impl->stream.context->GetCodecContext(), nullptr);
    impl->stream.Receive(pictures);
    Reset();
}

void Nx2VideoDecoder::Reset() {
    if (impl->open) {
        impl->stream.Flush();
        if (impl->gpu_start) {
            impl->gpu_start->Flush();
        }
    }
    impl->h264_packets.Reset();
}

void Nx2VideoDecoder::Render(const Nx2Picture& picture, Nx2PictureFormat format, u32 width,
                             u32 height, u64 pitch, u64 chroma_offset, std::span<u8> out) {
    const AVFrame* f = picture.frame->GetFrame();
    const u64 needed = format == Nx2PictureFormat::Nv12
                           ? chroma_offset + pitch * ((u64{height} + 1) / 2)
                           : pitch * height;
    const u64 min_pitch = format == Nx2PictureFormat::Nv12 ? ((u64{width} + 1) / 2) * 2 : 0;
    if (width == 0 || height == 0 || pitch < min_pitch || out.size() < needed) {
        return;
    }
    const AVPixelFormat target = format == Nx2PictureFormat::Nv12    ? AV_PIX_FMT_NV12
                                 : format == Nx2PictureFormat::Rgba8 ? AV_PIX_FMT_RGBA
                                                                     : AV_PIX_FMT_BGRA;
    // Frames copied back from a host GPU decoder are already NV12. Copy them as they are:
    // FFmpeg 6.1's swscale leaves the chroma plane of an NV12 to NV12 copy at zero, which shows
    // the movies green.
    if (target == AV_PIX_FMT_NV12 && f->format == AV_PIX_FMT_NV12 &&
        static_cast<u32>(f->width) == width && static_cast<u32>(f->height) == height) {
        for (u32 y = 0; y < height; ++y) {
            std::memcpy(out.data() + y * pitch, f->data[0] + y * f->linesize[0], width);
        }
        for (u32 y = 0; y < (height + 1) / 2; ++y) {
            std::memcpy(out.data() + chroma_offset + y * pitch, f->data[1] + y * f->linesize[1],
                        min_pitch);
        }
        return;
    }
    if (target == AV_PIX_FMT_NV12 && f->format == AV_PIX_FMT_YUV420P &&
        f->color_range != AVCOL_RANGE_JPEG && static_cast<u32>(f->width) == width &&
        static_cast<u32>(f->height) == height) {
        for (u32 y = 0; y < height; ++y) {
            std::memcpy(out.data() + y * pitch, f->data[0] + y * f->linesize[0], width);
        }
        const u32 chroma_width = static_cast<u32>(min_pitch / 2);
        for (u32 y = 0; y < (height + 1) / 2; ++y) {
            const u8* u = f->data[1] + y * f->linesize[1];
            const u8* v = f->data[2] + y * f->linesize[2];
            u8* dst = out.data() + chroma_offset + y * pitch;
            for (u32 x = 0; x < chroma_width; ++x) {
                dst[x * 2] = u[x];
                dst[x * 2 + 1] = v[x];
            }
        }
        return;
    }
    AVPixelFormat source = static_cast<AVPixelFormat>(f->format);
    std::array<const u8*, 4> source_planes{f->data[0], f->data[1], f->data[2], nullptr};
    std::array<int, 4> source_strides{f->linesize[0], f->linesize[1], f->linesize[2], 0};
    // swscale has fast RGB conversions for planar chroma only: NV12 took 35 ms at 3648x2052 and
    // came out in slightly other colours than the CPU decoder's pictures.
    if (source == AV_PIX_FMT_NV12 && target != AV_PIX_FMT_NV12) {
        const std::size_t chroma_width = (static_cast<std::size_t>(f->width) + 1) / 2;
        const std::size_t chroma_height = (static_cast<std::size_t>(f->height) + 1) / 2;
        const std::size_t stride = Common::AlignUp(chroma_width, 64);
        impl->chroma.resize(stride * chroma_height * 2 + Padding);
        u8* const u = impl->chroma.data();
        u8* const v = u + stride * chroma_height;
        for (std::size_t y = 0; y < chroma_height; ++y) {
            SplitChroma(f->data[1] + static_cast<std::ptrdiff_t>(y) * f->linesize[1],
                        u + y * stride, v + y * stride, chroma_width);
        }
        source = AV_PIX_FMT_YUV420P;
        source_planes = {f->data[0], u, v, nullptr};
        source_strides = {f->linesize[0], static_cast<int>(stride), static_cast<int>(stride), 0};
    }
    impl->scaler = sws_getCachedContext(impl->scaler, f->width, f->height, source,
                                        static_cast<int>(width), static_cast<int>(height), target,
                                        SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (impl->scaler == nullptr) {
        LOG_ERROR(HW_GPU, "nx2 video: cannot convert {} to {}", av_get_pix_fmt_name(source),
                  av_get_pix_fmt_name(target));
        return;
    }
    // The stream's matrix and range; untagged HD video is BT.709.
    int space = SWS_CS_ITU601;
    if (f->colorspace == AVCOL_SPC_BT709 ||
        (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height >= 720)) {
        space = SWS_CS_ITU709;
    } else if (f->colorspace == AVCOL_SPC_BT2020_NCL || f->colorspace == AVCOL_SPC_BT2020_CL) {
        space = SWS_CS_BT2020;
    }
    const bool full_range_source = f->color_range == AVCOL_RANGE_JPEG ||
                                  f->format == AV_PIX_FMT_YUVJ420P ||
                                  f->format == AV_PIX_FMT_YUVJ422P ||
                                  f->format == AV_PIX_FMT_YUVJ444P ||
                                  f->format == AV_PIX_FMT_YUVJ440P ||
                                  f->format == AV_PIX_FMT_YUVJ411P;
    const int* coefficients = sws_getCoefficients(space);
    sws_setColorspaceDetails(impl->scaler, coefficients, full_range_source, coefficients,
                             format != Nx2PictureFormat::Nv12, 0, 1 << 16, 1 << 16);
    std::array<u8*, 4> planes{out.data(), nullptr, nullptr, nullptr};
    std::array<int, 4> strides{static_cast<int>(pitch), 0, 0, 0};
    if (format == Nx2PictureFormat::Nv12) {
        planes[1] = out.data() + chroma_offset;
        strides[1] = static_cast<int>(pitch);
    }
    sws_scale(impl->scaler, source_planes.data(), source_strides.data(), 0, f->height,
              planes.data(), strides.data());
}

} // namespace Tegra::Host1x
