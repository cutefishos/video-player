// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <limits>
#include <png.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr int kReadLimit = 32 * 1024 * 1024;
constexpr int kBufferSize = 32768;
constexpr int64_t kMaxPixels = 4096 * 2304;

struct Video
{
    int fd = -1;
    int remaining = kReadLimit;
    int64_t size = 0;
    AVIOContext* io = nullptr;
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    AVStream* stream = nullptr;

    ~Video()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
        if (io) {
            // The demuxer may replace the buffer supplied to avio_alloc_context.
            av_freep(&io->buffer);
            avio_context_free(&io);
        }
        if (fd >= 0)
            ::close(fd);
    }

    static int read(void* opaque, uint8_t* buffer, int count)
    {
        auto& video = *static_cast<Video*>(opaque);
        if (!video.remaining)
            return AVERROR(EIO);
        const ssize_t bytes = ::read(video.fd, buffer, std::min(count, video.remaining));
        if (bytes < 0)
            return AVERROR(errno);
        if (!bytes)
            return AVERROR_EOF;
        video.remaining -= int(bytes);
        return int(bytes);
    }

    static int64_t seek(void* opaque, int64_t offset, int whence)
    {
        auto& video = *static_cast<Video*>(opaque);
        if (whence == AVSEEK_SIZE)
            return video.size;
        const off_t position = ::lseek(video.fd, offset, whence & ~AVSEEK_FORCE);
        return position < 0 ? AVERROR(errno) : position;
    }

    bool open(const char* path)
    {
        fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        struct stat st;
        if (fd < 0 || ::fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
            return false;
        size = st.st_size;

        auto* buffer = static_cast<uint8_t*>(av_malloc(kBufferSize));
        if (!buffer)
            return false;
        io = avio_alloc_context(buffer, kBufferSize, 0, this, read, nullptr, seek);
        if (!io) {
            av_free(buffer);
            return false;
        }

        format = avformat_alloc_context();
        if (!format)
            return false;
        format->pb = io;
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        // A thumbnail may read only the selected file, including for containers with external references.
        format->io_open = [](AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) {
            return AVERROR(EACCES);
        };
        format->format_whitelist = av_strdup("mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi,mpeg,mpegts,ogg,asf,flv");
        format->max_streams = 64;
        format->probesize = 2 * 1024 * 1024;
        format->max_analyze_duration = AV_TIME_BASE;
        if (!format->format_whitelist || avformat_open_input(&format, nullptr, nullptr, nullptr) < 0)
            return false;

        const AVCodec* decoder = nullptr;
        int index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        if (index < 0 || format->streams[index]->codecpar->width <= 0 || format->duration <= 0) {
            avformat_find_stream_info(format, nullptr);
            index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        }
        if (index < 0)
            return false;
        stream = format->streams[index];
        if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
            return false;
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            if (format->streams[i] != stream)
                format->streams[i]->discard = AVDISCARD_ALL;
        }

        codec = avcodec_alloc_context3(decoder);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0)
            return false;
        codec->thread_count = 1;
        codec->max_pixels = kMaxPixels;
        codec->skip_frame = AVDISCARD_NONREF;
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        return packet && frame && avcodec_open2(codec, decoder, nullptr) >= 0;
    }

    bool grab(int percent)
    {
        int64_t duration = stream->duration;
        if (duration <= 0 && format->duration > 0)
            duration = av_rescale_q(format->duration, AV_TIME_BASE_Q, stream->time_base);
        int64_t target = AV_NOPTS_VALUE;
        if (duration > 0) {
            const int64_t start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
            const int64_t offset = av_rescale(duration, percent, 100);
            if (start > std::numeric_limits<int64_t>::max() - offset)
                return false;
            if (av_seek_frame(format, stream->index, start + offset, AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(codec);
                // Different seeks may land on the same black keyframe in a long group of pictures.
                if (percent > 10)
                    target = start + offset;
            }
        }

        const AVRational rate = av_guess_frame_rate(format, stream, nullptr);
        const double fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 30;
        const int packetLimit = int(std::ceil(std::clamp(3 * fps, 60.0, 240.0)));
        const std::clock_t startCpu = std::clock();
        int packets = 0;
        for (int i = 0; i < 512 && packets < packetLimit; ++i) {
            const bool eof = av_read_frame(format, packet) < 0;
            if (!eof && packet->stream_index != stream->index) {
                av_packet_unref(packet);
                continue;
            }
            const int result = avcodec_send_packet(codec, eof ? nullptr : packet);
            av_packet_unref(packet);
            ++packets;
            if (result < 0)
                return false;
            while (avcodec_receive_frame(codec, frame) == 0) {
                if (eof || packets == packetLimit || std::clock() - startCpu >= CLOCKS_PER_SEC / 4
                    || frame->best_effort_timestamp == AV_NOPTS_VALUE
                    || frame->best_effort_timestamp >= target)
                    return true;
            }
            if (eof || std::clock() - startCpu >= CLOCKS_PER_SEC / 4)
                break;
        }
        return false;
    }

    int quarterTurns() const
    {
        const auto* parameters = stream->codecpar;
        const auto* matrix = av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data,
                                                      AV_PKT_DATA_DISPLAYMATRIX);
        if (!matrix || matrix->size < 9 * sizeof(int32_t))
            return 0;
        const double degrees = av_display_rotation_get(reinterpret_cast<const int32_t*>(matrix->data));
        return std::isfinite(degrees) ? (4 - int(std::lround(degrees / 90))) % 4 : 0;
    }
};

