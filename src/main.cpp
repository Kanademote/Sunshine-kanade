/**
 * @file src/main.cpp
 * @brief Definitions for the main entry point for Sunshine.
 */
// standard includes
#include <array>
#include <cerrno>
#include <codecvt>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>

// platform includes
#ifdef __APPLE__
  #include "platform/macos/misc.h"

  #include <mach-o/dyld.h>
#endif
#ifdef __linux__
  #include "platform/common.h"
  #include "platform/linux/graphics.h"
  #include "platform/linux/misc.h"

  #include <sys/auxv.h>
#endif

// lib includes
#include <rs.h>
#ifdef _WIN32
  #include <libvirtualhid/license.hpp>
#endif

// local includes
#include "confighttp.h"
#include "display_device.h"
#include "entry_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "loopback_fixture.h"
#include "loopback_ingest.h"
#include "main.h"
#include "nvhttp.h"
#include "platform/permissions.h"
#include "process.h"
#include "remote_capture.h"
#include "rtsp.h"
#include "stream_broker.h"
#include "system_tray.h"
#include "upnp.h"
#include "video.h"

using namespace std::literals;

std::map<int, std::function<void()>> signal_handlers;  ///< Signal handlers.

/**
 * @brief Forward a POSIX signal to the registered Sunshine handler.
 *
 * @param sig Native signal number being handled.
 */
void on_signal_forwarder(int sig) {
  signal_handlers.at(sig)();
}

/**
 * @brief Register the handler invoked for a POSIX signal.
 *
 * @param sig Native signal number being handled.
 * @param fn Signal handler function to install.
 */
template<class FN>
void on_signal(int sig, FN &&fn) {
  signal_handlers.emplace(sig, std::forward<FN>(fn));

  std::signal(sig, on_signal_forwarder);
}

/**
 * @brief Dispatch commands through a common signature, ignoring arguments each command does not need.
 */
std::map<std::string_view, std::function<int(const char *name, int argc, char **argv)>> cmd_to_func {
  {"creds"sv, [](const char *name, int argc, char **argv) {
     return args::creds(name, argc, argv);
   }},
  {"help"sv, [](const char *name, int, char **) {
     return args::help(name);
   }},
  {"version"sv, [](const char *, int, char **) {
     return args::version();
   }},
#ifdef _WIN32
  {"restore-nvprefs-undo"sv, [](const char *, int, char **) {
     return args::restore_nvprefs_undo();
   }},
#endif
};

#ifdef _WIN32
/**
 * @brief Handle Windows session-change messages for the monitor window.
 *
 * @param hwnd Window handle receiving the Windows control event.
 * @param uMsg U msg.
 * @param wParam W param.
 * @param lParam L param.
 * @return Process or platform callback exit code.
 */
LRESULT CALLBACK SessionMonitorWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
  switch (uMsg) {
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    case WM_ENDSESSION:
      {
        // Terminate ourselves with a blocking exit call
        std::cout << "Received WM_ENDSESSION"sv << std::endl;
        lifetime::exit_sunshine(0, false);
        return 0;
      }
    default:
      return DefWindowProc(hwnd, uMsg, wParam, lParam);
  }
}

/**
 * @brief Handle Windows console control events for shutdown.
 *
 * @param type Protocol, message, or resource type selector.
 * @return Process or platform callback exit code.
 */
WINAPI BOOL ConsoleCtrlHandler(DWORD type) {
  if (type == CTRL_CLOSE_EVENT) {
    BOOST_LOG(info) << "Console closed handler called";
    lifetime::exit_sunshine(0, false);
  }
  return FALSE;
}
#endif

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
constexpr bool tray_is_enabled = true;  ///< Compile-time flag indicating tray support is enabled.
#else
constexpr bool tray_is_enabled = false;
#endif

/**
 * @brief Run the main event loop until Sunshine is asked to exit.
 *
 * @param shutdown_event Shutdown event.
 */
