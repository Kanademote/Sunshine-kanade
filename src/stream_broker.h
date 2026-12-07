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
#include <span>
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
    ingest_input,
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
    if (line == "INGEST_INPUT") {
      return request_t {operation::ingest_input};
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

  /** @brief Whether a worker consumes encoded media through the inherited pipe. */
  inline constexpr bool is_ingest(operation role) {
    return role == operation::ingest || role == operation::ingest_input;
  }

  /** @brief Only these event types may travel back over an interactive worker lease. */
  enum class input_kind : std::uint8_t {
    key = 1,
    relative_move = 2,
    absolute_move = 3,
    button = 4,
    vertical_scroll = 5,
    horizontal_scroll = 6,
    reset = 7
  };

  using input_record_t = std::array<std::uint8_t, 16>;  ///< Fixed-size RDI1 wire record.

  /** @brief Serialize an allowlisted RDI1 event and leave unused fields zero. */
  inline constexpr input_record_t encode_input(input_kind kind, bool down = false, std::uint16_t code = 0, std::int32_t a = 0, std::int32_t b = 0) {
    input_record_t bytes {'R', 'D', 'I', '1', static_cast<std::uint8_t>(kind), static_cast<std::uint8_t>(down)};
    const auto write_le = [&](std::size_t at, std::size_t size, std::uint32_t value) {
      for (std::size_t i = 0; i < size; ++i) {
        bytes[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
      }
    };
    write_le(6, 2, code);
    write_le(8, 4, static_cast<std::uint32_t>(a));
    write_le(12, 4, static_cast<std::uint32_t>(b));
    return bytes;
  }

  /** @brief Convert one complete Moonlight keyboard/mouse packet without recording or injecting input. */
  std::optional<input_record_t> translate_input(std::span<const std::uint8_t> packet);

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

  /** @brief Whether the authenticated broker lease enabled input for this worker. */
  bool uses_broker_input();

  /** @brief Launch the sole bounded pipe writer for this interactive worker. */
  std::jthread start_input_writer();

  /** @brief Queue one validated input record without doing any pipe I/O on the caller thread. */
  bool queue_input(input_record_t record);

  /** @brief Bounded overlapped I/O against the inherited media endpoint; no endpoint is opened. */
  bool media_io(void *pipe, void *bytes, std::uint32_t count, std::uint32_t &transferred, bool write);
#endif
}  // namespace stream_broker
