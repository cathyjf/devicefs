// SPDX-FileCopyrightText: Copyright 2026 Cathy J. Fitzpatrick <cathy@cathyjf.com>
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.

module;

#include <devicefs/strsafe_compat.h>

module devicefs.supervisor.native_backup:pbs;

import std;
import <devicefs/common.h>;
import <devicefs/malloca.h>;
import <devicefs/malloca_list.h>;
import <devicefs/windows_imports.h>;
import :internal;
import :s4u_logon;
import devicefs.bitmap_set;
import devicefs.constant_sequence;
import devicefs.file_reader;
import devicefs.lightweight_future;
import devicefs.stream_writer;
import devicefs.supervisor.account_management;
import devicefs.supervisor.configuration;
import devicefs.supervisor.embedded_artifacts;
import devicefs.supervisor.installation;
import devicefs.supervisor.materialize_oci;
import devicefs.supervisor.math;
import devicefs.supervisor.process_launch;
import devicefs.supervisor.process_privileges;
import devicefs.supervisor.temporary_paths;
import devicefs.terminal.safecast;
import devicefs.terminal.transcoding;

using devicefs::terminal::Transcode;

namespace internal {

using namespace std::chrono_literals;
using namespace std::string_view_literals;
using namespace wil::literals;

enum class PbsStandardOutput {
    Forward,
    Capture,
    Readiness,
};

template <class ArgumentRange, class ManifestCallable = std::monostate>
struct PbsFishRequest {
    const ArgumentRange &additional_arguments;
    std::string_view additional_program{};
    [[msvc::no_unique_address]] ManifestCallable snapshot_manifest;
    std::string_view rpc_password{};
    // If true, append the encryption-key document to the WSL input for
    // an operation that encrypts or decrypts backup data.
    bool send_encryption_key = false;
    PbsStandardOutput standard_output = PbsStandardOutput::Forward;
    std::chrono::milliseconds term_grace = 45s;
    std::chrono::milliseconds kill_grace = 30s;
};

constexpr auto kLocalDomain = L"."_zv;
constexpr auto kWslCreationFlags = DWORD{
    CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT};

[[nodiscard]] auto RunningAsLocalSystem() {
    auto is_local_system = false;
    const auto result = wil::test_token_membership_nothrow(
        &is_local_system, nullptr, SECURITY_NT_AUTHORITY, SECURITY_LOCAL_SYSTEM_RID);
    if (FAILED(result)) {
        WinError("could not identify the backup-supervisor account",
            ExplicitHresult{result});
    }
    return is_local_system;
}

[[nodiscard]] auto StartWslWithLogon(
    const wil::zwstring_view username,
    const wil::zwstring_view password,
    const std::filesystem::path &wsl_path,
    std::string &command,
    const std::filesystem::path &working_directory,
    const HANDLE standard_input,
    const HANDLE standard_output,
    const HANDLE standard_error) {
    const auto child_handles = std::array{
        DuplicateInheritableHandle(standard_input),
        DuplicateInheritableHandle(standard_output),
        DuplicateInheritableHandle(standard_error),
    };
    auto startup = STARTUPINFOW{
        .cb = sizeof(STARTUPINFOW),
        .dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES,
        .wShowWindow = SW_HIDE,
        .hStdInput = child_handles[0].get(),
        .hStdOutput = child_handles[1].get(),
        .hStdError = child_handles[2].get(),
    };
    auto wide_command = Transcode<std::wstring>(command);
    if (wide_command.length() > 1024) {
        // CreateProcessWithLogonW supports a maximum command line length of
        // 1024 characters. A longer command line will cause
        // CreateProcessWithLogonW to fail in a manner that is difficult to
        // diagnose. This explicit error makes the failure more identifiable.
        // See <https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createprocesswithlogonw>.
        throw std::runtime_error{std::format(
            "command line is {} characters, which is too long for CreateProcessWithLogonW: {}",
            wide_command.length(), command)};
    }
    auto process = wil::unique_process_information{};
    // This API copies STARTF_USESTDHANDLES itself and, unlike the service
    // launch path below, is available only when the caller is not LocalSystem.
    // Manual backups create no supervisor job, so do not request breakaway.
    if (!CreateProcessWithLogonW(
            username.c_str(), kLocalDomain.c_str(), password.c_str(),
            LOGON_WITH_PROFILE, wsl_path.c_str(), wide_command.data(),
            kWslCreationFlags,
            nullptr, working_directory.c_str(), &startup, &process)) {
        WinError("could not start WSL '{}' as configured account '{}'",
            std::wstring_view{wsl_path.native()},
            std::wstring_view{username.c_str(), username.size()});
    }
    return process;
}

struct CapturePipeOutput {
    [[nodiscard]] auto operator()(const std::span<const char8_t> data)
        -> PipeOutputConsumption {
        output.append(data);
        return data.size();
    }

