#include "song_decoder.h"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace pgr4 {
namespace {

class FFmpegDecoder final : public SongDecoder {
 public:
  ~FFmpegDecoder() override {
    swr_free(&resampler_);
    av_frame_free(&frame_);
    av_packet_free(&packet_);
    avcodec_free_context(&codec_);
    avformat_close_input(&format_);
    if (io_) av_freep(&io_->buffer);
    avio_context_free(&io_);
  }

  bool Init(std::vector<uint8_t> file) {
    file_ = std::move(file);
    constexpr int kBuffer = 32 * 1024;
    auto* buffer = static_cast<uint8_t*>(av_malloc(kBuffer));
    if (!buffer) return false;
    io_ = avio_alloc_context(buffer, kBuffer, 0, this, &ReadFile, nullptr, &SeekFile);
    if (!io_) {
      av_free(buffer);
      return false;
    }
    format_ = avformat_alloc_context();
    if (!format_) return false;
    format_->pb = io_;
    if (avformat_open_input(&format_, nullptr, nullptr, nullptr) < 0) return false;  // frees format_ on failure
    if (avformat_find_stream_info(format_, nullptr) < 0) return false;
    const AVCodec* decoder = nullptr;
    stream_ = av_find_best_stream(format_, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (stream_ < 0 || !decoder) return false;
    codec_ = avcodec_alloc_context3(decoder);
    if (!codec_ || avcodec_parameters_to_context(codec_, format_->streams[stream_]->codecpar) < 0 ||
        avcodec_open2(codec_, decoder, nullptr) < 0)
      return false;
    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    if (!packet_ || !frame_ ||
        swr_alloc_set_opts2(&resampler_, &stereo, AV_SAMPLE_FMT_FLTP, kRate, &codec_->ch_layout,
                            codec_->sample_fmt, codec_->sample_rate, 0, nullptr) < 0)
      return false;
    return swr_init(resampler_) >= 0;
  }

  size_t Read(float* left, float* right, size_t count) override {
    size_t done = 0;
    while (done < count) {
      if (at_ == left_.size() && !Decode()) break;
      const size_t n = std::min(count - done, left_.size() - at_);
      std::copy_n(left_.data() + at_, n, left + done);
      std::copy_n(right_.data() + at_, n, right + done);
      at_ += n, done += n;
    }
    return done;
  }

 private:
  static int ReadFile(void* self, uint8_t* to, int size) {
    auto& d = *static_cast<FFmpegDecoder*>(self);
    const size_t n = std::min(size_t(size), d.file_.size() - d.position_);
    if (!n) return AVERROR_EOF;
    std::memcpy(to, d.file_.data() + d.position_, n);
    d.position_ += n;
    return int(n);
  }

  static int64_t SeekFile(void* self, int64_t offset, int whence) {
    auto& d = *static_cast<FFmpegDecoder*>(self);
    const auto size = int64_t(d.file_.size());
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return size;
    if (whence == SEEK_CUR) offset += int64_t(d.position_);
    else if (whence == SEEK_END) offset += size;
    else if (whence != SEEK_SET) return AVERROR(EINVAL);
    if (offset < 0 || offset > size) return AVERROR(EINVAL);
    d.position_ = size_t(offset);
    return offset;
  }

  // Resamples `in` (null: what the resampler still holds) into left_ and right_.
  bool Convert(const AVFrame* in) {
    const int samples = in ? in->nb_samples : 0;
    const int room = swr_get_out_samples(resampler_, samples);
    if (room <= 0) return false;
    left_.resize(size_t(room)), right_.resize(size_t(room));
    uint8_t* out[2] = {reinterpret_cast<uint8_t*>(left_.data()), reinterpret_cast<uint8_t*>(right_.data())};
    const int n = swr_convert(resampler_, out, room, in ? const_cast<const uint8_t**>(in->extended_data) : nullptr, samples);
    left_.resize(size_t(std::max(n, 0))), right_.resize(left_.size());
    return n > 0;
  }

  // The next piece of the song. False at its end.
  bool Decode() {
    at_ = 0;
    left_.clear(), right_.clear();
    while (!ended_) {
      const int got = avcodec_receive_frame(codec_, frame_);
      if (got >= 0) {
        // A song never changes its format; a frame that says so is damaged.
        const bool same = frame_->format == codec_->sample_fmt && frame_->ch_layout.nb_channels == codec_->ch_layout.nb_channels;
        const bool ok = same && Convert(frame_);
        av_frame_unref(frame_);
        if (ok) return true;
      } else if (got == AVERROR(EAGAIN)) {
        const int read = av_read_frame(format_, packet_);
        if (read < 0) avcodec_send_packet(codec_, nullptr);
        else if (packet_->stream_index == stream_) avcodec_send_packet(codec_, packet_);  // damaged ones are left out
        av_packet_unref(packet_);
      } else {
        ended_ = true;
        return Convert(nullptr);
      }
    }
    return false;
  }

  std::vector<uint8_t> file_;
  size_t position_ = 0;
  AVIOContext* io_ = nullptr;
  AVFormatContext* format_ = nullptr;
  AVCodecContext* codec_ = nullptr;
  SwrContext* resampler_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVFrame* frame_ = nullptr;
  int stream_ = -1;
  bool ended_ = false;
  std::vector<float> left_, right_;
  size_t at_ = 0;
};

}  // namespace

std::unique_ptr<SongDecoder> SongDecoder::Open(std::vector<uint8_t> file) {
  av_log_set_level(AV_LOG_QUIET);
  auto decoder = std::make_unique<FFmpegDecoder>();
  if (!decoder->Init(std::move(file))) return nullptr;
  return decoder;
}

}  // namespace pgr4
