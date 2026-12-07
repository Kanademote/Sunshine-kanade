/**
 * @file src/stream_broker.cpp
 * @brief Windows local RustDesk streaming broker and isolated worker supervision.
 */

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  // standard includes
  #include <algorithm>
  #include <array>
  #include <chrono>
  #include <cstddef>
  #include <cstring>
  #include <cwchar>
  #include <mutex>
  #include <stop_token>
  #include <type_traits>
  #include <vector>

  // platform includes
  // clang-format off
  #include <winsock2.h>
  #include <windows.h>
  #include <aclapi.h>
  #include <shlobj.h>
  #include <userenv.h>
  #include <wtsapi32.h>
  // clang-format on

  // local includes
  #include "globals.h"
  #include "logging.h"
  #include "remote_capture.h"
  #include "stream_broker.h"
  #include "thread_safe.h"
  #include "utility.h"

namespace stream_broker {
  using namespace std::chrono_literals;
  namespace fs = std::filesystem;

  namespace {
    using handle_t = util::safe_ptr_v2<void, BOOL, &CloseHandle>;
    using service_t = util::safe_ptr_v2<std::remove_pointer_t<SC_HANDLE>, BOOL, &CloseServiceHandle>;

    constexpr DWORD pipe_client_access = FILE_GENERIC_READ | FILE_WRITE_DATA;
    constexpr std::size_t pipe_instances = 4;
    constexpr auto startup_timeout = 15s;
    constexpr auto request_timeout = 3s;

    // Retained in the binary for read-only capability discovery; not an authorization credential.
    constexpr char marker[] = "KANADE_SUNSHINE_STREAM_IPC_V1";
    HANDLE worker_parent = nullptr, worker_open = nullptr, worker_initialized = nullptr, worker_pin = nullptr;
    operation worker_role = operation::status;
    safe::queue_t<input_record_t> worker_input {128, safe::queue_t<input_record_t>::overflow_policy_e::reject};

    /** @brief Convert INVALID_HANDLE_VALUE to the RAII representation of failure. */
    handle_t file_handle(HANDLE handle) {
      return handle_t {handle == INVALID_HANDLE_VALUE ? nullptr : handle};
    }

    /** @brief Query a sized, aligned Win32 token information record. */
    std::vector<std::max_align_t> token_info(HANDLE token, TOKEN_INFORMATION_CLASS kind) {
      DWORD bytes = 0;
      GetTokenInformation(token, kind, nullptr, 0, &bytes);
      if (!bytes || bytes > 64 * 1024) {
        return {};
      }
      std::vector<std::max_align_t> data((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
      return GetTokenInformation(token, kind, data.data(), bytes, &bytes) ? std::move(data) : std::vector<std::max_align_t> {};
    }

    /** @brief Open a process token without inheriting its authority. */
    handle_t process_token(HANDLE process, DWORD access = TOKEN_QUERY) {
      HANDLE token = nullptr;
      return OpenProcessToken(process, access, &token) ? handle_t {token} : handle_t {};
    }

    /** @brief Capture user identity and the specific logon (not merely username or Windows session number). */
    struct identity_t {
      std::vector<std::max_align_t> user, groups;
      LUID logon {};
      bool elevated = false, system = false;

      PSID sid() const {
        return user.empty() ? nullptr : reinterpret_cast<const TOKEN_USER *>(user.data())->User.Sid;
      }

      PSID logon_sid() const {
        if (!groups.empty()) {
          const auto *values = reinterpret_cast<const TOKEN_GROUPS *>(groups.data());
          for (DWORD i = 0; i < values->GroupCount; ++i) {
            if ((values->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
              return values->Groups[i].Sid;
            }
          }
        }
        return nullptr;
      }
    };

    /** @brief Snapshot a local token's identity and elevation. */
    std::optional<identity_t> identity(HANDLE token) {
      if (!token) {
        return std::nullopt;
      }
      auto user = token_info(token, TokenUser);
      auto groups = token_info(token, TokenGroups);
      TOKEN_STATISTICS stats {};
      TOKEN_ELEVATION elevation {};
      DWORD count = 0;
      if (user.empty() || groups.empty() || !GetTokenInformation(token, TokenStatistics, &stats, sizeof(stats), &count) || !GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &count)) {
        return std::nullopt;
      }
      const bool system = IsWellKnownSid(reinterpret_cast<const TOKEN_USER *>(user.data())->User.Sid, WinLocalSystemSid);
      return identity_t {std::move(user), std::move(groups), stats.AuthenticationId, !!elevation.TokenIsElevated, system};
    }

    /** @brief Match both user and authentication LUID. */
    bool same_logon(const identity_t &a, const identity_t &b) {
      return a.logon.HighPart == b.logon.HighPart && a.logon.LowPart == b.logon.LowPart && EqualSid(a.sid(), b.sid());
    }

    /** @brief Confirm a process still exists and is in the active physical console. */
    bool in_console(HANDLE process, DWORD session) {
      DWORD observed = 0;
      return session != 0 && session != 0xffffffff && WTSGetActiveConsoleSessionId() == session && WaitForSingleObject(process, 0) == WAIT_TIMEOUT && ProcessIdToSessionId(GetProcessId(process), &observed) && observed == session;
    }

    /** @brief Check that a service generation still belongs to the current WTS logon, not just its console session ID. */
    bool current_logon(DWORD session, const identity_t &expected) {
      HANDLE raw = nullptr;
      if (WTSGetActiveConsoleSessionId() != session || !WTSQueryUserToken(session, &raw)) {
        return false;
      }
      handle_t token {raw};
      TOKEN_STATISTICS stats {};
      DWORD count = 0;
      return GetTokenInformation(token.get(), TokenStatistics, &stats, sizeof(stats), &count) &&
             stats.AuthenticationId.HighPart == expected.logon.HighPart && stats.AuthenticationId.LowPart == expected.logon.LowPart &&
             WTSGetActiveConsoleSessionId() == session;
    }

    /** @brief Query a fixed OS folder; never trust the process environment's LocalAppData or Program Files. */
    std::optional<fs::path> known_folder(REFKNOWNFOLDERID id) {
      PWSTR path = nullptr;
      if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &path)) || !path) {
        return std::nullopt;
      }
      auto free_path = util::fail_guard([&] {
        CoTaskMemFree(path);
      });
      return fs::path {path};
    }

