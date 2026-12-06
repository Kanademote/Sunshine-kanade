/**
 * @file src/remote_capture.h
 * @brief Restricted Windows desktop capture child mode.
 */
#pragma once

// standard includes
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace platf {
  enum class capture_e : int;
}

namespace remote_capture {
  inline constexpr std::uint32_t max_access_unit_size = 4U * 1024U * 1024U;
  inline constexpr std::uint32_t rdm1_header_size = 16;

  /** @brief Fixed producer exit statuses for terminal failures; no source identifiers or raw HRESULTs. */
  enum class worker_failure : int {
    unclassified = 15,
    acquire_access_lost = 21,
    acquire_access_denied = 22,
    acquire_abandoned = 23,
    snapshot_reinit = 24,
    snapshot_error = 25,
    snapshot_interrupted = 26,
    factory_stale = 27,
    callback_stop = 28,
    release_error = 29,
    display_init = 30,
    encode_device_init = 31,
    worker_exception = 32,
  };

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

  /**
   * @brief Report whether the dedicated remote-capture desktop guard is active.
   * @return True when restricted capture is active.
   */
  bool desktop_guard_active() noexcept;

  /**
   * @brief Verify that the current thread and input desktop are the same interactive Default desktop.
   * @return True only when both desktop handles belong to the current input station and are named Default.
   */
  bool current_desktop_is_interactive_default() noexcept;

  /** @brief Check the immutable authorized primary and desktop; latch violations until process exit. */
  bool capture_context_valid() noexcept;

  /** @brief Preserve the first terminal cause so a later teardown callback cannot overwrite it. */
  void note_worker_failure(worker_failure cause) noexcept;

  /** @brief Classify the raw AcquireNextFrame reinit result before its HRESULT is lost. */
  void note_acquire_reinit(long result) noexcept;

  /** @brief Only a positively identified lost duplication object can be reopened after authorization is rechecked. */
  inline constexpr bool can_reopen_duplication(worker_failure cause, bool release_lost) noexcept {
    return cause == worker_failure::acquire_access_lost || (release_lost && cause == worker_failure::unclassified);
  }

  /** @brief Consume the joined generation's failure classification. */
  worker_failure take_worker_failure() noexcept;

  /** @brief Record the terminal DDX stage and status, without restarting the display thread. */
  void note_ddx_stop(std::string_view stage, platf::capture_e status) noexcept;

  /** @brief Consume a release-loss indication only after the previous producer has joined. */
  bool take_ddx_release_loss() noexcept;
#else
  /** @brief Restricted capture is unavailable on this architecture. */
  inline constexpr bool desktop_guard_active() noexcept {
    return false;
  }

  /** @brief No restricted acquisition is active on this architecture. */
  inline constexpr void note_acquire_reinit(long) noexcept {}

  /** @brief No restricted DDX worker is active on this architecture. */
  inline constexpr void note_ddx_stop(std::string_view, platf::capture_e) noexcept {}

  /** @brief No restricted desktop can be authorized on this architecture. */
  inline constexpr bool current_desktop_is_interactive_default() noexcept {
    return false;
  }

  /** @brief No restricted capture context exists on this architecture. */
  inline constexpr bool capture_context_valid() noexcept {
    return false;
  }
#endif

  /**
   * @brief Verify that a named GDI monitor is the currently attached primary display.
   * @param expected_name Exact GDI device name requested by the RustDesk controller.
   * @return True only when an exact current primary device match exists.
   */
  bool is_current_primary_monitor(std::string_view expected_name) noexcept;

  /** @brief Decoder restart headers owned by one encoder generation; never shared across workers. */
  class parameter_sets_t {
  public:
    /** @brief Restore missing SPS/PPS on an IDR using only this generation's in-band headers. */
    std::vector<std::uint8_t> restore(std::span<const std::uint8_t> au);

  private:
    std::vector<std::uint8_t> sps, pps;  ///< Owned Annex B parameter sets.
  };

  /**
   * @brief Build one fixed RDM1 video record for a complete Annex-B access unit.
   * @param access_unit Encoded H.264 access-unit bytes.
   * @param keyframe Whether this access unit contains an IDR frame.
   * @param timestamp_ms Relative source time in milliseconds.
   * @return Serialized record, or empty when input bounds/Annex-B are invalid.
   */
  std::vector<std::uint8_t> make_rdm1_record(std::span<const std::uint8_t> access_unit, bool keyframe, std::uint32_t timestamp_ms);

  /**
   * @brief Check whether an Annex-B access unit contains SPS, PPS and IDR NAL units.
   * @param access_unit Encoded H.264 access-unit bytes.
   * @return True if NAL types 7, 8, and 5 are all present.
   */
  bool contains_sps_pps_idr(std::span<const std::uint8_t> access_unit) noexcept;

  /**
   * @brief Run the isolated Windows capture child mode.
   * @param argc Process argument count.
   * @param argv Process argument vector.
   * @param broker_display Fixed physical display identity from the authorized broker request, or empty for the original CLI.
   * @return Process exit status.
   */
  int run(int argc, char *argv[], std::string_view broker_display = {});
}  // namespace remote_capture