    [[nodiscard]] auto Finish(const DWORD error) {
        if (error != ERROR_SUCCESS) {
            WinError("could not copy WSL output",
                ExplicitWin32Error{error});
        }
        return std::move(output);
    }

    devicefs::ReallocUtf8String output{};
};

template <class Operation>
class PipeReader {
    struct PipeReaderTask {
        wil::unique_handle source;
        Operation operation;
        auto operator()() noexcept(noexcept(operation.Finish(
                ReadPipeOutput(source.get(), operation)))) -> decltype(auto) {
            return operation.Finish(ReadPipeOutput(source.get(), operation));
        }
    };
public:
    PipeReader(wil::unique_handle &&source, Operation &&operation) :
        future_{PipeReaderTask{std::move(source), std::move(operation)}} {}

    [[nodiscard]]
    auto Finish() noexcept(noexcept(future_.Get())) -> decltype(auto) {
        return future_.Get();
    }
private:
    devicefs::AsyncFuture<PipeReaderTask,
        devicefs::FuturePolicy::DetachOnDestruction |
            devicefs::FuturePolicy::AllocateExternalState |
            devicefs::FuturePolicy::UseLongRunningCallbackHint> future_;
};

using PipeCopy = PipeReader<ForwardPipeOutput>;
using PipeCapture = PipeReader<CapturePipeOutput>;

class SambaReadinessReader {
    struct SambaTask {
        wil::unique_handle source;
        wil::unique_event_nothrow completion_signal;
        auto operator()() noexcept -> DWORD {
            const auto result = [this] noexcept -> DWORD {
                auto data_received = char{};
                auto number_of_bytes_read = DWORD{};
                if (!ReadFile(source.get(),
                        &data_received, sizeof(data_received),
                        &number_of_bytes_read, nullptr)) {
                    return GetLastError();
                }
                return (number_of_bytes_read == 1) ?
                    ERROR_SUCCESS : ERROR_BROKEN_PIPE;
            }();
            completion_signal.SetEvent();
            return result;
        }
    };
public:
    explicit SambaReadinessReader(wil::unique_handle &&source) :
        completion_{[] static {
            auto event = wil::unique_event_nothrow{};
            if (!event.try_create(
                    wil::EventOptions::ManualReset, nullptr)) {
                WinError("failed to create the Samba-readiness event");
            }
            return event;
        }()},
        future_{SambaTask{std::move(source), [this] {
            auto completion_signal = wil::unique_event_nothrow{};
            if (!DuplicateHandle(
                    GetCurrentProcess(), completion_.get(),
                    GetCurrentProcess(), completion_signal.addressof(),
                    0, FALSE, DUPLICATE_SAME_ACCESS)) {
                WinError("failed to duplicate the Samba-readiness event");
            }
            return completion_signal;
        }()}} {}

    auto GetEvent() const noexcept {
        return completion_.get();
    }

    auto Finish() noexcept(noexcept(future_.Get())) -> decltype(auto) {
        return future_.Get();
    }
private:
    wil::unique_event_nothrow completion_;
    devicefs::AsyncFuture<SambaTask,
        devicefs::FuturePolicy::DetachOnDestruction |
            devicefs::FuturePolicy::AllocateExternalState> future_;
};

struct WslProcess {
    struct ProfileCloser {
        using pointer = HANDLE;
        wil::unique_handle token;

