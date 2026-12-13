#include "OfflineGraph.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <cwchar>
#include <string_view>
#include <vector>

namespace
{
	using Path = std::filesystem::path;
	using OfflineGraph::Candidate;
	using OfflineGraph::Status;
	constexpr std::uint32_t format = 0x3242474fu;
	constexpr std::uint64_t minSource = (GraphPlan::nodeThreshold + 1u) * 72;
	constexpr std::uint64_t maxSource = 64u << 20;
	constexpr std::uint64_t totalSourceBytes = 512u << 20;
	constexpr std::size_t maxEntries = 32768;
	constexpr auto zero = std::uint32_t{0};

	struct SourceStamp
	{
		std::uint64_t volume, file, size, created, written, changed;
		bool operator==(const SourceStamp&) const = default;
	};

	std::optional<SourceStamp> Identify(HANDLE file)
	{
		BY_HANDLE_FILE_INFORMATION info{};
		FILE_BASIC_INFO basic{};
		if (GetFileType(file) != FILE_TYPE_DISK ||
			!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
			!GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) || !basic.ChangeTime.QuadPart) return {};
		return SourceStamp{info.dwVolumeSerialNumber, (std::uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow,
			(std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow,
			static_cast<std::uint64_t>(basic.CreationTime.QuadPart), static_cast<std::uint64_t>(basic.LastWriteTime.QuadPart),
			static_cast<std::uint64_t>(basic.ChangeTime.QuadPart)};
	}

	bool IsNtfs(HANDLE file, std::uint64_t volume, std::vector<std::pair<std::uint64_t, bool>>& cache) noexcept
	{
		for (const auto& [cachedVolume, ntfs] : cache) {
			if (cachedVolume == volume) return ntfs;
		}
		wchar_t filesystem[16]{};
		const bool ntfs = GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, nullptr, filesystem, 16) &&
			_wcsicmp(filesystem, L"NTFS") == 0;
		cache.emplace_back(volume, ntfs);
		return ntfs;
	}

