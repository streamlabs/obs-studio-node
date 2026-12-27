#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include "nodeobs_configManager.hpp"
#include "nodeobs_service.h"
#include "obs-setup.hpp"
#include "osn-error.hpp"
#include "osn-file-output.hpp"
#include "osn-recording.hpp"
#include "shared.hpp"
#include <util/platform.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <vector>

#ifdef WIN32
#include <windows.h>
#include <winioctl.h>
#endif

// FindBestFilename resolves a recording path against both the filesystem and the paths already
// claimed by other live outputs. The second half is what stops dual output pointing two muxers at
// one file: the first output has not created its file yet when the second one starts, so a
// disk-only check sees nothing and hands out the same name.

namespace {
using namespace std::chrono_literals;

class FilenameOutputs {
public:
	explicit FilenameOutputs(const char *type = "mp4_output")
	{
		REQUIRE(obs_startup("en-US", nullptr, nullptr));
		obs_output_info writer{};
		writer.id = type;
		writer.flags = OBS_OUTPUT_ENCODED;
		writer.get_name = [](void *) { return "Filename reservation test"; };
		writer.create = [](obs_data_t *, obs_output_t *output) -> void * {
			signal_handler_add(obs_output_get_signal_handler(output),
					   "void resolve_split_file(string proposed_file, bool allow_overwrite, out string resolved_file)");
			return output;
		};
		writer.destroy = [](void *) {};
		writer.start = [](void *data) { return obs_output_begin_data_capture(static_cast<obs_output_t *>(data), 0); };
		writer.stop = [](void *data, uint64_t) {
			auto *output = static_cast<obs_output_t *>(data);
			obs_output_end_data_capture(output);
			obs_output_signal_write(output, "wrote");
		};
		writer.encoded_packet = [](void *, encoder_packet *) {};
		obs_register_output(&writer);
		first = obs_output_create(writer.id, "first", nullptr, nullptr);
		second = obs_output_create(writer.id, "second", nullptr, nullptr);
		REQUIRE(first);
		REQUIRE(second);
	}

	~FilenameOutputs()
	{
		osn::IFileOutput::ReleaseFilenames(first);
		osn::IFileOutput::ReleaseFilenames(second);
		obs_output_release(first);
		obs_output_release(second);
		obs_wait_for_destroy_queue();
		obs_shutdown();
	}

	obs_output_t *first;
	obs_output_t *second;
};

// libobs clears active only after every deactivate handler returns.
class PauseDeactivation {
public:
	explicit PauseDeactivation(obs_output_t *output) : handler(obs_output_get_signal_handler(output))
	{
		signal_handler_connect(handler, "deactivate", Pause, this);
	}

	~PauseDeactivation()
	{
		resume.set_value();
		signal_handler_disconnect(handler, "deactivate", Pause, this);
	}

	std::promise<void> reached;

private:
	static void Pause(void *data, calldata_t *)
	{
		auto &gate = *static_cast<PauseDeactivation *>(data);
		gate.reached.set_value();
		gate.resume.get_future().wait_for(5s);
	}

	signal_handler_t *handler;
	std::promise<void> resume;
};

std::string resolve(const std::string &path, obs_output_t *owner, bool noSpace = false, bool allowOverwrite = false)
{
	std::string resolved = path;
	REQUIRE(osn::IFileOutput::FindBestFilename(resolved, noSpace, owner, allowOverwrite));
	return resolved;
}

std::string reserveSplit(obs_output_t *owner, const std::string &path)
{
	calldata_t data{};
	calldata_set_string(&data, "proposed_file", path.c_str());
	signal_handler_signal(obs_output_get_signal_handler(owner), "resolve_split_file", &data);
	const char *resolved = calldata_string(&data, "resolved_file");
	std::string result = resolved ? resolved : "";
	calldata_free(&data);
	REQUIRE_FALSE(result.empty());
	return result;
}
}

