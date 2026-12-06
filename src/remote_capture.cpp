/**
 * @file src/remote_capture.cpp
 * @brief Restricted H.264 desktop capture child for RustDesk relay transport.
 */

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <charconv>
  #include <chrono>
  #include <cstdio>
  #include <cstdlib>
  #include <iostream>
  #include <string>
  #include <thread>

  // platform includes
  #include <io.h>
  // MinGW must see Winsock2 before Windows.h.
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  #include <dxgi.h>
  // clang-format on

  // local includes
  #include "config.h"
  #include "globals.h"
  #include "loopback_ingest.h"
  #include "remote_capture.h"
  #include "stream_broker.h"
  #include "video.h"

namespace platf::dxgi {
  /** @brief Initialize Sunshine's D3D11 capture/encode shaders without audio or host services. */
  int init();
}  // namespace platf::dxgi

namespace remote_capture {
  namespace {
    constexpr std::string_view display_environment = "RUSTDESK_CAPTURE_DISPLAY";
    constexpr std::uint32_t min_width = 320;
    constexpr std::uint32_t max_width = 1920;
    constexpr std::uint32_t min_height = 180;
    constexpr std::uint32_t max_height = 1080;
    constexpr std::uint32_t min_fps = 1;
    constexpr std::uint32_t max_fps = 60;
    constexpr std::uint32_t min_bitrate = 1000;
    constexpr std::uint32_t max_bitrate = 40000;

    /** @brief Capture child failure codes for the parent; no frame or desktop data leaves via diagnostics. */
    enum capture_exit_e : int {
      com_failed = 10,
      dxgi_failed = 11,
      context_revoked = 12,
      encoder_probe_failed = 13,
      h264_unavailable = 14,
      idr_timeout = 16,
      invalid_packet = 17,
      invalid_record = 18,
      first_pipe_write_failed = 19,
      timestamp_exhausted = 20,
    };

    std::atomic<worker_failure> failure {worker_failure::unclassified};
    std::atomic_bool active {false};
    std::atomic_bool revoked {false};
    std::atomic_bool release_lost {false};  ///< One terminal indication from the active DDX capture loop.
    std::string authorized_display;  ///< Written once before publishing active.
    using handle_t = util::safe_ptr_v2<void, BOOL, &CloseHandle>;

    /**
     * @brief Write a fixed diagnostic to stderr without exposing credentials.
     * @param text Diagnostic text.
     */
    void diagnostic(std::string_view text) {
      std::cerr << "remote capture: " << text << '\n';
    }

    /**
     * @brief Parse one positive bounded decimal integer argument.
     * @param text Input token.
     * @param minimum Inclusive minimum.
     * @param maximum Inclusive maximum.
     * @param value Parsed value destination.
     * @return True when the entire token is a valid in-range decimal integer.
     */
    bool parse_decimal(std::string_view text, std::uint32_t minimum, std::uint32_t maximum, std::uint32_t &value) {
      if (text.empty()) {
        return false;
      }
      std::uint32_t parsed = 0;
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
      if (error != std::errc {} || end != text.data() + text.size() || parsed < minimum || parsed > maximum) {
        return false;
      }
      value = parsed;
      return true;
    }

    /** @brief Check an interactive object by its UOI_NAME, not by handle equality. */
    bool named(HANDLE object, std::wstring_view expected) noexcept {
      wchar_t name[64] {};
      DWORD bytes = 0;
      return object && GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name), &bytes) &&
             bytes == (expected.size() + 1) * sizeof(wchar_t) &&
             CompareStringOrdinal(name, static_cast<int>(expected.size()), expected.data(), static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
    }

