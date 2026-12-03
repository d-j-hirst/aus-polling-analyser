#include "LiveResultsInput.h"

#include "json.h"
#include "Date.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace LiveResultsInput {

std::filesystem::path cachedSupportFile(std::string source, std::string const& suffix) {
    for (char& character : source)
        if (character == '/' || character == '.' || character == ':') character = '$';
    return pathFromUtf8("downloads/" + source + suffix);
}

std::optional<PreferenceCountCutoff> snapshotPreferenceCutoff(
	std::optional<CurrentFile> const& selected, std::string const& electionRegion)
{
	if (!selected) return std::nullopt;
	if (selected->preferenceEvidenceThrough)
		return PreferenceCountCutoff{*selected->preferenceEvidenceThrough, electionRegion};
	// A replay is dated by the commission's count. At 11:55 am
	// in Adelaide, for example, a sample published at 12:10 pm Sydney time
	// that day is already known. Use the election's clock for an unzoned feed.
	if (selected->sourceObservationTime) {
		return PreferenceCountCutoff{*selected->sourceObservationTime, electionRegion};
	}
	if (!selected->timestamp) return std::nullopt;

	// Manual archive sequences use the capture filename as their cutoff.
	// These filenames follow the eastern clock except for the WA archive,
	// whose capture names are already expressed in Perth time.
	std::string code = *selected->timestamp;
	if (code.size() == 12) code.insert(0, "20");
	if (code.size() != 14) throw std::runtime_error("Invalid replay capture timestamp.");
	auto time = code.substr(0, 4) + "-" + code.substr(4, 2) + "-" + code.substr(6, 2) +
		"T" + code.substr(8, 2) + ":" + code.substr(10, 2) + ":" + code.substr(12, 2);
	return PreferenceCountCutoff{time, electionRegion == "wa" ? "wa" : "fed"};
}

std::string waObservationTime(CurrentFile const& file)
{
	if (file.timestamp) {
		auto code = file.timestamp->size() == 12 ? "20" + *file.timestamp : *file.timestamp;
		if (code.size() != 14 || !Timestamp::parseCompactLocal(code))
			throw std::runtime_error("Invalid WA capture timestamp.");
		return code.substr(0,4) + "-" + code.substr(4,2) + "-" + code.substr(6,2) + "T" +
			code.substr(8,2) + ":" + code.substr(10,2) + ":" + code.substr(12,2);
	}
	// Read this before making a working copy: its new write time is unrelated
	// to when the operator actually received the official export.
	// MSVC's file clock converts through UTC; libstdc++ exposes to_sys instead.
#ifdef _WIN32
	auto instant = std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(file.path));
#else
	auto instant = std::chrono::file_clock::to_sys(std::filesystem::last_write_time(file.path));
#endif
	auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(instant.time_since_epoch()).count();
	return Timestamp::fromUnixMilliseconds(milliseconds + 8LL * 60 * 60 * 1000).formatIsoUtc().substr(0,19);
}

std::optional<PreloadFiles> localPreloadFiles(std::string_view source)
{
	if (!source.starts_with("local:")) return std::nullopt;
	auto results = pathFromUtf8(source.substr(6));
	auto companion = results.stem();
	companion += "@polling_places.xml";
	return PreloadFiles{results, results.parent_path() / companion};
}

bool isSnapshotResultsXml(std::string_view memberName, std::string_view regionCode)
{
	// Match member names without extracting their paths. Case normalization
	// accommodates the spelling used by different archive collectors.
	std::string name(memberName);
	std::transform(name.begin(), name.end(), name.begin(),
		[](unsigned char c) { return char(std::tolower(c)); });
	if (name.size() < 4 || name.substr(name.size() - 4) != ".xml") return false;
	if (regionCode == "fed") return name.find("aec-mediafeed-results-detailed") != std::string::npos;
	if (regionCode == "vic") return name.find("mediafilelitepplh_") != std::string::npos ||
		name.find("mediafilelitepplhv2_") != std::string::npos;
	// ECQ bundles the state election and any concurrent local elections in one
	// publicResults.xml. Election identity is checked after reading that document.
	if (regionCode == "qld") {
		auto const separator = name.find_last_of("/\\");
		return name.substr(separator == std::string::npos ? 0 : separator + 1) == "publicresults.xml";
	}
	return false;
}