TEST_CASE("Recording restart waits for native deactivation after stop and wrote", "[file-output][recording-restart]")
{
	FilenameOutputs outputs("ffmpeg_muxer");
	osn::Recording recording;
	recording.SetOutput(outputs.first);
	recording.StartOutput();
	REQUIRE(obs_output_active(outputs.first));

	std::future<const char *> restart;
	{
		PauseDeactivation gate(outputs.first);
		obs_output_stop(outputs.first);
		REQUIRE(gate.reached.get_future().wait_for(2s) == std::future_status::ready);
		for (const char *name : {"start", "stopping", "stop", "wrote"}) {
			auto signal = recording.PopReceivedSignal();
			REQUIRE(signal.has_value());
			CHECK(signal->signal == name);
		}
		REQUIRE(obs_output_active(outputs.first));
		restart = std::async(std::launch::async, [&] { return recording.PrepareOutput("ffmpeg_muxer"); });
		CHECK(restart.wait_for(50ms) == std::future_status::timeout);
	}

	REQUIRE(restart.get() == nullptr);
	REQUIRE(recording.GetOutput() == outputs.first);
	REQUIRE_FALSE(obs_output_active(outputs.first));
	const std::string path = "C:/osn-test/restarted.mp4";
	REQUIRE(resolve(path, outputs.first) == path);
	recording.StartOutput();
	REQUIRE(obs_output_active(outputs.first));
	const char *duplicate = recording.PrepareOutput("ffmpeg_muxer");
	REQUIRE(duplicate != nullptr);
	CHECK(std::string(duplicate) == "Recording is already active.");
	CHECK(resolve(path, outputs.second, true, true) == "C:/osn-test/restarted_2.mp4");
	obs_output_stop(outputs.first);
}

TEST_CASE("Recording restart times out without replacing a writer still shutting down", "[file-output][recording-restart]")
{
	FilenameOutputs outputs("ffmpeg_muxer");
	osn::Recording recording;
	recording.SetOutput(outputs.first);
	recording.StartOutput();
	REQUIRE(obs_output_active(outputs.first));
	PauseDeactivation gate(outputs.first);
	obs_output_stop(outputs.first);
	REQUIRE(gate.reached.get_future().wait_for(2s) == std::future_status::ready);
	const char *error = recording.PrepareOutput("ffmpeg_output");
	REQUIRE(error != nullptr);
	CHECK_THAT(error, Catch::Matchers::ContainsSubstring("still stopping"));
	CHECK(recording.GetOutput() == outputs.first);
	CHECK(obs_output_active(outputs.first));
}

TEST_CASE_METHOD(FilenameOutputs, "FindBestFilename avoids a path claimed by another live output", "[file-output]")
{
	const std::string wanted = "C:/osn-test/2026-08-08 14-30-12.mp4";

	SECTION("second output is bumped, first keeps the name")
	{
		REQUIRE(resolve(wanted, first) == wanted);
		REQUIRE(resolve(wanted, second) == "C:/osn-test/2026-08-08 14-30-12 (2).mp4");
	}

	SECTION("noSpace uses the underscore form")
	{
		REQUIRE(resolve(wanted, first, true) == wanted);
		REQUIRE(resolve(wanted, second, true) == "C:/osn-test/2026-08-08 14-30-12_2.mp4");
	}

	SECTION("overwrite does not license two live outputs onto one file")
	{
		REQUIRE(resolve(wanted, first, false, true) == wanted);
		REQUIRE(resolve(wanted, second, false, true) == "C:/osn-test/2026-08-08 14-30-12 (2).mp4");
	}

#ifdef WIN32
	// Windows only: separator and case are not part of path identity there. On POSIX a backslash
	// is an ordinary filename character, so these really are different paths.
	SECTION("separator and case differences do not evade the check")
	{
		REQUIRE(resolve(wanted, first) == wanted);
		REQUIRE(resolve("C:\\OSN-Test\\2026-08-08 14-30-12.mp4", second) == "C:\\OSN-Test\\2026-08-08 14-30-12 (2).mp4");
	}
#else
	SECTION("paths differing only by separator are distinct files")
	{
		REQUIRE(resolve(wanted, first) == wanted);
		const std::string backslashed = "C:\\osn-test\\2026-08-08 14-30-12.mp4";
		REQUIRE(resolve(backslashed, second) == backslashed);
	}
#endif

	SECTION("a split is reserved before the writer creates the next file")
	{
		const std::string split = "C:/osn-test/next.mp4";
		REQUIRE(resolve(wanted, first) == wanted);
		REQUIRE(reserveSplit(first, split) == split);
		CHECK(resolve(split, second, true, true) == "C:/osn-test/next_2.mp4");
		osn::IFileOutput::ReleaseFilenames(second);
		CHECK(resolve(wanted, second, false, true) == "C:/osn-test/2026-08-08 14-30-12 (2).mp4");
		osn::IFileOutput::ReleaseFilenames(second);
		obs_output_signal_stop(first, OBS_OUTPUT_SUCCESS);
		CHECK(resolve(split, second, true, true) == split);
	}

	SECTION("the name is reusable once the first output stops")
	{
		REQUIRE(resolve(wanted, first) == wanted);
		obs_output_signal_stop(first, OBS_OUTPUT_SUCCESS);
		REQUIRE(resolve(wanted, second) == wanted);
	}

	SECTION("a second start on the same writer keeps its original reservation")
	{
		REQUIRE(resolve(wanted, first) == wanted);
		std::string another = "C:/osn-test/another.mp4";
		CHECK_FALSE(osn::IFileOutput::FindBestFilename(another, false, first, true));
		CHECK(resolve(wanted, second, false, true) == "C:/osn-test/2026-08-08 14-30-12 (2).mp4");
	}

	// osn_generate_formatted_filename() appends the extension and then truncates to 255 bytes, so a
	// long enough prefix/suffix leaves no extension at all. The claim must still hold.
	SECTION("an extensionless name is still made unique")
	{
		const std::string noExt = "C:/osn-test/2026-08-08 14-30-12";
		REQUIRE(resolve(noExt, first) == noExt);
		REQUIRE(resolve(noExt, second) == noExt + " (2)");
	}

	// A dot in a directory name is not an extension; the counter belongs on the filename.
	SECTION("a dot in a directory is not treated as the extension")
	{
		const std::string dottedDir = "C:/osn.test/recording";
		REQUIRE(resolve(dottedDir, first) == dottedDir);
		REQUIRE(resolve(dottedDir, second) == "C:/osn.test/recording (2)");
	}
}