    /** @brief Only an unelevated, non-SYSTEM user process may capture. */
    bool ordinary_user() {
      HANDLE raw = nullptr;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) {
        return false;
      }
      handle_t token {raw};
      TOKEN_ELEVATION elevation {};
      alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE] {};
      DWORD bytes = 0;
      if (!GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &bytes) || elevation.TokenIsElevated || !GetTokenInformation(token.get(), TokenUser, user, sizeof(user), &bytes)) {
        return false;
      }
      auto sid = reinterpret_cast<TOKEN_USER *>(user)->User.Sid;
      return IsValidSid(sid) && !IsWellKnownSid(sid, WinLocalSystemSid);
    }

    /** @brief Retain the parent's write pipe privately; detach CRT and Win32 stdout before logging. */
    handle_t take_output_pipe() {
      HANDLE inherited = GetStdHandle(STD_OUTPUT_HANDLE);
      HANDLE private_pipe = nullptr;
      if (GetFileType(inherited) != FILE_TYPE_PIPE || !DuplicateHandle(GetCurrentProcess(), inherited, GetCurrentProcess(), &private_pipe, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return {};
      }
      handle_t result {private_pipe};
      // RustDesk supplies NUL on stderr. Do not allow a caller's merged stderr to contaminate RDM1 either.
      if (GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_PIPE && (!std::freopen("NUL", "w", stderr) || !SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr)))))) {
        return {};
      }
      if (!std::freopen("NUL", "w", stdout) || !SetStdHandle(STD_OUTPUT_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdout))))) {
        return {};
      }
      return result;
    }

    /** @brief Write a complete bounded RDM1 record, or stop on a broken parent pipe. */
    bool write_all(HANDLE output, std::span<const std::uint8_t> bytes) {
      while (!bytes.empty()) {
        DWORD written = 0;
        std::uint32_t broker_count = 0;
        const bool written_ok = stream_broker::uses_broker_media() ?
                                  stream_broker::media_io(output, const_cast<std::uint8_t *>(bytes.data()), static_cast<std::uint32_t>(bytes.size()), broker_count, true) :
                                  WriteFile(output, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) != 0;
        if (stream_broker::uses_broker_media()) {
          written = broker_count;
        }
        if (!written_ok || !written) {
          return false;
        }
        bytes = bytes.subspan(written);
      }
      return true;
    }

    /** @brief Find a three- or four-byte Annex B prefix starting at or after offset. */
    std::size_t next_prefix(std::span<const std::uint8_t> au, std::size_t offset) {
      for (auto i = offset; i + 2 < au.size(); ++i) {
        if (au[i] == 0 && au[i + 1] == 0 && (au[i + 2] == 1 || (i + 3 < au.size() && au[i + 2] == 0 && au[i + 3] == 1))) {
          return i;
        }
      }
      return au.size();
    }

  }  // namespace

  std::vector<std::uint8_t> parameter_sets_t::restore(std::span<const std::uint8_t> au) {
    std::vector<std::uint8_t> new_sps, new_pps;
    for (auto pos = next_prefix(au, 0); pos < au.size();) {
      auto header = pos + (au[pos + 2] == 1 ? 3 : 4);
      if (header >= au.size()) {
        return {};
      }
      auto type = au[header] & 31;
      if (type == 1 || type == 5) {
        break;
      }
      auto end = next_prefix(au, header + 1);
      if (type == 7 || type == 8) {
        auto &sets = type == 7 ? new_sps : new_pps;
        sets.insert(sets.end(), au.begin() + pos, au.begin() + end);
      }
      pos = end;
    }
    const bool need_sps = new_sps.empty(), need_pps = new_pps.empty();
    if (!need_sps) {
      sps = std::move(new_sps);
    }
    if (!need_pps) {
      pps = std::move(new_pps);
    }
    if (sps.empty() || pps.empty()) {
      return {};
    }
    std::vector<std::uint8_t> result;
    if (need_sps || need_pps) {
      if (sps.size() + pps.size() + au.size() > max_access_unit_size) {
        return {};
      }
      result.insert(result.end(), sps.begin(), sps.end());
      result.insert(result.end(), pps.begin(), pps.end());
    }
    result.insert(result.end(), au.begin(), au.end());
    return result;
  }

  void note_worker_failure(worker_failure cause) noexcept {
    auto expected = worker_failure::unclassified;
    failure.compare_exchange_strong(expected, cause);
  }

  void note_acquire_reinit(long result) noexcept {
    switch (result) {
      case DXGI_ERROR_ACCESS_LOST:
        note_worker_failure(worker_failure::acquire_access_lost);
        break;
      case DXGI_ERROR_ACCESS_DENIED:
        note_worker_failure(worker_failure::acquire_access_denied);
        break;
      case WAIT_ABANDONED:
        note_worker_failure(worker_failure::acquire_abandoned);
        break;
    }
  }

  worker_failure take_worker_failure() noexcept {
    return failure.exchange(worker_failure::unclassified);
  }

  void note_ddx_stop(std::string_view stage, platf::capture_e status) noexcept {
    // In this child the backend is fixed to DDX. Only its explicit ReleaseFrame maps
    // ACCESS_LOST to release/reinit; AcquireNextFrame also maps ACCESS_DENIED to reinit.
    release_lost.store(stage == "release" && status == platf::capture_e::reinit);
    if (stage == "snapshot") {
      note_worker_failure(status == platf::capture_e::reinit ? worker_failure::snapshot_reinit : status == platf::capture_e::interrupted ? worker_failure::snapshot_interrupted :
                                                                                                                                           worker_failure::snapshot_error);
    } else if (stage == "factory_stale") {
      note_worker_failure(worker_failure::factory_stale);
    } else if (stage == "callback_stop") {
      note_worker_failure(worker_failure::callback_stop);
    } else if (stage == "release" && status != platf::capture_e::reinit) {
      note_worker_failure(worker_failure::release_error);
    }
  }

  bool take_ddx_release_loss() noexcept {
    return release_lost.exchange(false);
  }

  bool desktop_guard_active() noexcept {
    return active.load(std::memory_order_acquire);
  }

  bool current_desktop_is_interactive_default() noexcept {
    DWORD session = 0;
    const DWORD console = WTSGetActiveConsoleSessionId();
    if (!console || console == 0xffffffff || !ProcessIdToSessionId(GetCurrentProcessId(), &session) || session != console || !named(GetProcessWindowStation(), L"WinSta0") || !named(GetThreadDesktop(GetCurrentThreadId()), L"Default")) {
      return false;
    }
    auto input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) {
      return false;
    }
    const bool ok = named(input, L"Default");
    CloseDesktop(input);
    return ok;
  }

  bool is_current_primary_monitor(std::string_view expected_name) noexcept {
    MONITORINFOEXA primary {};
    primary.cbSize = sizeof(primary);
    const auto monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    return monitor && GetMonitorInfoA(monitor, reinterpret_cast<MONITORINFO *>(&primary)) &&
           (primary.dwFlags & MONITORINFOF_PRIMARY) && expected_name == primary.szDevice;
  }

  bool capture_context_valid() noexcept {
    if (revoked.load() || !current_desktop_is_interactive_default() || !is_current_primary_monitor(authorized_display)) {
      revoked.store(true);
      return false;
    }
    return true;
  }

  bool contains_sps_pps_idr(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.empty() || bytes.size() > max_access_unit_size) {
      return false;
    }
    try {
      auto record = loopback_ingest::make_record({loopback_ingest::kind::video, true, static_cast<std::uint32_t>(bytes.size()), 0}, {bytes.begin(), bytes.end()});
      return record && record->restart_point;
    } catch (...) {
      return false;
    }
  }

  std::vector<std::uint8_t> make_rdm1_record(std::span<const std::uint8_t> access_unit, bool keyframe, std::uint32_t timestamp_ms) {
    if (access_unit.empty() || access_unit.size() > max_access_unit_size) {
      return {};
    }
    auto valid = loopback_ingest::make_record({loopback_ingest::kind::video, keyframe, static_cast<std::uint32_t>(access_unit.size()), timestamp_ms}, {access_unit.begin(), access_unit.end()});
    if (!valid || (keyframe && !valid->restart_point)) {
      return {};
    }
    std::vector<std::uint8_t> result(rdm1_header_size + access_unit.size());
    result[0] = 'R';
    result[1] = 'D';
    result[2] = 'M';
    result[3] = '1';
    result[4] = 1;
    result[5] = keyframe ? 1 : 0;
    result[6] = 0;
    result[7] = 0;
    const auto payload_size = static_cast<std::uint32_t>(access_unit.size());
    for (unsigned int i = 0; i < 4; ++i) {
      result[8 + i] = static_cast<std::uint8_t>((payload_size >> (8 * i)) & 0xff);
      result[12 + i] = static_cast<std::uint8_t>((timestamp_ms >> (8 * i)) & 0xff);
    }
    std::copy(access_unit.begin(), access_unit.end(), result.begin() + rdm1_header_size);
    return result;
  }

  int run(int argc, char *argv[], std::string_view broker_display) {
    auto output = take_output_pipe();
    if (!output) {
      return 2;
    }
    if (argc != 6 || std::string_view {argv[1]} != "--rustdesk-capture") {
      diagnostic("invalid arguments; expected --rustdesk-capture <w> <h> <fps> <kbps>");
      return 2;
    }
    std::uint32_t width = 0, height = 0, fps = 0, bitrate = 0;
    if (!parse_decimal(argv[2], min_width, max_width, width) || !parse_decimal(argv[3], min_height, max_height, height) || !parse_decimal(argv[4], min_fps, max_fps, fps) || !parse_decimal(argv[5], min_bitrate, max_bitrate, bitrate) || (width & 1U) != 0 || (height & 1U) != 0) {
      diagnostic("arguments are outside the supported range");
      return 2;
    }

    const char *display = broker_display.empty() ? std::getenv(display_environment.data()) : broker_display.data();
    if (!display || !*display || !ordinary_user() || !current_desktop_is_interactive_default() || !is_current_primary_monitor(display)) {
      diagnostic("capture requires an unelevated console user on WinSta0 Default and the named primary display");
      return 3;
    }
    authorized_display = display;
    config::video.output_name = authorized_display;
    config::video.capture = "ddx";
    config::video.hevc_mode = 1;  // H.264 only: do not probe unrelated codecs.
    config::video.av1_mode = 1;
    config::video.minimum_fps_target = (std::max) (1.0, fps / 2.0);
    active.store(true, std::memory_order_release);
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
      return com_failed;
    }
    auto uninit = util::fail_guard([] {
      CoUninitialize();
    });
    auto probe_failure = [](capture_exit_e reason) {
      diagnostic("H.264 capture probe failed");
      return reason;
    };
    if (platf::dxgi::init()) {
      return probe_failure(dxgi_failed);
    }
    if (!capture_context_valid()) {
      return probe_failure(context_revoked);
    }
    if (video::probe_encoders()) {
      return probe_failure(encoder_probe_failed);
    }
    if (!video::probed_codec_modes().h264) {
      return probe_failure(h264_unavailable);
    }
    if (!capture_context_valid()) {
      return probe_failure(context_revoked);
    }

    video::config_t config {static_cast<int>(width), static_cast<int>(height), static_cast<int>(fps), static_cast<int>(fps * 100), static_cast<int>(bitrate), 1, 0, 0, video::format_h264, 0, 0, 0};
    const auto start = std::chrono::steady_clock::now();
    auto last_key = start;
    auto next_idr = start + std::chrono::seconds(2);
    bool sent_any = false;
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    for (;;) {
      if (!capture_context_valid()) {
        return context_revoked;
      }
      if (std::chrono::steady_clock::now() - last_key > std::chrono::seconds(10)) {
        return idr_timeout;
      }
      // The probe or previous joined worker may have left unconsumed packets.
      while (packets->pop(std::chrono::milliseconds(0))) {}
      auto local_mail = std::make_shared<safe::mail_raw_t>();
      auto shutdown = local_mail->event<bool>(mail::shutdown);
      auto idr = local_mail->event<bool>(mail::idr);
      std::atomic_bool done {false};
      bool worker_failed = false;
      std::jthread worker([&] {
        try {
          video::capture(local_mail, config, nullptr);
        } catch (...) {
          worker_failed = true;
          diagnostic("video capture failed");
        }
        done.store(true);
      });
      auto stop = util::fail_guard([&] {
        shutdown->raise(true);
      });

      bool started = false;
      parameter_sets_t sets;
      while (!done.load() && !shutdown->peek() && !release_lost.load()) {
        if (!capture_context_valid()) {
          return context_revoked;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_key > std::chrono::seconds(10)) {
          diagnostic("encoder stopped producing restartable IDRs");
          return idr_timeout;
        }
        if (now >= next_idr) {
          idr->raise(true);
          next_idr = now + std::chrono::seconds(2);
        }
        // queue_t<unique_ptr<T>>::pop() returns the nullable unique_ptr itself, not optional<unique_ptr<T>>.
        auto packet = packets->pop(std::chrono::milliseconds(100));
        if (!packet) {
          continue;
        }
        if (!packet->data() || !packet->data_size() || packet->data_size() > max_access_unit_size) {
          return invalid_packet;
        }
        const bool key = packet->is_idr();
        if (!started && !key) {
          continue;
        }
        std::span<const std::uint8_t> au {packet->data(), packet->data_size()};
        std::vector<std::uint8_t> restored;
        if (key) {
          restored = sets.restore(au);
          au = restored;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        if (ms > UINT32_MAX) {
          return timestamp_exhausted;
        }
        auto record = make_rdm1_record(au, key, static_cast<std::uint32_t>(ms));
        if (record.empty()) {
          return invalid_record;
        }
        if (done.load() || release_lost.load()) {
          break;
        }
        if (!capture_context_valid()) {
          return context_revoked;
        }
        if (!sent_any && stream_broker::uses_broker_media() && !stream_broker::worker_ready()) {
          return first_pipe_write_failed;
        }
        if (!write_all(output.get(), record)) {
          return sent_any ? 0 : first_pipe_write_failed;
        }
        if (key) {
          last_key = now;
          started = true;
          sent_any = true;
        }
      }
      // No old producer may publish after the next generation drains the shared queue.
      shutdown->raise(true);
      worker.join();
      if (!capture_context_valid()) {
        return context_revoked;
      }
      const auto cause = take_worker_failure();
      if (worker_failed) {
        return static_cast<int>(worker_failure::worker_exception);
      }
      if (!can_reopen_duplication(cause, take_ddx_release_loss())) {
        return static_cast<int>(cause);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}  // namespace remote_capture
#endif