namespace {

constexpr std::string_view HomeTag = "<HOME>";

bool filenameContains(
	std::filesystem::path const& path,
	std::string const& marker)
{
	auto const nativeMarker = std::filesystem::path(marker).native();
	auto const nativeFilename = path.filename().native();
	return nativeFilename.find(nativeMarker) !=
		decltype(nativeFilename)::npos;
}

bool filenameEquals(
	std::filesystem::path const& path,
	std::string const& expected)
{
	return path.filename().native() ==
		std::filesystem::path(expected).native();
}

std::optional<std::string> fixedWidthNativeDigits(
	std::filesystem::path::string_type const& text,
	size_t offset,
	size_t length)
{
	if (offset > text.size() || text.size() - offset < length) {
		return std::nullopt;
	}
	std::string value;
	value.reserve(length);
	for (size_t index = offset; index < offset + length; ++index) {
		auto const character = text[index];
		if (character < std::filesystem::path::value_type('0') ||
			character > std::filesystem::path::value_type('9')) {
			return std::nullopt;
		}
		value.push_back(char(character));
	}
	return value;
}

std::optional<std::string> stateFeedTimestamp(
	std::filesystem::path const& path,
	std::string const& regionCode)
{
	if (regionCode == "wa") {
		if (!filenameContains(path, "waec-la-verbose-")) return std::nullopt;
		return fixedWidthNativeDigits(path.filename().native(), 16, 14);
	}
	if (regionCode == "qld") {
		if (!filenameContains(path, "_publicResults")) return std::nullopt;
		return fixedWidthNativeDigits(path.filename().native(), 0, 14);
	}
	if (regionCode == "vic") {
		auto name = pathToUtf8(path.filename());
		std::transform(name.begin(), name.end(), name.begin(),
			[](unsigned char c) { return char(std::tolower(c)); });
		// VEC distributes separate example elections alongside the genuine
		// feed. A mixed download directory must not select a TestState file.
		if (name.starts_with("teststate")) return std::nullopt;
		auto const marker = std::filesystem::path(name.find("mediafilelitepplhv2_") != std::string::npos ?
			"mediafilelitepplhv2_" : "mediafilelitepplh_").native();
		auto const filename = pathFromUtf8(name).native();
		auto const markerOffset = filename.find(marker);
		if (markerOffset == decltype(filename)::npos) return std::nullopt;
		auto const date = fixedWidthNativeDigits(
			filename, markerOffset + marker.size(), 8);
		auto const time = fixedWidthNativeDigits(
			filename, markerOffset + marker.size() + 9, 6);
		if (!date || !time ||
			filename[markerOffset + marker.size() + 8] !=
				std::filesystem::path::value_type('_')) {
			return std::nullopt;
		}
		return *date + *time;
	}
	if (regionCode == "nsw") {
		auto const marker = std::filesystem::path("-SG").native();
		if (!filenameContains(path, "-SG")) return std::nullopt;
		auto const filename = path.filename().native();
		auto const markerOffset = filename.find(marker);
		auto const time = fixedWidthNativeDigits(filename, 0, markerOffset);
		auto const date = fixedWidthNativeDigits(
			filename, markerOffset + marker.size(), 8);
		if (!date || !time || time->empty()) return std::nullopt;
		return *date + *time;
	}
	return std::nullopt;
}

bool isCurrentResultsCandidate(
	std::filesystem::path const& path,
	std::string const& regionCode,
	std::string const& termCode)
{
	std::error_code error;
	if (!std::filesystem::is_regular_file(path, error)) return false;
	if (regionCode == "sa") {
		return filenameEquals(path,
			"el" + termCode.substr(0, 4) + "_ha_detail.xml");
	}
	if (regionCode == "wa") {
		return filenameContains(path, "LA VERBOSE RESULTS") || stateFeedTimestamp(path, regionCode).has_value();
	}
	return stateFeedTimestamp(path, regionCode).has_value();
}

std::optional<std::string> saReplayTimestamp(
	std::filesystem::path const& path,
	std::string const& termCode)
{
	if (termCode.size() < 4) return std::nullopt;
	std::string const filename = pathToUtf8(path.filename());
	std::string const prefix = "el" + termCode.substr(0, 4);
	constexpr std::size_t TimestampLength = 12;
	if (filename.size() != prefix.size() + TimestampLength + 4 ||
		filename.compare(0, prefix.size(), prefix) != 0 ||
		filename.substr(filename.size() - 4) != ".xml") {
		return std::nullopt;
	}
	std::string const timestamp = filename.substr(prefix.size(), TimestampLength);
	if (!std::all_of(timestamp.begin(), timestamp.end(),
		[](unsigned char character) { return std::isdigit(character); })) {
		return std::nullopt;
	}
	return timestamp;
}

bool filesMatch(
	std::filesystem::path const& first,
	std::filesystem::path const& second)
{
	std::error_code error;
	auto const firstSize = std::filesystem::file_size(first, error);
	if (error) return false;
	auto const secondSize = std::filesystem::file_size(second, error);
	if (error || firstSize != secondSize) return false;

	std::ifstream firstFile(first, std::ios::binary);
	std::ifstream secondFile(second, std::ios::binary);
	if (!firstFile || !secondFile) return false;
	std::array<char, 64 * 1024> firstBuffer;
	std::array<char, 64 * 1024> secondBuffer;
	do {
		firstFile.read(firstBuffer.data(), firstBuffer.size());
		secondFile.read(secondBuffer.data(), secondBuffer.size());
		auto const firstRead = firstFile.gcount();
		auto const secondRead = secondFile.gcount();
		if (firstRead != secondRead || !std::equal(
			firstBuffer.begin(), firstBuffer.begin() + firstRead,
			secondBuffer.begin())) {
			return false;
		}
	} while (firstFile);
	return firstFile.eof() && secondFile.eof();
}

void writeReplayState(
	std::filesystem::path const& statePath,
	CurrentFile const& selected)
{
	nlohmann::json const state = {
		{"timestamp", selected.timestamp.value_or("")},
		{"source_filename", pathToUtf8(selected.path.filename())}
	};
	auto temporaryPath = statePath;
	temporaryPath += ".tmp";
	{
		std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
		if (!output || !(output << state.dump(2) << '\n')) {
			std::error_code removeError;
			std::filesystem::remove(temporaryPath, removeError);
			throw std::runtime_error(
				"Could not update live replay state: " + pathToUtf8(statePath));
		}
	}
	std::error_code error;
	std::filesystem::copy_file(
		temporaryPath, statePath,
		std::filesystem::copy_options::overwrite_existing, error);
	std::filesystem::remove(temporaryPath);
	if (error) {
		throw std::runtime_error(
			"Could not update live replay state: " + pathToUtf8(statePath));
	}
}

std::filesystem::path absolutePath(std::filesystem::path path)
{
	std::error_code error;
	auto absolute = std::filesystem::absolute(path, error);
	return error ? path.lexically_normal() : absolute.lexically_normal();
}

std::filesystem::path homeDirectory()
{
#ifdef _WIN32
	auto environmentValue = [](wchar_t const* name) {
		wchar_t* value = nullptr;
		size_t length = 0;
		std::wstring result;
		if (_wdupenv_s(&value, &length, name) == 0 && value) {
			result.assign(value);
		}
		std::free(value);
		return result;
	};
	if (auto profile = environmentValue(L"USERPROFILE"); !profile.empty()) {
		return std::filesystem::path(std::move(profile));
	}
	auto drive = environmentValue(L"HOMEDRIVE");
	auto homePath = environmentValue(L"HOMEPATH");
	if (!drive.empty() && !homePath.empty()) {
		return std::filesystem::path(drive + homePath);
	}
#else
	if (auto const* home = std::getenv("HOME")) {
		return std::filesystem::path(home);
	}
#endif
	return std::filesystem::current_path();
}

bool isWithinHome(std::filesystem::path const& relative)
{
	if (relative.empty() || relative.is_absolute()) return false;
	return *relative.begin() != "..";
}

std::string genericPathToUtf8(std::filesystem::path const& path)
{
	auto const utf8Path = path.generic_u8string();
	return std::string(
		reinterpret_cast<char const*>(utf8Path.data()), utf8Path.size());
}

}