// prefix/suffix are how a caller keeps two canvases apart on disk. The rename in FindBestFilename
// is only the backstop for when it did not.
TEST_CASE("DecoratedFileFormat wraps the configured pattern", "[file-output]")
{
	osn::Recording recording;
	recording.fileFormat = "%CCYY-%MM-%DD %hh-%mm-%ss";

	SECTION("untouched when neither is set")
	{
		REQUIRE(recording.DecoratedFileFormat() == "%CCYY-%MM-%DD %hh-%mm-%ss");
	}

	SECTION("suffix is appended after a space")
	{
		recording.suffix = "Vertical";
		REQUIRE(recording.DecoratedFileFormat() == "%CCYY-%MM-%DD %hh-%mm-%ss Vertical");
	}

	SECTION("prefix is prepended before a space")
	{
		recording.prefix = "Stream";
		REQUIRE(recording.DecoratedFileFormat() == "Stream %CCYY-%MM-%DD %hh-%mm-%ss");
	}

	SECTION("caller-supplied spacing is not doubled")
	{
		recording.prefix = "Stream ";
		recording.suffix = " Vertical";
		REQUIRE(recording.DecoratedFileFormat() == "Stream %CCYY-%MM-%DD %hh-%mm-%ss Vertical");
	}

	SECTION("reserved path characters are stripped from prefix and suffix")
	{
		recording.suffix = "a/b\\c:d";
		REQUIRE(recording.DecoratedFileFormat() == "%CCYY-%MM-%DD %hh-%mm-%ss a_b_c_d");
	}

	SECTION("fileFormat itself is left exactly as configured")
	{
		recording.fileFormat = "%CCYY-%MM-%DD/%hh-%mm-%ss";
		recording.suffix = "Vertical";
		REQUIRE(recording.DecoratedFileFormat() == "%CCYY-%MM-%DD/%hh-%mm-%ss Vertical");
	}
}

TEST_CASE_METHOD(FilenameOutputs, "FindBestFilename keeps its existing on-disk behaviour", "[file-output]")
{
	const std::string dir = std::string(OSN_TEST_WD) + "/osn-file-output-test";
	os_mkdirs(dir.c_str());
	const std::string wanted = dir + "/existing.mp4";

	{
		std::ofstream f(wanted, std::ios::binary);
		f << "x";
	}
	REQUIRE(os_file_exists(wanted.c_str()));

	SECTION("an existing file is stepped over")
	{
		REQUIRE(resolve(wanted, first) == dir + "/existing (2).mp4");
	}

	SECTION("overwrite still reuses an existing file with no live claim")
	{
		REQUIRE(resolve(wanted, first, false, true) == wanted);
	}

	os_unlink(wanted.c_str());
}