    /** @brief An executable identity pinned with an exclusive-to-read file handle. */
    struct image_t {
      handle_t file;
      fs::path path;
      BY_HANDLE_FILE_INFORMATION file_id {};
    };

    /** @brief Resolve an absolute, drive-local executable path and pin its file identity. */
    std::optional<image_t> pin_image(const fs::path &path) {
      const auto &name = path.native();
      if (!path.is_absolute() || name.size() < 4 || name[1] != L':' || name.find(L':', 2) != std::wstring::npos || _wcsicmp(path.extension().c_str(), L".exe") != 0) {
        return std::nullopt;
      }
      const auto drive_type = GetDriveTypeW(path.root_path().c_str());
      if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE) {
        return std::nullopt;
      }
      auto file = file_handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      BY_HANDLE_FILE_INFORMATION file_id {};
      if (!file || !GetFileInformationByHandle(file.get(), &file_id) || file_id.nNumberOfLinks != 1 || (file_id.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        return std::nullopt;
      }
      std::wstring canonical(32768, L'\0');
      const auto size = GetFinalPathNameByHandleW(file.get(), canonical.data(), static_cast<DWORD>(canonical.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
      if (size < 7 || size >= canonical.size() || !canonical.starts_with(L"\\\\?\\")) {
        return std::nullopt;
      }
      canonical = canonical.substr(4, size - 4);
      if (_wcsicmp(path.lexically_normal().c_str(), canonical.c_str()) != 0) {
        return std::nullopt;
      }
      return image_t {std::move(file), fs::path {canonical}, file_id};
    }

    /** @brief Read a live process image without trusting argv[0] or any PID from the request. */
    std::optional<image_t> process_image(HANDLE process) {
      std::wstring path(32768, L'\0');
      DWORD size = static_cast<DWORD>(path.size());
      if (!QueryFullProcessImageNameW(process, 0, path.data(), &size)) {
        return std::nullopt;
      }
      path.resize(size);
      return pin_image(path);
    }

    /** @brief Compare canonical paths and stable volume/file identity of pinned handles. */
    bool same_image(const image_t &a, const image_t &b) {
      return _wcsicmp(a.path.c_str(), b.path.c_str()) == 0 && a.file_id.dwVolumeSerialNumber == b.file_id.dwVolumeSerialNumber && a.file_id.nFileIndexHigh == b.file_id.nFileIndexHigh && a.file_id.nFileIndexLow == b.file_id.nFileIndexLow;
    }

    /** @brief Restrict an installed image's writable principals to trusted Windows installers/admins. */
    bool installer_sid(PSID sid) {
      std::array<BYTE, SECURITY_MAX_SID_SIZE> builtin {};
      DWORD size = static_cast<DWORD>(builtin.size());
      return sid && (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid) ||
                     (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, builtin.data(), &size) && EqualSid(sid, builtin.data())) ||
                     (IsValidSid(sid) && *GetSidSubAuthorityCount(sid) == 6 && GetSidIdentifierAuthority(sid)->Value[5] == 5 &&
                      *GetSidSubAuthority(sid, 0) == 80 && *GetSidSubAuthority(sid, 1) == 956008885 && *GetSidSubAuthority(sid, 2) == 3418522649U &&
                      *GetSidSubAuthority(sid, 3) == 1831038044 && *GetSidSubAuthority(sid, 4) == 1853292631 && *GetSidSubAuthority(sid, 5) == 2271478464U));  // NT SERVICE\TrustedInstaller
    }

