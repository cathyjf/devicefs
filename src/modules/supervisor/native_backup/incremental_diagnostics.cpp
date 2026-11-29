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

module devicefs.supervisor.native_backup:incremental_diagnostics_impl;

import std;
import <devicefs/common.h>;
import <devicefs/malloca.h>;
import <devicefs/windows_imports.h>;
import :devicefs_process;
import :filesystem_verifier;
import :incremental;
import :incremental_diagnostics;
import :internal;
import :manifest;
import devicefs.allocation;
import devicefs.byte_comparison;
import devicefs.constant_sequence;
import devicefs.filesystem;
import devicefs.guid_formatter;
import devicefs.object_creator;
import devicefs.rpc_block_device_server;
import devicefs.stream_writer;
import devicefs.supervisor.temporary_paths;
import devicefs.supervisor.vshadow;
import devicefs.synthetic_backup_block_device;
import devicefs.terminal.safecast;
import devicefs.terminal.transcoding;
import devicefs.vss_block_descriptors;

using devicefs::terminal::Transcode;

namespace {

using namespace std::chrono_literals;
using namespace std::string_view_literals;

// Each volume owns its worker pool, so work assigned to another volume cannot
// consume its workers. The two 4-MiB buffers per worker bound storage to
// 32 MiB per volume while allowing four independent reads to remain in flight.
constexpr auto kComparisonChunkSize = 4uz * 1024 * 1024;
constexpr auto kVerificationWorkerCount = 4uz;
constexpr auto kProgressReportInterval = 1min;
// Polling only schedules progress and observes completion; 100 ms avoids a
// noticeable final-report delay without busy-waiting.
constexpr auto kWorkerPollInterval = 100ms;
constexpr auto kBaselineDescription =
    "the retained snapshot"sv;
constexpr auto kPayloadDescription =
    "the new snapshot"sv;
static_assert(devicefs::vss::kBlockSize <=
    std::numeric_limits<std::size_t>::max());
constexpr auto kMapBlockSize =
    std::size_t{devicefs::vss::kBlockSize};
static_assert((kComparisonChunkSize % kMapBlockSize) == 0);
static_assert(kComparisonChunkSize <=
    std::numeric_limits<DWORD>::max());

// A zero callback result retains a snapshot set. Diagnostic B and C are
// temporary, so both nested VSS callbacks return this private nonzero result.
constexpr auto kTemporarySnapshotsComplete = 1;

struct AvailableBaseline {
    GUID volume_identifier;
    GUID snapshot_identifier;
    std::string volume;
    std::string device;
};

struct SnapshotInterval {
    GUID volume_identifier;
    GUID baseline_snapshot_identifier;
    GUID payload_snapshot_identifier;
    std::string volume;
    std::string baseline_device;
    std::string payload_device;
};

struct VolumeReport {
    SnapshotInterval interval;
    std::expected<DirtyBlockMap, std::string> map;
};

struct DirtyBlockReportResult {
    int exit_code;
    std::vector<VolumeReport> reports;
};

struct IncrementalDiagnosticResult {
    int map_exit_code = 0;
    int verification_exit_code = 0;
    int filesystem_verification_exit_code = 0;
    std::vector<VolumeReport> reports;
};

struct SnapshotDiagnosticResult {
    int exit_code;
    IncrementalDiagnosticResult diagnostics;
};

[[nodiscard]] auto VolumeName(const GUID &identifier) {
    return std::format("\\\\?\\Volume{}\\", FormatGuid(identifier));
}

[[nodiscard]] auto CollectAvailableBaselines(
    const PreviousBackupManifestResult::SnapshotManifest::SnapshotVolumes
        &snapshot_volumes) {
    return snapshot_volumes |
        std::views::transform([](const auto &entry) {
            const auto &[volume_identifier, snapshot] = entry;
            return AvailableBaseline{
                .volume_identifier = volume_identifier,
                .snapshot_identifier = snapshot.snapshot_identifier,
                .volume = VolumeName(volume_identifier),
                .device = snapshot.device,
            };
        }) |
        std::ranges::to<std::vector<AvailableBaseline>>();
}

[[nodiscard]] auto QueryBaselineSnapshot(
    const GUID &snapshot_identifier) -> std::vector<AvailableBaseline> {
    devicefs::WriteToStream(devicefs::stdout,
        "Retrieving the volume and device path of baseline snapshot A.\n");
    auto snapshot = std::move(
        devicefs::vshadow::QuerySnapshotProperties(
            std::array{snapshot_identifier}).front());
    if (!snapshot) {
        return {};
    }
    return {{
        .volume_identifier = [&snapshot] {
            const auto identifier =
                internal::ParseVolumeGuid(snapshot->original_volume);
            if (!identifier) {
                WinError("could not read the volume GUID from '{}'",
                    snapshot->original_volume, ExplicitHresult{identifier.error()});
            }
            return *identifier;
        }(),
        .snapshot_identifier = snapshot_identifier,
        .volume = std::move(snapshot->original_volume),
        .device = std::move(snapshot->device),
    }};
}

[[nodiscard]] auto SelectPayloadVolumes(
    const std::span<const AvailableBaseline> baselines,
    const std::span<const std::string> volume_override) {
    if (!volume_override.empty()) {
        return std::vector<std::string>{
            volume_override.begin(), volume_override.end()};
    }
    return baselines |
        std::views::transform(&AvailableBaseline::volume) |
        std::ranges::to<std::vector<std::string>>();
}

[[nodiscard]] auto SameVolume(
    const std::string_view left,
    const std::string_view right) {
    const auto lowercase = [](const char value) {
        return (value >= 'A') && (value <= 'Z')
            ? value + ('a' - 'A') : value;
    };
    return std::ranges::equal(
        left, right, std::ranges::equal_to{}, lowercase, lowercase);
}

[[nodiscard]] auto AssociateSnapshotIntervals(
    const std::span<const AvailableBaseline> baselines,
    const devicefs::vshadow::SnapshotSet &payload) {
    auto result = std::vector<SnapshotInterval>{};
    for (const auto &current : payload.snapshots) {
        const auto baseline = std::ranges::find_if(
            baselines,
            [&](const AvailableBaseline &candidate) {
                return SameVolume(
                    candidate.volume, current.original_volume);
            });
        if (baseline == baselines.end()) {
            continue;
        }
        result.push_back({
            .volume_identifier = baseline->volume_identifier,
            .baseline_snapshot_identifier = baseline->snapshot_identifier,
            .payload_snapshot_identifier = current.identifier,
            .volume = current.original_volume,
            .baseline_device = baseline->device,
            .payload_device = current.device,
        });
    }
    return result;
}

auto PrintUnavailableSnapshots(const std::size_t count) noexcept {
    if (count == 0) {
        return;
    }
    devicefs::WriteToStream(
        devicefs::stdout,
        "{} selected volume(s) had no retained snapshot and were skipped.\n",
        count);
}

[[nodiscard]] constexpr auto VolumeBlockCount(
    const std::uint64_t volume_size) {
    return volume_size / devicefs::vss::kBlockSize +
        ((volume_size % devicefs::vss::kBlockSize) != 0);
}

auto PrintStatistics(const std::span<const VolumeReport> reports) {
    devicefs::WriteToStream(
        devicefs::stdout, "Incremental dirty-block statistics:\n");
    auto mapped = std::size_t{};
    auto candidate_total = std::size_t{};
    auto volume_block_total = std::uint64_t{};
    for (const auto &report : reports) {
        devicefs::WriteToStream(devicefs::stdout, "\n  Volume ID: {}\n",
            FormatGuid(report.interval.volume_identifier));
        if (!report.map) {
            devicefs::WriteToStream(devicefs::stdout,
                "    Dirty map unavailable: {}\n", report.map.error());
            continue;
        }

        ++mapped;
        const auto &map = *report.map;
        const auto volume_blocks = VolumeBlockCount(map.volume_size);
        const auto candidate_blocks = map.block_offsets.size();
        const auto percentage =
            (static_cast<double>(candidate_blocks) * 100.0) /
            static_cast<double>(volume_blocks);
        candidate_total += candidate_blocks;
        volume_block_total += volume_blocks;
        devicefs::WriteToStream(devicefs::stdout,
            "    Volume size: {} bytes\n"
            "    Potentially dirty: {} of {} 16-KiB blocks ({:.2f}%)\n"
            "    Descriptor evidence: {} unique block(s) from {} "
            "descriptor(s) in {} list block(s) across {} store(s)\n"
            "    Allocation changes: {} unique block(s)\n"
            "    System Volume Information extents: {} unique block(s)\n",
            map.volume_size,
            candidate_blocks, volume_blocks, percentage,
            map.descriptor_block_count, map.descriptor_count,
            map.descriptor_list_block_count, map.descriptor_store_count,
            map.allocation_block_count,
            map.svi_block_count);
    }

    const auto unavailable = reports.size() - mapped;
    const auto percentage = volume_block_total == 0
        ? 0.0
        : (static_cast<double>(candidate_total) * 100.0) /
            static_cast<double>(volume_block_total);
    devicefs::WriteToStream(devicefs::stdout,
        "\nSummary: {} volume(s) mapped, {} unavailable; {} of {} "
        "16-KiB blocks potentially dirty ({:.2f}%).\n",
        mapped, unavailable, candidate_total, volume_block_total, percentage);
}

[[nodiscard]] auto BuildDirtyBlockReports(
    const HANDLE cancellation_event,
    const std::span<const SnapshotInterval> intervals) {
    const auto successor_volumes = intervals |
        std::views::transform(&SnapshotInterval::volume) |
        std::ranges::to<std::vector<std::string>>();
    auto reports = std::vector<VolumeReport>{};

    devicefs::WriteToStream(devicefs::stdout,
        "Creating temporary successor snapshots so snapshot B's "
        "block descriptors can be read.\n");
    // C only makes payload B nonlatest; it is not a map input.
    const auto exit_code = devicefs::vshadow::Run(
        cancellation_event, false, successor_volumes,
        [&](const devicefs::vshadow::SnapshotSet &) {
            for (const auto &interval : intervals) {
                if (wil::event_is_signaled(cancellation_event)) {
                    return internal::kCancelledExitCode;
                }
                devicefs::WriteToStream(devicefs::stdout,
                    "\nVolume '{}':\n"
                    "  Snapshot A: {}\n"
                    "    Device: {}\n"
                    "  Snapshot B: {}\n"
                    "    Device: {}\n",
                    interval.volume,
                    FormatGuid(interval.baseline_snapshot_identifier),
                    interval.baseline_device,
                    FormatGuid(interval.payload_snapshot_identifier),
                    interval.payload_device);
                reports.push_back(VolumeReport{
                    .interval = interval,
                    .map = [&interval] -> std::expected<DirtyBlockMap, std::string> {
                        try {
                            return BuildDirtyBlockMap(
                                interval.baseline_snapshot_identifier,
                                interval.payload_snapshot_identifier,
                                interval.baseline_device,
                                interval.payload_device);
                        } catch (const std::runtime_error &error) {
                            return std::unexpected{std::string{error.what()}};
                        }
                    }(),
                });
            }
            return kTemporarySnapshotsComplete;
        });
    return DirtyBlockReportResult{
        .exit_code = exit_code,
        .reports = std::move(reports),
    };
}

using SyntheticBackupDevice =
    devicefs::SyntheticBackupBlockDevice<
        devicefs::WindowsBlockDevice<true>,
        devicefs::vss::kBlockSize>;
using SyntheticBackupServer =
    devicefs::RpcBlockDeviceServer<SyntheticBackupDevice>;

enum class BackupViewPreparation {
    Ready,
    OptimizationUnavailable,
    Failed,
};

[[nodiscard]] auto AddBackupViews(
    const VolumeReport &report,
    SyntheticBackupServer::Devices &devices,
    std::vector<internal::DeviceFsSource> &synthetic_sources,
    std::vector<internal::DeviceFsSource> &real_sources,
    std::vector<FilesystemVerificationVolume> &verification_volumes,
    const auto output) {
    const auto volume_identifier = FormatGuid(report.interval.volume_identifier);
    if (!report.map) {
        devicefs::WriteToStream(output,
            "\n  Volume ID: {}\n",
            volume_identifier);
        devicefs::WriteToStream(output,
            "    Not exposed: dirty map unavailable: {}\n",
            report.map.error());
        return BackupViewPreparation::OptimizationUnavailable;
    }

    auto synthetic = [&report, &devices, &volume_identifier, output]
        -> std::optional<SyntheticBackupDevice> {
        try {
            auto baseline = devicefs::WindowsBlockDevice<true>::FromFilename(
                std::filesystem::path{report.interval.baseline_device},
                true, true, kBaselineDescription);
            auto payload = devicefs::WindowsBlockDevice<true>::FromFilename(
                std::filesystem::path{report.interval.payload_device},
                true, true, kPayloadDescription);
            const auto alignment = std::max(baseline.buffer_alignment, payload.buffer_alignment);
            devicefs::WindowsBlockDevice<>::read_buffer_alignment = devices.empty()
                ? alignment : std::max(
                    devicefs::WindowsBlockDevice<>::read_buffer_alignment,
                    alignment);
            return SyntheticBackupDevice::FromBlockDevices(
                std::move(baseline), std::move(payload),
                report.map->block_offsets.storage());
        } catch (const std::runtime_error &error) {
            devicefs::WriteToStream(output,
                "\n  Volume ID: {}\n",
                volume_identifier);
            devicefs::WriteToStream(output,
                "    Not exposed: {}\n", error.what());
            return std::nullopt;
        }
    }();
    if (!synthetic) {
        return BackupViewPreparation::Failed;
    }

    using namespace devicefs::literals;
    const auto filename = devicefs::StringFromSequence(
        internal::VolumeImageNameSequence(report.interval.volume,
            ".vhdx"_text));
    devicefs::WriteToStream(output,
        "\n  File: {}\n"
        "    Volume ID: {}\n"
        "    Snapshot A: {}\n"
        "      Device: {}\n"
        "    Snapshot B: {}\n"
        "      Device: {}\n"
        "    RPC symbol: {}\n",
        filename,
        volume_identifier,
        FormatGuid(report.interval.baseline_snapshot_identifier),
        report.interval.baseline_device,
        FormatGuid(report.interval.payload_snapshot_identifier),
        report.interval.payload_device,
        filename);
    devicefs::WriteToStream(output,
        "    Dirty map: {} 16-KiB block(s); {} contributing descriptor store(s)\n",
        report.map->block_offsets.size(), report.map->descriptor_store_count);

    synthetic_sources.push_back({
        .name{filename},
        .source{filename},
    });
    real_sources.push_back({
        .name{filename},
        .source{report.interval.payload_device},
    });
    verification_volumes.push_back({
        .volume_identifier = report.interval.volume_identifier,
        .payload_snapshot_identifier =
            report.interval.payload_snapshot_identifier,
        .filename = filename,
    });
    devices.emplace_back(
        std::basic_string<unsigned char>{
            filename.begin(), filename.end()},
        std::move(*synthetic));
    return BackupViewPreparation::Ready;
}

// Run the mounted-view diagnostics and stop their RPC server before returning.
// Precondition: the maps in `reports` must remain alive and unchanged until
// this call returns; the RPC devices borrow their bitmap storage.
[[nodiscard]] auto RunBackupViewDiagnostics(
    const HANDLE cancellation_event,
    const std::span<const VolumeReport> reports,
    const std::optional<std::filesystem::path> &mount_root_override,
    const std::optional<double> verification_percentage,
    const std::size_t unavailable_snapshots) -> int {
    if (verification_percentage) {
        devicefs::WriteToStream(devicefs::stdout,
            "Synthetic and real backup VHDX verification:\n");
    } else {
        devicefs::WriteToStream(devicefs::stdout,
            "Synthetic and real backup VHDX exposure:\n");
    }
    auto devices = SyntheticBackupServer::Devices{};
    auto synthetic_sources =
        std::vector<internal::DeviceFsSource>{};
    auto real_sources = std::vector<internal::DeviceFsSource>{};
    auto verification_volumes =
        std::vector<FilesystemVerificationVolume>{};
    auto optimization_unavailable = unavailable_snapshots;
    auto preparation_failures = 0uz;
    for (const auto &report : reports) {
        switch (AddBackupViews(report, devices,
            synthetic_sources, real_sources, verification_volumes,
            devicefs::stdout)) {
        case BackupViewPreparation::Ready:
            break;
        case BackupViewPreparation::OptimizationUnavailable:
            ++optimization_unavailable;
            break;
        case BackupViewPreparation::Failed:
            ++preparation_failures;
            break;
        }
    }
    const auto mount_root = mount_root_override ?
        *mount_root_override :
        TemporaryDeviceFsViewPath();
    const auto synthetic_mount = mount_root / L"synthetic"sv;
    const auto real_mount = mount_root / L"real"sv;
    if (devices.empty()) {
        if (verification_percentage) {
            return VerifyFilesystemViews(
                cancellation_event, verification_volumes,
                synthetic_mount, real_mount,
                *verification_percentage,
                optimization_unavailable, preparation_failures);
        }
        throw std::runtime_error("no synthetic backup VHDX could be exposed");
    }

    // WinFsp creates and removes the leaf mount directories. Only their
    // shared parent (the "mount root") must exist before the children start.
    //
    // If the caller specified a mount root and it already exists, we leave
    // it alone. Otherwise, we create it and retain a delete-on-close handle.
    // If the mount root already exists but is not a directory, an exception
    // will be thrown by `MakeTemporaryDirectory`.
    const auto mount_root_deleter =
        (!mount_root_override || !std::filesystem::is_directory(mount_root)) ?
            std::optional{MakeTemporaryDirectory(mount_root)} : std::nullopt;

    const auto synthetic_mount_text = Transcode<std::string>(synthetic_mount.native());
    const auto real_mount_text = Transcode<std::string>(real_mount.native());
    using namespace devicefs::literals;
    const auto endpoint = devicefs::MakeExactSequence<char>(
        "devicefs-block-device-"_text, UniqueNameSequence(), '\0');
    const auto endpoint_view = wil::zstring_view{
        endpoint.data(), endpoint.size() - 1};
    auto suspended_synthetic = internal::DeviceFsProcess{
        internal::BasicDeviceFsStartRequest{
            .sources = synthetic_sources,
            .mount_target = synthetic_mount_text,
            .rpc_endpoint = endpoint_view,
            .vhdx = true,
        }};
    auto terminate_synthetic = wil::scope_exit([&] {
        static_cast<void>(TerminateProcess(
            suspended_synthetic.process.hProcess,
            ERROR_PROCESS_ABORTED));
    });
    // The child owners must be destroyed before the RPC server because
    // unmounting the synthetic VHDX can issue final block-device reads.
    auto server = SyntheticBackupServer::Start(
        Transcode<std::wstring>(endpoint_view),
        suspended_synthetic.process.dwProcessId,
        std::move(devices));
    suspended_synthetic.Resume();
    auto synthetic_devicefs = internal::DeviceFsChild{
        std::move(suspended_synthetic)};
    terminate_synthetic.release();
    auto real_devicefs = internal::DeviceFsChild{
        internal::DeviceFsStartRequest{
            .sources = real_sources,
            .mount_target = real_mount_text,
            .vhdx = true,
        }};
    if (!synthetic_devicefs.Process().WaitUntilReady(cancellation_event) ||
        !real_devicefs.Process().WaitUntilReady(cancellation_event)) {
        if (verification_percentage) {
            return VerifyFilesystemViews(
                cancellation_event, verification_volumes,
                synthetic_mount, real_mount,
                *verification_percentage,
                optimization_unavailable, preparation_failures);
        }
        return 0;
    }

    if (verification_percentage) {
        devicefs::WriteToStream(
            devicefs::stdout,
            "\nMounted {} synthetic backup VHDX file(s) at {}.\n"
            "Mounted the corresponding real-B VHDX files at {}.\n",
            synthetic_sources.size(), synthetic_mount_text,
            real_mount_text);
        return VerifyFilesystemViews(
            cancellation_event, verification_volumes,
            synthetic_mount, real_mount,
            *verification_percentage,
            optimization_unavailable, preparation_failures);
    }

    devicefs::WriteToStream(
        devicefs::stdout,
        "\nMounted {} synthetic backup VHDX file(s) at {}.\n"
        "Mounted the corresponding real VHDX files at {}.\n"
        "Press Ctrl+C to stop.\n",
        synthetic_sources.size(), synthetic_mount_text,
        real_mount_text);
    const auto exit = synthetic_devicefs.Process().WaitForExit(
        cancellation_event, real_devicefs.Process());
    if (exit) {
        constexpr auto kChildNames =
            std::array{"synthetic", "real"};
        throw std::runtime_error(std::format(
            "the {} devicefs child exited while exposing backup "
            "views with code {}.",
            kChildNames[exit->process_index], exit->exit_code));
    }
    return 0;
}

struct UnexpectedDifference {
    std::uint64_t block_offset;
    std::uint64_t byte_offset;
    unsigned char baseline;
    unsigned char payload;
};

struct ComparisonObservation {
    std::uint64_t compared_bytes = 0;
    std::uint64_t differing_bytes = 0;
    std::uint64_t differing_blocks = 0;
    std::uint64_t uncovered_bytes = 0;
    std::uint64_t uncovered_blocks = 0;
    std::optional<UnexpectedDifference> first_uncovered;
    std::vector<std::uint64_t> uncovered_clusters;
    std::string failure;
};

class VerificationState {
public:
    [[nodiscard]] auto Failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

