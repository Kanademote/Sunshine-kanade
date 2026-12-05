/**
 * @file src/loopback_fixture.h
 * @brief Deterministic encoded media source for loopback streaming tests.
 */
#pragma once

#include "audio.h"
#include "video.h"

namespace stream {
  struct session_t;
}

namespace loopback_fixture {
  /**
   * @brief Check whether the deterministic fixture supports the negotiated media settings and encoder.
   *
   * @param video_config Requested encoded video settings.
   * @param audio_config Requested encoded audio settings.
   * @return True when the fixture can produce both media streams.
   */
  bool supports(const video::config_t &video_config, const audio::config_t &audio_config);

  /**
   * @brief Check whether required runtime encoders are available.
   *
   * @return True when FFmpeg exposes libx264 and Opus can initialize a stereo encoder.
   */
  bool available();

  /**
   * @brief Generate and encode a deterministic H.264 desktop pattern until session shutdown.
   *
   * @param mail Mailbox used to publish encoded video packets.
   * @param config Negotiated video settings.
   * @param session Stream session receiving the packets.
   */
  void video(safe::mail_t mail, const video::config_t &config, stream::session_t *session);

  /**
   * @brief Generate and encode deterministic stereo Opus audio until session shutdown.
   *
   * @param mail Mailbox used to publish encoded audio packets.
   * @param config Negotiated audio settings.
   * @param session Stream session receiving the packets.
   */
  void audio(safe::mail_t mail, const audio::config_t &config, stream::session_t *session);
}  // namespace loopback_fixture