namespace {
using Catch::Matchers::ContainsSubstring;

std::string utf8(const std::filesystem::path &path)
{
	const std::u8string u8 = path.u8string();
	return std::string(u8.begin(), u8.end());
}

// A fresh directory under the system temp folder, so CheckOutputDirectory sees a path nothing else
// has touched. Cleanup removes links themselves and never recurses through them.
class ScopedTempDir {
public:
	ScopedTempDir()
	{
		const auto base = std::filesystem::temp_directory_path();
		for (int i = 0;; i++) {
			path = base / ("osn-check-dir-" + std::to_string(os_gettime_ns()) + "-" + std::to_string(i));
			if (std::filesystem::create_directory(path))
				break;
		}
	}
	~ScopedTempDir()
	{
		std::error_code ec;
		for (const auto &link : links)
			std::filesystem::remove(link, ec);
		std::filesystem::remove_all(path, ec);
	}

	std::filesystem::path path;
	std::vector<std::filesystem::path> links;
};

class RecordingWithoutPlugins {
public:
	RecordingWithoutPlugins()
	{
		REQUIRE(obs_startup("en-US", nullptr, nullptr));
#ifdef __APPLE__
		platform.init();
		g_util_osx = &platform;
#endif
		const auto oldFile = configs.getRecord();
		previousDirectory = oldFile.substr(0, oldFile.find_last_of("/\\"));
		configs.reloadConfig();
		configs.setAppdataPath(utf8(directory.path));
	}