std::filesystem::path pathFromUtf8(std::string_view path)
{
	std::u8string utf8Path;
	utf8Path.reserve(path.size());
	for (unsigned char character : path) {
		utf8Path.push_back(static_cast<char8_t>(character));
	}
	return pathFromUtf8(utf8Path);
}

std::filesystem::path pathFromUtf8(std::u8string_view path)
{
	return std::filesystem::path(path);
}

std::string pathToUtf8(std::filesystem::path const& path)
{
	auto const utf8Path = path.u8string();
	return std::string(
		reinterpret_cast<char const*>(utf8Path.data()), utf8Path.size());
}

std::string defaultDirectory()
{
	return std::string(HomeTag) + "/Downloads";
}

std::filesystem::path resolveDirectory(std::string_view setting)
{
	std::string fallback;
	if (setting.empty()) {
		fallback = defaultDirectory();
		setting = fallback;
	}
	if (setting == HomeTag) return absolutePath(homeDirectory());
	if (setting.starts_with(HomeTag) && setting.size() > HomeTag.size() &&
		(setting[HomeTag.size()] == '/' || setting[HomeTag.size()] == '\\')) {
		return absolutePath(homeDirectory() /
			pathFromUtf8(setting.substr(HomeTag.size() + 1)));
	}
	return pathFromUtf8(setting).lexically_normal();
}