void mainThreadLoop(const std::shared_ptr<safe::event_t<bool>> &shutdown_event) {
  bool run_loop = false;

  // Conditions that would require the main thread event loop
#ifndef _WIN32
  run_loop = tray_is_enabled && config::sunshine.system_tray;  // On Windows, tray runs in separate thread, so no main loop needed for tray
#endif

  if (!run_loop) {
    BOOST_LOG(info) << "No main thread features enabled, skipping event loop"sv;
    // Wait for shutdown
    shutdown_event->view();
    return;
  }

  // Main thread event loop
  BOOST_LOG(info) << "Starting main loop"sv;
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
  system_tray::run_tray_until_exit(shutdown_event);
#endif
  BOOST_LOG(info) << "Main loop has exited"sv;
}

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
/**
 * @brief Run a standalone IPv4 loopback-only GameStream host.
 * @param argc Process argument count (no normal configuration arguments allowed).
 * @param argv Process arguments, including state directory and optional base port.
 * @param ingest Use pre-encoded media from inherited stdin instead of the fixture.
 * @param broker_profile Fixed local profile for a broker worker; absent for the legacy CLI.
 * @param pairing_only Start the isolated pairing service without a media listener.
 * @return Nonzero for invalid arguments or failed startup.
 */
static int run_loopback_gamestream(int argc, char *argv[], bool ingest, std::optional<std::filesystem::path> broker_profile = std::nullopt, bool pairing_only = false) {
  namespace fs = std::filesystem;

  if (!broker_profile && ((argc != 3 && argc != 4) || !*argv[2])) {
    std::cerr << "Usage: sunshine " << argv[1] << " <state-dir> [base-port]\n";
    return 2;
  }
  if (broker_profile) {
    config::sunshine.port = stream_broker::base_port;
  } else if (argc == 4) {
    const auto port = config::parse_loopback_port(argv[3]);
    if (!port) {
      std::cerr << "Loopback GameStream base port must be a decimal number in 1029..65514\n";
      return 2;
    }
    config::sunshine.port = *port;
  }

  if (!ingest && !pairing_only && !loopback_fixture::available()) {
    std::cerr << "Loopback GameStream requires the libx264 and Opus encoders.\n";
    return 1;
  }

  HANDLE state_lock = INVALID_HANDLE_VALUE;
  const auto release_state_lock = util::fail_guard([&] {
    if (state_lock != INVALID_HANDLE_VALUE) {
      CloseHandle(state_lock);
    }
  });
  try {
    const auto directory = broker_profile ? *broker_profile : fs::absolute(fs::path {argv[2]});
    if (!ingest) {
      fs::create_directories(directory);
    }
    const auto state_dir = fs::canonical(directory);
    if (broker_profile && _wcsicmp(directory.lexically_normal().c_str(), state_dir.c_str()) != 0) {
      return 2;
    }
    // Keep two sidecars from changing the same TLS and pairing state even when
    // launched with different base ports. This file never contains secrets.
    state_lock = CreateFileW((state_dir / "loopback.lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION lock_info {};
    if (state_lock == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(state_lock, &lock_info) || (lock_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || lock_info.nNumberOfLinks != 1) {
      std::cerr << "Loopback GameStream state directory is in use or its lock is unsafe.\n";
      return 2;
    }
    constexpr std::array files {"loopback-key.pem", "loopback-cert.pem", "loopback-pairings.json", "loopback-gamestream.log"};
    for (std::size_t i = 0; i < files.size(); ++i) {
      const auto *file = files[i];
      const auto status = fs::symlink_status(state_dir / file);
      if (ingest && i < 3 && !fs::is_regular_file(status)) {
        std::cerr << "Loopback GameStream ingest requires an existing paired profile: " << file << '\n';
        return 2;
      }
      if (fs::exists(status) && !fs::is_regular_file(status)) {
        std::cerr << "Loopback GameStream refuses a non-regular state file: " << file << '\n';
        return 2;
      }
      if (fs::is_regular_file(status) && fs::hard_link_count(state_dir / file) != 1) {
        std::cerr << "Loopback GameStream refuses a hard-linked state file: " << file << '\n';
        return 2;
      }
    }

    config::nvhttp.pkey = (state_dir / files[0]).string();
    config::nvhttp.cert = (state_dir / files[1]).string();
    config::nvhttp.file_state = (state_dir / files[2]).string();
    config::sunshine.log_file = (state_dir / files[3]).string();
  } catch (const std::exception &error) {
    std::cerr << "Cannot configure Loopback GameStream state: " << error.what() << '\n';
    return 2;
  }

  config::loopback_gamestream = true;
  config::loopback_gamestream_ingest = ingest;
  config::loopback_gamestream_pair_only = pairing_only;
  config::sunshine.address_family = "ipv4";
  config::sunshine.bind_address = "127.0.0.1";
  config::sunshine.system_tray = false;
  config::sunshine.flags.reset().set(config::flag::PIN_STDIN, !ingest);
  config::nvhttp.sunshine_name = "Sunshine Loopback GameStream";
  config::stream.dscp_tagging = false;
  config::input.mouse = false;
  config::input.keyboard = false;
  config::input.controller = false;
  config::input.native_pen_touch = false;

  auto log_deinit_guard = logging::init(config::sunshine.min_log_level, config::sunshine.log_file);
  BOOST_LOG(info) << "Loopback GameStream: " << (ingest ? "encoded stdin" : pairing_only ? "pairing only" :
                                                                                           "synthetic Desktop")
                  << " only at 127.0.0.1 (base port " << config::sunshine.port << ")";
  if (http::init()) {
    BOOST_LOG(error) << "Could not initialize Loopback GameStream TLS identity";
    return 1;
  }
  reed_solomon_init();

  const auto shutdown = mail::man->event<bool>(mail::shutdown);
  on_signal(SIGINT, [shutdown]() {
    shutdown->raise(true);
  });
  on_signal(SIGTERM, [shutdown]() {
    shutdown->raise(true);
  });
  #ifdef _WIN32
  SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
  #endif
  std::jthread ingest_reader;
  if (ingest) {
    ingest_reader = loopback_ingest::start_pipe();
    if (!ingest_reader.joinable()) {
      BOOST_LOG(error) << "Loopback GameStream ingest requires an inherited byte-mode stdin pipe";
      return 2;
    }
  }
  std::jthread input_writer;
  if (stream_broker::uses_broker_input()) {
    input_writer = stream_broker::start_input_writer();
    if (!input_writer.joinable()) {
      shutdown->raise(true);
      return 2;
    }
  }
  task_pool.start(1);

  std::promise<bool> rtsp_bound;
  auto rtsp_result = rtsp_bound.get_future();
  std::jthread rtsp_thread;
  if (!pairing_only) {
    rtsp_thread = std::jthread {[&] {
      try {
        rtsp_stream::start(&rtsp_bound);
      } catch (const std::exception &ex) {
        BOOST_LOG(error) << "Loopback GameStream could not start RTSP: "sv << ex.what();
        lifetime::desired_exit_code.store(1);
        shutdown->raise(true);
        try {
          rtsp_bound.set_value(false);
        } catch (const std::future_error &) {
          // The listen socket became ready before a later startup operation failed.
        }
      }
    }};
  }
  const bool started_rtsp = pairing_only || rtsp_result.get();
  if (started_rtsp && !shutdown->view(std::chrono::milliseconds {0})) {
    std::jthread nvhttp_thread {[&] {
      try {
        if (broker_profile) {
          nvhttp::start_loopback(stream_broker::worker_ready);
        } else {
          nvhttp::start();
        }
      } catch (const std::exception &ex) {
        BOOST_LOG(error) << "Loopback GameStream could not start HTTP(S): "sv << ex.what();
        lifetime::desired_exit_code.store(1);
        shutdown->raise(true);
      }
    }};
    shutdown->view();
  }
  if (rtsp_thread.joinable()) {
    rtsp_thread.join();
  }
  if (ingest_reader.joinable()) {
    ingest_reader.request_stop();
    ingest_reader.join();
  }
  if (input_writer.joinable()) {
    input_writer.request_stop();
    input_writer.join();
  }
  task_pool.stop();
  task_pool.join();
  return started_rtsp ? lifetime::desired_exit_code.load() : 1;
}
#endif

/**
 * @brief Run the main application or worker loop.
 *
 * @param argc The number of arguments.
 * @param argv The arguments.
 * @return Process or platform callback exit code.
 */
int main(int argc, char *argv[]) {
  const bool ingest = argc > 1 && argv[1] == "--loopback-gamestream-ingest"sv;
  const bool loopback = ingest || (argc > 1 && argv[1] == "--loopback-gamestream"sv);
#if !defined(_WIN32) || (!defined(_M_X64) && !defined(__x86_64__))
  if (loopback) {
    std::cerr << "Loopback GameStream is currently supported only on Windows x64.\n";
    return 2;
  }
#endif
#ifdef __linux__
  const bool privileged_execution = getauxval(AT_SECURE) != 0 || platf::has_elevated_privileges(true);
  if (privileged_execution && !platf::sanitize_process_environment()) {
    std::cerr << "Failed to sanitize the environment for privileged execution: " << std::strerror(errno) << '\n';
    return 1;
  }
#endif

#ifdef __APPLE__
  // Bundle assets are referenced relative to the executable
  // (e.g. ../Resources/assets), so anchor cwd to Contents/MacOS.
  {
    char executable[2048];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size) == 0) {
      std::error_code ec;
      auto exec_dir = std::filesystem::weakly_canonical(std::filesystem::path {executable}, ec).parent_path();
      if (!ec) {
        std::filesystem::current_path(exec_dir, ec);
      }
      if (ec) {
        std::cerr << "Failed to set working directory to executable path: " << ec.message() << '\n';
      }
    }
  }
#endif
#if defined(__linux__)
  // On Linux, child threads inherit capabilities from the parent at creation time.
  // We ensure the privileged worker starts while capabilities are still held,
  // and then immediately strip global privileges from the main thread and future tasks.
  // Please ensure that these calls remain ordered as early as possible in startup initialization.
  #if defined(SUNSHINE_BUILD_DRM)
  platf::kms::ensure_privileged_drm_worker_started();
  #endif
  // Check and drop capabilities but use 'false' to retain CAP_SYS_NICE for EGL high priority contexts
  if (platf::has_elevated_privileges(false)) {
    platf::drop_elevated_privileges(false);
  }

  // Next, initialize privileged EGL worker thread
  egl::ensure_privileged_egl_worker_started();
  // Finally, check and drop all capabilities via 'true', which includes CAP_SYS_NICE.
  if (platf::has_elevated_privileges(true)) {
    platf::drop_elevated_privileges(true);
  }
#endif

  lifetime::argv = argv;

  task_pool_util::TaskPool::task_id_t force_shutdown = nullptr;

#ifdef _WIN32
  // Avoid searching the PATH in case a user has configured their system insecurely
  // by placing a user-writable directory in the system-wide PATH variable.
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);

  setlocale(LC_ALL, "C");
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  // Use UTF-8 conversion for the default C++ locale (used by boost::log)
  std::locale::global(std::locale(std::locale(), new std::codecvt_utf8<wchar_t>));
#pragma GCC diagnostic pop

  mail::man = std::make_shared<safe::mail_raw_t>();

  if (argc > 1 && argv[1] == "--rustdesk-capture"sv) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return remote_capture::run(argc, argv);
#else
    std::cerr << "RustDesk capture is supported only on Windows x64.\n";
    return 2;
#endif
  }

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  if (argc > 1 && argv[1] == stream_broker::worker_command) {
    stream_broker::operation role;
    std::string display;
    auto profile = stream_broker::initialize_worker(argc, argv, role, display);
    if (!profile) {
      return 2;
    }
    if (role == stream_broker::operation::capture) {
      char command[] = "--rustdesk-capture";
      char width[] = "1280", height[] = "720", fps[] = "30", bitrate[] = "8000";
      char *capture_argv[] {argv[0], command, width, height, fps, bitrate};
      return remote_capture::run(6, capture_argv, display);
    }
    return run_loopback_gamestream(argc, argv, stream_broker::is_ingest(role), std::move(profile), role == stream_broker::operation::pair);
  }
  if (loopback) {
    return run_loopback_gamestream(argc, argv, ingest);
  }