    auto Record(
        const std::uint64_t compared_bytes,
        const ComparisonObservation &observation) -> void {
        const auto lock = std::scoped_lock{mutex_};
        observation_.compared_bytes += compared_bytes;
        observation_.differing_bytes += observation.differing_bytes;
        observation_.differing_blocks += observation.differing_blocks;
        observation_.uncovered_bytes += observation.uncovered_bytes;
        observation_.uncovered_blocks += observation.uncovered_blocks;
        observation_.uncovered_clusters.append_range(
            observation.uncovered_clusters);
        if (observation.first_uncovered &&
            (!observation_.first_uncovered ||
                (observation.first_uncovered->byte_offset <
                    observation_.first_uncovered->byte_offset))) {
            observation_.first_uncovered = observation.first_uncovered;
        }
    }

    auto Fail(const std::string_view error) -> void {
        const auto lock = std::scoped_lock{mutex_};
        if (observation_.failure.empty()) {
            observation_.failure = error;
        }
        failed_.store(true, std::memory_order_release);
    }

    [[nodiscard]] auto Snapshot() const {
        const auto lock = std::scoped_lock{mutex_};
        return observation_;
    }

private:
    mutable std::mutex mutex_;
    ComparisonObservation observation_;
    std::atomic_bool failed_ = false;
};

struct AllocationBitmap {
    std::uint64_t volume_size;
    decltype(std::declval<devicefs::WindowsBlockDevice<true>>().
        allocation_bitmap) bitmap;