        auto operator()(const HANDLE profile) const noexcept {
            UnloadUserProfile(token.get(), profile);
        }
    };

    std::unique_ptr<HANDLE, ProfileCloser> profile;
    wil::unique_process_information process;
    std::variant<std::monostate,
        PipeCopy, PipeCapture, SambaReadinessReader> standard_output;
    std::optional<PipeCopy> standard_error;

    constexpr auto GetToken(this auto &self) noexcept -> auto & {
        return self.profile.get_deleter().token;
    }

    WslProcess(const WslProcess &) = delete;
    auto operator=(const WslProcess &) -> WslProcess & = delete;
    WslProcess(WslProcess &&) = default;
    auto operator=(WslProcess &&) -> WslProcess & = delete;

    ~WslProcess() {
        if (profile && (process.hProcess != nullptr) &&
            !wil::handle_wait(process.hProcess, 0)) {
            // UnloadUserProfile must not run until the child has exited. An
            // abandoned WSL process therefore retains the loaded profile and
            // its associated token until this process exits.
            GetToken().release();
            profile.release();
        }
    }

    auto Finish() {
        struct PbsFishResult {
            int exit_code;
            std::optional<devicefs::ReallocUtf8String> standard_output;
        };
        using FinishForwarding = decltype([](auto &reader,
            const std::string_view context) static {
            if (const auto error = reader.Finish(); error != ERROR_SUCCESS) {
                TryWriteNonFatalError(context,
                    TryConstructWinError("", ExplicitWin32Error{error}));
            }
        });
        if (standard_error) {
            FinishForwarding::operator()(*standard_error,
                "failed to forward WSL standard error");
        }
        return PbsFishResult{
            .exit_code = std::bit_cast<int>(ProcessExitCode(process.hProcess)),
            .standard_output = std::visit([]<class T>(T &reader) static
                -> std::optional<devicefs::ReallocUtf8String> {
                if constexpr (std::is_same_v<T, PipeCapture>) {
                    return std::move(reader.Finish());
                } else if constexpr (std::is_same_v<T, PipeCopy>) {
                    FinishForwarding::operator()(reader,
                        "failed to forward WSL standard output");
                    return {};
                } else if constexpr (std::is_same_v<T, SambaReadinessReader>) {
                    reader.Finish();
                    return {};
                } else {
                    return {};
                }
            }, standard_output),
        };
    }

private:
    WslProcess() noexcept = default;
    friend class WslProcessFactory;
};

class WslProcessFactory {
private:
    [[nodiscard]] static auto StartWslAsConfiguredUser(
        const BackupConfiguration &, const auto &,
        const HANDLE, const HANDLE, const HANDLE);
    friend auto StartInchoateWslFishProcess(
        const BackupConfiguration &, const auto &);
};

[[nodiscard]] auto WslProcessFactory::StartWslAsConfiguredUser(
    const BackupConfiguration &configuration,
    const auto &arguments,
    const HANDLE standard_input,
    const HANDLE standard_output,
    const HANDLE standard_error) {
    const auto wsl_path = WslExecutablePath();
    const auto wsl_path_text = Transcode<std::string>(wsl_path.native());
    auto command = wil::ArgvToCommandLine(devicefs::DisjointRange{
        std::array{std::string_view{wsl_path_text}}, arguments});
    const auto wsl_directory = wsl_path.parent_path();
    const auto windows_username = Transcode<std::wstring>(
        configuration.windows_username);
    if (!RunningAsLocalSystem()) {
        auto result = WslProcess{};
        result.process = StartWslWithLogon(
            windows_username,
            ResetBackupAccountPassword(windows_username).c_str(),
            wsl_path, command, wsl_directory,
            standard_input, standard_output, standard_error);
        return result;
    }

    auto result = WslProcess{};
    result.profile = [&windows_username] -> decltype(result.profile) {
        auto token = LogOnWindowsAccountWithS4u(windows_username);
        auto profile = PROFILEINFOW{
            .dwSize = sizeof(PROFILEINFOW),
            .dwFlags = PI_NOUI,
            .lpUserName = [username_ = windows_username.c_str()] noexcept {
                [[gsl::suppress("type.3", justification:
                    "LoadUserProfileW retains a mutable historical parameter "
                    "for an input-only username.")]]
                return const_cast<PWSTR>(username_);
            }()
        };
        const auto privileges = ProcessPrivilegeEnabler{
            GetCurrentProcess(),
            std::array{
                wil::zwstring_view(SE_BACKUP_NAME),
                wil::zwstring_view(SE_RESTORE_NAME),
            },
            "the user profile privileges"sv};
        if (!LoadUserProfileW(token.get(), &profile)) {
            WinError("failed to load the profile for configured WSL account '{}'",
                std::wstring_view{windows_username});
        }
        return {profile.hProfile, WslProcess::ProfileCloser{std::move(token)}};
    }();

    // The default environment for a process created by `CreateProcessAsUser`
    // is the environment of the calling process. That is undesirable here
    // because the supervisor is running as a different, elevated user
    // compared to the user that will execute the WSL process. Therefore, we
    // create a new environment block to supply to `CreateProcessAsUser`.
    auto environment = [token_ = result.GetToken().get(), &windows_username] {
        auto environment = wil::unique_environment_block{};
        if (!CreateEnvironmentBlock(environment.addressof(), token_, FALSE)) {
            WinError("failed to create an environment block for configured "
                "WSL account '{}'", std::wstring_view{windows_username});
        }
        return environment;
    }();

    // `CreateProcessAsUser` must be used instead of `CreateProcessWithTokenW`
    // because `CreateProcessWithTokenW` has no `bInheritHandles` parameter,
    // so it cannot satisfy the documented requirements for
    // `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`.
    //
    // WSL is excluded from the job object because WSL manages its own runtime
    // infrastructure, such as its `init` process. Forcibly attempting to close
    // WSL's `init` process raises errors.
    result.process = StartProcessWithHandles(
        standard_input,
        standard_output,
        standard_error,
        [token = result.GetToken().get(), environment_ = environment.get(),
        &wsl_path_text, &command, &wsl_directory, &windows_username](
            STARTUPINFOA *const startup) {
            if (auto process = wil::unique_process_information{};
                CreateProcessAsUserA(
                    token, wsl_path_text.c_str(), command.data(),
                    nullptr, nullptr, TRUE,
                    kWslCreationFlags | CREATE_BREAKAWAY_FROM_JOB |
                        EXTENDED_STARTUPINFO_PRESENT,
                    environment_, Transcode<std::string>(
                        wsl_directory.native()).c_str(), startup, &process)) {
                return process;
            }
            WinError("failed to start WSL as the configured account ('{}')",
                std::wstring_view{windows_username});
        });
    return result;
}

struct InchoateWslFishProcess {
    WslProcess process;
    wil::unique_handle standard_input;
    wil::unique_handle standard_output;
    wil::unique_handle standard_error;
};

namespace inchoate_wsl_fish_detail {

struct UniquePipe {
    wil::unique_handle read;
    wil::unique_handle write;