	~RecordingWithoutPlugins()
	{
		OBS_service::setRecordingOutput(nullptr);
		obs_wait_for_destroy_queue();
		obs_shutdown();
		configs.reloadConfig();
		configs.setAppdataPath(previousDirectory);
#ifdef __APPLE__
		g_util_osx = previousPlatform;
#endif
	}

private:
	ScopedTempDir directory;
	ConfigManager &configs = ConfigManager::getInstance();
	std::string previousDirectory;
#ifdef __APPLE__
	UtilInt platform;
	UtilInt *previousPlatform = g_util_osx;
#endif
};

TEST_CASE("Legacy recording reports an empty folder before reserving a filename", "[file-output]")
{
	RecordingWithoutPlugins setup;
	auto *config = ConfigManager::getInstance().getBasic();
	for (bool simple : {true, false}) {
		const char *section = simple ? "SimpleOutput" : "AdvOut";
		config_set_string(config, section, simple ? "FilePath" : "RecFilePath", "");
		config_set_string(config, section, "RecFormat", "hybrid_mp4");
		const char *error = OBS_service::updateFfmpegOutput(simple, nullptr);
		REQUIRE(error);
		CHECK_THAT(std::string(error), ContainsSubstring("recording folder"));
	}
}

TEST_CASE("A missing Hybrid writer sends one recording error and preserves the saved format", "[file-output][hybrid]")
{
	RecordingWithoutPlugins setup;
	auto *config = ConfigManager::getInstance().getBasic();
	REQUIRE(config);
	for (const char *mode : {"Simple", "Advanced"}) {
		const char *section = strcmp(mode, "Simple") == 0 ? "SimpleOutput" : "AdvOut";
		config_set_string(config, "Output", "Mode", mode);
		for (const char *format : {"hybrid_mp4", "hybrid_mov"}) {
			CAPTURE(mode, format);
			config_set_string(config, section, "RecFormat", format);
			std::vector<ipc::value> response;
			OBS_service::OBS_service_startRecording(nullptr, 0, {}, response);
			REQUIRE_FALSE(response.empty());
			CHECK(static_cast<ErrorCode>(response[0].value_union.ui64) == ErrorCode::Error);
			CHECK(std::string(config_get_string(config, section, "RecFormat")) == format);

			response.clear();
			OBS_service::Query(nullptr, 0, {}, response);
			REQUIRE(response.size() == 6);
			CHECK(response[1].value_str == "recording");
			CHECK(response[2].value_str == "stop");
			CHECK(response[3].value_union.i32 == OBS_OUTPUT_ERROR);
			CHECK_THAT(response[4].value_str, ContainsSubstring("Hybrid"));
			response.clear();
			OBS_service::Query(nullptr, 0, {}, response);
			REQUIRE(response.size() == 1);
		}
	}
}

TEST_CASE("An unavailable replacement writer leaves the previous recording output usable", "[file-output][hybrid]")
{
	osn::tests::ObsSetup setup;
	auto *previous = OBS_service::getRecordingOutput();
	REQUIRE_FALSE(obs_obj_invalid(previous));
	CHECK_FALSE(OBS_service::createRecordingOutput("osn-test-unknown-recording-writer"));
	REQUIRE(OBS_service::getRecordingOutput() == previous);
	CHECK_FALSE(obs_obj_invalid(previous));
}

#ifdef WIN32
// Same layout as REPARSE_DATA_BUFFER's MountPointReparseBuffer, which lives in the DDK headers.
struct MountPointReparseBuffer {
	DWORD tag;
	WORD dataLength;
	WORD reserved;
	WORD substituteOffset;
	WORD substituteLength;
	WORD printOffset;
	WORD printLength;
	wchar_t path[1];
};

// Junctions need no privilege, unlike symbolic links, so this runs on any CI machine.
bool createJunction(const std::filesystem::path &link, const std::filesystem::path &target)
{
	alignas(MountPointReparseBuffer) BYTE buffer[MAXIMUM_REPARSE_DATA_BUFFER_SIZE]{};
	auto *data = reinterpret_cast<MountPointReparseBuffer *>(buffer);
	const std::wstring substitute = L"\\??\\" + target.native();
	const auto substituteBytes = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
	const auto targetBytes = static_cast<WORD>(target.native().size() * sizeof(wchar_t));
	const DWORD headerSize = FIELD_OFFSET(MountPointReparseBuffer, substituteOffset);
	data->tag = IO_REPARSE_TAG_MOUNT_POINT;
	data->substituteLength = substituteBytes;
	data->printOffset = substituteBytes + sizeof(wchar_t);
	data->printLength = targetBytes;
	memcpy(data->path, substitute.c_str(), substituteBytes + sizeof(wchar_t));
	memcpy(reinterpret_cast<BYTE *>(data->path) + data->printOffset, target.c_str(), targetBytes + sizeof(wchar_t));
	data->dataLength = static_cast<WORD>(FIELD_OFFSET(MountPointReparseBuffer, path) - headerSize + substituteBytes + targetBytes + 2 * sizeof(wchar_t));

	if (!CreateDirectoryW(link.c_str(), nullptr))
		return false;
	HANDLE directory =
		CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (directory == INVALID_HANDLE_VALUE)
		return false;
	DWORD bytes;
	const bool success = DeviceIoControl(directory, FSCTL_SET_REPARSE_POINT, data, data->dataLength + headerSize, nullptr, 0, &bytes, nullptr);
	CloseHandle(directory);
	return success;
}
#endif
}

TEST_CASE("CheckOutputDirectory accepts an ordinary folder", "[file-output]")
{
	ScopedTempDir dir;
	REQUIRE(osn::IFileOutput::CheckOutputDirectory(utf8(dir.path)).empty());
}