#endif

  // parse config file
  if (config::parse(argc, argv)) {
    return 0;
  }

  auto log_deinit_guard = logging::init(config::sunshine.min_log_level, config::sunshine.log_file);
  if (!log_deinit_guard) {
    BOOST_LOG(error) << "Logging failed to initialize"sv;
  }

  // logging can begin at this point
  // if anything is logged prior to this point, it will appear in stdout, but not in the log viewer in the UI
  // the version should be printed to the log before anything else
  BOOST_LOG(info) << PROJECT_NAME << " version: " << PROJECT_VERSION << " commit: " << PROJECT_VERSION_COMMIT;

  // Log publisher metadata
  log_publisher_data();

  // Log modified_config_settings
  config::log_config_settings(config::modified_config_settings, false);
  config::modified_config_settings.clear();

  if (!config::sunshine.cmd.name.empty()) {
    auto fn = cmd_to_func.find(config::sunshine.cmd.name);
    if (fn == std::end(cmd_to_func)) {
      BOOST_LOG(fatal) << "Unknown command: "sv << config::sunshine.cmd.name;

      BOOST_LOG(info) << "Possible commands:"sv;
      for (auto &[key, _] : cmd_to_func) {
        BOOST_LOG(info) << '\t' << key;
      }

      return 7;
    }

    return fn->second(argv[0], config::sunshine.cmd.argc, config::sunshine.cmd.argv);
  }