    static auto FromFilename(const std::filesystem::path &snapshot,
        const std::string_view description) {
        auto device = devicefs::WindowsBlockDevice<true>::FromFilename(
            snapshot, false, false, description);
        return AllocationBitmap{
            .volume_size = device.length,
            .bitmap = std::move(device.allocation_bitmap)
        };
    }

    template <auto Extent>
    auto SynthesizeFreeClusters(const std::span<unsigned char, Extent> output,
        const std::uint64_t offset) const noexcept {
        if (output.empty()) {
            return;
        }
        bitmap.SynthesizeFreeClusters(output.data(), output.size(), offset);
    }
};

struct VerificationAllocation {
    AllocationBitmap baseline;
    AllocationBitmap payload;
};

enum class SnapshotEndpoint {
    Baseline,
    Payload,
};

struct SnapshotStreamMatch {
    std::uint64_t cluster;
    DWORD flags;
    std::wstring name;
};

struct EndpointStreamOwnership {
    DWORD flags = 0;
    std::set<std::uint64_t> clusters;
};

struct StreamOwnership {
    EndpointStreamOwnership baseline;
    EndpointStreamOwnership payload;
    bool printed_during_progress = false;
};

struct SnapshotOwnershipResult {
    std::set<std::uint64_t> no_stream_clusters;
    std::set<std::uint64_t> failed_clusters;
    std::string failure;
};

struct ClusterOwnershipCache {
    std::map<std::wstring, StreamOwnership> streams;
    SnapshotOwnershipResult baseline;
    SnapshotOwnershipResult payload;
    std::set<std::uint64_t> queried_clusters;
};

struct VerificationRange {
    std::uint64_t start;
    std::uint64_t end;
};

struct VerificationJob;

struct VerificationRangeContext {
    VerificationJob &job;
    HANDLE cancellation_event;
    VerificationRange range;