TEST_CASE_METHOD(FilenameOutputs, "FindBestFilename recognizes aliases of a split before the segment exists", "[file-output]")
{
	ScopedTempDir dir;
	REQUIRE(resolve(utf8(dir.path / "first.mp4"), first) == utf8(dir.path / "first.mp4"));
	const auto filename = std::filesystem::path(u8"\u00c5ngstr\u00f6m_2.mp4");
	const auto segment = dir.path / filename;
	REQUIRE(reserveSplit(first, utf8(segment)) == utf8(segment));
	REQUIRE_FALSE(std::filesystem::exists(segment));

	SECTION("a dot in the directory name")
	{
		const auto alias = dir.path / "." / filename;
		CHECK(resolve(utf8(alias), second, true, true) == utf8(dir.path / "." / u8"\u00c5ngstr\u00f6m_2_2.mp4"));
	}

	SECTION("Unicode case follows the destination filesystem")
	{
		const auto upper = dir.path / u8"\u00c5-probe";
		std::ofstream(upper).put('x');
		REQUIRE(std::filesystem::exists(upper));
		const bool caseInsensitive = std::filesystem::exists(dir.path / u8"\u00e5-probe");
		const auto alias = dir.path / u8"\u00e5ngstr\u00f6m_2.mp4";
		CHECK(resolve(utf8(alias), second, true, true) == utf8(caseInsensitive ? dir.path / u8"\u00e5ngstr\u00f6m_2_2.mp4" : alias));
	}

#ifdef __APPLE__
	SECTION("a symbolic link to the recording directory")
	{
		const auto link = dir.path / "linked";
		std::filesystem::create_directory_symlink(dir.path, link);
		dir.links.push_back(link);
		CHECK(resolve(utf8(link / filename), second, true, true) == utf8(link / u8"\u00c5ngstr\u00f6m_2_2.mp4"));
	}
#endif
}

// On Windows, obs-studio-server links the C runtime statically, so it can't see errno set inside
// obs.dll. These tests make sure the reason still arrives through os_check_path_safe's return value.
TEST_CASE("CheckOutputDirectory names the folder and why it was rejected", "[file-output]")
{
	ScopedTempDir dir;

	SECTION("missing folder")
	{
		const std::string missing = utf8(dir.path / "missing");
		const std::string error = osn::IFileOutput::CheckOutputDirectory(missing);
		REQUIRE_THAT(error, ContainsSubstring(missing));
		REQUIRE_THAT(error, ContainsSubstring("does not exist"));
	}

	SECTION("regular file")
	{
		const auto file = dir.path / "file.mp4";
		std::ofstream(file, std::ios::binary) << "x";
		const std::string error = osn::IFileOutput::CheckOutputDirectory(utf8(file));
		REQUIRE_THAT(error, ContainsSubstring(utf8(file)));
		REQUIRE_THAT(error, ContainsSubstring("is not a folder"));
	}
}

#ifdef WIN32
// Links, junctions, and mounted folders are only rejected on Windows.
TEST_CASE("CheckOutputDirectory rejects Windows-only unsafe folders", "[file-output]")
{
	ScopedTempDir dir;

	// A bare root has nothing below it to open, so libobs must check the root itself -- this is a
	// recording drive that has been disconnected while selected at its root.
	SECTION("missing drive root")
	{
		const DWORD drives = GetLogicalDrives();
		int unused = -1;
		for (int i = 25; i >= 3 && unused < 0; i--) {
			if (!(drives & (1u << i)))
				unused = i;
		}
		if (unused < 0)
			SKIP("Every drive letter from D: to Z: is in use.");

		const std::string root = std::string(1, char('A' + unused)) + ":\\";
		const std::string error = osn::IFileOutput::CheckOutputDirectory(root);
		REQUIRE_THAT(error, ContainsSubstring(root));
		REQUIRE_THAT(error, ContainsSubstring("does not exist"));
	}

	SECTION("junction")
	{
		const auto target = dir.path / "target";
		const auto junction = dir.path / "junction";
		REQUIRE(std::filesystem::create_directory(target));
		REQUIRE(createJunction(junction, target));
		dir.links.push_back(junction);
		// A dangling junction is rejected too, so prove this one resolves before relying on it.
		REQUIRE(std::filesystem::equivalent(junction, target));

		const std::string error = osn::IFileOutput::CheckOutputDirectory(utf8(junction));
		REQUIRE_THAT(error, ContainsSubstring(utf8(junction)));
		REQUIRE_THAT(error, ContainsSubstring("symbolic link, junction, or mounted folder"));
	}
}
#else
// Off Windows, links are ordinary (/tmp is one on macOS), so a linked folder is accepted.
TEST_CASE("CheckOutputDirectory follows a symbolic link to a folder", "[file-output]")
{
	ScopedTempDir dir;
	const auto target = dir.path / "target";
	const auto link = dir.path / "link";
	REQUIRE(std::filesystem::create_directory(target));
	std::filesystem::create_directory_symlink(target, link);
	dir.links.push_back(link);

	REQUIRE(osn::IFileOutput::CheckOutputDirectory(utf8(link)).empty());
}
#endif
