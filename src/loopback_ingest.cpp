/**
 * @file src/loopback_ingest.cpp
 * @brief Windows loopback GameStream feed of inherited, framed pre-encoded media.
 */
#include "loopback_ingest.h"

// standard includes
#include <algorithm>
#include <array>
#include <exception>
#include <utility>

// lib includes
#include <opus/opus.h>

// local includes
#include "audio.h"
#include "entry_handler.h"
#include "globals.h"
#include "logging.h"
#include "stream_broker.h"
#include "video.h"

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  #include <windows.h>
#endif

namespace loopback_ingest {
  using namespace std::chrono_literals;

  namespace {
    constexpr std::size_t video_queue_limit = 4;
    constexpr std::size_t audio_queue_limit = 16;
    constexpr int opus_sample_rate = 48000;
    constexpr auto consumer_wait = 20ms;
    source_t source;

    /** @brief Read an unaligned little-endian 32-bit field. @param bytes Four input bytes. @return Decoded value. */
    std::uint32_t read_u32(std::span<const std::uint8_t, 4> bytes) {
      return std::uint32_t {bytes[0]} | (std::uint32_t {bytes[1]} << 8) |
             (std::uint32_t {bytes[2]} << 16) | (std::uint32_t {bytes[3]} << 24);
    }

    /**
     * @brief Find a three- or four-byte Annex B start code.
     * @param data Access-unit bytes.
     * @param from Start of the search.
     * @return Offset of the NAL header or no value.
     */
    std::optional<std::size_t> nal_start(std::span<const std::uint8_t> data, std::size_t from) {
      for (auto i = from; i + 2 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
          return i + 3;
        }
      }
      return std::nullopt;
    }