    auto operator()() const -> void;
};

using OptionalVerificationFuture = std::optional<
    devicefs::AsyncFuture<VerificationRangeContext,
        devicefs::FuturePolicy::ProvideAtomicReadiness>>;

struct VerificationJob {
    const VolumeReport &volume;
    std::uint64_t volume_size{};
    VerificationState state{};
    std::optional<VerificationAllocation> allocation;
    ClusterOwnershipCache ownership;
    // Futures are destroyed first so an exceptional unwind cannot release
    // state or allocation data while a worker still refers to them.
    std::array<OptionalVerificationFuture, kVerificationWorkerCount> workers;

    VerificationJob(const VolumeReport &);
};

[[nodiscard]] auto OpenVerificationSnapshot(
    const std::string &source,
    const std::string_view description) {
    auto result = wil::unique_hfile{CreateFileA(
        source.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING,
        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr)};
    if (!result) {
        WinError("could not open {} '{}' for incremental verification",
            description, source);
    }

    // Exact reads remain authoritative. This request only permits access to
    // the final raw-volume sectors where the filesystem supports it.
    auto returned = DWORD{};
    static_cast<void>(DeviceIoControl(
        result.get(), FSCTL_ALLOW_EXTENDED_DASD_IO,
        nullptr, 0, nullptr, 0, &returned, nullptr));
    return result;
}

[[nodiscard]] auto AllocateComparisonBuffer(const HANDLE snapshot,
    const std::string_view source) {
    const auto alignment = QueryBufferAlignment(snapshot);
    if (!alignment) {
        WinError("could not query buffer alignment for verification snapshot '{}'",
            source);
    }
    auto result = NewAlignedBuffer(
        kComparisonChunkSize, *alignment);
    if (!result) {
        WinError("could not allocate an incremental verification buffer",
            ExplicitWin32Error{ERROR_NOT_ENOUGH_MEMORY});
    }
    return result;
}

auto SeekVerificationSnapshot(
    const HANDLE snapshot,
    const std::uint64_t offset,
    const std::string_view description,
    const std::string_view source) -> void {
    const auto position = LARGE_INTEGER{
        .QuadPart = devicefs::terminal::FailFastCast<LONGLONG>(offset),
    };
    if (!SetFilePointerEx(snapshot, position, nullptr, FILE_BEGIN)) {
        WinError("could not seek {} '{}' to offset 0x{:x} for incremental verification",
            description, source, offset);
    }
}

auto ReadVerificationChunk(
    const HANDLE snapshot,
    const std::span<unsigned char> destination,
    const std::uint64_t offset,
    const std::string_view description,
    const std::string_view source) -> void {
    const auto requested =
        devicefs::terminal::FailFastCast<DWORD>(destination.size());
    auto completed = DWORD{};
    if (!ReadFile(snapshot, destination.data(), requested,
            &completed, nullptr)) {
        WinError("could not read {} '{}' at offset 0x{:x} "
            "during incremental verification", description, source, offset);
    }
    if (completed != requested) {
        throw std::runtime_error(std::format(
            "the incremental verification read from {} at offset 0x{:x} "
            "completed with {} of {} bytes",
            description, offset, completed, requested));
    }
}

auto AppendDifferingClusters(
    const std::span<const unsigned char> baseline,
    const std::span<const unsigned char> payload,
    const std::uint64_t block_offset,
    const std::uint32_t cluster_size,
    std::vector<std::uint64_t> &clusters) -> void {
    const auto block_end = block_offset +
        devicefs::terminal::FailFastMaybeCast<std::uint64_t>(baseline.size());
    const auto first_cluster = block_offset / cluster_size;
    const auto past_last_cluster =
        ((block_end - 1) / cluster_size) + 1;
    for (const auto cluster :
        std::views::iota(first_cluster, past_last_cluster)) {
        const auto cluster_start = cluster * cluster_size;
        const auto cluster_end = cluster_start + cluster_size;
        const auto start = std::max(block_offset, cluster_start);
        const auto end = std::min(block_end, cluster_end);
        const auto relative =
            devicefs::terminal::FailFastMaybeCast<std::size_t>(
                start - block_offset);
        const auto size = devicefs::terminal::FailFastMaybeCast<std::size_t>(
            end - start);
        const auto baseline_cluster = baseline.subspan(relative, size);
        const auto mismatch = std::ranges::mismatch(
            baseline_cluster, payload.subspan(relative, size));
        if (mismatch.in1 != baseline_cluster.end()) {
            clusters.push_back(cluster);
        }
    }
}

// Return counts of differing bytes and `kMapBlockSize`-byte blocks in the
// two buffers. If `dirty_map` contains a map, the result also includes counts
// and cluster indices for differences outside that map, plus the offset and
// both byte values of the first such difference.
//
// Precondition: the chunks have equal lengths.
_Pre_satisfies_((chunk_offset % kMapBlockSize) == 0)
// Suppression justification: parameter `dirty_map` is not a smart pointer or
// a shared pointer. It is a reference to an `std::expected` object.
#pragma warning(push)
#pragma warning(disable : 26415 26418)
[[nodiscard]] auto CompareVerificationChunk(
    const std::span<const unsigned char> baseline,
    const std::span<const unsigned char> payload,
    const std::uint64_t chunk_offset,
    _Pre_satisfies_(cluster_size != 0) const std::uint32_t cluster_size,
    const std::expected<DirtyBlockMap, std::string> &dirty_map) {
#pragma warning(pop)
    auto result = ComparisonObservation{};
    for (auto relative = 0uz; relative < baseline.size();
        relative += kMapBlockSize) {
        const auto mismatch = std::ranges::mismatch(
            baseline.begin() + relative, baseline.end(),
            payload.begin() + relative, payload.end());
        if (mismatch.in1 == baseline.end()) {
            break;
        }
        const auto first_relative =
            devicefs::terminal::FailFastCast<std::size_t>(
                std::ranges::distance(baseline.begin(), mismatch.in1));
        relative = first_relative - (first_relative % kMapBlockSize);
        const auto size = std::min(
            kMapBlockSize, baseline.size() - relative);
        const auto baseline_block = baseline.subspan(relative, size);
        const auto payload_block = payload.subspan(relative, size);

        const auto differing_bytes = devicefs::CountDifferingBytes(
            std::to_address(mismatch.in1), std::to_address(mismatch.in2),
            (relative + size) - first_relative);
        result.differing_bytes += differing_bytes;
        ++result.differing_blocks;
        if (!dirty_map) {
            continue;
        }

        const auto block_offset = chunk_offset +
            devicefs::terminal::FailFastMaybeCast<std::uint64_t>(relative);
        if (dirty_map->block_offsets.contains(block_offset)) {
            continue;
        }
        result.uncovered_bytes += differing_bytes;
        ++result.uncovered_blocks;
        AppendDifferingClusters(
            baseline_block, payload_block, block_offset,
            cluster_size, result.uncovered_clusters);
        if (!result.first_uncovered) {
            result.first_uncovered = UnexpectedDifference{
                .block_offset = block_offset,
                .byte_offset = chunk_offset +
                    devicefs::terminal::FailFastMaybeCast<std::uint64_t>(
                        first_relative),
                .baseline = *mismatch.in1,
                .payload = *mismatch.in2,
            };
        }
    }
    return result;
}

auto VerifySnapshotRange(
    VerificationState &state,
    const VolumeReport &volume,
    const VerificationAllocation &allocation,
    const HANDLE cancellation_event,
    const std::uint64_t range_start,
    const std::uint64_t range_end) -> void {
    try {
        if (state.Failed() ||
            wil::event_is_signaled(cancellation_event)) {
            return;
        }
        auto baseline = OpenVerificationSnapshot(
            volume.interval.baseline_device, kBaselineDescription);
        auto payload = OpenVerificationSnapshot(
            volume.interval.payload_device, kPayloadDescription);
        auto baseline_storage = AllocateComparisonBuffer(baseline.get(), volume.interval.baseline_device);
        auto payload_storage = AllocateComparisonBuffer(payload.get(), volume.interval.payload_device);
        SeekVerificationSnapshot(
            baseline.get(), range_start, kBaselineDescription,
            volume.interval.baseline_device);
        SeekVerificationSnapshot(
            payload.get(), range_start, kPayloadDescription,
            volume.interval.payload_device);

        const auto cluster_size = allocation.baseline.bitmap.cluster_size;
        for (auto offset = range_start; offset < range_end;
            offset += kComparisonChunkSize) {
            if (state.Failed() ||
                wil::event_is_signaled(cancellation_event)) {
                return;
            }
            const auto size =
                devicefs::terminal::FailFastMaybeCast<std::size_t>(
                    std::min<std::uint64_t>(
                        kComparisonChunkSize, range_end - offset));
            const auto baseline_chunk =
                std::span{baseline_storage.get(), kComparisonChunkSize}
                    .first(size);
            const auto payload_chunk =
                std::span{payload_storage.get(), kComparisonChunkSize}
                    .first(size);
            ReadVerificationChunk(
                baseline.get(), baseline_chunk,
                offset, kBaselineDescription, volume.interval.baseline_device);
            ReadVerificationChunk(
                payload.get(), payload_chunk,
                offset, kPayloadDescription, volume.interval.payload_device);
            // Raw free-cluster contents are not stable across snapshot
            // devices. Compare the synthetic views that DeviceFs backs up.
            allocation.baseline.SynthesizeFreeClusters(
                baseline_chunk, offset);
            allocation.payload.SynthesizeFreeClusters(
                payload_chunk, offset);
            state.Record(
                devicefs::terminal::FailFastMaybeCast<std::uint64_t>(size),
                CompareVerificationChunk(
                    baseline_chunk, payload_chunk, offset,
                    cluster_size, volume.map));
        }
    } catch (const std::runtime_error &error) {
        state.Fail(error.what());
    }
}

auto VerificationRangeContext::operator()() const -> void {
    VerifySnapshotRange(job.state, job.volume, *job.allocation,
        cancellation_event, range.start, range.end);
}

[[nodiscard]] constexpr auto VerificationWorkerRange(
    const std::uint64_t volume_size,
    const std::size_t worker) {
    const auto chunk_count =
        volume_size / kComparisonChunkSize +
        ((volume_size % kComparisonChunkSize) != 0);
    const auto worker_index =
        devicefs::terminal::FailFastMaybeCast<std::uint64_t>(worker);
    const auto first_chunk =
        (chunk_count * worker_index) / kVerificationWorkerCount;
    const auto past_last_chunk =
        (chunk_count * (worker_index + 1)) / kVerificationWorkerCount;
    return VerificationRange{
        .start = first_chunk * kComparisonChunkSize,
        .end = std::min<std::uint64_t>(
            past_last_chunk * kComparisonChunkSize, volume_size),
    };
}

auto StartVerificationWorkers(
    VerificationJob &job,
    const HANDLE cancellation_event) {
    if (!job.allocation) {
        return;
    }
    for (auto worker = 0uz; worker < job.workers.size(); ++worker) {
        if (job.state.Failed() ||
            wil::event_is_signaled(cancellation_event)) {
            return;
        }
        const auto range = VerificationWorkerRange(job.volume_size, worker);
        if (range.start == range.end) {
            continue;
        }
        try {
            job.workers.at(worker).emplace(VerificationRangeContext{
                job, cancellation_event, range});
        } catch (const std::system_error &error) {
            job.state.Fail(error.what());
            return;
        }
    }
}

[[nodiscard]] auto LookupSnapshotStreams(
    const std::string &snapshot,
    const std::string_view description,
    const std::span<const std::uint64_t> clusters) {
    const auto api_clusters = clusters |
        std::views::transform([](const auto cluster) static {
            return LARGE_INTEGER{
                .QuadPart = devicefs::terminal::FailFastCast<LONGLONG>(
                    cluster),
            };
        }) |
        std::ranges::to<std::vector<LARGE_INTEGER>>();
    const auto api_cluster_bytes =
        std::as_bytes(std::span{api_clusters});
    constexpr auto input_header_size =
        offsetof(LOOKUP_STREAM_FROM_CLUSTER_INPUT, Cluster);
    const auto input_size = [input_size_ =
            input_header_size + api_cluster_bytes.size()] {
        /* [[indeterminate]] */ DWORD output;
        if (!devicefs::terminal::TryCast(input_size_, output)) {
            throw std::runtime_error(
                "the uncovered-cluster lookup input is too large");
        }
        return output;
    }();
    const auto input_header = LOOKUP_STREAM_FROM_CLUSTER_INPUT{
        .Flags = 0,
        .NumberOfClusters =
            devicefs::terminal::FailFastCast<DWORD>(clusters.size()),
    };
    const auto input_storage = NEW_MALLOCA_BUFFER(std::byte, input_size);
    std::memcpy(input_storage.get(), &input_header, input_header_size);
    std::memcpy(input_storage.get() + input_header_size,
        api_cluster_bytes.data(), api_cluster_bytes.size());

    auto device = OpenVerificationSnapshot(snapshot, description);
    const auto lookup = [&](
        void *const output, const DWORD output_size, DWORD &returned) {
        return DeviceIoControl(device.get(),
            FSCTL_LOOKUP_STREAM_FROM_CLUSTER,
            input_storage.get(),
            input_size,
            output, output_size, &returned, nullptr);
    };

    auto probe = LOOKUP_STREAM_FROM_CLUSTER_OUTPUT{};
    auto returned = DWORD{};
    if (!lookup(&probe, sizeof(probe), returned)) {
        const auto error = GetLastError();
        if (error != ERROR_MORE_DATA) {
            WinError("FSCTL_LOOKUP_STREAM_FROM_CLUSTER failed for {}",
                description, ExplicitWin32Error{error});
        }
    }
    if (probe.NumberOfMatches == 0) {
        return std::vector<SnapshotStreamMatch>{};
    }

    const auto output_storage_ =
        NEW_MALLOCA_BUFFER(std::byte, probe.BufferSizeRequired);
    if (!lookup(output_storage_.get(), probe.BufferSizeRequired, returned)) {
        WinError("FSCTL_LOOKUP_STREAM_FROM_CLUSTER failed for {}",
            description);
    }
    const auto output_filled = std::span{output_storage_.get(), returned};

    const auto [stream_matches, stream_offset] = [output_filled] {
        const auto output =
            std::start_lifetime_as<LOOKUP_STREAM_FROM_CLUSTER_OUTPUT>(
                output_filled.data());
        return std::pair{output->NumberOfMatches, output->Offset};
    }();
    auto result = std::vector<SnapshotStreamMatch>{};
    result.reserve(stream_matches);
    if (stream_offset == 0) {
        return result;
    }
    auto entries = output_filled.subspan(stream_offset);
    constexpr auto entry_header_size =
        offsetof(LOOKUP_STREAM_FROM_CLUSTER_ENTRY, FileName);
    while (true) {
        const auto entry =
            std::start_lifetime_as<LOOKUP_STREAM_FROM_CLUSTER_ENTRY>(
                entries.data());
        const auto next_offset = entry->OffsetToNext;
        result.push_back({
            .cluster = devicefs::terminal::FailFastCast<std::uint64_t>(
                entry->Cluster.QuadPart),
            .flags = entry->Flags,
            .name = [next_offset, entries] {
                using CharType = std::remove_extent_t<decltype(
                    entry->FileName)>;
                const auto entry_size = (next_offset == 0)
                    ? entries.size() : next_offset;
                const auto name_maximum_length_in_characters =
                    (entry_size - entry_header_size) / sizeof(CharType);
                return std::wstring{std::start_lifetime_as_array<CharType>(
                    entries.subspan(entry_header_size).data(),
                    name_maximum_length_in_characters)};
            }(),
        });
        if (next_offset == 0) {
            break;
        }
        entries = entries.subspan(next_offset);
    }
    return result;
}

auto ResolveSnapshotOwnership(
    ClusterOwnershipCache &ownership_cache,
    const SnapshotEndpoint endpoint,
    const std::string &snapshot,
    const std::span<const std::uint64_t> clusters) -> void {
    const auto description = endpoint == SnapshotEndpoint::Baseline
        ? kBaselineDescription : kPayloadDescription;
    auto &snapshot_result = endpoint == SnapshotEndpoint::Baseline
        ? ownership_cache.baseline : ownership_cache.payload;
    try {
        auto unmatched = std::set<std::uint64_t>{
            clusters.begin(), clusters.end()};
        for (auto &stream :
            LookupSnapshotStreams(snapshot, description, clusters)) {
            auto &ownership = ownership_cache.streams[stream.name];
            auto &endpoint_ownership =
                endpoint == SnapshotEndpoint::Baseline
                    ? ownership.baseline : ownership.payload;
            endpoint_ownership.flags |= stream.flags;
            endpoint_ownership.clusters.insert(stream.cluster);
            unmatched.erase(stream.cluster);
        }
        snapshot_result.no_stream_clusters.insert_range(unmatched);
    } catch (const std::runtime_error &error) {
        snapshot_result.failed_clusters.insert_range(clusters);
        if (snapshot_result.failure.empty()) {
            snapshot_result.failure = error.what();
        }
    }
}

auto UpdateClusterOwnership(
    VerificationJob &job,
    const std::span<const std::uint64_t> observed_clusters) -> void {
    auto new_clusters = std::vector<std::uint64_t>{};
    for (const auto cluster : observed_clusters) {
        if (job.ownership.queried_clusters.insert(cluster).second) {
            new_clusters.push_back(cluster);
        }
    }
    if (new_clusters.empty()) {
        return;
    }
    ResolveSnapshotOwnership(
        job.ownership, SnapshotEndpoint::Baseline,
        job.volume.interval.baseline_device, new_clusters);
    ResolveSnapshotOwnership(
        job.ownership, SnapshotEndpoint::Payload,
        job.volume.interval.payload_device, new_clusters);
}

[[nodiscard]] constexpr auto VerificationPercentage(
    const std::uint64_t part,
    const std::uint64_t whole) {
    return whole == 0
        ? 0.0
        : (static_cast<double>(part) * 100.0) /
            static_cast<double>(whole);
}

auto PrintEndpointClusters(
    const auto output,
    const std::string_view endpoint,
    const std::set<std::uint64_t> &clusters,
    const std::optional<DWORD> flags = std::nullopt) noexcept -> void {
    if (clusters.empty()) {
        return;
    }
    devicefs::WriteToStream(output,
        "        {}: {} cluster(s)",
        endpoint, clusters.size());
    if (flags) {
        devicefs::WriteToStream(
            output, ", flags 0x{:08x}", *flags);
    }
    devicefs::WriteToStream(output, ", LCNs:");
    for (const auto cluster : clusters) {
        devicefs::WriteToStream(output, " 0x{:x}", cluster);
    }
    devicefs::WriteToStream(output, "\n");
}

auto PrintStreamOwnership(
    const auto output,
    const std::wstring_view name,
    const StreamOwnership &ownership) noexcept -> void {
    devicefs::WriteToStream(output, L"      {}\n", name);
    PrintEndpointClusters(
        output, "A", ownership.baseline.clusters,
        ownership.baseline.flags);
    PrintEndpointClusters(
        output, "B", ownership.payload.clusters,
        ownership.payload.flags);
}

auto PrintOwnershipUpdate(
    const auto output,
    const GUID &volume_identifier,
    ClusterOwnershipCache &ownership) noexcept -> void {
    auto wrote_heading = false;
    for (auto &[name, stream] : ownership.streams) {
        if (stream.printed_during_progress) {
            continue;
        }
        if (!wrote_heading) {
            devicefs::WriteToStream(output,
                "  Volume ID: {}\n", FormatGuid(volume_identifier));
            devicefs::WriteToStream(
                output, "    NTFS ownership update:\n");
            wrote_heading = true;
        }
        PrintStreamOwnership(output, name, stream);
        stream.printed_during_progress = true;
    }
}

auto PrintClusterOwnership(
    const auto output,
    const ClusterOwnershipCache &ownership,
    const std::uint32_t cluster_size) noexcept -> void {
    devicefs::WriteToStream(output,
        "    NTFS ownership of uncovered differences:\n"
        "      {} distinct {}-byte NTFS cluster(s) queried\n",
        ownership.queried_clusters.size(), cluster_size);
    for (const auto &[name, stream] : ownership.streams) {
        PrintStreamOwnership(output, name, stream);
    }

    if (!ownership.baseline.failure.empty()) {
        devicefs::WriteToStream(output,
            "      A ownership lookup failed: {}\n",
            ownership.baseline.failure);
        PrintEndpointClusters(
            output, "A unresolved", ownership.baseline.failed_clusters);
    }
    if (!ownership.payload.failure.empty()) {
        devicefs::WriteToStream(output,
            "      B ownership lookup failed: {}\n",
            ownership.payload.failure);
        PrintEndpointClusters(
            output, "B unresolved", ownership.payload.failed_clusters);
    }
    if (!ownership.baseline.no_stream_clusters.empty() ||
        !ownership.payload.no_stream_clusters.empty()) {
        devicefs::WriteToStream(
            output, "      No stream reported by NTFS:\n");
        PrintEndpointClusters(
            output, "A", ownership.baseline.no_stream_clusters);
        PrintEndpointClusters(
            output, "B", ownership.payload.no_stream_clusters);
    }
}

auto PrintVerificationProgress(
    const std::span<VerificationJob> jobs) {
    const auto observations = jobs |
        std::views::transform([](const VerificationJob &job) static {
            return job.state.Snapshot();
        }) |
        std::ranges::to<std::vector<ComparisonObservation>>();
    devicefs::WriteToStream(
        devicefs::stdout, "\nIncremental verification progress:\n");
    auto compared_total = std::uint64_t{};
    auto volume_total = std::uint64_t{};
    auto differing_total = std::uint64_t{};
    auto uncovered_total = std::uint64_t{};
    auto coverage_unavailable = std::size_t{};
    for (auto &&[job, observation] :
        std::views::zip(jobs, observations)) {
        const auto volume_size = job.volume_size;
        compared_total += observation.compared_bytes;
        volume_total += volume_size;
        differing_total += observation.differing_bytes;
        uncovered_total += observation.uncovered_blocks;
        devicefs::WriteToStream(devicefs::stdout,
            "  Volume ID: {}\n",
            FormatGuid(job.volume.interval.volume_identifier));
        devicefs::WriteToStream(devicefs::stdout,
            "    Compared: {} of {} bytes ({:.2f}%)\n"
            "    Differences observed: {} byte(s) in {} 16-KiB block(s)\n",
            observation.compared_bytes, volume_size,
            VerificationPercentage(
                observation.compared_bytes, volume_size),
            observation.differing_bytes,
            observation.differing_blocks);
        if (!job.volume.map) {
            ++coverage_unavailable;
            devicefs::WriteToStream(devicefs::stdout,
                "    Dirty-map coverage unavailable: {}\n",
                job.volume.map.error());
        } else {
            devicefs::WriteToStream(devicefs::stdout,
                "    Dirty-map coverage: {} differing block(s) "
                "were absent\n",
                observation.uncovered_blocks);
        }
        if (!observation.failure.empty()) {
            devicefs::WriteToStream(devicefs::stdout,
                "    Verification unavailable: {}\n",
                observation.failure);
        }
    }
    devicefs::WriteToStream(devicefs::stdout,
        "  Total: {} of {} bytes ({:.2f}%); {} differing byte(s), "
        "{} uncovered block(s); dirty-map coverage unavailable for "
        "{} volume(s)\n",
        compared_total, volume_total,
        VerificationPercentage(compared_total, volume_total),
        differing_total, uncovered_total, coverage_unavailable);
    for (auto &&[job, observation] :
        std::views::zip(jobs, observations)) {
        if (observation.uncovered_clusters.empty()) {
            continue;
        }
        UpdateClusterOwnership(job, observation.uncovered_clusters);
        PrintOwnershipUpdate(
            devicefs::stdout, job.volume.interval.volume_identifier,
            job.ownership);
    }
}

struct VerificationSummary {
    std::size_t verified = 0;
    std::size_t coverage_failures = 0;
    std::size_t coverage_unavailable = 0;
    std::size_t incomplete = 0;
    std::uint64_t compared_bytes = 0;
    std::uint64_t volume_bytes = 0;
    std::uint64_t differing_bytes = 0;
    std::uint64_t differing_blocks = 0;
    std::uint64_t uncovered_bytes = 0;
    std::uint64_t uncovered_blocks = 0;
};

auto AddVerificationResult(
    VerificationSummary &summary,
    const ComparisonObservation &observation,
    const std::uint64_t volume_size,
    const bool complete,
    const bool coverage_available) noexcept {
    if (!complete) {
        ++summary.incomplete;
    }
    if (!coverage_available) {
        ++summary.coverage_unavailable;
    }
    if (observation.uncovered_blocks != 0) {
        ++summary.coverage_failures;
    } else if (complete && coverage_available) {
        ++summary.verified;
    }
    summary.compared_bytes += observation.compared_bytes;
    summary.volume_bytes += volume_size;
    summary.differing_bytes += observation.differing_bytes;
    summary.differing_blocks += observation.differing_blocks;
    summary.uncovered_bytes += observation.uncovered_bytes;
    summary.uncovered_blocks += observation.uncovered_blocks;
}

auto PrintVerificationResult(
    const auto output,
    const VerificationJob &job,
    const ComparisonObservation &observation,
    const std::uint64_t volume_size,
    const bool complete,
    const bool cancelled) {
    devicefs::WriteToStream(output,
        "\n  Volume ID: {}\n",
        FormatGuid(job.volume.interval.volume_identifier));
    if (!observation.failure.empty()) {
        devicefs::WriteToStream(output,
            "    Status: failed after comparing {} byte(s): {}\n",
            observation.compared_bytes, observation.failure);
    } else if (complete) {
        devicefs::WriteToStream(output,
            "    Status: comparison complete\n");
    } else if (cancelled) {
        devicefs::WriteToStream(output,
            "    Status: cancelled after comparing {} byte(s)\n",
            observation.compared_bytes);
    } else {
        devicefs::WriteToStream(output,
            "    Status: incomplete after comparing {} byte(s)\n",
            observation.compared_bytes);
    }
    devicefs::WriteToStream(output,
        "    Compared: {} of {} bytes ({:.2f}%)\n"
        "    Differences: {} byte(s) in {} 16-KiB block(s)\n",
        observation.compared_bytes, volume_size,
        VerificationPercentage(
            observation.compared_bytes, volume_size),
        observation.differing_bytes,
        observation.differing_blocks);
    if (!job.volume.map) {
        devicefs::WriteToStream(output,
            "    Dirty-map candidates and coverage unavailable: {}\n",
            job.volume.map.error());
        return;
    }

    devicefs::WriteToStream(output,
        "    Dirty-map candidates: {} 16-KiB block(s)\n",
        job.volume.map->block_offsets.size());
    if (observation.uncovered_blocks != 0) {
        devicefs::WriteToStream(output,
            "    Coverage failure: {} differing byte(s) in {} "
            "block(s) were absent from the dirty map\n",
            observation.uncovered_bytes,
            observation.uncovered_blocks);
    } else if (complete) {
        devicefs::WriteToStream(output,
            "    Coverage: every observed differing block was present "
            "in the dirty map\n");
    } else {
        devicefs::WriteToStream(output,
            "    Coverage so far: no uncovered differing block was "
            "observed in the completed ranges\n");
    }
    if (observation.first_uncovered) {
        devicefs::WriteToStream(output,
            "    First uncovered difference: block 0x{:x}, byte "
            "0x{:x}, A=0x{:02x}, B=0x{:02x}\n",
            observation.first_uncovered->block_offset,
            observation.first_uncovered->byte_offset,
            observation.first_uncovered->baseline,
            observation.first_uncovered->payload);
    }
    if (!job.ownership.queried_clusters.empty()) {
        PrintClusterOwnership(output, job.ownership,
            job.allocation->baseline.bitmap.cluster_size);
    }
}

[[nodiscard]] auto PrintVerificationSummary(
    const std::span<const VerificationJob> jobs,
    const std::size_t unprocessed_volumes,
    const std::size_t unavailable_snapshots,
    const bool cancelled) {
    devicefs::WriteToStream(
        devicefs::stdout, "\nIncremental verification results:\n");
    auto summary = VerificationSummary{};
    for (const auto &job : jobs) {
        const auto observation = job.state.Snapshot();
        const auto volume_size = job.volume_size;
        const auto complete = observation.failure.empty() &&
            (observation.compared_bytes == volume_size);
        AddVerificationResult(
            summary, observation, volume_size, complete,
            job.volume.map.has_value());
        PrintVerificationResult(
            devicefs::stdout, job, observation,
            volume_size, complete, cancelled);
    }
    devicefs::WriteToStream(devicefs::stdout,
        "\nSummary: {} volume(s) verified, {} with uncovered differences, "
        "{} with dirty-map coverage unavailable, {} incomplete, "
        "{} not reached, {} selected without an available retained "
        "snapshot; {} of {} bytes compared "
        "({:.2f}%), {} differing byte(s) in {} block(s), {} uncovered "
        "byte(s) in {} block(s).\n",
        summary.verified, summary.coverage_failures,
        summary.coverage_unavailable, summary.incomplete,
        unprocessed_volumes, unavailable_snapshots,
        summary.compared_bytes, summary.volume_bytes,
        VerificationPercentage(
            summary.compared_bytes, summary.volume_bytes),
        summary.differing_bytes, summary.differing_blocks,
        summary.uncovered_bytes, summary.uncovered_blocks);
    return ((summary.incomplete != 0) ||
        (summary.coverage_failures != 0) ||
        (unprocessed_volumes != 0)) ? 1 : 0;
}

VerificationJob::VerificationJob(const VolumeReport &volume) :
    volume{volume} {
    try {
        auto baseline = AllocationBitmap::FromFilename(
            volume.interval.baseline_device, kBaselineDescription);
        auto payload = AllocationBitmap::FromFilename(
            volume.interval.payload_device, kPayloadDescription);
        if (baseline.volume_size != payload.volume_size) {
            throw std::runtime_error(std::format(
                "the retained snapshot '{}' is {} bytes, but the new "
                "snapshot '{}' is {} bytes",
                volume.interval.baseline_device, baseline.volume_size,
                volume.interval.payload_device, payload.volume_size));
        }
        allocation.emplace(std::move(baseline), std::move(payload));
        volume_size = allocation->baseline.volume_size;
    } catch (const std::runtime_error &error) {
        state.Fail(error.what());
    }
}

[[nodiscard]] auto RunIncrementalVerification(
    const HANDLE cancellation_event,
    const std::span<const VolumeReport> volumes,
    const std::size_t unprocessed_volumes,
    const std::size_t unavailable_snapshots) -> int {
    auto jobs_buffer = NEW_MALLOCA_BUFFER(VerificationJob, volumes.size());
    auto jobs = jobs_buffer.CreateObjects(volumes,
        [cancellation_event](auto *const buffer, auto &volume) {
        if (wil::event_is_signaled(cancellation_event)) {
            return devicefs::ObjectCreationDisposition::StopCreatingObjects;
        }
        ::new (buffer) VerificationJob{volume};
        return devicefs::ObjectCreationDisposition::ObjectCreated;
    });

    for (auto &job : jobs) {
        StartVerificationWorkers(job, cancellation_event);
    }

    const auto all_workers_ready = [&jobs] {
        return std::ranges::all_of(
            jobs, [](const VerificationJob &job) static {
                return std::ranges::all_of(
                    job.workers, [](const auto &worker) static {
                        return !worker || worker->IsReady();
                    });
            });
    };
    auto next_progress =
        std::chrono::steady_clock::now() +
        kProgressReportInterval;
    while (!all_workers_ready()) {
        std::this_thread::sleep_for(kWorkerPollInterval);
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_progress) {
            PrintVerificationProgress(jobs);
            next_progress = std::chrono::steady_clock::now() +
                kProgressReportInterval;
        }
    }
    for (auto &job : jobs) {
        for (auto &worker : job.workers) {
            if (worker) {
                worker->Get();
            }
        }
        const auto observation = job.state.Snapshot();
        UpdateClusterOwnership(job, observation.uncovered_clusters);
    }

