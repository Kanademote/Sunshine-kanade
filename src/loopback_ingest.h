/**
 * @file src/loopback_ingest.h
 * @brief Encoded media ingress from a private, inherited stdin pipe.
 */
#pragma once

// standard includes
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

// local includes
#include "thread_safe.h"

namespace audio {
  struct config_t;
}

namespace stream {
  struct session_t;
}

namespace video {
  struct config_t;
}

namespace loopback_ingest {
  inline constexpr std::size_t header_size = 16;  ///< RDM1 header bytes.
  inline constexpr std::size_t max_video_bytes = 4 * 1024 * 1024;  ///< Maximum encoded H.264 AU size.
  inline constexpr std::size_t max_audio_bytes = 1275;  ///< Maximum encoded stereo Opus packet size.

  /** @brief Media types carried by the RDM1 byte stream. */
  enum class kind : std::uint8_t {
    video = 1,  ///< One H.264 Annex B access unit.
    audio = 2,  ///< One stereo Opus packet.
  };

  /** @brief Validated fixed-size wire header without its encoded payload. */
  struct header_t {
    kind type;  ///< Media type.
    bool key;  ///< Producer marks a video IDR.
    std::uint32_t bytes;  ///< Encoded payload size in bytes.
    std::uint32_t timestamp_ms;  ///< Timestamp from the first source sample.
  };

  /** @brief Validated record owned by the receiving source. */
  struct record_t {
    header_t header;  ///< Decoded framing information.
    std::vector<std::uint8_t> payload;  ///< Encoded bytes, never decoded or modified here.
    bool restart_point;  ///< The AU contains SPS and PPS before the first IDR slice.
  };

  /**
   * @brief Parse a little-endian RDM1 header without allocating payload storage.
   * @param bytes Exactly 16 wire bytes.
   * @return Decoded header or no value on invalid framing.
   */
  std::optional<header_t> parse_header(std::span<const std::uint8_t, header_size> bytes);

  /**
   * @brief Validate elementary stream framing and identify a decoder restart point.
   * @param header Validated header for the payload.
   * @param payload Exactly the encoded bytes declared by the header.
   * @return A valid owned record or no value on inconsistent or unsupported media.
   */
  std::optional<record_t> make_record(header_t header, std::vector<std::uint8_t> payload);

  /**
   * @brief Check that a client requests the fixed controller playback profile.
   * @param video_config Requested video settings (bitrate is set by the producer).
   * @param audio_config Requested audio settings, even for video-only sources.
   * @return True for 720p30 H.264 SDR with stereo audio of a supported duration.
   */
  bool supports(const ::video::config_t &video_config, const ::audio::config_t &audio_config);

  /**
   * @brief Bounded, single-session media source. Pre-handshake records are discarded.
   * @details Overflow on video drops the queued GOP and waits for a new self-contained IDR.
   * Audio overflow discards the oldest packet. NO audio is synthesized.
   */
  class source_t {
  public:
    /** @brief Claim the one allowed session; return false on any second claim. */
    bool claim();

    /** @brief Begin buffering the given media kind after its UDP endpoint has been authenticated. @param type Media kind. */
    void ready(kind type);

    /**
     * @brief Offer one validated media record to the active session.
     * @param record Record to queue or discard if not yet usable.
     * @return False when the source is closed or a timestamp moves backwards for this kind.
     */
    bool offer(record_t record);

    /**
     * @brief Consume a queued record or return on timeout or source close.
     * @param type Media kind to consume.
     * @param wait Maximum wait for a queued record.
     * @return Next record or no value when none is ready.
     */
    std::optional<record_t> take(kind type, std::chrono::milliseconds wait);

    /** @brief Discard dependent video up to the next queued or incoming self-contained IDR. */
    void recover_video();

    /** @brief Close the source, discard queued data, and wake both consumers. */
    void close();

    /** @brief Return the timestamp of the first usable video IDR, if any. */
    std::optional<std::uint32_t> origin();

    /** @brief Fix the timeline at the first queued video IDR. @param timestamp Source milliseconds for that IDR. */
    void begin_video(std::uint32_t timestamp);

  private:
    /** @brief Media queue and producer ordering state for one stream kind. */
    struct lane_t {
      std::deque<record_t> pending;  ///< Buffered records.
      std::optional<std::uint32_t> last_timestamp;  ///< Last accepted input timestamp.
      bool ready = false;  ///< Session endpoint is ready.
    };

    std::mutex mutex;  ///< Protects both queues and the session lifecycle.
    std::condition_variable changed;  ///< Wakes consumers on new records or close.
    lane_t video_lane;  ///< Video track.
    lane_t audio_lane;  ///< Audio track.
    std::optional<std::uint32_t> video_origin;  ///< Timeline origin after the first usable IDR.
    bool video_needs_idr = true;  ///< Drop dependent frames until a decoder restart point.
    bool claimed = false;  ///< Monotonic single-session latch.
    bool closed = false;  ///< No records accepted after shutdown.
  };

  /**
   * @brief Read the inherited Windows stdin pipe until shutdown, EOF, or malformed input.
   * @return Reader thread or an empty thread if stdin is not a pipe or the platform is unsupported.
   */
  std::jthread start_pipe();

  /** @brief Claim the process-wide pipe for a single authenticated RTSP ANNOUNCE. @return Whether a claim was granted. */
  bool claim_session();

  /** @brief Close ingress and request process shutdown when the claimed session stops. */
  void stop_session();

  /**
   * @brief Feed pre-encoded H.264 AUs to the existing GameStream packetizer.
   * @param mail Session mailbox used for shutdown and decoder refresh events.
   * @param session Session that owns the video endpoint.
   * @param max_payload Largest AU the current GameStream packetization can represent.
   */
  void video(safe::mail_t mail, stream::session_t *session, std::size_t max_payload);

  /**
   * @brief Feed real stereo Opus to the existing GameStream packetizer when available.
   * @param mail Session mailbox used for shutdown.
   * @param session Session that owns the audio endpoint.
   * @param packet_duration Negotiated packet duration in milliseconds.
   */
  void audio(safe::mail_t mail, stream::session_t *session, int packet_duration);
}  // namespace loopback_ingest