	bool Plain(DWORD attributes, bool directory) noexcept
	{
		return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
			((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
	}

	struct SourceFile
	{
		Path path;
		bool character;
	};

	bool Earlier(const SourceFile& lhs, const SourceFile& rhs) noexcept
	{
		if (lhs.character != rhs.character) return lhs.character;
		return lhs.path < rhs.path;
	}

	void ListBehaviorFiles(const Path& directory, std::vector<SourceFile>& files, const std::atomic_bool& stop,
		std::size_t& remaining, unsigned depth, bool character, bool verifyDirectory = true)
	{
		if (!remaining || stop.load(std::memory_order_relaxed) ||
			(verifyDirectory && !Plain(GetFileAttributesW(directory.c_str()), true))) return;
		WIN32_FIND_DATAW item{};
		const auto handle = FindFirstFileW((directory / L"*").c_str(), &item);
		if (handle == INVALID_HANDLE_VALUE) return;
		const std::unique_ptr<void, decltype(&FindClose)> close(handle, FindClose);
		do {
			if (!remaining || stop.load(std::memory_order_relaxed)) return;
			--remaining;
			const std::wstring_view name(item.cFileName);
			if (name == L"." || name == L"..") continue;
			if (depth && Plain(item.dwFileAttributes, true)) {
				ListBehaviorFiles(directory / name, files, stop, remaining, depth - 1, character, false);
			}
			if (!Plain(item.dwFileAttributes, false) || name.size() <= 4 || _wcsnicmp(name.data() + name.size() - 4, L".hkx", 4) != 0) continue;
			const auto size = (std::uint64_t{item.nFileSizeHigh} << 32) | item.nFileSizeLow;
			if (size >= minSource && size <= maxSource) files.push_back({directory / name, character});
		} while (FindNextFileW(handle, &item));
	}

	void ListActorBehaviors(const Path& actor, std::vector<SourceFile>& files, const std::atomic_bool& stop,
		std::size_t& remaining, bool character)
	{
		ListBehaviorFiles(actor / L"behaviors", files, stop, remaining, 3, character);
		if (!remaining || stop.load(std::memory_order_relaxed)) return;
		const auto firstPerson = actor / L"_1stperson";
		if (Plain(GetFileAttributesW(firstPerson.c_str()), true)) {
			ListBehaviorFiles(firstPerson / L"behaviors", files, stop, remaining, 3, character);
		}
	}

	bool ReadSource(HANDLE file, std::span<char> bytes, std::uint64_t& totalRead,
		const std::atomic_bool& stop, HkxTiming::File& timing)
	{
		while (!bytes.empty()) {
			if (stop.load(std::memory_order_relaxed)) return false;
			const auto request = static_cast<DWORD>((std::min)(bytes.size(), std::size_t{256} << 10));
			DWORD read{};
			const auto readStart = timing.Now();
			const bool success = ReadFile(file, bytes.data(), request, &read, nullptr) != FALSE;
			timing.Read(readStart, success, read, request);
			if (!success) return false;
			totalRead += read;
			if (read != request) return false;
			bytes = bytes.subspan(read);
		}
		return true;
	}

	std::optional<OfflineGraph::Analysis> AnalyzeSource(HANDLE file, const SourceStamp& stamp,
		OfflineGraph::Summary& summary, const std::atomic_bool& stop, HkxTiming::File& timing, std::vector<char>& sourceBuffer)
	{
		auto& totalRead = summary.sourceBytesRead;
		std::array<char, OfflineGraph::packfileHeaderBytes> header;
		if (header.size() > totalSourceBytes - totalRead) {
			++summary.deferred;
			return {};
		}
		if (!ReadSource(file, header, totalRead, stop, timing)) return {};
		if (const auto screened = OfflineGraph::ScreenHeader(header, stamp.size)) return OfflineGraph::Analysis{*screened, {}};

		const auto remaining = stamp.size - header.size();
		if (remaining > totalSourceBytes - totalRead) {
			++summary.deferred;
			return {};
		}
		if (stop.load(std::memory_order_relaxed)) return {};
		const auto fullSize = static_cast<std::size_t>(stamp.size);
		sourceBuffer.resize(fullSize);
		std::memcpy(sourceBuffer.data(), header.data(), header.size());
		const std::span data{sourceBuffer.data(), fullSize};
		if (!ReadSource(file, data.subspan(header.size()), totalRead, stop, timing)) return {};
		const auto decodeStart = timing.Now();
		auto result = OfflineGraph::Analyze(data, stop);
		if (timing.Enabled()) summary.sourceDecode.Add(OfflineGraph::Clock::now() - decodeStart);
		return result;
	}

	template <class T>
	bool TakeSpan(std::span<const char>& data, T& value) noexcept
	{
		if (data.size() < sizeof(T)) return false;
		std::memcpy(&value, data.data(), sizeof(T));
		data = data.subspan(sizeof(T));
		return true;
	}

	template <class T>
	bool Read(std::istream& in, T& value)
	{
		return static_cast<bool>(in.read(reinterpret_cast<char*>(&value), sizeof(value)));
	}

	void Write(std::ostream& out, const auto& value)
	{
		out.write(reinterpret_cast<const char*>(&value), sizeof(value));
	}

	GraphPlan::Shape Shape(const GraphPlan::Entry& plan)
	{
		GraphPlan::Signature classification;
		for (const auto ordinal : plan.stateMachines) classification.Add(ordinal);
		return {plan.topology, classification.value, plan.nodes};
	}

	std::optional<OfflineGraph::Analysis> ReadCache(const Path& path, const SourceStamp& expected, std::vector<char>& buffer)
	{
		const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (file == INVALID_HANDLE_VALUE) return {};
		const std::unique_ptr<void, decltype(&CloseHandle)> close(file, CloseHandle);
		BY_HANDLE_FILE_INFORMATION info{};
		if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
			(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return {};
		const auto fileSize = (std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
		constexpr auto header = 4 * sizeof(std::uint32_t) + sizeof(SourceStamp);
		constexpr auto maxCacheBytes = header + 255 + GraphPlan::maxFileSize + InstanceTopology::Trace::maxPortableBytes;
		if (fileSize < header || fileSize > maxCacheBytes) return {};
		const auto size = static_cast<std::size_t>(fileSize);
		buffer.resize(size);
		for (std::size_t offset = 0; offset < size;) {
			DWORD readBytes{};
			if (!ReadFile(file, buffer.data() + offset, static_cast<DWORD>(size - offset), &readBytes, nullptr) || !readBytes) return {};
			offset += readBytes;
		}
		std::span<const char> data(buffer.data(), size);
		std::uint32_t version{}, status{}, nameLength{}, planLength{};
		SourceStamp stamp{};
		if (!TakeSpan(data, version) || version != format || !TakeSpan(data, stamp) || stamp != expected ||
			!TakeSpan(data, status) || !TakeSpan(data, nameLength) || !TakeSpan(data, planLength)) return {};
		if (status <= static_cast<unsigned>(Status::belowLimit) && !nameLength && !planLength && data.empty()) {
			return OfflineGraph::Analysis{static_cast<Status>(status), {}};
		}
		if (status != static_cast<unsigned>(Status::planned) || !nameLength || nameLength > 255 ||
			planLength < GraphPlan::headerSize || planLength > GraphPlan::maxFileSize ||
			data.size() <= static_cast<std::size_t>(nameLength) + planLength) return {};
		std::string name(data.data(), nameLength);
		data = data.subspan(nameLength);
		if (std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; }) || name == "<unnamed>") return {};
		auto planBytes = data.first(planLength);
		data = data.subspan(planLength);
		auto plan = GraphPlan::ReadEntryBytes([&planBytes](char* target, std::size_t count) {
			if (count > planBytes.size()) return false;
			std::memcpy(target, planBytes.data(), count);
			planBytes = planBytes.subspan(count);
			return true;
		}, planLength);
		if (!plan) return {};
		auto links = InstanceTopology::Trace::ReadPortableBytes(data.size(), *plan,
			[&data](char* target, std::size_t count) {
				if (count > data.size()) return false;
				std::memcpy(target, data.data(), count);
				data = data.subspan(count);
				return true;
			});
		if (!links) return {};
		const auto shape = Shape(*plan);
		return OfflineGraph::Analysis{Status::planned, Candidate{std::move(name), shape,
			{std::move(*links), std::make_shared<const GraphPlan::Entry>(std::move(*plan))}}};
	}

	void SaveCache(const Path& path, const SourceStamp& stamp, const OfflineGraph::Analysis& analysis, const std::atomic_bool& stop)
	{
		if (stop.load(std::memory_order_relaxed) || analysis.status == Status::cancelled) return;
		struct RemoveTemporary
		{
			const Path& target;
			bool ownsFile{};
			~RemoveTemporary()
			{
				if (!ownsFile) return;
				std::error_code cleanupError;
				std::filesystem::remove(target, cleanupError);
			}
		};
		static std::atomic<std::uint64_t> saveSequence{};
		auto temporary = path;
		temporary += std::format(".{}-{}.tmp", GetCurrentProcessId(), saveSequence.fetch_add(1, std::memory_order_relaxed));
		RemoveTemporary cleanup{temporary};
		std::ofstream out(temporary, std::ios::binary | std::ios::noreplace);
		if (!out) {
			std::error_code error;
			std::filesystem::create_directories(path.parent_path(), error);
			if (error) return;
			out.clear();
			out.open(temporary, std::ios::binary | std::ios::noreplace);
			if (!out) return;
		}
		cleanup.ownsFile = true;
		Write(out, format);
		Write(out, stamp);
		Write(out, static_cast<std::uint32_t>(analysis.status));
		if (const auto& candidate = analysis.candidate) {
			const auto& plan = *candidate->payload.plan;
			const auto nameLength = static_cast<std::uint32_t>(candidate->name.size());
			const auto planLength = static_cast<std::uint32_t>(GraphPlan::headerSize + plan.stateMachines.size() * sizeof(std::uint32_t));
			Write(out, nameLength);
			Write(out, planLength);
			out.write(candidate->name.data(), nameLength);
			GraphPlan::WriteEntry(out, plan);
			if (!candidate->payload.links.WritePortable(out, plan)) out.setstate(std::ios::failbit);
		} else {
			Write(out, zero);
			Write(out, zero);
		}
		out.close();
		if (out && !stop.load(std::memory_order_relaxed) &&
			MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
			cleanup.ownsFile = false;
		}
	}

	Path CacheName(const Path& directory, const Path& path, const Path& meshes)
	{
		GraphPlan::Signature key;
		const auto& full = path.native();
		const auto& base = meshes.native();
		const auto hash = [&](std::wstring_view relative) {
			for (const auto ch : relative) key.Add(ch >= L'A' && ch <= L'Z' ? ch + (L'a' - L'A') : ch);
		};
		if (full.size() > base.size() + 1 && !base.empty() && full.starts_with(base) &&
			(full[base.size()] == L'\\' || full[base.size()] == L'/')) {
			const std::wstring_view tail(full.data() + base.size() + 1, full.size() - (base.size() + 1));
			if (tail.find(L'/') == tail.npos && tail.find(L"..") == tail.npos) {
				hash(tail);
				return directory / std::format("{:016x}.off", key.value);
			}
		}
		hash(path.lexically_relative(meshes).native());
		return directory / std::format("{:016x}.off", key.value);
	}
}

namespace OfflineGraph
{
	Summary Prepare(const Path& meshes, const Path& directory, const std::atomic_bool& stop, Publish publish, Progress progress,
		unsigned maxPlans, bool measureIO) noexcept
	{
		Summary summary;
		try {
			if (stop.load(std::memory_order_relaxed)) return {.interrupted = true};
			if (GetModuleHandleW(L"usvfs_x64.dll")) return {.virtualFilesystem = true};
			const auto actors = meshes / L"actors";
			if (!directory.is_absolute() || !actors.is_absolute() || !publish || !Plain(GetFileAttributesW(actors.c_str()), true)) return summary;
			std::vector<SourceFile> files;
			files.reserve(64);
			std::size_t remaining = maxEntries;
			const auto character = actors / L"character";
			const bool foundCharacter = Plain(GetFileAttributesW(character.c_str()), true);
			if (foundCharacter) ListActorBehaviors(character, files, stop, remaining, true);
			if (remaining && !stop.load(std::memory_order_relaxed)) {
				WIN32_FIND_DATAW item{};
				const auto search = FindFirstFileW((actors / L"*").c_str(), &item);
				if (search != INVALID_HANDLE_VALUE) {
					const std::unique_ptr<void, decltype(&FindClose)> close(search, FindClose);
					do {
						if (stop.load(std::memory_order_relaxed)) return {.interrupted = true};
						if (!remaining) break;
						--remaining;
						const std::wstring_view name(item.cFileName);
						if (name == L"." || name == L".." || !Plain(item.dwFileAttributes, true)) continue;
						const bool isCharacter = _wcsicmp(item.cFileName, L"character") == 0;
						if (foundCharacter && isCharacter) continue;
						ListActorBehaviors(actors / name, files, stop, remaining, isCharacter);
					} while (FindNextFileW(search, &item));
				}
			}
			if (stop.load(std::memory_order_relaxed)) return {.interrupted = true};
			summary.catalogLimited = remaining == 0;
			std::ranges::sort(files, Earlier);
			const auto count = static_cast<unsigned>(files.size());
			if (count && progress && !stop.load(std::memory_order_relaxed)) progress(0, count);
			std::vector<std::pair<std::uint64_t, bool>> ntfsVolumes;
			ntfsVolumes.reserve(4);
			std::vector<char> cacheBuffer;
			std::vector<char> sourceBuffer;
			for (const auto& source : files) {
				if (stop.load(std::memory_order_relaxed)) break;
				const auto& path = source.path;
				++summary.checked;
				try {
					HkxTiming::File timing(measureIO ? &summary.sourceIO : nullptr);
					const auto openStart = timing.Now();
					const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
						nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
					timing.Opened(openStart, handle != INVALID_HANDLE_VALUE);
					if (handle != INVALID_HANDLE_VALUE) {
						const std::unique_ptr<void, decltype(&CloseHandle)> close(handle, CloseHandle);
						const auto stamp = Identify(handle);
						if (stamp && stamp->size >= minSource && stamp->size <= maxSource && IsNtfs(handle, stamp->volume, ntfsVolumes)) {
							const auto cache = CacheName(directory, path, meshes);
							auto result = ReadCache(cache, *stamp, cacheBuffer);
							const bool reused = result.has_value();
							if (!result) result = AnalyzeSource(handle, *stamp, summary, stop, timing, sourceBuffer);
							if (result && result->status != Status::cancelled &&
								!stop.load(std::memory_order_relaxed) && (reused || Identify(handle) == stamp)) {
								if (reused) ++summary.reused;
								else {
									if (result->candidate) ++summary.built;
									try {
										SaveCache(cache, *stamp, *result, stop);
									} catch (const std::exception&) {
										// A valid candidate remains usable even if persistence fails.
									}
								}
								if (stop.load(std::memory_order_relaxed)) break;
								if (result->status == Status::belowLimit) ++summary.belowLimit;
								if (result->status == Status::unsupported) ++summary.unsupported;
								if (result->candidate) {
									if (summary.admitted < maxPlans && publish(std::move(*result->candidate))) ++summary.admitted;
									else ++summary.notAdmitted;
								}
							}
						}
					}
				} catch (const std::exception&) {
					// The asset and the regular live path remain available.
				}
				if (progress && !stop.load(std::memory_order_relaxed)) progress(summary.checked, count);
			}
			summary.interrupted = stop.load(std::memory_order_relaxed);
		} catch (const std::exception&) {
			summary.interrupted = true;
		}
		return summary;
	}
}