    return PrintVerificationSummary(
        jobs,
        unprocessed_volumes + volumes.size() - jobs.size(),
        unavailable_snapshots,
        wil::event_is_signaled(cancellation_event));
}

[[nodiscard]] auto RunPayloadDiagnostics(
    const HANDLE cancellation_event,
    const std::span<const AvailableBaseline> baselines,
    const devicefs::vshadow::SnapshotSet &payload,
    const IncrementalDiagnosticOptions &options) {
    const auto intervals = AssociateSnapshotIntervals(
        baselines, payload);
    if (intervals.empty()) {
        throw std::runtime_error(
            "none of the selected volumes has a retained snapshot "
            "still available");
    }

    const auto unavailable_snapshots =
        payload.snapshots.size() - intervals.size();
    PrintUnavailableSnapshots(unavailable_snapshots);
    auto maps = BuildDirtyBlockReports(
        cancellation_event, intervals);
    auto result = IncrementalDiagnosticResult{
        .map_exit_code = maps.exit_code == kTemporarySnapshotsComplete
            ? 0 : maps.exit_code,
        .reports = std::move(maps.reports),
    };
    if (options.verify) {
        result.verification_exit_code = RunIncrementalVerification(
            cancellation_event, result.reports,
            intervals.size() - result.reports.size(),
            unavailable_snapshots);
    }
    if (options.expose_synthetic_backup &&
        (result.map_exit_code == 0) &&
        !wil::event_is_signaled(cancellation_event)) {
        static_cast<void>(RunBackupViewDiagnostics(
            cancellation_event, result.reports,
            options.backup_view_mount_root, std::nullopt,
            unavailable_snapshots));
    }
    if (options.verify_synthetic_backup &&
        (result.map_exit_code == 0) &&
        !wil::event_is_signaled(cancellation_event)) {
        result.filesystem_verification_exit_code =
            RunBackupViewDiagnostics(
                cancellation_event, result.reports,
                options.backup_view_mount_root,
                options.filesystem_verification_percentage,
                unavailable_snapshots);
    }
    return result;
}