#ifdef _WIN32
  config::select_all_gamepad_drivers_if_licensed(lvh::get_license_status().license.licensed());
#endif

  // Adding guard here first as it also performs recovery after crash,
  // otherwise people could theoretically end up without display output.
  // It also should be destroyed before forced shutdown to expedite the cleanup.
  auto display_device_deinit_guard = display_device::init(platf::appdata() / "display_device.state", config::video);
  if (!display_device_deinit_guard) {
    BOOST_LOG(error) << "Display device session failed to initialize"sv;
  }

#ifdef _WIN32
  // Modify relevant NVIDIA control panel settings if the system has corresponding gpu
  if (nvprefs_instance.load()) {
    // Restore global settings to the undo file left by improper termination of sunshine.exe
    nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
    // Modify application settings for sunshine.exe
    nvprefs_instance.modify_application_profile();
    // Modify global settings, undo file is produced in the process to restore after improper termination
    nvprefs_instance.modify_global_profile();
    // Unload dynamic library to survive driver re-installation
    nvprefs_instance.unload();
  }

  // Wait as long as possible to terminate Sunshine.exe during logoff/shutdown
  SetProcessShutdownParameters(0x100, SHUTDOWN_NORETRY);

  // We must create a hidden window to receive shutdown notifications since we load gdi32.dll
  std::promise<HWND> session_monitor_hwnd_promise;
  auto session_monitor_hwnd_future = session_monitor_hwnd_promise.get_future();
  std::promise<void> session_monitor_join_thread_promise;
  auto session_monitor_join_thread_future = session_monitor_join_thread_promise.get_future();

  std::jthread session_monitor_thread([&]() {
    platf::set_thread_name("session_monitor");
    session_monitor_join_thread_promise.set_value_at_thread_exit();

    WNDCLASSA wnd_class {};
    wnd_class.lpszClassName = "SunshineSessionMonitorClass";
    wnd_class.lpfnWndProc = SessionMonitorWindowProc;
    if (!RegisterClassA(&wnd_class)) {
      session_monitor_hwnd_promise.set_value(nullptr);
      BOOST_LOG(error) << "Failed to register session monitor window class"sv << std::endl;
      return;
    }

    auto wnd = CreateWindowExA(
      0,
      wnd_class.lpszClassName,
      "Sunshine Session Monitor Window",
      0,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      nullptr,
      nullptr,
      nullptr,
      nullptr
    );

    session_monitor_hwnd_promise.set_value(wnd);

    if (!wnd) {
      BOOST_LOG(error) << "Failed to create session monitor window"sv << std::endl;
      return;
    }

    ShowWindow(wnd, SW_HIDE);

    // Run the message loop for our window
    MSG msg {};
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessage(&msg);
    }
  });

  auto session_monitor_join_thread_guard = util::fail_guard([&]() {
    if (session_monitor_hwnd_future.wait_for(1s) == std::future_status::ready) {
      if (HWND session_monitor_hwnd = session_monitor_hwnd_future.get()) {
        PostMessage(session_monitor_hwnd, WM_CLOSE, 0, 0);
      }

      if (session_monitor_join_thread_future.wait_for(1s) == std::future_status::ready) {
        session_monitor_thread.join();
        return;
      } else {
        BOOST_LOG(warning) << "session_monitor_join_thread_future reached timeout";
      }
    } else {
      BOOST_LOG(warning) << "session_monitor_hwnd_future reached timeout";
    }

    session_monitor_thread.detach();
  });

