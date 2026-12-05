/**
 * @file tests/unit/test_loopback_fixture.cpp
 * @brief Tests for deterministic loopback fixture capability negotiation.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <limits>

// local includes
#include <src/loopback_fixture.h>

namespace {
  /**
   * @brief Construct a supported 720p30 H.264 stream request.
   * @return H.264 stream configuration accepted by the loopback fixture.
   */
  video::config_t supported_video() {
    video::config_t config {};
    config.width = 1280;
    config.height = 720;
    config.framerate = 30;
    config.bitrate = 10000;
    config.videoFormat = video::format_h264;
    return config;
  }

  /**
   * @brief Construct a supported stereo Opus stream request.
   * @return Stereo configuration accepted by the loopback fixture.
   */
  audio::config_t supported_audio() {
    audio::config_t config {};
    config.channels = 2;
    config.packetDuration = 20;
    return config;
  }
}  // namespace

TEST(LoopbackFixtureTest, AcceptsBoundedH264AndStereoOpus) {
  auto video_config = supported_video();
  const auto audio_config = supported_audio();
  EXPECT_TRUE(loopback_fixture::supports(video_config, audio_config));

  video_config.width = 1920;
  video_config.height = 1080;
  video_config.framerate = 60;
  video_config.bitrate = 100000;
  EXPECT_TRUE(loopback_fixture::supports(video_config, audio_config));
}

TEST(LoopbackFixtureTest, RejectsUnsupportedVideoAndOverflowBitrate) {
  auto video_config = supported_video();
  const auto audio_config = supported_audio();
  video_config.bitrate = std::numeric_limits<int>::max();
  EXPECT_FALSE(loopback_fixture::supports(video_config, audio_config));

  video_config = supported_video();
  video_config.videoFormat = video::format_hevc;
  EXPECT_FALSE(loopback_fixture::supports(video_config, audio_config));

  video_config = supported_video();
  video_config.width = 1279;
  EXPECT_FALSE(loopback_fixture::supports(video_config, audio_config));
}

TEST(LoopbackFixtureTest, RejectsUnsupportedAudioLayoutAndDuration) {
  const auto video_config = supported_video();
  auto audio_config = supported_audio();
  audio_config.channels = 6;
  EXPECT_FALSE(loopback_fixture::supports(video_config, audio_config));

  audio_config = supported_audio();
  audio_config.flags.set(audio::config_t::CUSTOM_SURROUND_PARAMS);
  EXPECT_FALSE(loopback_fixture::supports(video_config, audio_config));

  audio_config = supported_audio();
  audio_config.packetDuration = 15;
  EXPECT_FALSE(loopback_fixture::supports(video_config, audio_config));
}
