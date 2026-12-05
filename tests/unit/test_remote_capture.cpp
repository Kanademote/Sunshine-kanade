/**
 * @file tests/unit/test_remote_capture.cpp
 * @brief Tests for remote capture RDM1 framing using only in-memory H.264 access units.
 */

#if defined(_WIN64) && (defined(_M_X64) || defined(__x86_64__))
  // test includes
  #include "../tests_common.h"

  // standard includes
  #include <array>
  #include <cstdint>
  #include <vector>

  // local includes
  #include "src/remote_capture.h"

namespace {
  /**
   * @brief SPS, PPS and IDR with a mixture of four- and three-byte Annex-B start codes.
   */
  constexpr std::array<std::uint8_t, 16> restart_au {0, 0, 0, 1, 0x67, 0x80, 0, 0, 1, 0x68, 0x80, 0, 0, 1, 0x65, 0x80};
}  // namespace

TEST(RemoteCaptureTest, EncodesKeyframeHeaderAndPreservesPayload) {
  std::vector<std::uint8_t> expected {'R', 'D', 'M', '1', 1, 1, 0, 0, 16, 0, 0, 0, 0xef, 0xcd, 0xab, 0x89};
  expected.insert(expected.end(), restart_au.begin(), restart_au.end());
  EXPECT_EQ(remote_capture::make_rdm1_record(restart_au, true, 0x89abcdefu), expected);
}

TEST(RemoteCaptureTest, EncodesDeltaFlagAndMultibytePayloadLength) {
  std::vector<std::uint8_t> delta {0, 0, 1, 0x41};
  delta.resize(0x102, 0x80);
  std::vector<std::uint8_t> expected {'R', 'D', 'M', '1', 1, 0, 0, 0, 2, 1, 0, 0, 0, 0, 0, 0};
  expected.insert(expected.end(), delta.begin(), delta.end());
  EXPECT_EQ(remote_capture::make_rdm1_record(delta, false, 0), expected);
}

TEST(RemoteCaptureTest, RequiresSpsPpsAndIdrForDecoderRestart) {
  EXPECT_TRUE(remote_capture::contains_sps_pps_idr(restart_au));
  const std::array<std::vector<std::uint8_t>, 5> ordinary {{
    {0, 0, 1, 0x41, 0x67, 0x68, 0x65},  // Slice payload bytes are not NAL headers.
    {0, 0, 1, 0x68, 0x80, 0, 0, 1, 0x65, 0x80},  // Missing SPS.
    {0, 0, 1, 0x67, 0x80, 0, 0, 1, 0x65, 0x80},  // Missing PPS.
    {0, 0, 1, 0x67, 0x80, 0, 0, 1, 0x68, 0x80, 0, 0, 1, 0x41, 0x80},  // No IDR.
    {0, 0, 1, 0x65, 0x80, 0, 0, 1, 0x67, 0x80, 0, 0, 1, 0x68, 0x80},  // Parameter sets arrive too late.
  }};
  for (const auto &au : ordinary) {
    SCOPED_TRACE(::testing::PrintToString(au));
    EXPECT_FALSE(remote_capture::contains_sps_pps_idr(au));
    EXPECT_TRUE(remote_capture::make_rdm1_record(au, true, 0).empty());
  }
  EXPECT_TRUE(remote_capture::make_rdm1_record(restart_au, false, 0).empty());
}

TEST(RemoteCaptureTest, RejectsEmptyAndMalformedAnnexB) {
  const std::array<std::vector<std::uint8_t>, 5> malformed {{
    {},
    {0, 0, 0, 2, 0x41, 0x80},  // Length-prefixed, not Annex-B.
    {0, 0, 1},  // Missing NAL header.
    {0, 0, 0, 1},  // Missing NAL header after a four-byte start code.
    {0, 0, 1, 0x41, 0x80, 0, 0, 1},  // Trailing empty NAL.
  }};
  for (const auto &au : malformed) {
    SCOPED_TRACE(::testing::PrintToString(au));
    EXPECT_TRUE(remote_capture::make_rdm1_record(au, false, 0).empty());
    EXPECT_FALSE(remote_capture::contains_sps_pps_idr(au));
  }

  auto invalid_restart = restart_au;
  invalid_restart[4] |= 0x80;  // Forbidden bit on an otherwise recognizable SPS.
  EXPECT_FALSE(remote_capture::contains_sps_pps_idr(invalid_restart));
  EXPECT_TRUE(remote_capture::make_rdm1_record(invalid_restart, true, 0).empty());
}

TEST(RemoteCaptureTest, EnforcesInclusiveAccessUnitSizeLimit) {
  std::vector<std::uint8_t> delta {0, 0, 1, 0x41};
  delta.resize(remote_capture::max_access_unit_size, 0x80);
  EXPECT_EQ(remote_capture::make_rdm1_record(delta, false, 0).size(), 16u + delta.size());
  delta.push_back(0x80);
  EXPECT_TRUE(remote_capture::make_rdm1_record(delta, false, 0).empty());
}
#endif