    explicit UniquePipe() {
        if (!CreatePipe(read.addressof(), write.addressof(), nullptr, 0)) {
            WinError("failed to create a pipe for a Fish program");
        }
    }
};

} // namespace inchoate_wsl_fish_detail

[[nodiscard]] auto StartInchoateWslFishProcess(
    const BackupConfiguration &configuration,
    const auto &arguments) {
    const auto range_one = std::array{"--distribution"sv,
        std::string_view{configuration.wsl.distribution}};
    const auto range_two = configuration.wsl.linux_user ?
        MALLOCA_LIST(std::string_view, "--user"sv,
            std::string_view{*configuration.wsl.linux_user}) :
        MALLOCA_LIST(std::string_view);
    constexpr auto range_three = std::array{
        "--exec"sv, "/usr/local/bin/devicefs-wsl-startup-broker"sv,
        "--no-config"sv, "-c"sv,
        "read --null --global DEVICEFS_FISH_PROGRAM && eval $DEVICEFS_FISH_PROGRAM"sv,
        "--"sv};

    auto input = inchoate_wsl_fish_detail::UniquePipe{};
    auto output = inchoate_wsl_fish_detail::UniquePipe{};
    auto error = inchoate_wsl_fish_detail::UniquePipe{};
    return InchoateWslFishProcess{
        .process = WslProcessFactory::StartWslAsConfiguredUser(
            configuration,
            devicefs::DisjointRange{range_one, range_two} + range_three +
                arguments,
            input.read.get(), output.write.get(), error.write.get()),
        .standard_input = std::move(input.write),
        .standard_output = std::move(output.read),
        .standard_error = std::move(error.read),
    };
}

template <class T>
concept FishProgram = std::same_as<T, std::span<const char>> ||
    std::same_as<T, std::string_view>;

template <class T>
concept FishProgramRange = FishProgram<
    std::remove_cvref_t<decltype(*std::declval<T>().begin())>>;

[[nodiscard]] auto StartWslFish(InchoateWslFishProcess &&started,
    const FishProgramRange auto &programs,
    const std::span<const char8_t> standard_input,
    const PbsStandardOutput standard_output = PbsStandardOutput::Forward) {
    if (standard_output == PbsStandardOutput::Forward) {
        started.process.standard_output.emplace<PipeCopy>(
            std::move(started.standard_output),
            ForwardPipeOutput{
                .destination = GetStdHandle(STD_OUTPUT_HANDLE)});
    } else if (standard_output == PbsStandardOutput::Capture) {
        started.process.standard_output.emplace<PipeCapture>(
            std::move(started.standard_output), CapturePipeOutput{});
    } else {
        started.process.standard_output.emplace<SambaReadinessReader>(
            std::move(started.standard_output));
    }
    started.process.standard_error.emplace(
        std::move(started.standard_error),
        ForwardPipeOutput{
            .destination = GetStdHandle(STD_ERROR_HANDLE)});

    const auto write_input = [handle = started.standard_input.get(),
        &started = std::as_const(started)](const auto &input) {
        const auto result = WriteEntireBuffer(handle, input);
        if (result) {
            return;
        }
        const auto extra_message = [&started, &result] noexcept -> std::string {
            if (result.error() != ERROR_BROKEN_PIPE) {
                return {};
            }
            auto code = DWORD{};
            if (!GetExitCodeProcess(started.process.process.hProcess, &code) ||
                    (code == STILL_ACTIVE)) {
                return {};
            }
            try {
                return std::format(" because the WSL process terminated "
                    "prematurely with exit code 0x{:08x}"sv, code);
            } catch (...) {}
            return {};
        }();
        WinError("failed to write the WSL input{}",
            std::string_view{extra_message}, result.error());
    };
    for (const auto program : programs) {
        write_input(program);
    }
    constexpr auto kProgramTerminator = std::array{char{0}};
    write_input(kProgramTerminator);
    write_input(standard_input);
    started.standard_input.reset();
    return std::move(started.process);
}

enum class PbsFishSignal {
    Term,
    Kill,
};

[[nodiscard]] constexpr auto SignalText(
    const PbsFishSignal signal) noexcept -> std::string_view {
    switch (signal) {
    case PbsFishSignal::Term:
        return "TERM"sv;
    case PbsFishSignal::Kill:
        return "KILL"sv;
    }
    std::unreachable();
}

auto SendPbsFishSignal(
    const std::string_view pid_file,
    const std::string_view stop_file,
    const PbsFishSignal signal) {
    constexpr auto kControlTimeout = 15s;
    constexpr auto program =
        "touch $argv[2]; "
        "if test -s $argv[1]; kill -s $argv[3] (cat $argv[1]); end"sv;
    const auto text = SignalText(signal);
    const auto arguments = std::array{
        pid_file, stop_file, text};
    auto request = [&arguments, program] {
        const auto persistent = ResolvePersistentPaths();
        const auto configuration =
            ReadBackupConfiguration(persistent.configuration);
        return StartWslFish(
            StartInchoateWslFishProcess(configuration, arguments),
            std::array{program},
            std::span<const char8_t>{});
    }();
    if (!WaitForProcess(
            request.process.hProcess, kControlTimeout)) {
        throw std::runtime_error(std::format(
            "the WSL {} request did not exit before its timeout",
            text));
    }
    const auto result = request.Finish();
    if (result.exit_code != 0) {
        throw std::runtime_error(std::format(
            "the WSL {} request exited with code {}",
            text, result.exit_code));
    }
}

auto TrySendPbsFishSignal(
    const std::string_view pid_file,
    const std::string_view stop_file,
    const PbsFishSignal signal) noexcept {
    try {
        SendPbsFishSignal(pid_file, stop_file, signal);
    } catch (const std::exception &error) {
        TryWriteError("could not signal the PBS operation", error);
    }
}

auto MakeFishControlPathSequences() noexcept {
    using namespace devicefs::literals;
    const auto control_path = devicefs::MakeExactSequence<char>(
        "/tmp/devicefs-"_text, UniqueNameSequence());
    return [](const auto &...args) static noexcept {
        return std::pair<decltype(devicefs::MakeExactSequence<char>(args))...>{
            std::piecewise_construct, std::forward_as_tuple(args)...};
    }(devicefs::DeferredSequence{control_path, ".pid"_text},
        devicefs::DeferredSequence{control_path, ".stop"_text});
}

class FishControlPaths {
public:
    auto GetPidFile() const noexcept {
        return std::string_view{paths_.first.data(), paths_.first.size()};
    }
    auto GetStopFile() const noexcept {
        return std::string_view{paths_.second.data(), paths_.second.size()};
    }
private:
    decltype(MakeFishControlPathSequences()) paths_ =
        MakeFishControlPathSequences();
};

struct PbsFishOperation {
    FishControlPaths control_paths;
    std::chrono::milliseconds term_grace;
    std::chrono::milliseconds kill_grace;
    WslProcess process;