#endif

  task_pool.start(1);

  // Create signal handler after logging has been initialized
  auto shutdown_event = mail::man->event<bool>(mail::shutdown);
  on_signal(SIGINT, [&force_shutdown, &display_device_deinit_guard, shutdown_event]() {
    BOOST_LOG(info) << "Interrupt handler called"sv;

    auto task = []() {
      BOOST_LOG(fatal) << "10 seconds passed, yet Sunshine's still running: Forcing shutdown"sv;
      logging::log_flush();
      lifetime::debug_trap();
    };
    force_shutdown = task_pool.pushDelayed(task, 10s).task_id;

    // Break out of the main loop
    shutdown_event->raise(true);

    if (tray_is_enabled && config::sunshine.system_tray) {
      system_tray::end_tray();
    }

    display_device_deinit_guard = nullptr;
  });

  on_signal(SIGTERM, [&force_shutdown, &display_device_deinit_guard, shutdown_event]() {
    BOOST_LOG(info) << "Terminate handler called"sv;

    auto task = []() {
      BOOST_LOG(fatal) << "10 seconds passed, yet Sunshine's still running: Forcing shutdown"sv;
      logging::log_flush();
      lifetime::debug_trap();
    };
    force_shutdown = task_pool.pushDelayed(task, 10s).task_id;

    // Break out of the main loop
    shutdown_event->raise(true);

    if (tray_is_enabled && config::sunshine.system_tray) {
      system_tray::end_tray();
    }

    display_device_deinit_guard = nullptr;
  });

