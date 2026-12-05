/**
 * @file tests/unit/test_loopback_ingest.cpp
 * @brief Tests for controller-side encoded media framing and delivery.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

// local includes
#include "src/audio.h"
#include "src/loopback_ingest.h"
#include "src/video.h"

namespace {
  using loopback_ingest::header_size;
  using loopback_ingest::header_t;
  using loopback_ingest::kind;
  using loopback_ingest::make_record;
  using loopback_ingest::max_audio_bytes;
  using loopback_ingest::max_video_bytes;
  using loopback_ingest::parse_header;
  using loopback_ingest::source_t;
  using namespace std::chrono_literals;

  const std::vector<std::uint8_t> restart_au {0, 0, 0, 1, 0x67, 0x80, 0, 0, 1, 0x68, 0x80, 0, 0, 0, 1, 0x65, 0x80};
  const std::vector<std::uint8_t> idr_au {0, 0, 1, 0x65, 0x80};
  const std::vector<std::uint8_t> delta_au {0, 0, 1, 0x41, 0x80};
  const std::vector<std::uint8_t> stereo_opus {0x8c, 0xff};

  /** @brief Construct framing for a test payload. */
  header_t describe(kind type, bool key, const std::vector<std::uint8_t> &bytes, std::uint32_t timestamp = 0) {
    return {type, key, static_cast<std::uint32_t>(bytes.size()), timestamp};
  }

  /** @brief Offer a validated test payload to the media source. */
  bool offer(source_t &source, kind type, bool key, const std::vector<std::uint8_t> &bytes, std::uint32_t timestamp) {
    auto record = make_record(describe(type, key, bytes, timestamp), bytes);
    return record && source.offer(std::move(*record));
  }
}  // namespace

TEST(LoopbackIngestTest, ChecksHeaderBeforeAllocatingPayload) {
  std::array<std::uint8_t, header_size> wire {'R', 'D', 'M', '1', 1, 1, 0, 0, 0, 0, 0x40, 0, 0x78, 0x56, 0x34, 0x12};
  const auto video_header = parse_header(wire);
  ASSERT_TRUE(video_header);
  EXPECT_EQ(video_header->type, kind::video);
  EXPECT_TRUE(video_header->key);
  EXPECT_EQ(video_header->bytes, max_video_bytes);
  EXPECT_EQ(video_header->timestamp_ms, 0x12345678u);

  for (const int index : {0, 4, 5, 6, 7, 8}) {
    auto invalid = wire;
    invalid[index] = 3;
    EXPECT_FALSE(parse_header(invalid)) << "header byte " << index;
  }
  wire[10] = 0;
  EXPECT_FALSE(parse_header(wire));
  wire[4] = 2;
  wire[8] = 0xfb;
  wire[9] = 4;
  EXPECT_FALSE(parse_header(wire));
  wire[5] = 0;
  const auto audio_header = parse_header(wire);
  ASSERT_TRUE(audio_header);
  EXPECT_EQ(audio_header->type, kind::audio);
  EXPECT_EQ(audio_header->bytes, max_audio_bytes);
  ++wire[8];
  EXPECT_FALSE(parse_header(wire));
}

TEST(LoopbackIngestTest, RejectsBadFramingAndDistinguishesDecoderRestart) {
  const auto restart = make_record(describe(kind::video, true, restart_au), restart_au);
  ASSERT_TRUE(restart);
  EXPECT_TRUE(restart->restart_point);
  const auto idr = make_record(describe(kind::video, true, idr_au), idr_au);
  ASSERT_TRUE(idr);
  EXPECT_FALSE(idr->restart_point);
  EXPECT_FALSE(make_record(describe(kind::video, false, idr_au), idr_au));
  EXPECT_FALSE(make_record(describe(kind::video, true, restart_au), idr_au));
  const std::array<std::vector<std::uint8_t>, 6> malformed_access_units {{
    {1, 0, 0, 1, 0x65, 0x80},
    {0, 0, 1, 0x65},
    {0, 0, 1, 0xe5, 0x80},
    {0, 0, 1, 0x65, 0x80, 0, 0, 1, 0x41, 0x80},
    {0, 0, 1, 0x65, 0, 0, 1, 0x65, 0x80},
    {0, 0, 1, 0x65, 0, 0, 0, 1, 0x65, 0x80},
  }};
  for (const auto &malformed : malformed_access_units) {
    EXPECT_FALSE(make_record(describe(kind::video, true, malformed), malformed));
  }
  EXPECT_TRUE(make_record(describe(kind::audio, false, stereo_opus), stereo_opus));
  EXPECT_FALSE(make_record({kind::audio, false, 2, 0}, {0x88, 0xff}));  // Mono TOC.
  EXPECT_FALSE(make_record({kind::audio, false, 1, 0}, {0x8f}));  // Missing frame count.
}