std::string portableDirectory(std::string_view setting)
{
	if (setting.empty()) return defaultDirectory();
	if (setting == HomeTag ||
		(setting.starts_with(HomeTag) && setting.size() > HomeTag.size() &&
			(setting[HomeTag.size()] == '/' ||
				setting[HomeTag.size()] == '\\'))) {
		return std::string(setting);
	}

	auto const path = pathFromUtf8(setting);
	if (!path.is_absolute()) return std::string(setting);
	auto const relative = path.lexically_normal().lexically_relative(
		absolutePath(homeDirectory()));
	if (!isWithinHome(relative)) return std::string(setting);
	if (relative == ".") return std::string(HomeTag);
	return std::string(HomeTag) + "/" + genericPathToUtf8(relative);
}

bool supportsDirectoryFeed(std::string const& regionCode)
{
	return regionCode == "vic" || regionCode == "nsw" ||
		regionCode == "qld" || regionCode == "wa" || regionCode == "sa";
}

std::optional<CurrentFile> findCurrentFile(
	std::filesystem::path const& directory,
	std::string const& regionCode,
	std::string const& termCode)
{
	if (!supportsDirectoryFeed(regionCode)) return std::nullopt;

	std::error_code error;
	std::filesystem::directory_iterator entry(directory, error);
	std::filesystem::directory_iterator const end;
	std::optional<CurrentFile> selected;
	while (!error && entry != end) {
		if (isCurrentResultsCandidate(entry->path(), regionCode, termCode)) {
			auto timestamp = stateFeedTimestamp(entry->path(), regionCode);
			if (!selected ||
				(timestamp && (!selected->timestamp ||
					*timestamp > *selected->timestamp))) {
				selected = CurrentFile{ entry->path(), std::move(timestamp) };
			}
		}
		entry.increment(error);
	}
	return selected;
}