    /** @brief Check the RDM1 payload bound for a media kind. @param header Input record header. @return Whether the size and flags are supported. */
    bool valid_header(header_t header) {
      return header.bytes > 0 && ((header.type == kind::video && header.bytes <= max_video_bytes) ||
                                  (header.type == kind::audio && !header.key && header.bytes <= max_audio_bytes));
    }
  }  // namespace

  std::optional<header_t> parse_header(std::span<const std::uint8_t, header_size> bytes) {
    constexpr std::array<std::uint8_t, 4> magic {'R', 'D', 'M', '1'};
    if (!std::equal(magic.begin(), magic.end(), bytes.begin()) || (bytes[5] & ~1u) || bytes[6] || bytes[7]) {
      return std::nullopt;
    }
    header_t header {static_cast<kind>(bytes[4]), bytes[5] == 1, read_u32(bytes.subspan<8, 4>()), read_u32(bytes.subspan<12, 4>())};
    return valid_header(header) ? std::optional {header} : std::nullopt;
  }

  std::optional<record_t> make_record(header_t header, std::vector<std::uint8_t> payload) {
    if (!valid_header(header) || payload.size() != header.bytes) {
      return std::nullopt;
    }
    if (header.type == kind::audio) {
      std::array<const unsigned char *, 48> frames {};
      std::array<opus_int16, 48> lengths {};
      if (opus_packet_get_nb_channels(payload.data()) != 2 || opus_packet_parse(payload.data(), static_cast<opus_int32>(payload.size()), nullptr, frames.data(), lengths.data(), nullptr) <= 0) {
        return std::nullopt;
      }
      return record_t {header, std::move(payload), false};
    }

    const auto data = std::span<const std::uint8_t> {payload};
    auto nal = nal_start(data, 0);
    if (!nal || *nal > 4 || (*nal == 4 && data.front() != 0)) {
      return std::nullopt;
    }
    bool sps = false;
    bool pps = false;
    bool idr = false;
    bool vcl = false;
    bool restart = false;
    while (nal) {
      if (*nal + 1 >= data.size() || (data[*nal] & 0x80)) {
        return std::nullopt;
      }
      const auto type = data[*nal] & 0x1f;
      const auto next = nal_start(data, *nal + 1);
      const bool empty_nal = next && (*next <= *nal + 4 || (*next == *nal + 5 && data[*nal + 1] == 0));
      if (type == 0 || type >= 24 || empty_nal) {
        return std::nullopt;
      }
      if (!vcl) {
        sps |= type == 7;
        pps |= type == 8;
      }
      if (type == 1 || type == 5) {
        if (vcl && idr != (type == 5)) {
          return std::nullopt;
        }
        if (!vcl) {
          idr = type == 5;
          restart = idr && sps && pps;
          vcl = true;
        }
      }
      nal = next;
    }
    if (!vcl || idr != header.key) {
      return std::nullopt;
    }
    return record_t {header, std::move(payload), restart};
  }

  bool supports(const ::video::config_t &video_config, const ::audio::config_t &audio_config) {
    const auto duration = audio_config.packetDuration;
    return video_config.width == 1280 && video_config.height == 720 && video_config.framerate == 30 &&
           video_config.videoFormat == ::video::format_h264 && video_config.dynamicRange == 0 && video_config.chromaSamplingType == 0 &&
           audio_config.channels == 2 && !audio_config.flags[::audio::config_t::CUSTOM_SURROUND_PARAMS] &&
           (duration == 5 || duration == 10 || duration == 20 || duration == 40 || duration == 60);
  }

  bool source_t::claim() {
    std::lock_guard lock {mutex};
    if (claimed || closed) {
      return false;
    }
    claimed = true;
    return true;
  }

  void source_t::ready(kind type) {
    std::lock_guard lock {mutex};
    if (claimed && !closed) {
      (type == kind::video ? video_lane : audio_lane).ready = true;
    }
  }

  bool source_t::offer(record_t record) {
    std::lock_guard lock {mutex};
    if (closed) {
      return false;
    }
    const bool video = record.header.type == kind::video;
    auto &lane = video ? video_lane : audio_lane;
    const auto timestamp = record.header.timestamp_ms;
    if (lane.last_timestamp && timestamp < *lane.last_timestamp) {
      return false;
    }
    lane.last_timestamp = timestamp;
    if (!lane.ready) {
      return true;
    }
    if (video) {
      if (lane.pending.size() >= video_queue_limit) {
        lane.pending.clear();
        video_needs_idr = true;
      }
      if (video_needs_idr) {
        if (!record.restart_point) {
          return true;
        }
        video_needs_idr = false;
      }
    } else {
      if (!video_origin || timestamp < *video_origin) {
        return true;
      }
      if (lane.pending.size() >= audio_queue_limit) {
        lane.pending.pop_front();
      }
    }
    lane.pending.push_back(std::move(record));
    changed.notify_all();
    return true;
  }

  std::optional<record_t> source_t::take(kind type, std::chrono::milliseconds wait) {
    std::unique_lock lock {mutex};
    auto &pending = (type == kind::video ? video_lane : audio_lane).pending;
    changed.wait_for(lock, wait, [&] {
      return closed || !pending.empty();
    });
    if (closed || pending.empty()) {
      return std::nullopt;
    }
    auto record = std::move(pending.front());
    pending.pop_front();
    return record;
  }

  void source_t::recover_video() {
    std::lock_guard lock {mutex};
    // Preserve a restart point if already queued, without sending its predecessors.
    while (!video_lane.pending.empty() && !video_lane.pending.front().restart_point) {
      video_lane.pending.pop_front();
    }
    video_needs_idr = video_lane.pending.empty();
  }

  void source_t::close() {
    std::lock_guard lock {mutex};
    closed = true;
    video_lane.pending.clear();
    audio_lane.pending.clear();
    changed.notify_all();
  }

  std::optional<std::uint32_t> source_t::origin() {
    std::lock_guard lock {mutex};
    return video_origin;
  }

  void source_t::begin_video(std::uint32_t timestamp) {
    std::lock_guard lock {mutex};
    if (!closed && !video_origin) {
      video_origin = timestamp;
    }
  }

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  namespace {
    /** @brief Outcome of a bounded, cancelable pipe read. */
    enum class read_result {
      ok,  ///< All bytes were read.
      eof,  ///< EOF on a record boundary.
      stopped,  ///< Process shutdown requested.
      invalid,  ///< Pipe error or truncation.
    };

    /**
     * @brief Read exactly one field from the inherited pipe without blocking on an idle producer.
     * @param pipe Process stdin, verified as an anonymous byte-mode pipe.
     * @param buffer Span to fill.
     * @param stopped Predicate for process or reader shutdown.
     * @return Bounded pipe read outcome.
     */
    read_result read_exact(HANDLE pipe, std::span<std::uint8_t> buffer, const auto &stopped) {
      const auto size = buffer.size();
      while (!buffer.empty()) {
        if (stopped()) {
          return read_result::stopped;
        }
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
          return GetLastError() == ERROR_BROKEN_PIPE && buffer.size() == size ? read_result::eof : read_result::invalid;
        }
        if (available == 0) {
          std::this_thread::sleep_for(2ms);
          continue;
        }
        DWORD received = 0;
        const auto count = static_cast<DWORD>(std::min<std::size_t>({buffer.size(), available, 64 * 1024}));
        std::uint32_t broker_count = 0;
        const bool read_ok = stream_broker::uses_broker_media() ?
                               stream_broker::media_io(pipe, buffer.data(), count, broker_count, false) :
                               ReadFile(pipe, buffer.data(), count, &received, nullptr) != 0;
        if (stream_broker::uses_broker_media()) {
          received = broker_count;
        }
        if (!read_ok || received == 0) {
          return read_result::invalid;
        }
        buffer = buffer.subspan(received);
      }
      return read_result::ok;
    }
  }  // namespace