[[nodiscard]] auto RunSnapshotDiagnostics(
    const HANDLE cancellation_event,
    const std::span<const std::string> volumes,
    const std::span<const AvailableBaseline> baselines,
    const IncrementalDiagnosticOptions &options) {
    auto result = SnapshotDiagnosticResult{};
    if (options.payload_snapshot_identifier) {
        const auto identifier = *options.payload_snapshot_identifier;
        devicefs::WriteToStream(devicefs::stdout,
            "Retrieving the volume and device path of comparison snapshot B.\n");
        const auto properties = devicefs::vshadow::QuerySnapshotProperties(
            std::array{identifier}).front();
        if (!properties) {
            throw std::runtime_error(std::format(
                "could not query the requested payload snapshot '{}'", FormatGuid(identifier)));
        }
        if (std::ranges::none_of(volumes, [&properties](const auto &volume) {
                return SameVolume(properties->original_volume,
                    Transcode<std::string>(devicefs::vshadow::ResolveVolumeName(volume)));
            })) {
            throw std::runtime_error(std::format(
                "requested payload snapshot '{}' belongs to volume '{}', "
                "which is not among the selected volumes",
                FormatGuid(identifier), properties->original_volume));
        }
        // The test suite creates snapshots around controlled file changes and
        // supplies their IDs to each diagnostic. Using the requested payload
        // snapshot makes the filesystem comparison test those same changes.
        // The caller remains responsible for deleting this snapshot.
        // `BuildDirtyBlockReports` creates and deletes a later snapshot to
        // freeze the descriptor stores while constructing the dirty map.
        [[gsl::suppress("6001", justification:
            "This expression initializes `payload`; it does not read it.")]]
        const auto payload = devicefs::vshadow::SnapshotSet{
            .identifier = properties->snapshot_set_identifier,
            .snapshots = {{.identifier = identifier,
                .original_volume = properties->original_volume,
                .device = properties->device}},
        };
        result.exit_code = internal::RunVssOperation(cancellation_event, [&] {
            result.diagnostics = RunPayloadDiagnostics(
                cancellation_event, baselines, payload, options);
            return kTemporarySnapshotsComplete;
        });
        return result;
    }
    result.exit_code = internal::RunVssOperation(
        cancellation_event,
        [&] {
            devicefs::WriteToStream(devicefs::stdout,
                "Creating snapshot set B for comparison with "
                "the retained snapshots.\n");
            return devicefs::vshadow::Run(
                cancellation_event, false, volumes,
                [&](const devicefs::vshadow::SnapshotSet &payload) {
                    result.diagnostics = RunPayloadDiagnostics(
                        cancellation_event, baselines, payload, options);
                    return kTemporarySnapshotsComplete;
                });
        });
    return result;
}

} // namespace