    PbsFishOperation(const BackupConfiguration &configuration,
        const std::optional<std::u8string> &namespace_override,
        const auto &request, const bool parallel_images) :
            term_grace{request.term_grace},
            kill_grace{request.kill_grace},
            process{MakeProcess(configuration, namespace_override,
                request, parallel_images)} {}

    [[nodiscard]] auto Process() const noexcept {
        return process.process.hProcess;
    }
private:
    auto MakeProcess(const auto &, const auto &, const auto &, const bool);
};

// Precondition:
//   `operation.process.standard_output` holds a `SambaReadinessReader`.
[[nodiscard]] auto WaitForSambaReadiness(
    PbsFishOperation &operation,
    const HANDLE cancellation_event) {
    auto &readiness = std::get<SambaReadinessReader>(
        operation.process.standard_output);
    const auto result = wil::wait_any_failfast(readiness.GetEvent(),
        operation.Process(), cancellation_event).status();
    if (result == WAIT_OBJECT_0) {
        const auto error = readiness.Finish();
        operation.process.standard_output.emplace<std::monostate>();
        if (error != ERROR_SUCCESS) {
            if (WaitForProcess(operation.Process(), 0ms)) {
                throw std::runtime_error(std::format(
                    "the PBS view operation exited before Samba "
                    "reported readiness with code {}",
                    ProcessExitCode(operation.Process())));
            }
            WinError("could not read Samba readiness from WSL",
                ExplicitWin32Error{error});
        }
        return true;
    }
    if (result == (WAIT_OBJECT_0 + 1)) {
        throw std::runtime_error(std::format(
            "the PBS view operation exited before Samba "
            "reported readiness with code {}",
            ProcessExitCode(operation.Process())));
    }
    if (result == (WAIT_OBJECT_0 + 2)) {
        return false;
    }
    std::unreachable();
}

[[nodiscard]] auto StopPbsFish(PbsFishOperation &operation) {
    if (!WaitForProcess(operation.Process(), 0ms)) {
        TrySendPbsFishSignal(
            operation.control_paths.GetPidFile(),
            operation.control_paths.GetStopFile(),
            PbsFishSignal::Term);
        if (!WaitForProcess(
                operation.Process(), operation.term_grace)) {
            TrySendPbsFishSignal(
                operation.control_paths.GetPidFile(),
                operation.control_paths.GetStopFile(),
                PbsFishSignal::Kill);
            if (!WaitForProcess(
                    operation.Process(), operation.kill_grace)) {
                throw std::runtime_error(
                    "the PBS operation did not exit after the KILL request");
            }
        }
    }
    return operation.process.Finish();
}

auto TryStopPbsFish(PbsFishOperation &operation) noexcept -> void {
    try {
        const auto result = StopPbsFish(operation);
        if (result.exit_code != 0) {
            devicefs::WriteToStream(
                devicefs::stdout,
                "The GNU/Linux view operation exited with code {} "
                "during cleanup.\n",
                result.exit_code);
        }
    } catch (const std::exception &error) {
        TryWriteError("GNU/Linux view cleanup failed", error);
    }
}

template <class Sequence>
class NullTerminatedSequence {
public:
    constexpr static auto kIsSpecialSequence = true;
    constexpr NullTerminatedSequence(const Sequence &sequence) noexcept :
        sequence_{sequence} {}
    constexpr auto size() const noexcept {
        return devicefs::SequenceLength(sequence_) + 1;
    }
    constexpr auto operator()(auto *const cursor) const noexcept {
        return devicefs::JoinSequences(cursor, sequence_, '\0');
    }
private:
    const Sequence &sequence_;
};

auto PbsFishOperation::MakeProcess(const auto &configuration,
    const auto &namespace_override, const auto &request,
    const bool parallel_images) {
    const auto computer_name = [] static {
        constexpr auto name = L"COMPUTERNAME";
        auto value = std::wstring{};
        if (const auto result = wil::GetEnvironmentVariableW(name, value);
            FAILED(result)) {
            WinError("could not read the {} environment variable",
                std::wstring_view{name},
                ExplicitHresult{result});
        }
        return Transcode<std::string>(value);
    }();

    const auto range_one = std::array{
        control_paths.GetPidFile(),
        control_paths.GetStopFile(),
        std::string_view{computer_name}};

    const auto range_two = parallel_images ?
        MALLOCA_LIST(std::string_view, "--parallel-images"sv) :
        MALLOCA_LIST(std::string_view);

    // Preparing the manifest below requires a token to identify the user who
    // will run `wsl.exe`. Starting `wsl.exe` here (before preparing the
    // manifest) allows the process handle to be used to obtain that token.
    auto started = StartInchoateWslFishProcess(configuration,
        devicefs::DisjointRange{range_one, range_two} +
            request.additional_arguments);

    const auto textual_pbs_server_port =
        devicefs::TextualNumber{configuration.pbs_port};
    const auto namespace_view = std::u8string_view{namespace_override ?
        *namespace_override : configuration.pbs_namespace};
    const auto manifest = [&request, &configuration,
        &started = std::as_const(started)] {
        if constexpr (std::same_as<decltype(request.snapshot_manifest),
                std::monostate>) {
            return std::string_view{};
        } else {
            return request.snapshot_manifest(ReadWslOciLayerDigest(
                configuration.wsl.distribution,
                started.process.process.hProcess));
        }
    }();
    const auto encryption_key_view = request.send_encryption_key ?
        std::u8string_view{configuration.pbs_encryption_key} :
        std::u8string_view{};

    // `start-pbs.fish` consumes these ten null-delimited records in order,
    // followed, when requested, by the key document that proxmox-backup-client
    // reads from its inherited standard input.
    const auto fish_stdin_records = devicefs::DeferredSequence{
        NullTerminatedSequence{configuration.wsl.client_path},
        NullTerminatedSequence{configuration.pbs_server},
        NullTerminatedSequence{textual_pbs_server_port},
        NullTerminatedSequence{configuration.pbs_datastore},
        NullTerminatedSequence{configuration.pbs_auth_id},
        NullTerminatedSequence{namespace_view},
        NullTerminatedSequence{configuration.pbs_fingerprint},
        NullTerminatedSequence{configuration.pbs_authentication_secret},
        NullTerminatedSequence{manifest},
        NullTerminatedSequence{request.rpc_password},
        encryption_key_view};
    const auto fish_stdin_length = devicefs::SequenceLength(fish_stdin_records);
    const auto fish_stdin_buffer =
        NEW_MALLOCA_BUFFER(char8_t, fish_stdin_length);
    const auto clear_fish_stdin_buffer = wil::SecureZeroMemory_scope_exit(
        fish_stdin_buffer.get(), fish_stdin_length);
    devicefs::JoinSequences(fish_stdin_buffer.get(), fish_stdin_records);
    const auto fish_stdin_span = std::span<const char8_t>{
        std::start_lifetime_as_array<char8_t>(
            fish_stdin_buffer.get(), fish_stdin_length),
        fish_stdin_length};

    using FishProgram = std::span<const char>;
    const auto fish_program_one = std::array{StartPbsProgram()};
    const auto fish_program_two = request.additional_program.empty() ?
        MALLOCA_LIST(FishProgram) :
        MALLOCA_LIST(FishProgram, "\n"sv, request.additional_program);

    return StartWslFish(std::move(started),
        devicefs::DisjointRange{fish_program_one, fish_program_two},
        fish_stdin_span,
        request.standard_output);
}

[[nodiscard]] auto StartViewFish(
    const std::optional<std::u8string> &namespace_override,
    const std::optional<std::string_view> snapshot_override,
    const std::optional<std::string_view> timestamp,
    const std::string_view archive,
    const std::string_view address,
    const std::string_view port,
    const std::string_view rpc_password) {
    const auto configuration =
        ReadBackupConfiguration(ResolvePersistentPaths().configuration);
    const auto arguments = std::array{
        "--view"sv, "--"sv,
        snapshot_override.value_or(std::string_view{}),
        archive, address, port,
        std::string_view{configuration.wsl.rpc_helper_path},
        std::string_view{configuration.wsl.samba_dcerpcd_path},
    };
    using TailView = std::span<const std::string_view>;
    const auto argument_tail = timestamp ?
        TailView{std::addressof(*timestamp), 1} : TailView{};
    return PbsFishOperation{
        configuration, namespace_override,
        PbsFishRequest{
            .additional_arguments = devicefs::DisjointRange{
                arguments, argument_tail},
            .rpc_password = rpc_password,
            .send_encryption_key = true,
            .standard_output = PbsStandardOutput::Readiness,
        },
        false};
}

[[nodiscard]] auto RunPbsFish(const HANDLE cancellation_event,
    const std::optional<std::u8string> &namespace_override,
    const auto &request) {
    constexpr auto kPollInterval = 100ms;
    auto operation = [&namespace_override, &request] {
        const auto persistent = ResolvePersistentPaths();
        const auto configuration =
            ReadBackupConfiguration(persistent.configuration);
        return PbsFishOperation{
            configuration, namespace_override, request,
            configuration.pbs_parallelize_image_upload};
    }();

    while (true) {
        if (WaitForProcess(operation.Process(), kPollInterval)) {
            return operation.process.Finish();
        }
        if (wil::event_is_signaled(cancellation_event)) {
            break;
        }
    }

    auto result = StopPbsFish(operation);
    if (result.exit_code != 0) {
        devicefs::WriteToStream(
            devicefs::stdout,
            "The PBS operation exited with code {} during cancellation.\n",
            result.exit_code);
    }
    return result;
}

} // namespace internal
