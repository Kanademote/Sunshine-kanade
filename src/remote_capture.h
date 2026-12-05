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

namespace remote_capture {
  inline constexpr std::uint32_t max_access_unit_size = 4U * 1024U * 1024U;
  inline constexpr std::uint32_t rdm1_header_size = 16;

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
#else
  /** @brief Restricted capture is unavailable on this architecture. */
  inline constexpr bool desktop_guard_active() noexcept {
    return false;
  }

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
   * @return Process exit status.
   */
  int run(int argc, char *argv[]);
}  // namespace remote_capture