SaReplaySequence loadSaReplaySequence(
	std::filesystem::path const& directory,
	std::string const& termCode,
	std::filesystem::path const& statePath)
{
	if (termCode.size() < 5 || termCode.substr(4) != "sa") {
		throw std::runtime_error(
			"Automatic snapshot replay currently supports SA elections only.");
	}
	SaReplaySequence sequence;
	sequence.targetPath = directory /
		("el" + termCode.substr(0, 4) + "_ha_detail.xml");
	sequence.statePath = statePath;
	if (!std::filesystem::is_regular_file(sequence.targetPath)) {
		throw std::runtime_error(
			"The installed SA results file was not found: " +
			pathToUtf8(sequence.targetPath));
	}

	std::error_code directoryError;
	for (std::filesystem::directory_iterator entry(directory, directoryError), end;
		!directoryError && entry != end; entry.increment(directoryError)) {
		auto timestamp = saReplayTimestamp(entry->path(), termCode);
		if (timestamp && std::filesystem::is_regular_file(entry->path())) {
			sequence.snapshots.push_back(
				CurrentFile{entry->path(), std::move(timestamp)});
		}
	}
	if (directoryError) {
		throw std::runtime_error(
			"Could not scan the current-results directory: " + pathToUtf8(directory));
	}
	std::sort(sequence.snapshots.begin(), sequence.snapshots.end(),
		[](CurrentFile const& first, CurrentFile const& second) {
			return first.timestamp < second.timestamp;
		});
	if (sequence.snapshots.empty()) {
		throw std::runtime_error(
			"No archived SA snapshots were found in " + pathToUtf8(directory));
	}

	std::ifstream stateInput(statePath, std::ios::binary);
	if (!stateInput) {
		throw std::runtime_error(
			"No replay selection exists. Select the initial snapshot with "
			"Replay-Sa2026LiveSnapshot.ps1 first.");
	}
	nlohmann::json state;
	try {
		stateInput >> state;
	}
	catch (nlohmann::json::exception const&) {
		throw std::runtime_error(
			"The live replay state is malformed: " + pathToUtf8(statePath));
	}
	std::string const selectedFilename =
		state.value("source_filename", std::string());
	auto const selected = std::find_if(
		sequence.snapshots.begin(), sequence.snapshots.end(),
		[&](CurrentFile const& snapshot) {
			return pathToUtf8(snapshot.path.filename()) == selectedFilename;
		});
	if (selected == sequence.snapshots.end()) {
		throw std::runtime_error(
			"The replay state does not identify an available archived snapshot. "
			"Select the initial snapshot manually again.");
	}
	if (!filesMatch(sequence.targetPath, selected->path)) {
		throw std::runtime_error(
			"The installed SA results file does not match the remembered replay "
			"snapshot. Select the initial snapshot manually again.");
	}
	sequence.currentIndex = std::size_t(
		std::distance(sequence.snapshots.begin(), selected));
	return sequence;
}

CurrentFile advanceSaReplaySequence(SaReplaySequence& sequence)
{
	if (!sequence.remaining()) {
		throw std::runtime_error("The selected snapshot is already the latest available.");
	}
	CurrentFile const& next = sequence.snapshots[sequence.currentIndex + 1];
	std::error_code copyError;
	std::filesystem::copy_file(
		next.path, sequence.targetPath,
		std::filesystem::copy_options::overwrite_existing, copyError);
	if (copyError) {
		throw std::runtime_error(
			"Could not install the next SA snapshot: " + pathToUtf8(next.path));
	}
	writeReplayState(sequence.statePath, next);
	++sequence.currentIndex;
	return next;
}

}