#endif

  std::jthread start_pipe() {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    const HANDLE pipe = GetStdHandle(STD_INPUT_HANDLE);
    DWORD flags = 0;
    // Windows anonymous pipes are byte-mode named-pipe kernel objects with a generated name.
    // Never open an endpoint: only use the already inherited read handle.
    if (!pipe || pipe == INVALID_HANDLE_VALUE || GetFileType(pipe) != FILE_TYPE_PIPE || !GetNamedPipeInfo(pipe, &flags, nullptr, nullptr, nullptr) || (flags & PIPE_TYPE_MESSAGE) || !PeekNamedPipe(pipe, nullptr, 0, nullptr, nullptr, nullptr)) {
      return {};
    }
    return std::jthread {[pipe](std::stop_token stop) {
      auto shutdown = mail::man->event<bool>(mail::shutdown);
      const auto stopped = [&] {
        return stop.stop_requested() || shutdown->view(0ms);
      };
      auto finish = util::fail_guard([&] {
        shutdown->raise(true);
        source.close();
      });
      if (stream_broker::uses_broker_media() && !stream_broker::wait_media_gate()) {
        return;
      }
      try {
        while (!stopped()) {
          std::array<std::uint8_t, header_size> bytes {};
          const auto first = read_exact(pipe, bytes, stopped);
          if (first == read_result::eof || first == read_result::stopped) {
            return;
          }
          const auto header = first == read_result::ok ? parse_header(bytes) : std::nullopt;
          if (!header) {
            break;
          }
          std::vector<std::uint8_t> payload(header->bytes);
          const auto second = read_exact(pipe, payload, stopped);
          if (second == read_result::stopped) {
            return;
          }
          auto record = second == read_result::ok ? make_record(*header, std::move(payload)) : std::nullopt;
          if (!record || !source.offer(std::move(*record))) {
            break;
          }
        }
      } catch (const std::exception &) {
        // The producer's bytes and exceptions must not appear in logs.
      }
      if (!stopped()) {
        BOOST_LOG(error) << "Loopback GameStream ingest: invalid or truncated media record";
        lifetime::desired_exit_code.store(1);
      }
    }};
#else
    return {};
#endif
  }

  bool claim_session() {
    return source.claim();
  }

  void stop_session() {
    mail::man->event<bool>(mail::shutdown)->raise(true);
    source.close();
  }

  void video(safe::mail_t mail, stream::session_t *session, std::size_t max_payload) {
    auto shutdown = mail->event<bool>(mail::shutdown);
    auto global_shutdown = mail::man->event<bool>(mail::shutdown);
    auto idr = mail->event<bool>(mail::idr);
    auto packets = mail::man->queue<::video::packet_t>(mail::video_packets);
    source.ready(kind::video);
    auto epoch = std::chrono::steady_clock::now();
    std::int64_t frame_index = 0;
    while (!shutdown->view(0ms) && !global_shutdown->view(0ms)) {
      if (idr->try_pop()) {
        source.recover_video();
      }
      if (auto record = source.take(kind::video, consumer_wait)) {
        if (record->payload.size() > max_payload) {
          source.recover_video();
          continue;
        }
        const auto timestamp = record->header.timestamp_ms;
        const auto origin = source.origin().value_or(timestamp);
        const auto arrival = std::chrono::steady_clock::now();
        if (frame_index == 0) {
          epoch = arrival;
        }
        auto packet = std::make_unique<::video::packet_raw_generic>(std::move(record->payload), frame_index + 1, record->header.key);
        packet->channel_data = session;
        packet->frame_timestamp = epoch + std::chrono::milliseconds(timestamp - origin);
        if (!packets->try_raise(video_queue_limit, std::move(packet))) {
          source.recover_video();
          continue;
        }
        if (frame_index == 0) {
          source.begin_video(timestamp);
        }
        ++frame_index;
      }
    }
  }

  void audio(safe::mail_t mail, stream::session_t *session, int packet_duration) {
    auto shutdown = mail->event<bool>(mail::shutdown);
    auto global_shutdown = mail::man->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<::audio::packet_t>(mail::audio_packets);
    source.ready(kind::audio);
    bool warned = false;
    while (!shutdown->view(0ms) && !global_shutdown->view(0ms)) {
      if (auto record = source.take(kind::audio, consumer_wait)) {
        const auto bytes = static_cast<opus_int32>(record->payload.size());
        const auto samples = opus_packet_get_nb_samples(record->payload.data(), bytes, opus_sample_rate);
        if (samples != packet_duration * opus_sample_rate / 1000) {
          if (!warned) {
            BOOST_LOG(warning) << "Loopback GameStream ingest: Opus packet duration differs from the negotiated duration";
            warned = true;
          }
          continue;
        }
        // GameStream audio FEC encodes equal-length shards. Pad within the Opus container
        // (not with synthetic samples) so real variable-length payloads can use the same path.
        ::audio::buffer_t packet {max_audio_bytes};
        std::copy(record->payload.begin(), record->payload.end(), packet.begin());
        if (opus_packet_pad(packet.begin(), bytes, static_cast<opus_int32>(packet.size())) != OPUS_OK) {
          continue;
        }
        if (const auto origin = source.origin()) {
          packets->try_raise(audio_queue_limit, session, std::move(packet), record->header.timestamp_ms - *origin);
        }
      }
    }
  }
}  // namespace loopback_ingest
