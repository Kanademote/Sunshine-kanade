/**
 * @file src/loopback_fixture.cpp
 * @brief Definitions for deterministic loopback media generation.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

// lib includes
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
}
#include <opus/opus_multistream.h>

// local includes
#include "globals.h"
#include "logging.h"
#include "loopback_fixture.h"
#include "stream.h"
#include "utility.h"

namespace loopback_fixture {
  namespace {
    constexpr int sample_rate = 48000;
    constexpr int max_width = 1920;
    constexpr int max_height = 1080;
    constexpr int max_framerate = 60;
    constexpr int max_bitrate_kbps = 100000;

    /**
     * @brief Validate frame dimensions and cadence accepted by the fixture.
     *
     * @param config Requested video settings.
     * @return True when the frame geometry and cadence are bounded and valid.
     */
    bool supports_video(const video::config_t &config) {
      return config.videoFormat == video::format_h264 &&
             config.dynamicRange == 0 && config.chromaSamplingType == 0 &&
             config.width >= 320 && config.width <= max_width && (config.width % 2) == 0 &&
             config.height >= 180 && config.height <= max_height && (config.height % 2) == 0 &&
             config.framerate >= 1 && config.framerate <= max_framerate &&
             config.bitrate >= 0 && config.bitrate <= max_bitrate_kbps;
    }

    /**
     * @brief Validate a client-requested Opus duration.
     *
     * @param duration Packet duration in milliseconds.
     * @return True when the duration is a supported Opus frame size.
     */
    bool supports_audio_duration(int duration) {
      return duration == 5 || duration == 10 || duration == 20 || duration == 40 || duration == 60;
    }

    /**
     * @brief Generate deterministic stereo PCM samples for one Opus frame.
     *
     * @param samples Interleaved stereo destination samples.
     * @param frame_size Samples per channel.
     * @param sample_index Monotonic sample counter owned by the audio worker.
     */
    void make_tone(std::vector<float> &samples, int frame_size, std::uint64_t &sample_index) {
      constexpr double tau = 6.2831853071795864769;
      constexpr double frequency = 440.0;
      constexpr double amplitude = 0.03;
      for (int i = 0; i < frame_size; ++i, ++sample_index) {
        const auto sample = static_cast<float>(amplitude * std::sin(tau * frequency * sample_index / sample_rate));
        samples[static_cast<std::size_t>(i) * 2] = sample;
        samples[static_cast<std::size_t>(i) * 2 + 1] = sample;
      }
    }

    /**
     * @brief Paint a deterministic color-bar image with a moving white marker.
     *
     * @param frame Writable YUV420P frame.
     * @param frame_index Monotonic frame number.
     */
    void paint_frame(AVFrame *frame, int64_t frame_index) {
      for (int y = 0; y < frame->height; ++y) {
        auto *row = frame->data[0] + y * frame->linesize[0];
        for (int x = 0; x < frame->width; ++x) {
          const int bar = std::min(7, (x * 8) / frame->width);
          row[x] = static_cast<std::uint8_t>(32 + bar * 28 + ((y / 32) % 2) * 4);
        }
      }
      for (int plane = 1; plane < 3; ++plane) {
        for (int y = 0; y < frame->height / 2; ++y) {
          auto *row = frame->data[plane] + y * frame->linesize[plane];
          std::fill_n(row, frame->width / 2, static_cast<std::uint8_t>(plane == 1 ? 96 : 160));
        }
      }

      const int marker_width = std::max(16, frame->width / 24);
      const int marker_height = std::max(16, frame->height / 18);
      const int marker_x = static_cast<int>((frame_index * 7) % std::max(1, frame->width - marker_width));
      const int marker_y = frame->height / 2 - marker_height / 2;
      for (int y = marker_y; y < marker_y + marker_height; ++y) {
        auto *row = frame->data[0] + y * frame->linesize[0];
        std::fill_n(row + marker_x, marker_width, static_cast<std::uint8_t>(235));
      }
    }

    /**
     * @brief Encode generated stereo float PCM as one Opus frame.
     *
     * @param encoder Initialized Opus multistream encoder.
     * @param samples Interleaved stereo float PCM samples.
     * @param frame_size Samples per channel in this packet.
     * @param packet Destination packet buffer.
     * @return Encoded packet byte count or a negative Opus error.
     */
    int encode_packet(OpusMSEncoder *encoder, const std::vector<float> &samples, int frame_size, audio::buffer_t &packet) {
      return opus_multistream_encode_float(encoder, samples.data(), frame_size, packet.begin(), static_cast<opus_int32>(packet.size()));
    }
  }  // namespace

  bool supports(const video::config_t &video_config, const audio::config_t &audio_config) {
    return supports_video(video_config) && audio_config.channels == 2 &&
           !audio_config.flags.test(audio::config_t::CUSTOM_SURROUND_PARAMS) &&
           supports_audio_duration(audio_config.packetDuration);
  }

  bool available() {
    const auto *codec = avcodec_find_encoder_by_name("libx264");
    if (!codec || codec->id != AV_CODEC_ID_H264) {
      return false;
    }
    video::avcodec_ctx_t context {avcodec_alloc_context3(codec)};
    if (!context) {
      return false;
    }
    context->width = 320;
    context->height = 180;
    context->pix_fmt = AV_PIX_FMT_YUV420P;
    context->time_base = AVRational {1, 30};
    context->framerate = AVRational {30, 1};
    context->bit_rate = 250000;
    context->max_b_frames = 0;
    context->thread_count = 1;
    if (avcodec_open2(context.get(), codec, nullptr) < 0) {
      return false;
    }
    const auto &stream = audio::stream_configs[0];
    int opus_error = OPUS_OK;
    util::safe_ptr<OpusMSEncoder, opus_multistream_encoder_destroy> encoder {opus_multistream_encoder_create(
      sample_rate,
      2,
      stream.streams,
      stream.coupledStreams,
      stream.mapping,
      OPUS_APPLICATION_RESTRICTED_LOWDELAY,
      &opus_error
    )};
    return encoder && opus_error == OPUS_OK;
  }

  void video(safe::mail_t mail, const video::config_t &config, stream::session_t *session) {
    auto shutdown = mail->event<bool>(mail::shutdown);
    auto idr = mail->event<bool>(mail::idr);
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    const auto *encoder = avcodec_find_encoder_by_name("libx264");
    if (!encoder || encoder->id != AV_CODEC_ID_H264) {
      BOOST_LOG(error) << "Loopback fixture requires the FFmpeg libx264 H.264 encoder";
      stream::session::stop(*session);
      return;
    }

    video::avcodec_ctx_t context {avcodec_alloc_context3(encoder)};
    if (!context) {
      BOOST_LOG(error) << "Could not allocate loopback fixture H.264 encoder context";
      stream::session::stop(*session);
      return;
    }
    context->width = config.width;
    context->height = config.height;
    context->pix_fmt = AV_PIX_FMT_YUV420P;
    context->time_base = AVRational {1, config.framerate};
    context->framerate = AVRational {config.framerate, 1};
    context->bit_rate = std::max<int64_t>(250000, static_cast<int64_t>(config.bitrate) * 1000);
    context->gop_size = config.framerate;
    context->max_b_frames = 0;
    context->thread_count = 1;
    av_opt_set(context->priv_data, "preset", "ultrafast", 0);
    av_opt_set(context->priv_data, "tune", "zerolatency", 0);
    av_opt_set(context->priv_data, "x264-params", "repeat-headers=1:scenecut=0", 0);
    const int open_result = avcodec_open2(context.get(), encoder, nullptr);
    if (open_result < 0) {
      char error_message[AV_ERROR_MAX_STRING_SIZE] {};
      av_strerror(open_result, error_message, sizeof(error_message));
      BOOST_LOG(error) << "Could not initialize loopback fixture H.264 encoder: " << error_message;
      stream::session::stop(*session);
      return;
    }

    video::avcodec_frame_t frame {av_frame_alloc()};
    if (!frame) {
      BOOST_LOG(error) << "Could not allocate loopback fixture H.264 frame";
      stream::session::stop(*session);
      return;
    }
    frame->format = context->pix_fmt;
    frame->width = context->width;
    frame->height = context->height;
    if (av_frame_get_buffer(frame.get(), 32) < 0) {
      BOOST_LOG(error) << "Could not allocate loopback fixture H.264 frame buffer";
      stream::session::stop(*session);
      return;
    }

    auto next_frame = std::chrono::steady_clock::now();
    const auto start_time = next_frame;
    const auto frame_period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / config.framerate));
    std::int64_t frame_index = 0;
    while (!shutdown->peek()) {
      next_frame += frame_period;
      const bool force_idr = frame_index == 0 || (frame_index % context->gop_size) == 0 || idr->peek();
      if (force_idr && idr->peek()) {
        idr->pop();
      }
      if (av_frame_make_writable(frame.get()) < 0) {
        BOOST_LOG(error) << "Could not prepare loopback fixture H.264 frame";
        stream::session::stop(*session);
        return;
      }
      paint_frame(frame.get(), frame_index);
      frame->pts = frame_index;
      frame->pict_type = force_idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
      const int send_result = avcodec_send_frame(context.get(), frame.get());
      if (send_result < 0) {
        char error_message[AV_ERROR_MAX_STRING_SIZE] {};
        av_strerror(send_result, error_message, sizeof(error_message));
        BOOST_LOG(error) << "Could not send loopback fixture H.264 frame: " << error_message;
        stream::session::stop(*session);
        return;
      }

      video::packet_raw_avcodec packet {};
      if (!packet.av_packet) {
        BOOST_LOG(error) << "Could not allocate loopback fixture H.264 packet";
        stream::session::stop(*session);
        return;
      }
      int result = 0;
      while ((result = avcodec_receive_packet(context.get(), packet.av_packet)) == 0) {
        std::vector<std::uint8_t> bytes(packet.av_packet->data, packet.av_packet->data + packet.av_packet->size);
        auto output = std::make_unique<video::packet_raw_generic>(
          std::move(bytes),
          packet.frame_index(),
          packet.is_idr()
        );
        output->channel_data = session;
        output->frame_timestamp = start_time + frame_period * packet.frame_index();
        packets->raise(std::move(output));
        av_packet_unref(packet.av_packet);
      }
      if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
        char error_message[AV_ERROR_MAX_STRING_SIZE] {};
        av_strerror(result, error_message, sizeof(error_message));
        BOOST_LOG(error) << "Could not receive loopback fixture H.264 packet: " << error_message;
        stream::session::stop(*session);
        return;
      }
      ++frame_index;
      std::this_thread::sleep_until(next_frame);
    }
  }

  void audio(safe::mail_t mail, const audio::config_t &config, stream::session_t *session) {
    auto shutdown = mail->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);
    const auto &stream = audio::stream_configs[0];
    int opus_error = OPUS_OK;
    util::safe_ptr<OpusMSEncoder, opus_multistream_encoder_destroy> encoder {opus_multistream_encoder_create(
      sample_rate,
      2,
      stream.streams,
      stream.coupledStreams,
      stream.mapping,
      OPUS_APPLICATION_RESTRICTED_LOWDELAY,
      &opus_error
    )};
    if (!encoder || opus_error != OPUS_OK) {
      BOOST_LOG(error) << "Could not initialize loopback fixture Opus encoder: " << opus_strerror(opus_error);
      stream::session::stop(*session);
      return;
    }
    opus_error = opus_multistream_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(stream.bitrate));
    if (opus_error != OPUS_OK) {
      BOOST_LOG(error) << "Could not configure loopback fixture Opus bitrate: " << opus_strerror(opus_error);
      stream::session::stop(*session);
      return;
    }
    opus_error = opus_multistream_encoder_ctl(encoder.get(), OPUS_SET_VBR(0));
    if (opus_error != OPUS_OK) {
      BOOST_LOG(error) << "Could not configure loopback fixture Opus VBR: " << opus_strerror(opus_error);
      stream::session::stop(*session);
      return;
    }
    const int frame_size = config.packetDuration * sample_rate / 1000;
    std::vector<float> samples(static_cast<std::size_t>(frame_size) * 2);
    std::uint64_t sample_index = 0;
    const auto packet_period = std::chrono::milliseconds(config.packetDuration);
    auto next_packet = std::chrono::steady_clock::now();
    while (!shutdown->peek()) {
      next_packet += packet_period;
      make_tone(samples, frame_size, sample_index);
      audio::buffer_t packet {1400};
      const int bytes = encode_packet(encoder.get(), samples, frame_size, packet);
      if (bytes <= 0) {
        BOOST_LOG(error) << "Could not encode loopback fixture Opus packet: " << opus_strerror(bytes);
        stream::session::stop(*session);
        return;
      }
      packet.fake_resize(static_cast<std::size_t>(bytes));
      packets->raise(session, std::move(packet));
      std::this_thread::sleep_until(next_packet);
    }
  }
}  // namespace loopback_fixture