#ifdef _WIN32
  // Terminate gracefully on Windows when console window is closed
  SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif

  proc::refresh(config::stream.file_apps);

  // If any of the following fail, we log an error and continue event though sunshine will not function correctly.
  // This allows access to the UI to fix configuration problems or view the logs.

  auto platf_deinit_guard = platf::init();
  if (!platf_deinit_guard) {
    BOOST_LOG(error) << "Platform failed to initialize"sv;
  }

  // Capture the pre-request state so access granted during this launch causes
  // one clean restart after every verifiable required permission is available.
  const bool permission_restart_needed = !platf::required_permissions_granted(platf::get_permission_statuses());
#ifdef __APPLE__
  platf::request_startup_permissions(tray_is_enabled && config::sunshine.system_tray);
#endif

  auto proc_deinit_guard = proc::init();
  if (!proc_deinit_guard) {
    BOOST_LOG(error) << "Proc failed to initialize"sv;
  }

  reed_solomon_init();
  auto input_deinit_guard = input::init();

  if (config::input.controller && input::probe_gamepads()) {
    BOOST_LOG(warning) << "No gamepad input is available"sv;
  }

  if (video::probe_encoders()) {
    BOOST_LOG(error) << "Video failed to find working encoder"sv;
  }

  if (http::init()) {
    BOOST_LOG(fatal) << "HTTP interface failed to initialize"sv;

#ifdef _WIN32
    BOOST_LOG(fatal) << "To relaunch Sunshine successfully, use the shortcut in the Start Menu. Do not run Sunshine.exe manually."sv;
    std::this_thread::sleep_for(10s);
#endif

    return -1;
  }

  std::unique_ptr<platf::deinit_t> mDNS;
  auto sync_mDNS = std::async(std::launch::async, [&mDNS]() {
    mDNS = platf::publish::start();
  });

  std::unique_ptr<platf::deinit_t> upnp_unmap;
  auto sync_upnp = std::async(std::launch::async, [&upnp_unmap]() {
    upnp_unmap = upnp::start();
  });

  // FIXME: Temporary workaround: Simple-Web_server needs to be updated or replaced
  if (shutdown_event->peek()) {
    return lifetime::desired_exit_code;
  }

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  auto rustdesk_broker = stream_broker::start(config::sunshine.rustdesk_client_path);
#endif
  std::jthread httpThread {nvhttp::start};
  std::jthread configThread {confighttp::start};
  std::jthread rtspThread {rtsp_stream::start, nullptr};

