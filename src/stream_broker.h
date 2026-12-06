/**
 * @file src/stream_broker.h
 * @brief Local RustDesk streaming broker protocol and worker entry points.
 */
#pragma once

// standard includes
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  #include <filesystem>
  #include <thread>
#endif

namespace stream_broker {
  inline constexpr std::size_t request_limit = 128;  ///< Maximum bytes including LF.
  inline constexpr std::uint16_t base_port = 49000;  ///< Controller GameStream profile's fixed base.

  /** @brief The only operations admitted on the local KDS1 pipe. */
  enum class operation {
    status,
    capture,
    ingest,
    pair,
    pin
  };

  /** @brief Parsed request with no arbitrary paths, commands or environment data. */
  struct request_t {
    operation role;
    unsigned int display = 0;
    std::array<char, 4> pin {};
  };

  /** @brief Parse exactly one LF-terminated KDS1 ASCII message, including its newline. */
  inline std::optional<request_t> parse_request(std::string_view line) {
    if (line.size() > request_limit || !line.starts_with("KDS1 ") || !line.ends_with('\n')) {
      return std::nullopt;
    }
    line.remove_prefix(5);
    line.remove_suffix(1);
    if (line == "STATUS") {
      return request_t {operation::status};
    }
    if (line == "INGEST") {
      return request_t {operation::ingest};
    }
    if (line == "PAIR") {
      return request_t {operation::pair};
    }
    if (line.starts_with("CAPTURE ")) {
      line.remove_prefix(8);
      unsigned int display = 0;
      const auto end = line.data() + line.size();
      const auto [ptr, error] = std::from_chars(line.data(), end, display);
      if (error == std::errc {} && ptr == end && line.front() != '0' && display >= 1 && display <= 99) {
        return request_t {operation::capture, display};
      }
    } else if (line.starts_with("PIN ")) {
      line.remove_prefix(4);
      request_t result {operation::pin};
      if (line.size() == result.pin.size()) {
        for (std::size_t i = 0; i < line.size(); ++i) {
          if (line[i] < '0' || line[i] > '9') {
            return std::nullopt;
          }
          result.pin[i] = line[i];
        }
        return result;
      }
    }
    return std::nullopt;
  }

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  inline constexpr std::string_view worker_command = "--rustdesk-stream-worker";  ///< Private worker entry point, not an IPC command.

  /** @brief Start the optional broker in the resident host; no-op without a trusted client anchor. */
  std::jthread start(const std::string &client_binding);

  /** @brief Verify this physical user and the inherited broker handles, returning the fixed local profile. */
  std::optional<std::filesystem::path> initialize_worker(int argc, char *argv[], operation &role, std::string &display);

  /** @brief Signal native worker readiness and wait for permission to start media I/O. */
  bool worker_ready();

  /** @brief Wait until the broker sent READY before reading media from an overlapped inherited pipe. */
  bool wait_media_gate();

  /** @brief Publish or clear the actual GameStream PIN wait. */
  void pin_needed(bool needed);

  /** @brief Whether this process is a broker worker using an overlapped inherited media endpoint. */
  bool uses_broker_media();

  /** @brief Bounded overlapped I/O against the inherited media endpoint; no endpoint is opened. */
  bool media_io(void *pipe, void *bytes, std::uint32_t count, std::uint32_t &transferred, bool write);
#endif
}  // namespace stream_broker