struct Picture
{
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;

    bool scale(const Video& video, int extent)
    {
        const AVFrame* frame = video.frame;
        const AVRational sar = av_guess_sample_aspect_ratio(video.format, video.stream, video.frame);
        const double displayWidth = frame->width * (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1);
        const double factor = extent / std::max(displayWidth, double(frame->height));
        const int w = std::max(1, int(std::lround(displayWidth * factor)));
        const int h = std::max(1, int(std::lround(frame->height * factor)));
        SwsContext* scaler = sws_getContext(frame->width, frame->height, AVPixelFormat(frame->format),
                                            w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler)
            return false;

        const int stride = (w + 15) & ~15;
        std::vector<uint32_t> scaled(size_t(stride) * h);
        uint8_t* data[] = {reinterpret_cast<uint8_t*>(scaled.data()), nullptr, nullptr, nullptr};
        const int lines[] = {stride * 4, 0, 0, 0};
        const int rows = sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, data, lines);
        sws_freeContext(scaler);
        if (rows != h)
            return false;

        const int turns = video.quarterTurns();
        width = turns % 2 ? h : w;
        height = turns % 2 ? w : h;
        pixels.resize(size_t(width) * height);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int dx = turns == 1 ? h - 1 - y : turns == 2 ? w - 1 - x : turns == 3 ? y : x;
                const int dy = turns == 1 ? x : turns == 2 ? h - 1 - y : turns == 3 ? w - 1 - x : y;
                pixels[dy * width + dx] = scaled[y * stride + x];
            }
        }
        return true;
    }

    double contrast() const
    {
        double sum = 0;
        double squares = 0;
        int samples = 0;
        for (size_t i = 0; i < pixels.size(); i += std::max<size_t>(1, pixels.size() / 1024)) {
            const auto* rgb = reinterpret_cast<const uint8_t*>(&pixels[i]);
            const int light = (rgb[0] + 2 * rgb[1] + rgb[2]) / 4;
            sum += light;
            squares += light * light;
            ++samples;
        }
        const double mean = sum / samples;
        return std::sqrt(std::max(0.0, squares / samples - mean * mean)) + mean / 255;
    }

    bool save(const char* path) const
    {
        png_image image {};
        image.version = PNG_IMAGE_VERSION;
        image.width = width;
        image.height = height;
        image.format = PNG_FORMAT_RGBA;
        image.flags = PNG_IMAGE_FLAG_FAST;
        return png_image_write_to_file(&image, path, 0, pixels.data(), 0, nullptr);
    }
};

} // namespace

int main(int argc, char** argv)
{
    if (argc != 4)
        return 1;
    int extent = 0;
    const char* end = argv[3] + std::strlen(argv[3]);
    const auto parsed = std::from_chars(argv[3], end, extent);
    if (parsed.ec != std::errc() || parsed.ptr != end || extent <= 0 || extent > 1024)
        return 1;

    av_max_alloc(64 * 1024 * 1024);
    Video video;
    if (!video.open(argv[1]))
        return 1;

    Picture best;
    double score = -1;
    for (int percent : {10, 30, 50}) {
        Picture sample;
        if (!video.grab(percent) || !sample.scale(video, extent))
            continue;
        const double contrast = sample.contrast();
        if (contrast > score) {
            score = contrast;
            best = std::move(sample);
        }
        if (score >= 10)
            break;
    }
    return !best.pixels.empty() && best.save(argv[2]) ? 0 : 1;
}