#ifdef _WIN32
  // If we're using the default port and GameStream is enabled, warn the user
  if (config::sunshine.port == 47989 && is_gamestream_enabled()) {
    BOOST_LOG(fatal) << "GameStream is still enabled in GeForce Experience! This *will* cause streaming problems with Sunshine!"sv;
    BOOST_LOG(fatal) << "Disable GameStream on the SHIELD tab in GeForce Experience or change the Port setting on the Advanced tab in the Sunshine Web UI."sv;
  }
#endif

  if (tray_is_enabled && config::sunshine.system_tray) {
    BOOST_LOG(info) << "Starting system tray"sv;
#if defined(_WIN32) || defined(__APPLE__)
    system_tray::prepare_tray_virtualhid_license();
    system_tray::prepare_tray_virtualhid_driver();
#endif
#ifdef _WIN32
    // TODO: Windows has a weird bug where when running as a service and on the first Windows boot,
    // the tray icon would not appear even though Sunshine is running correctly otherwise.
    // Restarting the service would allow the icon to appear normally.
    // For now we will keep the Windows tray icon on a separate thread.
    // Ideally, we would run the system tray on the main thread for all platforms.
    system_tray::init_tray_threaded();
#else
    system_tray::init_tray();
#endif
  }

#ifdef __APPLE__
  std::jthread macos_audio_permission_requester;
  if (!permission_restart_needed) {
    macos_audio_permission_requester = std::jthread([]() {
      platf::request_startup_system_audio_permission();
    });
  }
#endif

  std::jthread permission_watcher;
  if (permission_restart_needed) {
    permission_watcher = std::jthread([](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (platf::required_permissions_granted(platf::get_permission_statuses())) {
          BOOST_LOG(info) << "Required permissions granted; restarting Sunshine"sv;
          platf::restart();
          return;
        }
        std::this_thread::sleep_for(2s);
      }
    });
  }

  mainThreadLoop(shutdown_event);

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  rustdesk_broker.request_stop();
  if (rustdesk_broker.joinable()) {
    rustdesk_broker.join();
  }
#endif
  permission_watcher.request_stop();
  if (permission_watcher.joinable()) {
    permission_watcher.join();
  }
#ifdef __APPLE__
  if (macos_audio_permission_requester.joinable()) {
    macos_audio_permission_requester.join();
  }
#endif

  httpThread.join();
  configThread.join();
  rtspThread.join();

  task_pool.stop();
  task_pool.join();

#ifdef _WIN32
  // Restore global NVIDIA control panel settings
  if (nvprefs_instance.owning_undo_file() && nvprefs_instance.load()) {
    nvprefs_instance.restore_global_profile();
    nvprefs_instance.unload();
  }
#endif

  return lifetime::desired_exit_code;
}