[[nodiscard]] auto RunIncrementalDiagnostics(
    const HANDLE cancellation_event,
    const IncrementalDiagnosticOptions &options) -> int {
    const auto baseline_result = [&]
        -> std::expected<std::vector<AvailableBaseline>, int> {
        if (options.baseline_snapshot_identifier) {
            return QueryBaselineSnapshot(
                *options.baseline_snapshot_identifier);
        }
        const auto previous = RetrieveBackupManifest(
            cancellation_event, options.namespace_override);
        if (previous.exit_code != 0) {
            return std::unexpected{previous.exit_code};
        }
        devicefs::WriteToStream(devicefs::stdout,
            "Finding which snapshots from the previous backup still exist "
            "and match the snapshot set and volumes recorded in its manifest.\n");
        const auto snapshot_volumes =
            previous.ParseManifest().QuerySnapshotVolumes();
        if (snapshot_volumes.empty()) {
            throw std::runtime_error(
                "the previous backup has no snapshots still available");
        }
        return CollectAvailableBaselines(snapshot_volumes);
    }();
    if (!baseline_result) {
        return baseline_result.error();
    }
    const auto &baselines = *baseline_result;
    if (wil::event_is_signaled(cancellation_event)) {
        return internal::kCancelledExitCode;
    }

    const auto volumes = SelectPayloadVolumes(
        baselines, options.volume_override);
    const auto result = RunSnapshotDiagnostics(
        cancellation_event, volumes, baselines, options);
    if (result.exit_code != kTemporarySnapshotsComplete) {
        return result.exit_code;
    }
    if (options.print_statistics &&
        (result.diagnostics.map_exit_code == 0)) {
        PrintStatistics(result.diagnostics.reports);
    }
    return result.diagnostics.map_exit_code != 0
        ? result.diagnostics.map_exit_code
        : result.diagnostics.verification_exit_code != 0
            ? result.diagnostics.verification_exit_code
            : result.diagnostics.filesystem_verification_exit_code;
}