TEST(LoopbackIngestTest, FiltersPreHandshakeAndDoesNotSynthesizeAudio) {
  source_t source;
  ASSERT_TRUE(offer(source, kind::video, true, restart_au, 0));
  ASSERT_TRUE(source.claim());
  EXPECT_FALSE(source.claim());
  source.ready(kind::video);
  source.ready(kind::audio);
  ASSERT_TRUE(offer(source, kind::video, false, delta_au, 20));
  ASSERT_TRUE(offer(source, kind::video, true, idr_au, 30));
  EXPECT_FALSE(source.take(kind::video, 0ms));
  ASSERT_TRUE(offer(source, kind::audio, false, stereo_opus, 40));
  EXPECT_FALSE(source.take(kind::audio, 0ms));
  ASSERT_TRUE(offer(source, kind::video, true, restart_au, 100));
  auto first = source.take(kind::video, 0ms);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->payload, restart_au);
  EXPECT_FALSE(source.origin());
  source.begin_video(first->header.timestamp_ms);
  source.begin_video(200);
  EXPECT_EQ(source.origin(), 100u);
  EXPECT_FALSE(source.take(kind::audio, 0ms));
  ASSERT_TRUE(offer(source, kind::audio, false, stereo_opus, 90));
  EXPECT_FALSE(source.take(kind::audio, 0ms));
  ASSERT_TRUE(offer(source, kind::audio, false, stereo_opus, 105));
  EXPECT_FALSE(offer(source, kind::audio, false, stereo_opus, 104));
  auto sound = source.take(kind::audio, 0ms);
  ASSERT_TRUE(sound);
  EXPECT_EQ(sound->header.timestamp_ms, 105u);
  EXPECT_EQ(sound->payload, stereo_opus);
  source.close();
  EXPECT_FALSE(source.claim());
  EXPECT_FALSE(offer(source, kind::video, true, restart_au, 200));
  EXPECT_FALSE(source.take(kind::video, 0ms));
}

TEST(LoopbackIngestTest, RecoversAtAQueuedOrFutureSelfContainedKeyframe) {
  source_t source;
  ASSERT_TRUE(source.claim());
  source.ready(kind::video);
  ASSERT_TRUE(offer(source, kind::video, true, restart_au, 100));
  ASSERT_TRUE(source.take(kind::video, 0ms));
  for (std::uint32_t i = 1; i <= 5; ++i) {
    ASSERT_TRUE(offer(source, kind::video, false, delta_au, 100 + i));
  }
  EXPECT_FALSE(source.take(kind::video, 0ms));
  ASSERT_TRUE(offer(source, kind::video, true, idr_au, 106));
  EXPECT_FALSE(source.take(kind::video, 0ms));
  ASSERT_TRUE(offer(source, kind::video, true, restart_au, 107));
  ASSERT_TRUE(source.take(kind::video, 0ms));
  ASSERT_TRUE(offer(source, kind::video, false, delta_au, 108));
  ASSERT_TRUE(offer(source, kind::video, true, restart_au, 109));
  source.recover_video();
  auto resumed = source.take(kind::video, 0ms);
  ASSERT_TRUE(resumed);
  EXPECT_EQ(resumed->header.timestamp_ms, 109u);
}

TEST(LoopbackIngestTest, SharedPacketQueueRejectsOverflowWithoutDiscardingOlderFrames) {
  safe::queue_t<int> queue {2};
  ASSERT_TRUE(queue.try_raise(1, 7));
  EXPECT_FALSE(queue.try_raise(1, 8));
  EXPECT_EQ(queue.pop(0ms), 7);
  ASSERT_TRUE(queue.try_raise(3, 9));
  ASSERT_TRUE(queue.try_raise(3, 10));
  EXPECT_FALSE(queue.try_raise(3, 11));
  EXPECT_EQ(queue.pop(0ms), 9);
  EXPECT_EQ(queue.pop(0ms), 10);
  queue.stop();
  EXPECT_FALSE(queue.try_raise(3, 12));
}

TEST(LoopbackIngestTest, AcceptsOnlyTheFixedEncodedPlaybackProfile) {
  video::config_t picture {};
  picture.width = 1280;
  picture.height = 720;
  picture.framerate = 30;
  picture.videoFormat = video::format_h264;
  audio::config_t sound {.packetDuration = 5, .channels = 2, .mask = 0x3};
  EXPECT_TRUE(loopback_ingest::supports(picture, sound));
  picture.bitrate = 10001;
  EXPECT_TRUE(loopback_ingest::supports(picture, sound));
  picture.framerate = 60;
  EXPECT_FALSE(loopback_ingest::supports(picture, sound));
  picture.framerate = 30;
  picture.videoFormat = video::format_hevc;
  EXPECT_FALSE(loopback_ingest::supports(picture, sound));
  picture.videoFormat = video::format_h264;
  sound.flags[audio::config_t::CUSTOM_SURROUND_PARAMS] = true;
  EXPECT_FALSE(loopback_ingest::supports(picture, sound));
  sound.flags[audio::config_t::CUSTOM_SURROUND_PARAMS] = false;
  sound.packetDuration = 7;
  EXPECT_FALSE(loopback_ingest::supports(picture, sound));
}