    /** @brief Fail closed for untrusted writable, redirected, unsupported, or owner-replaceable installed paths. */
    bool protected_entry(const fs::path &path, bool directory) {
      auto handle = file_handle(CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      BY_HANDLE_FILE_INFORMATION info {};
      if (!handle || !GetFileInformationByHandle(handle.get(), &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory) {
        return false;
      }
      PACL acl = nullptr;
      PSID owner = nullptr;
      PSECURITY_DESCRIPTOR descriptor = nullptr;
      if (GetSecurityInfo(handle.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS) {
        return false;
      }
      auto release = util::fail_guard([&] {
        LocalFree(descriptor);
      });
      if (!acl || !installer_sid(owner)) {
        return false;
      }
      constexpr ACCESS_MASK change = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
      for (DWORD i = 0; i < acl->AceCount; ++i) {
        void *raw = nullptr;
        if (!GetAce(acl, i, &raw)) {
          return false;
        }
        const auto *header = static_cast<const ACE_HEADER *>(raw);
        if ((header->AceFlags & INHERIT_ONLY_ACE) || header->AceType == ACCESS_DENIED_ACE_TYPE || header->AceType == SYSTEM_AUDIT_ACE_TYPE) {
          continue;
        }
        if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
          auto *ace = static_cast<ACCESS_ALLOWED_ACE *>(raw);
          if ((ace->Mask & change) && !installer_sid(&ace->SidStart)) {
            return false;
          }
        } else {
          return false;
        }
      }
      return true;
    }

    /** @brief Allow privileged trust only beneath native Program Files, with a protected lexical ancestry. */
    bool protected_install(const image_t &image) {
      const auto root = known_folder(FOLDERID_ProgramFiles);
      if (!root || GetDriveTypeW(image.path.root_path().c_str()) != DRIVE_FIXED || !protected_entry(image.path, false)) {
        return false;
      }
      for (auto parent = image.path.parent_path(); parent != parent.root_path(); parent = parent.parent_path()) {
        if (!protected_entry(parent, true)) {
          return false;
        }
        if (_wcsicmp(parent.c_str(), root->c_str()) == 0) {
          return true;
        }
      }
      return false;
    }

    /** @brief Read the fixed service's exact registered executable, permitting only its specified literal argument. */
    std::optional<image_t> installed_image(const wchar_t *name, std::wstring_view suffix, bool require_system = true) {
      service_t scm {OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
      service_t service {scm ? OpenServiceW(scm.get(), name, SERVICE_QUERY_CONFIG) : nullptr};
      DWORD bytes = 0;
      if (!service || QueryServiceConfigW(service.get(), nullptr, 0, &bytes) || GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes > 64 * 1024) {
        return std::nullopt;
      }
      std::vector<std::max_align_t> data((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
      auto *config = reinterpret_cast<QUERY_SERVICE_CONFIGW *>(data.data());
      if (!QueryServiceConfigW(service.get(), config, bytes, &bytes) || config->dwServiceType != SERVICE_WIN32_OWN_PROCESS || !config->lpBinaryPathName || (require_system && (!config->lpServiceStartName || (_wcsicmp(config->lpServiceStartName, L"LocalSystem") != 0 && _wcsicmp(config->lpServiceStartName, L"NT AUTHORITY\\SYSTEM") != 0)))) {
        return std::nullopt;
      }
      const std::wstring_view command {config->lpBinaryPathName};
      const auto end = command.find(L'"', 1);
      if (!command.starts_with(L'"') || end == command.npos || command.substr(end + 1) != suffix) {
        return std::nullopt;
      }
      auto image = pin_image(fs::path {command.substr(1, end - 1)});
      return image && protected_install(*image) ? std::move(image) : std::nullopt;
    }

    /** @brief Revert identification impersonation before making any privilege or filesystem decision. */
    std::optional<identity_t> pipe_identity(HANDLE pipe) {
      if (!ImpersonateNamedPipeClient(pipe)) {
        return std::nullopt;
      }
      HANDLE raw = nullptr;
      const bool opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw) != 0;
      if (!RevertToSelf()) {
        std::terminate();
      }
      handle_t token {raw};
      return opened ? identity(token.get()) : std::nullopt;
    }

    /** @brief Execute one cancelable synchronous wait over an overlapped pipe operation. */
    bool pipe_operation(HANDLE pipe, const auto &begin, DWORD &count, const auto &live, const auto deadline) {
      handle_t event {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      if (!event) {
        return false;
      }
      OVERLAPPED request {};
      request.hEvent = event.get();
      if (begin(request)) {
        return true;
      }
      if (GetLastError() != ERROR_IO_PENDING) {
        return false;
      }
      while (live() && std::chrono::steady_clock::now() < deadline) {
        const DWORD wait = WaitForSingleObject(event.get(), 25);
        if (wait == WAIT_OBJECT_0) {
          return GetOverlappedResult(pipe, &request, &count, FALSE) != 0;
        }
        if (wait != WAIT_TIMEOUT) {
          break;
        }
      }
      CancelIoEx(pipe, &request);
      GetOverlappedResult(pipe, &request, &count, TRUE);
      return false;
    }

    /** @brief Read or write a bounded span on the connected broker instance. */
    bool pipe_io(HANDLE pipe, void *data, DWORD size, DWORD &count, bool write, const auto &live, const auto deadline) {
      return pipe_operation(pipe, [&](OVERLAPPED &io) {
        return write ? WriteFile(pipe, data, size, &count, &io) != 0 : ReadFile(pipe, data, size, &count, &io) != 0;
      },
                            count,
                            live,
                            deadline);
    }

    /** @brief Accept a connect without blocking resident shutdown. */
    bool connect(HANDLE pipe, const auto &live) {
      DWORD count = 0;
      return pipe_operation(pipe, [&](OVERLAPPED &io) {
        return ConnectNamedPipe(pipe, &io) || GetLastError() == ERROR_PIPE_CONNECTED;
      },
                            count,
                            live,
                            std::chrono::steady_clock::time_point::max());
    }

    /** @brief Take exactly the KDS1 line; never read ahead into an RDM1 record. */
    std::optional<request_t> read_request(HANDLE pipe, const auto &live) {
      std::array<char, request_limit> line {};
      auto erase = util::fail_guard([&] {
        SecureZeroMemory(line.data(), line.size());
      });
      const auto deadline = std::chrono::steady_clock::now() + request_timeout;
      for (std::size_t i = 0; i < line.size(); ++i) {
        DWORD count = 0;
        if (!pipe_io(pipe, &line[i], 1, count, false, live, deadline) || count != 1) {
          return std::nullopt;
        }
        if (line[i] == '\n') {
          return parse_request({line.data(), i + 1});
        }
      }
      return std::nullopt;
    }

    /** @brief Reply before activating worker media I/O; only fixed errors or native PID/base leave the broker. */
    bool reply(HANDLE pipe, std::string text, const auto &live) {
      DWORD count = 0;
      return pipe_io(pipe, text.data(), static_cast<DWORD>(text.size()), count, true, live, std::chrono::steady_clock::now() + 1s) && count == text.size();
    }

    /** @brief Use least pipe ACL rights; clients may not instantiate or reconfigure this endpoint. */
    handle_t instance(const std::wstring &name, PSID console_sid, bool first) {
      alignas(DWORD) std::array<BYTE, SECURITY_MAX_SID_SIZE> system {};
      DWORD sid_size = static_cast<DWORD>(system.size());
      if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system.data(), &sid_size)) {
        return {};
      }
      // The server handle is created by the current owner. A SYSTEM server's logon client gets no create-instance bit.
      const auto own = identity(process_token(GetCurrentProcess()).get());
      if (!own) {
        return {};
      }
      std::array<EXPLICIT_ACCESSW, 3> entries {};
      const std::array<PSID, 3> allowed {own->sid(), system.data(), console_sid};
      for (std::size_t i = 0; i < entries.size(); ++i) {
        entries[i].grfAccessPermissions = i < 2 ? FILE_ALL_ACCESS : pipe_client_access;
        entries[i].grfAccessMode = GRANT_ACCESS;
        BuildTrusteeWithSidW(&entries[i].Trustee, allowed[i]);
      }
      PACL acl = nullptr;
      if (SetEntriesInAclW(static_cast<ULONG>(entries.size()), entries.data(), nullptr, &acl) != ERROR_SUCCESS) {
        return {};
      }
      auto release = util::fail_guard([&] {
        LocalFree(acl);
      });
      SECURITY_DESCRIPTOR descriptor {};
      if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) || !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE)) {
        return {};
      }
      SECURITY_ATTRIBUTES security {sizeof(security), &descriptor, FALSE};
      return file_handle(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0), PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, pipe_instances, 64 * 1024, 64 * 1024, 0, &security));
    }

    /** @brief Grant or revoke read-only SYSTEM broker verification rights for one physical logon. */
    bool set_broker_verification(PSID console_sid, bool allow) {
      PACL current = nullptr;
      PSECURITY_DESCRIPTOR descriptor = nullptr;
      const HANDLE process = GetCurrentProcess();
      if (GetSecurityInfo(process, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &current, nullptr, &descriptor) != ERROR_SUCCESS) {
        return false;
      }
      auto release = util::fail_guard([&] {
        LocalFree(descriptor);
      });
      if (!current) {
        return false;
      }
      EXPLICIT_ACCESSW entry {};
      entry.grfAccessPermissions = PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;
      entry.grfAccessMode = allow ? GRANT_ACCESS : REVOKE_ACCESS;
      BuildTrusteeWithSidW(&entry.Trustee, console_sid);
      PACL adjusted = nullptr;
      if (SetEntriesInAclW(1, &entry, current, &adjusted) != ERROR_SUCCESS) {
        return false;
      }
      auto free_acl = util::fail_guard([&] {
        LocalFree(adjusted);
      });
      return SetSecurityInfo(process, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, adjusted, nullptr) == ERROR_SUCCESS;
    }

    /** @brief Only these per-resident leases share state, guarded against concurrent PIN or worker release. */
    struct leases_t {
      std::mutex mutex;
      bool capture = false, game = false;
      HANDLE pin_event = nullptr, pin_write = nullptr, pair_peer = nullptr;
    };

    /** @brief Pass only explicit inheritable copies to the restricted worker, never ambient broker handles. */
    handle_t inherit(HANDLE source, DWORD access = 0) {
      HANDLE copy = nullptr;
      if (!source || !DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, access, TRUE, access ? 0 : DUPLICATE_SAME_ACCESS)) {
        return {};
      }
      return handle_t {copy};
    }

    /** @brief Create a private job whose handle is never inherited. */
    handle_t make_job() {
      handle_t job {CreateJobObjectW(nullptr, nullptr)};
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit {};
      limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      return job && SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limit, sizeof(limit)) ? std::move(job) : handle_t {};
    }

    /** @brief Start the pinned executable restricted to the active WTS user's token and exactly one worker role. */
    handle_t spawn(const image_t &self, HANDLE console_token, bool system, const request_t &request, HANDLE pipe, HANDLE job, HANDLE begin, HANDLE ready, HANDLE needed, HANDLE pin_input) {
      const auto failed = [system](const char *stage, DWORD code = ERROR_SUCCESS) -> handle_t {
        if (system) {
          if (code == ERROR_SUCCESS) {
            BOOST_LOG(info) << marker << ": SYSTEM worker failed at " << stage;
          } else {
            BOOST_LOG(info) << marker << ": SYSTEM worker failed at " << stage << " (Win32 " << code << ')';
          }
        }
        return {};
      };
      auto null_handle = file_handle(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
      auto null_io = inherit(null_handle.get());
      auto parent = inherit(GetCurrentProcess(), PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE);
      auto own_token = process_token(GetCurrentProcess());
      auto parent_identity = inherit(own_token.get(), TOKEN_QUERY);
      auto start_handle = inherit(begin, SYNCHRONIZE);
      auto ready_handle = inherit(ready, SYNCHRONIZE | EVENT_MODIFY_STATE);
      auto pin_handle = inherit(needed, SYNCHRONIZE | EVENT_MODIFY_STATE);
      const DWORD pipe_access = request.role == operation::capture      ? FILE_WRITE_DATA | SYNCHRONIZE :
                                request.role == operation::ingest_input ? FILE_GENERIC_READ | FILE_WRITE_DATA :
                                                                          FILE_GENERIC_READ;
      auto data = request.role == operation::pair ? inherit(pin_input, FILE_GENERIC_READ) : inherit(pipe, pipe_access);
      if (!null_io || !parent || !parent_identity || !start_handle || !ready_handle || !pin_handle || !data) {
        return failed("duplicate inherited handles");
      }
      HANDLE allow[] {null_io.get(), parent.get(), start_handle.get(), ready_handle.get(), pin_handle.get(), data.get(), parent_identity.get()};
      SIZE_T bytes = 0;
      InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
      if (!bytes || bytes > 64 * 1024) {
        return failed("size inherited handle list");
      }
      std::vector<std::max_align_t> buffer((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
      auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
      if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) {
        return failed("initialize inherited handle list", GetLastError());
      }
      auto destroy_attributes = util::fail_guard([&] {
        DeleteProcThreadAttributeList(attributes);
      });
      if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, allow, sizeof(allow), nullptr, nullptr)) {
        return failed("apply inherited handle list", GetLastError());
      }
      STARTUPINFOEXW startup {};
      startup.StartupInfo.cb = sizeof(startup);
      startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
      wchar_t desktop[] = L"winsta0\\default";
      startup.StartupInfo.lpDesktop = desktop;
      startup.StartupInfo.hStdOutput = request.role == operation::capture ? data.get() : null_io.get();
      startup.StartupInfo.hStdInput = request.role != operation::capture ? data.get() : null_io.get();
      startup.StartupInfo.hStdError = null_io.get();
      startup.lpAttributeList = attributes;

      const auto *role_arg = request.role == operation::capture      ? L"capture" :
                             request.role == operation::ingest_input ? L"ingest-input" :
                             request.role == operation::ingest       ? L"ingest" :
                                                                       L"pair";
      std::wstring command = L"\"" + self.path.native() + L"\" --rustdesk-stream-worker " + role_arg + L" " + std::to_wstring(request.display);
      for (auto handle : {parent.get(), start_handle.get(), ready_handle.get(), pin_handle.get(), parent_identity.get()}) {
        command += L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
      }
      constexpr DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
      void *environment = nullptr;
      if (!CreateEnvironmentBlock(&environment, console_token, FALSE)) {
        return failed("create console environment", GetLastError());
      }
      auto destroy_environment = util::fail_guard([&] {
        DestroyEnvironmentBlock(environment);
      });
      PROCESS_INFORMATION child {};
      const auto cwd = self.path.parent_path();
      const auto new_process = [&] {
        if (system) {
          return CreateProcessAsUserW(console_token, self.path.c_str(), command.data(), nullptr, nullptr, TRUE, flags, environment, cwd.c_str(), &startup.StartupInfo, &child);
        }
        return CreateProcessW(self.path.c_str(), command.data(), nullptr, nullptr, TRUE, flags, environment, cwd.c_str(), &startup.StartupInfo, &child);
      };
      if (!new_process()) {
        return failed("CreateProcessAsUserW", GetLastError());
      }
      handle_t process {child.hProcess}, thread {child.hThread};
      const bool assigned = AssignProcessToJobObject(job, process.get()) != 0;
      if (!assigned || ResumeThread(thread.get()) == DWORD(-1)) {
        const auto code = GetLastError();
        TerminateProcess(process.get(), 1);
        return failed(assigned ? "resume worker" : "assign worker to job", code);
      }
      return process;
    }

    /** @brief Probe only connection liveness, without consuming any worker media records. */
    bool connected(HANDLE pipe) {
      return PeekNamedPipe(pipe, nullptr, 0, nullptr, nullptr, nullptr) != 0;
    }

    /** @brief Bind the complete pipe generation to a single physical logon SID. */
    std::optional<std::array<handle_t, pipe_instances>> make_instances(DWORD session, PSID console_sid) {
      const auto name = L"\\\\.\\pipe\\Kanademote.Sunshine.Stream.v1." + std::to_wstring(session);
      std::array<handle_t, pipe_instances> instances;
      for (std::size_t i = 0; i < instances.size(); ++i) {
        instances[i] = instance(name, console_sid, i == 0);
        if (!instances[i]) {
          return std::nullopt;
        }
      }
      return std::optional {std::move(instances)};
    }

    /** @brief Supervise the one authenticated request and its optional role lease. */
    void serve(HANDLE pipe, DWORD session, const identity_t &console, HANDLE console_token, bool system, const image_t &self, const std::optional<image_t> &binding, const std::optional<image_t> &installed, leases_t &leases, std::stop_token stop) {
      const auto resident = [&] {
        return !stop.stop_requested() && WTSGetActiveConsoleSessionId() == session;
      };
      ULONG pid = 0;
      if (!GetNamedPipeClientProcessId(pipe, &pid) || !pid) {
        return;
      }
      handle_t peer {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
      const auto live = [&] {
        return resident() && peer && in_console(peer.get(), session);
      };
      if (!live()) {
        return;
      }
      auto request = read_request(pipe, live);
      const auto caller = pipe_identity(pipe);
      const auto primary = identity(process_token(peer.get()).get());
      const auto image = process_image(peer.get());
      const auto ready = [&](DWORD ready_pid, unsigned int port) {
        return reply(pipe, "KDS1 READY " + std::to_string(ready_pid) + " " + std::to_string(port) + "\n", live);
      };
      const auto error = [&](const char *reason) {
        reply(pipe, std::string {"KDS1 ERROR "} + reason + '\n', live);
      };
      if (!caller || !primary || !same_logon(*caller, *primary) || !image || (primary->system ? !installed || !same_image(*installed, *image) : primary->elevated || !same_logon(console, *primary) || ((!binding || !same_image(*binding, *image)) && (!installed || !same_image(*installed, *image))))) {
        error("DENIED");
        return;
      }
      if (!request) {
        error("BAD_REQUEST");
        return;
      }
      auto wipe_pin = util::fail_guard([&] {
        SecureZeroMemory(request->pin.data(), request->pin.size());
      });
      const auto console_ready = [&] {
        return remote_capture::current_desktop_is_interactive_default() && (!system || current_logon(session, console));
      };
      if (!console_ready()) {
        error("CONSOLE_UNAVAILABLE");
        return;
      }
      if (request->role == operation::status) {
        ready(GetCurrentProcessId(), 0);
        return;
      }
      if (request->role == operation::pin) {
        bool sent = false;
        {
          std::lock_guard lock {leases.mutex};
          if (leases.pair_peer && GetProcessId(leases.pair_peer) == pid && in_console(leases.pair_peer, session) && leases.pin_write && WaitForSingleObject(leases.pin_event, 0) == WAIT_OBJECT_0) {
            char bytes[5];
            std::copy(request->pin.begin(), request->pin.end(), bytes);
            bytes[4] = '\n';
            DWORD count = 0;
            sent = WriteFile(leases.pin_write, bytes, sizeof(bytes), &count, nullptr) && count == sizeof(bytes);
            SecureZeroMemory(bytes, sizeof(bytes));
            leases.pin_write = nullptr;  // One PIN per pairing lease; never cache or replay it.
          }
        }
        if (sent) {
          ready(GetCurrentProcessId(), 0);
        } else {
          error("NO_ACTIVE_PAIRING");
        }
        return;
      }

      auto &busy = request->role == operation::capture ? leases.capture : leases.game;
      {
        std::lock_guard lock {leases.mutex};
        if (busy) {
          error("PIPE_BUSY");
          return;
        }
        busy = true;
      }
      auto release = util::fail_guard([&] {
        std::lock_guard lock {leases.mutex};
        if (request->role == operation::pair) {
          leases.pin_event = leases.pin_write = leases.pair_peer = nullptr;
        }
        busy = false;
      });
      handle_t begin {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      handle_t initialized {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      handle_t needed {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
      auto job = make_job();
      handle_t input, writer;
      if (request->role == operation::pair) {
        HANDLE r = nullptr, w = nullptr;
        if (!CreatePipe(&r, &w, nullptr, 32)) {
          error("WORKER_FAILED");
          return;
        }
        input.reset(r);
        writer.reset(w);
      }
      if (!begin || !initialized || !needed || !job) {
        error("WORKER_FAILED");
        return;
      }
      if (!live() || !console_ready()) {
        error("CONSOLE_UNAVAILABLE");
        return;
      }
      auto child = spawn(self, console_token, system, *request, pipe, job.get(), begin.get(), initialized.get(), needed.get(), input.get());
      input.reset();
      if (!child) {
        error("WORKER_FAILED");
        return;
      }
      auto terminate = util::fail_guard([&] {
        {
          std::lock_guard lock {leases.mutex};
          if (request->role == operation::pair) {
            leases.pin_event = leases.pin_write = leases.pair_peer = nullptr;
          }
        }
        TerminateJobObject(job.get(), 1);
        WaitForSingleObject(child.get(), 1000);
      });
      const auto supervised = [&] {
        return live() && connected(pipe) && console_ready();
      };
      const auto deadline = std::chrono::steady_clock::now() + startup_timeout;
      while (supervised() && std::chrono::steady_clock::now() < deadline && WaitForSingleObject(child.get(), 0) == WAIT_TIMEOUT) {
        if (WaitForSingleObject(initialized.get(), 25) == WAIT_OBJECT_0 && WaitForSingleObject(child.get(), 0) == WAIT_TIMEOUT) {
          if (request->role == operation::pair) {
            std::lock_guard lock {leases.mutex};
            leases.pin_event = needed.get();
            leases.pin_write = writer.get();
            leases.pair_peer = peer.get();
          }
          if (supervised() && ready(GetProcessId(child.get()), request->role == operation::capture ? 0 : base_port) && supervised() && SetEvent(begin.get())) {
            while (supervised() && WaitForSingleObject(child.get(), 100) == WAIT_TIMEOUT) {}
          }
          return;
        }
      }
      if (live() && connected(pipe)) {
        if (system) {
          DWORD code = 0;
          if (WaitForSingleObject(child.get(), 0) == WAIT_OBJECT_0 && GetExitCodeProcess(child.get(), &code)) {
            BOOST_LOG(info) << marker << ": SYSTEM worker exited before readiness (exit code " << code << ')';
          } else if (!console_ready()) {
            BOOST_LOG(info) << marker << ": SYSTEM worker lost console before readiness";
          } else {
            BOOST_LOG(info) << marker << ": SYSTEM worker readiness timed out";
          }
        }
        error("WORKER_FAILED");
      }
    }

    /** @brief Own and revoke all role workers before a different logon is allowed to bind these pipe names. */
    void serve_generation(std::array<handle_t, pipe_instances> &instances, DWORD session, const identity_t &console, HANDLE token, bool system, const image_t &self, const std::optional<image_t> &binding, const std::optional<image_t> &installed, std::stop_token stop, HANDLE wake) {
      if (stop.stop_requested() || (system && !current_logon(session, console))) {
        return;
      }
      BOOST_LOG(info) << marker << ": local stream broker ready";
      leases_t leases;
      std::stop_source generation;
      const std::stop_callback cancel {stop, [&] {
                                         generation.request_stop();
                                       }};
      std::vector<std::jthread> threads;
      auto stop_instances = util::fail_guard([&] {
        generation.request_stop();
      });
      for (auto &instance : instances) {
        threads.emplace_back([&, pipe = instance.get()] {
          const auto live = [&] {
            return !generation.stop_requested() && WTSGetActiveConsoleSessionId() == session;
          };
          while (live() && connect(pipe, live)) {
            try {
              serve(pipe, session, console, token, system, self, binding, installed, leases, generation.get_token());
            } catch (...) {
              // Never echo a client's bytes or local path from a broker exception.
            }
            // A response already queued may outlive the server action. The client closes after reading it.
            const auto deadline = std::chrono::steady_clock::now() + 1s;
            while (live() && connected(pipe) && std::chrono::steady_clock::now() < deadline) {
              std::this_thread::sleep_for(10ms);
            }
            DisconnectNamedPipe(pipe);
          }
        });
      }
      if (system) {
        while (!stop.stop_requested() && current_logon(session, console) && WaitForSingleObject(wake, 1000) == WAIT_TIMEOUT) {}
        generation.request_stop();
      }
      for (auto &thread : threads) {
        thread.join();
      }
    }
  }  // namespace

  std::jthread start(const std::string &client_binding) {
    try {
      auto own_token = process_token(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE);
      auto own = identity(own_token.get());
      auto self = process_image(GetCurrentProcess());
      if (!own || !self || (!own->system && own->elevated)) {
        return {};
      }
      if (!own->system) {
        auto binding = client_binding.empty() ? std::optional<image_t> {} : pin_image(fs::path {std::u8string {client_binding.begin(), client_binding.end()}});
        auto installed = installed_image(L"RustDesk", L" --service");
        if (!binding && !installed) {
          return {};
        }
        const auto session = WTSGetActiveConsoleSessionId();
        HANDLE raw = nullptr;
        if (!in_console(GetCurrentProcess(), session) || !remote_capture::current_desktop_is_interactive_default() || !DuplicateTokenEx(own_token.get(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, nullptr, SecurityIdentification, TokenPrimary, &raw)) {
          return {};
        }
        handle_t console_token {raw};
        auto console = identity(console_token.get());
        if (!console || !console->logon_sid()) {
          return {};
        }
        auto instances = make_instances(session, console->logon_sid());
        if (!instances) {
          return {};
        }
        return std::jthread([session, console = std::move(*console), token = std::move(console_token), self = std::move(*self), binding = std::move(binding), installed = std::move(installed), instances = std::move(*instances)](std::stop_token stop) mutable {
          serve_generation(instances, session, console, token.get(), false, self, binding, installed, stop, nullptr);
        });
      }

      // The SCM child can precede logon or the other product's service registration.
      handle_t wake {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      if (!wake) {
        return {};
      }
      return std::jthread([self = std::move(*self), wake = std::move(wake)](std::stop_token stop) mutable {
        try {
          const std::stop_callback cancel {stop, [&] {
                                             SetEvent(wake.get());
                                           }};
          std::optional<image_t> installed;
          std::string_view last_stage;
          while (!stop.stop_requested()) {
            const auto session = WTSGetActiveConsoleSessionId();
            const auto prepare = [&]() -> std::string_view {
              if (!in_console(GetCurrentProcess(), session)) {
                return "active physical console session";
              }
              if (!remote_capture::current_desktop_is_interactive_default()) {
                return "interactive console";
              }
              HANDLE raw = nullptr;
              if (!WTSQueryUserToken(session, &raw)) {
                return "console token";
              }
              handle_t token {raw};
              auto console = identity(token.get());
              if (!console || console->system || console->elevated || !console->logon_sid()) {
                return "ordinary console identity";
              }
              if (!installed) {
                const auto service = installed_image(L"SunshineService", L"");
                if (!service || !protected_install(self) || _wcsicmp(service->path.filename().c_str(), L"sunshinesvc.exe") || _wcsicmp(service->path.parent_path().filename().c_str(), L"tools") || _wcsicmp((service->path.parent_path().parent_path() / L"sunshine.exe").c_str(), self.path.c_str())) {
                  return "trusted Sunshine service image";
                }
                installed = installed_image(L"RustDesk", L" --service");
                if (!installed) {
                  return "trusted RustDesk service image";
                }
              }
              if (!current_logon(session, *console)) {
                return "current console logon";
              }
              auto instances = make_instances(session, console->logon_sid());
              if (!instances) {
                return "local pipe creation";
              }
              if (!set_broker_verification(console->logon_sid(), true)) {
                return "broker process ACL";
              }
              bool revoked = false;
              {
                auto revoke = util::fail_guard([&] {
                  revoked = set_broker_verification(console->logon_sid(), false);
                });
                serve_generation(*instances, session, *console, token.get(), true, self, {}, installed, stop, wake.get());
              }
              return revoked ? std::string_view {} : "broker ACL revocation";
            };
            const auto stage = prepare();
            if (stop.stop_requested()) {
              break;
            }
            if (!stage.empty() && stage != last_stage) {
              BOOST_LOG(info) << marker << ": SYSTEM broker unavailable at " << stage;
            }
            last_stage = stage;
            // Do not open a fresh generation if the previous logon's access could not be removed.
            if (stage == "broker ACL revocation" || WaitForSingleObject(wake.get(), 1000) != WAIT_TIMEOUT) {
              return;
            }
          }
        } catch (...) {
          BOOST_LOG(info) << marker << ": SYSTEM broker initialization aborted";
        }
      });
    } catch (const std::exception &) {
      return {};
    }
  }

  std::optional<fs::path> initialize_worker(int argc, char *argv[], operation &role, std::string &display) {
    if (argc != 9 || std::string_view {argv[1]} != worker_command || !remote_capture::current_desktop_is_interactive_default()) {
      return std::nullopt;
    }
    const auto own = identity(process_token(GetCurrentProcess()).get());
    if (!own || own->system || own->elevated) {
      return std::nullopt;
    }
    const std::string_view command {argv[2]}, arg {argv[3]};
    if (command == "capture") {
      const auto request = parse_request(std::string {"KDS1 CAPTURE "} + argv[3] + '\n');
      if (!request) {
        return std::nullopt;
      }
      role = operation::capture;
      display = "\\\\.\\DISPLAY" + std::to_string(request->display);
    } else if (arg == "0" && command == "ingest") {
      role = operation::ingest;
    } else if (arg == "0" && command == "ingest-input") {
      role = operation::ingest_input;
    } else if (arg == "0" && command == "pair") {
      role = operation::pair;
    } else {
      return std::nullopt;
    }
    const auto parse_handle = [](std::string_view token) -> HANDLE {
      std::uintptr_t value = 0;
      const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
      DWORD flags = 0;
      auto handle = reinterpret_cast<HANDLE>(value);
      if (!value || handle == INVALID_HANDLE_VALUE || error != std::errc {} || end != token.data() + token.size() || !GetHandleInformation(handle, &flags) || !(flags & HANDLE_FLAG_INHERIT)) {
        return nullptr;
      }
      SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0);
      return handle;
    };
    worker_parent = parse_handle(argv[4]);
    worker_open = parse_handle(argv[5]);
    worker_initialized = parse_handle(argv[6]);
    worker_pin = parse_handle(argv[7]);
    const auto console = WTSGetActiveConsoleSessionId();
    if (!worker_parent || !worker_open || !worker_initialized || !worker_pin || !in_console(worker_parent, console) || WaitForSingleObject(worker_open, 0) != WAIT_TIMEOUT || WaitForSingleObject(worker_initialized, 0) != WAIT_TIMEOUT || WaitForSingleObject(worker_pin, 0) != WAIT_TIMEOUT) {
      return std::nullopt;
    }
    handle_t inherited_identity {parse_handle(argv[8])};
    const auto parent = identity(inherited_identity.get());
    const auto image = process_image(worker_parent);
    const auto self = process_image(GetCurrentProcess());
    if (!parent || !image || !self || !same_image(*image, *self) || (parent->system ? !protected_install(*image) : parent->elevated || !same_logon(*parent, *own))) {
      return std::nullopt;
    }
    worker_role = role;
    if (role == operation::capture) {
      return fs::path {};
    }
    const auto appdata = known_folder(FOLDERID_LocalAppData);
    if (!appdata) {
      return std::nullopt;
    }
    return *appdata / "Kanademote" / "Sunshine" / "GameStream";
  }

  bool worker_ready() {
    if (!worker_initialized || !SetEvent(worker_initialized)) {
      return false;
    }
    return wait_media_gate();
  }

  bool wait_media_gate() {
    const HANDLE signals[] {worker_parent, worker_open};
    return WaitForMultipleObjects(2, signals, FALSE, 30 * 1000) == WAIT_OBJECT_0 + 1;
  }

  void pin_needed(bool needed) {
    if (worker_pin && worker_role == operation::pair) {
      if (needed) {
        SetEvent(worker_pin);
      } else {
        ResetEvent(worker_pin);
      }
    }
  }

  bool uses_broker_media() {
    return worker_role == operation::capture || is_ingest(worker_role);
  }

  bool uses_broker_input() {
    return worker_role == operation::ingest_input;
  }

  bool queue_input(input_record_t record) {
    return uses_broker_input() && worker_input.raise(std::move(record));
  }

  std::jthread start_input_writer() {
    const HANDLE pipe = GetStdHandle(STD_INPUT_HANDLE);
    if (!uses_broker_input() || !pipe || pipe == INVALID_HANDLE_VALUE || GetFileType(pipe) != FILE_TYPE_PIPE) {
      return {};
    }
    return std::jthread {[pipe](std::stop_token stop) {
      const auto shutdown = mail::man->event<bool>(mail::shutdown);
      const auto finish = util::fail_guard([&] {
        worker_input.stop();
        shutdown->raise(true);
      });
      const HANDLE signals[] {worker_parent, worker_open};
      DWORD gate = WAIT_TIMEOUT;
      while (!stop.stop_requested() && !shutdown->view(0ms) && gate == WAIT_TIMEOUT) {
        gate = WaitForMultipleObjects(2, signals, FALSE, 25);
      }
      if (gate != WAIT_OBJECT_0 + 1) {
        return;
      }
      const auto live = [] {
        return WaitForSingleObject(worker_parent, 0) == WAIT_TIMEOUT && remote_capture::current_desktop_is_interactive_default();
      };
      const auto running = [&] {
        return !stop.stop_requested() && !shutdown->view(0ms) && live();
      };
      const auto write = [&](input_record_t &record, const auto &can_write, auto timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::size_t offset = 0;
        while (offset < record.size()) {
          const auto remaining = static_cast<DWORD>(record.size() - offset);
          DWORD count = 0;
          if (!can_write() || !pipe_io(pipe, record.data() + offset, remaining, count, true, can_write, deadline) || count == 0 || count > remaining) {
            return false;
          }
          offset += count;
        }
        return true;
      };
      while (running()) {
        if (auto record = worker_input.pop(25ms); record && running() && !write(*record, running, 250ms)) {
          // A partial or cancelled record cannot be followed safely by another one. Closing
          // the lease is the required release signal when RESET cannot be delivered.
          return;
        }
      }
      auto reset = encode_input(input_kind::reset);
      write(reset, live, 100ms);
    }};
  }

  bool media_io(void *pipe, void *bytes, std::uint32_t count, std::uint32_t &transferred, bool write) {
    DWORD done = 0;
    const auto live = [] {
      return WaitForSingleObject(worker_parent, 0) == WAIT_TIMEOUT && remote_capture::current_desktop_is_interactive_default();
    };
    const bool ok = live() && pipe_io(pipe, bytes, count, done, write, live, std::chrono::steady_clock::now() + 2s);
    transferred = done;
    return ok;
  }
}  // namespace stream_broker
#endif
