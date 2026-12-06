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
  #include "src/platform/common.h"
  #include "src/remote_capture.h"

  // platform includes
  #include <dxgi.h>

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

TEST(RemoteCaptureTest, OnlyTerminalDdxReleaseLossRequestsOneFreshWorker) {
  using enum platf::capture_e;
  remote_capture::note_ddx_stop("snapshot", reinit);  // Includes access denied at acquisition.
  EXPECT_FALSE(remote_capture::take_ddx_release_loss());
  remote_capture::note_ddx_stop("factory_stale", reinit);
  EXPECT_FALSE(remote_capture::take_ddx_release_loss());
  remote_capture::note_ddx_stop("context_release", reinit);
  EXPECT_FALSE(remote_capture::take_ddx_release_loss());
  remote_capture::note_ddx_stop("release", capture_error);
  EXPECT_FALSE(remote_capture::take_ddx_release_loss());
  remote_capture::note_ddx_stop("release", reinit);
  EXPECT_TRUE(remote_capture::take_ddx_release_loss());
  EXPECT_FALSE(remote_capture::take_ddx_release_loss());
  EXPECT_EQ(remote_capture::take_worker_failure(), remote_capture::worker_failure::snapshot_reinit);
}

TEST(RemoteCaptureTest, ReopensOnlyLostDuplicationAndClearsCauseForNextWorker) {
  auto check = [](long hr, int expected) {
    remote_capture::note_acquire_reinit(hr);
    remote_capture::note_ddx_stop("snapshot", platf::capture_e::reinit);
    EXPECT_FALSE(remote_capture::take_ddx_release_loss());
    const auto cause = remote_capture::take_worker_failure();
    EXPECT_EQ(static_cast<int>(cause), expected);
    EXPECT_EQ(remote_capture::can_reopen_duplication(cause, false), hr == DXGI_ERROR_ACCESS_LOST);
    EXPECT_EQ(remote_capture::can_reopen_duplication(cause, true), hr == DXGI_ERROR_ACCESS_LOST);
    EXPECT_EQ(remote_capture::take_worker_failure(), remote_capture::worker_failure::unclassified);
  };
  check(DXGI_ERROR_ACCESS_LOST, 21);
  check(DXGI_ERROR_ACCESS_DENIED, 22);
  check(WAIT_ABANDONED, 23);
}

TEST(RemoteCaptureTest, FreshEncoderCannotReusePreviousGenerationParameterSets) {
  const std::array<std::uint8_t, 5> bare_idr {0, 0, 1, 0x65, 0x80};
  remote_capture::parameter_sets_t previous;
  EXPECT_TRUE(remote_capture::contains_sps_pps_idr(previous.restore(restart_au)));
  EXPECT_TRUE(remote_capture::contains_sps_pps_idr(previous.restore(bare_idr)));

  remote_capture::parameter_sets_t fresh;
  EXPECT_TRUE(fresh.restore(bare_idr).empty());
  auto new_headers = restart_au;
  new_headers[5] = 0x81;
  EXPECT_TRUE(remote_capture::contains_sps_pps_idr(fresh.restore(new_headers)));
  EXPECT_NE(previous.restore(bare_idr), fresh.restore(bare_idr));
}

TEST(RemoteCaptureTest, EnforcesInclusiveAccessUnitSizeLimit) {
  std::vector<std::uint8_t> delta {0, 0, 1, 0x41};
  delta.resize(remote_capture::max_access_unit_size, 0x80);
  EXPECT_EQ(remote_capture::make_rdm1_record(delta, false, 0).size(), 16u + delta.size());
  delta.push_back(0x80);
  EXPECT_TRUE(remote_capture::make_rdm1_record(delta, false, 0).empty());
}
#endif
