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

module devicefs.supervisor.native_backup:vhdx_attachment;

import std;
import <devicefs/common.h>;
import <devicefs/malloca.h>;
import <devicefs/windows_imports.h>;
import :internal;
import devicefs.constant_sequence;
import devicefs.stream_writer;
import devicefs.supervisor.math;

namespace {

using namespace std::chrono_literals;

constexpr auto kShareMode =
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

[[nodiscard]] auto QueryPhysicalDiskPath(const HANDLE disk) {
    auto bytes = [disk] -> ULONG {
        auto bytes = ULONG{};
        if (const auto status = GetVirtualDiskPhysicalPath(
                disk, &bytes, nullptr); status != ERROR_INSUFFICIENT_BUFFER) {
            WinError("failed to determine the buffer size required for the "
                "VHDX physical path", ExplicitWin32Error{status});
        }
        // The documentation for `GetVirtualDiskPhysicalPath` does not
        // specify that the `bytes` returned is divisible by `sizeof(wchar_t)`.
        // For simplicity, if `bytes` is not so divisible, we round `bytes`
        // up to the next-highest multiple of `sizeof(wchar_t)`.
        return devicefs::math::RoundUp<
            CompileTimeCast<decltype(bytes), sizeof(wchar_t)>()>(bytes);
    }();
    auto path = std::wstring(bytes / sizeof(wchar_t), L'\0');
    if (const auto status = GetVirtualDiskPhysicalPath(
            disk, &bytes, path.data()); status != ERROR_SUCCESS) {
        WinError("failed to obtain the VHDX physical path",
            ExplicitWin32Error{status});
    }
    // The documentation for `GetVirtualDiskPhysicalPath` does not say whether
    // it writes a null terminator into the output buffer. The following
    // expression removes any suffix starting with the first null character.
    // This allows us to support both null-terminated and non-null-terminated
    // string outputs.
    path.erase(std::ranges::find(path, L'\0'), path.end());
    return path;
}

[[nodiscard]] auto OpenPhysicalDisk(const std::wstring &path) {
    auto result = wil::unique_hfile{CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!result) {
        WinError("failed to open attached VHDX physical disk '{}'",
            std::wstring_view{path});
    }
    return result;
}

[[nodiscard]] auto QueryDiskNumber(
    const HANDLE disk,
    const std::wstring_view path) {
    auto number = STORAGE_DEVICE_NUMBER{};
    auto returned = DWORD{};
    if (!DeviceIoControl(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER,
            nullptr, 0, &number, sizeof(number), &returned, nullptr)) {
        WinError("failed to identify attached VHDX physical disk '{}'", path);
    }
    return number.DeviceNumber;
}

[[nodiscard]] auto QueryVolumeRoot(
    const DWORD disk_number,
    const HANDLE cancellation_event) {
    // VhdxViewer presents exactly one GPT partition. Open that known root and
    // ask Windows for the volume-GUID path of the filesystem mounted there.
    const auto partition_root = std::format(
        LR"(\\?\GLOBALROOT\Device\Harddisk{}\Partition1\)",
        disk_number);
    const auto partition_root_name = wil::zwstring_view{partition_root};
    devicefs::WriteToStream(
        devicefs::stdout,
        L"  Partition root: {}\n"
        L"  Opening its filesystem root.\n",
        partition_root);
    auto partition = [&] {
        constexpr auto retry_interval = 100ms;
        constexpr auto retry_period = 10s;
        const auto retry_deadline =
            std::chrono::steady_clock::now() + retry_period;
        while (true) {
            auto result = wil::unique_hfile{CreateFileW(
                partition_root_name.c_str(), 0,
                kShareMode, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
            if (result) {
                return result;
            }
            if (std::chrono::steady_clock::now() >= retry_deadline) {
                WinError("failed to open attached VHDX Partition1 root {}",
                    std::wstring_view{partition_root});
            }
            if (wil::handle_wait(
                    cancellation_event,
                    CompileTimeCast<DWORD, retry_interval.count()>())) {
                WinError("waiting for the attached filesystem was cancelled",
                    ExplicitWin32Error{ERROR_CANCELLED});
            }
        }
    }();

    devicefs::WriteToStream(devicefs::stdout,
        "  Filesystem root opened.\n"
        "  Querying its volume-GUID name.\n");
    auto volume_root = std::wstring{};
    const auto result = wil::GetFinalPathNameByHandleW(
        partition.get(), volume_root, wil::VolumePrefix::VolumeGuid);
    if (FAILED(result)) {
        WinError("failed to obtain the volume name for attached root '{}'",
            std::wstring_view{partition_root},
            ExplicitHresult{result});
    }
    return volume_root;
}

} // namespace

namespace internal {

[[nodiscard]] auto OpenVhdx(
    const std::filesystem::path &path) noexcept
    -> std::expected<wil::unique_handle, DWORD> {
    auto storage_type = VIRTUAL_STORAGE_TYPE{
        .DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX,
        .VendorId = VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT,
    };
    auto parameters = OPEN_VIRTUAL_DISK_PARAMETERS{
        .Version = OPEN_VIRTUAL_DISK_VERSION_2,
        .Version2 = {
            .ReadOnly = TRUE,
        },
    };
    auto disk = wil::unique_handle{};
    const auto status = OpenVirtualDisk(
        &storage_type, path.c_str(), VIRTUAL_DISK_ACCESS_NONE,
        OPEN_VIRTUAL_DISK_FLAG{
            OPEN_VIRTUAL_DISK_FLAG_CACHED_IO |
            OPEN_VIRTUAL_DISK_FLAG_SUPPORT_COMPRESSED_VOLUMES |
            OPEN_VIRTUAL_DISK_FLAG_SUPPORT_SPARSE_FILES_ANY_FS |
            OPEN_VIRTUAL_DISK_FLAG_SUPPORT_ENCRYPTED_FILES},
        &parameters, disk.addressof());
    if (status != ERROR_SUCCESS) {
        return std::unexpected{status};
    }
    return std::move(disk);
}

[[nodiscard]] auto AttachVhdx(
    const HANDLE disk,
    const HANDLE cancellation_event) {
    // Use the virtual-disk API's overlapped form so Ctrl+C can cancel a
    // pending attachment without waiting for its ordinary completion. The
    // OVERLAPPED and disk handle must remain alive until cancellation itself
    // completes, so the completion event is still awaited after CancelIoEx.
    auto completion_event = wil::unique_event_nothrow{};
    if (!completion_event.try_create(
            wil::EventOptions::ManualReset, nullptr)) {
        WinError("failed to create the VHDX attachment event");
    }
    auto operation = OVERLAPPED{
        .hEvent = completion_event.get(),
    };
    auto parameters = ATTACH_VIRTUAL_DISK_PARAMETERS{
        .Version = ATTACH_VIRTUAL_DISK_VERSION_1,
    };
    const auto status = AttachVirtualDisk(
        disk, nullptr,
        ATTACH_VIRTUAL_DISK_FLAG{
            ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY |
            ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER},
        0, &parameters, &operation);
    if (status != ERROR_IO_PENDING) {
        return status;
    }

    if (wil::wait_any_failfast(
            completion_event, cancellation_event).status() == (WAIT_OBJECT_0 + 1)) {
        devicefs::WriteToStream(
            devicefs::stdout,
            "Cancellation requested while VHDX attachment was pending; "
            "requesting cancellation of that attachment.\n");
        if (!CancelIoEx(disk, &operation)) {
            const auto error = GetLastError();
            if (error != ERROR_NOT_FOUND) {
                devicefs::WriteToStream(devicefs::stdout,
                    "Failed to cancel the pending VHDX attachment "
                    "({}); waiting for it to finish.\n",
                    TryConstructWinError("", ExplicitWin32Error{error}));
            }
        }
        completion_event.wait();
    }

    auto progress = VIRTUAL_DISK_PROGRESS{};
    const auto progress_status = GetVirtualDiskOperationProgress(
        disk, &operation, &progress);
    if (progress_status != ERROR_SUCCESS) {
        return progress_status;
    }
    return progress.OperationStatus;
}

[[nodiscard]] auto QueryAttachedVhdxRoot(
    const HANDLE disk,
    const HANDLE cancellation_event) {
    devicefs::WriteToStream(devicefs::stdout,
        "  VHDX attached.\n"
        "  Querying its physical-disk path.\n");
    const auto physical_path = QueryPhysicalDiskPath(disk);
    devicefs::WriteToStream(devicefs::stdout,
        L"  Attached physical disk: {}\n"
        L"  Opening that physical disk.\n",
        physical_path);
    auto physical_disk = OpenPhysicalDisk(physical_path);
    devicefs::WriteToStream(devicefs::stdout,
        "  Physical disk opened.\n"
        "  Querying its disk number.\n");
    const auto disk_number = QueryDiskNumber(
        physical_disk.get(), std::wstring_view{physical_path});
    devicefs::WriteToStream(
        devicefs::stdout,
        "  Disk number: {}\n",
        disk_number);
    auto root = QueryVolumeRoot(
        disk_number, cancellation_event);
    devicefs::WriteToStream(
        devicefs::stdout, L"  Attached volume: {}\n", root);
    return root;
}

[[nodiscard]] auto DetachVhdx(const HANDLE disk) noexcept -> DWORD {
    return DetachVirtualDisk(disk, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
}

class AttachedVhdx {
public:
    template <class FailureCallback = std::monostate>
        requires (std::same_as<FailureCallback, std::monostate> ||
            std::is_nothrow_invocable_v<FailureCallback>)
    [[nodiscard]] static auto Attach(const std::filesystem::path &path,
        const HANDLE cancellation_event,
        FailureCallback &&before_failed_attachment_cleanup = {}) {
        if (wil::event_is_signaled(cancellation_event)) {
            WinError("VHDX attachment was cancelled",
                ExplicitWin32Error{ERROR_CANCELLED});
        }
        devicefs::WriteToStream(
            devicefs::stdout,
            L"  File: {}\n"
            L"  Opening the VHDX.\n",
            path.native());
        auto disk = OpenVhdx(path);
        if (!disk) {
            WinError("failed to open VHDX '{}'",
                std::wstring_view{path.native()},
                ExplicitWin32Error{disk.error()});
        }
        devicefs::WriteToStream(
            devicefs::stdout, "  VHDX opened.\n  Attaching the VHDX.\n");
        if (wil::event_is_signaled(cancellation_event)) {
            WinError("VHDX attachment was cancelled",
                ExplicitWin32Error{ERROR_CANCELLED});
        }
        const auto attach_status = AttachVhdx(
            disk->get(), cancellation_event);
        if (attach_status != ERROR_SUCCESS) {
            WinError("failed to attach VHDX '{}'",
                std::wstring_view{path.native()},
                ExplicitWin32Error{attach_status});
        }
        auto cleanup_failed_attachment = wil::scope_exit([&] noexcept {
            if constexpr (!std::same_as<FailureCallback, std::monostate>) {
                std::invoke(before_failed_attachment_cleanup);
            }
            const auto detach_status = DetachVhdx(disk->get());
            if (detach_status != ERROR_SUCCESS) {
                devicefs::WriteToStream(devicefs::stdout,
                    "  VHDX preparation failed after attachment, and detaching "
                    "it failed: {}. Closing its nonpermanent attachment handle.\n",
                    TryConstructWinError("", ExplicitWin32Error{detach_status}));
            }
            disk->reset();
        });
        if (wil::event_is_signaled(cancellation_event)) {
            WinError("VHDX attachment was cancelled",
                ExplicitWin32Error{ERROR_CANCELLED});
        }
        auto root = QueryAttachedVhdxRoot(
            disk->get(), cancellation_event);
        cleanup_failed_attachment.release();
        return AttachedVhdx{std::move(*disk), std::move(root)};
    }

    AttachedVhdx(const AttachedVhdx &) = delete;
    auto operator=(const AttachedVhdx &) -> AttachedVhdx & = delete;
    AttachedVhdx(AttachedVhdx &&) noexcept = default;
    auto operator=(AttachedVhdx &&) -> AttachedVhdx & = delete;

    ~AttachedVhdx() noexcept {
        const auto status = DetachNoThrow();
        if (status != ERROR_SUCCESS) {
            [this, status] [[msvc::noinline]] noexcept {
                devicefs::WriteToStream(devicefs::stderr,
                    "backup-supervisor: VHDX cleanup failed: {}\n",
                    TryConstructWinError("failed to detach VHDX mounted as '{}'",
                        std::wstring_view{root_}, ExplicitWin32Error{status}));
            }();
        }
    }

    [[nodiscard]] auto Root() const noexcept -> wil::nonnull_zwstring_view {
        return root_;
    }

protected:
    [[nodiscard]] auto DetachNoThrow() noexcept -> DWORD {
        if (!disk_) {
            return ERROR_SUCCESS;
        }
        const auto status = DetachVhdx(disk_.get());
        // The attachment does not use PERMANENT_LIFETIME. Closing the handle
        // is the fallback detach if the explicit request failed.
        disk_.reset();
        return status;
    }

private:
    AttachedVhdx(wil::unique_handle &&disk, std::wstring &&root) noexcept :
        disk_{std::move(disk)}, root_{std::move(root)} {}

    wil::unique_handle disk_;
    std::wstring root_;
};

class MountedVolume {
public:
    MountedVolume(const std::filesystem::path &directory,
        const wil::nonnull_zwstring_view volume_root) :
        mount_path_{directory} {
        InvokeWithMountPath([this, volume_root](const wil::zwstring_view path) {
            if (!path.empty() && SetVolumeMountPointW(path.c_str(),
                    volume_root.c_str())) {
                return;
            }
            WinError("failed to mount the attached volume at {}",
                std::wstring_view{mount_path_.native()});
        });
    }

    MountedVolume(const MountedVolume &) = delete;
    MountedVolume(MountedVolume &&) = delete;
    auto operator=(const MountedVolume &) -> MountedVolume & = delete;
    auto operator=(MountedVolume &&) -> MountedVolume & = delete;

    ~MountedVolume() noexcept {
        InvokeWithMountPath([this](const wil::zwstring_view path)
            noexcept {
            if (!path.empty() && DeleteVolumeMountPointW(path.c_str())) {
                return;
            }
            [this] [[msvc::noinline]] noexcept {
                devicefs::WriteToStream(devicefs::stderr,
                    "backup-supervisor: attached-volume mount cleanup failed: {}\n",
                    TryConstructWinError(
                        "failed to remove the attached-volume mount point {}",
                        std::wstring_view{mount_path_.native()}));
            }();
        });
    }

private:
    auto InvokeWithMountPath(auto &&callback) const
        noexcept(noexcept(callback(std::declval<wil::zwstring_view>())))
        -> decltype(callback(std::declval<wil::zwstring_view>())) {
        const auto &native = mount_path_.native();
        if (native.ends_with(L'\\')) {
            return callback(wil::zwstring_view{native});
        }
        const auto sequence = devicefs::DeferredSequence{native, L'\\', L'\0'};
        const auto length = devicefs::SequenceLengthNoThrow(sequence);
        if (length.overflow) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return callback(wil::zwstring_view{});
        }
        const auto buffer = NEW_MALLOCA_BUFFER_NOTHROW(wchar_t, length.integer);
        if (!buffer) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return callback(wil::zwstring_view{});
        }
        devicefs::JoinSequences(buffer.get(), sequence);
        return callback(wil::zwstring_view{buffer.get(), length.integer - 1uz});
    }

    const std::filesystem::path &mount_path_;
};

} // namespace internal
