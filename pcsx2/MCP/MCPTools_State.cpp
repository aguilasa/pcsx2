// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "Config.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/ZipHelpers.h"

#include "fmt/chrono.h"
#include "fmt/format.h"

#include <algorithm>
#include <ctime>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MCP
{
	namespace
	{
		using rapidjson::Value;

		// Save states live in the save state folder of the data directory
		// (EmuFolders::Savestates), and nowhere else: a slot is the file PCSX2's
		// own menus use for the running game, and a file is a bare file name in
		// that folder, without any directory part.
		//
		// Saving, loading and resolving a slot run on the CPU thread, which is
		// where the GUI does them too. Every save is written before the tool
		// answers, so a load or a listing right after it sees the file.
		//
		// Before each load the machine as it was is saved to an undo file of the
		// running game, "<serial> (<crc>).undo.p2s" in the same folder.
		// undo_load_state loads that file and removes it, so there is one level
		// of undo and nothing is left behind once it is used.

		// The entry of a save state archive that holds its screenshot, a PNG.
		constexpr const char* SCREENSHOT_ENTRY = "Screenshot.png";

		constexpr size_t MAX_FILE_NAME = 200;
		constexpr std::string_view STATE_EXTENSION = ".p2s";
		constexpr std::string_view BACKUP_SUFFIX = ".backup";

		const char* GetVMStateName(VMState state)
		{
			switch (state)
			{
				case VMState::Shutdown:
					return "shutdown";
				case VMState::Initializing:
					return "initializing";
				case VMState::Running:
					return "running";
				case VMState::Paused:
					return "paused";
				case VMState::Resetting:
					return "resetting";
				case VMState::Stopping:
					return "stopping";
			}
			return "unknown";
		}

		bool HasMachine(VMState state)
		{
			return (state == VMState::Running || state == VMState::Paused);
		}

		ToolResult NoMachine(VMState state)
		{
			if (state == VMState::Shutdown)
				return ToolResult::Error("No game is running: start one first.");

			return ToolResult::Error(fmt::format(
				"The virtual machine is {}; save states work only while it is running or paused. Try again shortly.",
				GetVMStateName(state)));
		}

		std::string_view Clip(std::string_view text)
		{
			return text.substr(0, 64);
		}

		std::string_view StringOf(const Value& value)
		{
			return std::string_view(value.GetString(), value.GetStringLength());
		}

		void AddString(Value& object, const char* key, std::string_view text, rapidjson::Document::AllocatorType& allocator)
		{
			object.AddMember(rapidjson::StringRef(key),
				Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator), allocator);
		}

		std::optional<ToolResult> RejectUnknownArguments(const Value& arguments, std::initializer_list<std::string_view> known)
		{
			for (auto it = arguments.MemberBegin(); it != arguments.MemberEnd(); ++it)
			{
				const std::string_view name = StringOf(it->name);
				if (std::find(known.begin(), known.end(), name) != known.end())
					continue;

				if (known.size() == 0)
					return ToolResult::Error(fmt::format("Unknown argument '{}': this tool takes no arguments.", Clip(name)));

				return ToolResult::Error(fmt::format("Unknown argument '{}'.", Clip(name)));
			}
			return std::nullopt;
		}

		// A bare file name ending in .p2s: no directory part, no drive, nothing
		// a file system would read as a path, so it can only name a file in the
		// save state folder.
		std::optional<ToolResult> CheckFileName(std::string_view name)
		{
			if (name.empty() || name.size() > MAX_FILE_NAME)
				return ToolResult::Error(fmt::format("'file' has to be 1 to {} characters long.", MAX_FILE_NAME));

			for (const char c : name)
			{
				const unsigned char u = static_cast<unsigned char>(c);
				if (u < 0x20 || u == 0x7f || std::string_view("/\\:<>\"|?*").find(c) != std::string_view::npos)
				{
					return ToolResult::Error(fmt::format(
						"'file' is a file name in the save state folder, not a path: '{}' has a character that is not "
						"allowed (/ \\ : < > \" | ? * or a control character).",
						Clip(name)));
				}
			}

			if (name.front() == '.' || name.back() == ' ')
				return ToolResult::Error(fmt::format("'file' cannot start with a dot nor end with a space: '{}'.", Clip(name)));

			if (name.size() <= STATE_EXTENSION.size() ||
				name.substr(name.size() - STATE_EXTENSION.size()) != STATE_EXTENSION)
			{
				return ToolResult::Error(fmt::format("'file' has to end with .p2s: '{}'.", Clip(name)));
			}

			return std::nullopt;
		}

		// Which save state a call names: a slot of the running game, or a file.
		struct Target
		{
			std::optional<s32> slot;
			std::string file;
		};

		std::optional<ToolResult> ReadTarget(const Value& arguments, Target* target)
		{
			const auto slot_it = arguments.FindMember("slot");
			const auto file_it = arguments.FindMember("file");
			const bool has_slot = (slot_it != arguments.MemberEnd());
			const bool has_file = (file_it != arguments.MemberEnd());
			if (has_slot == has_file)
				return ToolResult::Error("Give exactly one of 'slot' (a slot of the running game) or 'file' (a file name).");

			if (has_slot)
			{
				const Value& value = slot_it->value;
				if (!value.IsInt64() || value.GetInt64() < 1 || value.GetInt64() > VMManager::NUM_SAVE_STATE_SLOTS)
				{
					return ToolResult::Error(
						fmt::format("'slot' has to be a whole number from 1 to {}.", VMManager::NUM_SAVE_STATE_SLOTS));
				}
				target->slot = static_cast<s32>(value.GetInt64());
				return std::nullopt;
			}

			if (!file_it->value.IsString())
				return ToolResult::Error("'file' has to be a string.");

			const std::string_view name = StringOf(file_it->value);
			if (std::optional<ToolResult> refused = CheckFileName(name))
				return refused;

			target->file = std::string(name);
			return std::nullopt;
		}

		// The running game, as save state file names know it.
		struct Game
		{
			VMState state = VMState::Shutdown;
			std::string serial;
			u32 crc = 0;
		};

		// On the CPU thread.
		Game ReadGame()
		{
			Game game;
			game.state = VMManager::GetState();
			if (VMManager::HasValidVM())
			{
				game.serial = VMManager::GetDiscSerial();
				game.crc = VMManager::GetDiscCRC();
			}
			return game;
		}

		std::string UndoFileName(const Game& game)
		{
			if (game.serial.empty())
				return {};

			return Path::Combine(EmuFolders::Savestates, fmt::format("{} ({:08X}).undo.p2s", game.serial, game.crc));
		}

		// On the CPU thread: the full path the target names, or an error.
		std::optional<ToolResult> ResolveTarget(const Target& target, const Game& game, std::string* path)
		{
			if (!target.slot.has_value())
			{
				*path = Path::Combine(EmuFolders::Savestates, target.file);
				return std::nullopt;
			}

			if (!HasMachine(game.state))
			{
				if (game.state == VMState::Shutdown)
					return ToolResult::Error("Slots belong to the running game, and no game is running: use 'file', or start one.");
				return NoMachine(game.state);
			}

			*path = VMManager::GetSaveStateFileName(game.serial.c_str(), game.crc, target.slot.value());
			if (path->empty())
				return ToolResult::Error("The running game has no serial, so it has no save state slots: use 'file'.");

			return std::nullopt;
		}

		std::string FormatTime(std::time_t time)
		{
			return fmt::format("{:%Y-%m-%dT%H:%M:%SZ}", fmt::gmtime(time));
		}

		// Name, modification time (UTC, ISO 8601) and size of a file.
		bool DescribeFile(const std::string& path, Value& out, rapidjson::Document::AllocatorType& allocator)
		{
			FILESYSTEM_STAT_DATA data;
			if (!FileSystem::StatFile(path.c_str(), &data))
				return false;

			out.SetObject();
			AddString(out, "file", Path::GetFileName(path), allocator);
			AddString(out, "modified", FormatTime(data.ModificationTime), allocator);
			out.AddMember("size", static_cast<int64_t>(data.Size), allocator);
			return true;
		}

		ToolResult FileResult(const std::string& path, const std::optional<s32>& slot, std::string_view extra_key = {},
			std::string_view extra_value = {})
		{
			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			Value described;
			if (DescribeFile(path, described, allocator))
			{
				for (auto it = described.MemberBegin(); it != described.MemberEnd(); ++it)
					result.AddMember(it->name, it->value, allocator);
			}
			else
			{
				AddString(result, "file", Path::GetFileName(path), allocator);
			}

			if (slot.has_value())
				result.AddMember("slot", slot.value(), allocator);
			else
				result.AddMember("slot", Value(rapidjson::kNullType), allocator);

			if (!extra_key.empty())
				AddString(result, extra_key.data(), extra_value, allocator);

			return ToolResult::Structured(std::move(result));
		}

		// The emulator leaves the screenshot out when it cannot take one, as
		// happens when the machine is saved while paused right after a load,
		// before any frame was shown.
		bool HasScreenshot(const std::string& path)
		{
			zip_error_t ze = {};
			auto zf = zip_open_managed(path.c_str(), ZIP_RDONLY, &ze);
			return (zf && zip_name_locate(zf.get(), SCREENSHOT_ENTRY, 0) >= 0);
		}

		ToolResult SaveState(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"slot", "file"}))
				return std::move(*refused);

			Target target;
			if (std::optional<ToolResult> refused = ReadTarget(arguments, &target))
				return std::move(*refused);

			std::optional<ToolResult> failure;
			std::string path;
			const bool ran = server.RunOnCPUThread([&target, &failure, &path]() {
				const Game game = ReadGame();
				if (!HasMachine(game.state))
				{
					failure = NoMachine(game.state);
					return;
				}

				if ((failure = ResolveTarget(target, game, &path)))
					return;

				// A save the GUI started may still be compressing; it is finished
				// first so the two cannot write the same file at once.
				VMManager::WaitForSaveStateFlush();

				std::string error;
				auto on_error = [&error](const std::string& message) { error = message; };
				if (target.slot.has_value())
					VMManager::SaveStateToSlot(target.slot.value(), false, on_error);
				else
					VMManager::SaveState(path.c_str(), false, EmuConfig.BackupSavestate, on_error);

				if (!error.empty())
					failure = ToolResult::Error(fmt::format("The state was not saved: {}", error));
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (failure.has_value())
				return std::move(*failure);

			ToolResult result = FileResult(path, target.slot);
			result.structured.AddMember("has_screenshot", HasScreenshot(path), result.structured.GetAllocator());
			return result;
		}

		ToolResult LoadState(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"slot", "file"}))
				return std::move(*refused);

			Target target;
			if (std::optional<ToolResult> refused = ReadTarget(arguments, &target))
				return std::move(*refused);

			std::optional<ToolResult> failure;
			std::string path;
			std::string undo_path;
			const bool ran = server.RunOnCPUThread([&target, &failure, &path, &undo_path]() {
				const Game game = ReadGame();
				if (!HasMachine(game.state))
				{
					failure = NoMachine(game.state);
					return;
				}

				if ((failure = ResolveTarget(target, game, &path)))
					return;

				VMManager::WaitForSaveStateFlush();
				if (!FileSystem::FileExists(path.c_str()))
				{
					failure = ToolResult::Error(target.slot.has_value() ?
						fmt::format("Slot {} of the running game is empty.", target.slot.value()) :
						fmt::format("There is no save state named '{}'.", Clip(target.file)));
					return;
				}

				// The machine as it is now, for undo_load_state.
				undo_path = UndoFileName(game);
				if (!undo_path.empty())
				{
					std::string error;
					VMManager::SaveState(undo_path.c_str(), false, false,
						[&error](const std::string& message) { error = message; });
					if (!error.empty())
					{
						failure = ToolResult::Error(fmt::format(
							"Nothing was loaded: the current state could not be kept for undo: {}", error));
						return;
					}
				}

				Error error;
				const bool loaded = target.slot.has_value() ?
										VMManager::LoadStateFromSlot(target.slot.value(), false, &error) :
										VMManager::LoadState(path.c_str(), &error);
				if (!loaded)
				{
					failure = ToolResult::Error(fmt::format("The state was not loaded: {}{}", error.GetDescription(),
						undo_path.empty() ? "" : " undo_load_state brings back the state from before the attempt."));
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (failure.has_value())
				return std::move(*failure);

			return FileResult(path, target.slot, "undo_file", undo_path.empty() ? std::string_view() : Path::GetFileName(undo_path));
		}

		ToolResult UndoLoadState(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			std::optional<ToolResult> failure;
			std::string undo_path;
			const bool ran = server.RunOnCPUThread([&failure, &undo_path]() {
				const Game game = ReadGame();
				if (!HasMachine(game.state))
				{
					failure = NoMachine(game.state);
					return;
				}

				undo_path = UndoFileName(game);
				if (undo_path.empty() || !FileSystem::FileExists(undo_path.c_str()))
				{
					failure = ToolResult::Error("There is no load to undo for the running game.");
					return;
				}

				Error error;
				if (!VMManager::LoadState(undo_path.c_str(), &error))
				{
					failure = ToolResult::Error(fmt::format("The undo failed: {}", error.GetDescription()));
					return;
				}

				Error remove_error;
				if (!FileSystem::DeleteFilePath(undo_path.c_str(), &remove_error))
				{
					Console.Warning(fmt::format("MCP: Could not remove the undo save state '{}': {}", undo_path,
						remove_error.GetDescription()));
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (failure.has_value())
				return std::move(*failure);

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, "restored_from", Path::GetFileName(undo_path), result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}

		ToolResult RemoveState(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"slot", "file"}))
				return std::move(*refused);

			Target target;
			if (std::optional<ToolResult> refused = ReadTarget(arguments, &target))
				return std::move(*refused);

			std::optional<ToolResult> failure;
			std::vector<std::string> removed;
			const bool ran = server.RunOnCPUThread([&target, &failure, &removed]() {
				std::string path;
				if ((failure = ResolveTarget(target, ReadGame(), &path)))
					return;

				VMManager::WaitForSaveStateFlush();

				const std::string backup_path = path + std::string(BACKUP_SUFFIX);
				for (const std::string* file : {static_cast<const std::string*>(&path), &backup_path})
				{
					if (!FileSystem::FileExists(file->c_str()))
						continue;

					Error error;
					if (!FileSystem::DeleteFilePath(file->c_str(), &error))
					{
						failure = ToolResult::Error(fmt::format(
							"Could not remove '{}': {}", Path::GetFileName(*file), error.GetDescription()));
						return;
					}
					removed.emplace_back(Path::GetFileName(*file));
				}

				if (removed.empty())
				{
					failure = ToolResult::Error(target.slot.has_value() ?
						fmt::format("Slot {} of the running game is empty.", target.slot.value()) :
						fmt::format("There is no save state named '{}'.", Clip(target.file)));
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (failure.has_value())
				return std::move(*failure);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			Value names(rapidjson::kArrayType);
			for (const std::string& name : removed)
				names.PushBack(Value(name.c_str(), static_cast<rapidjson::SizeType>(name.size()), allocator), allocator);
			result.AddMember("removed", names, allocator);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult ListStates(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			Game game;
			std::string folder;
			const bool ran = server.RunOnCPUThread([&game, &folder]() {
				game = ReadGame();
				folder = EmuFolders::Savestates;
			});
			if (!ran)
				return CPUThreadUnavailable();

			// Files are only read from here on; a save still being compressed is
			// waited for, so it is listed whole.
			VMManager::WaitForSaveStateFlush();

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, "folder", folder, allocator);
			AddString(result, "serial", game.serial, allocator);
			AddString(result, "crc", game.serial.empty() ? std::string() : fmt::format("{:08X}", game.crc), allocator);

			Value slots(rapidjson::kArrayType);
			bool undo_available = false;
			if (!game.serial.empty())
			{
				for (s32 slot = 1; slot <= VMManager::NUM_SAVE_STATE_SLOTS; slot++)
				{
					const std::string path = VMManager::GetSaveStateFileName(game.serial.c_str(), game.crc, slot);
					Value entry;
					if (path.empty() || !DescribeFile(path, entry, allocator))
						continue;

					entry.AddMember("slot", slot, allocator);
					entry.AddMember("has_backup",
						FileSystem::FileExists((path + std::string(BACKUP_SUFFIX)).c_str()), allocator);
					slots.PushBack(entry, allocator);
				}

				const std::string undo_path = UndoFileName(game);
				undo_available = (!undo_path.empty() && FileSystem::FileExists(undo_path.c_str()));
			}
			result.AddMember("slots", slots, allocator);
			result.AddMember("undo_available", undo_available, allocator);

			Value files(rapidjson::kArrayType);
			FileSystem::FindResultsArray found;
			FileSystem::FindFiles(folder.c_str(), "*.p2s", FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_SORT_BY_NAME, &found);
			for (const FILESYSTEM_FIND_DATA& fd : found)
			{
				Value entry(rapidjson::kObjectType);
				AddString(entry, "file", Path::GetFileName(fd.FileName), allocator);
				AddString(entry, "modified", FormatTime(fd.ModificationTime), allocator);
				entry.AddMember("size", static_cast<int64_t>(fd.Size), allocator);
				files.PushBack(entry, allocator);
			}
			result.AddMember("files", files, allocator);

			return ToolResult::Structured(std::move(result));
		}

		std::string EncodeBase64(const std::vector<u8>& data)
		{
			static constexpr char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

			std::string out;
			out.reserve(((data.size() + 2) / 3) * 4);
			size_t i = 0;
			for (; i + 3 <= data.size(); i += 3)
			{
				const u32 v = (static_cast<u32>(data[i]) << 16) | (static_cast<u32>(data[i + 1]) << 8) | data[i + 2];
				out.push_back(ALPHABET[(v >> 18) & 63]);
				out.push_back(ALPHABET[(v >> 12) & 63]);
				out.push_back(ALPHABET[(v >> 6) & 63]);
				out.push_back(ALPHABET[v & 63]);
			}

			const size_t rest = data.size() - i;
			if (rest > 0)
			{
				u32 v = static_cast<u32>(data[i]) << 16;
				if (rest == 2)
					v |= static_cast<u32>(data[i + 1]) << 8;
				out.push_back(ALPHABET[(v >> 18) & 63]);
				out.push_back(ALPHABET[(v >> 12) & 63]);
				out.push_back((rest == 2) ? ALPHABET[(v >> 6) & 63] : '=');
				out.push_back('=');
			}

			return out;
		}

		u32 ReadBigEndian32(const std::vector<u8>& data, size_t offset)
		{
			return (static_cast<u32>(data[offset]) << 24) | (static_cast<u32>(data[offset + 1]) << 16) |
				   (static_cast<u32>(data[offset + 2]) << 8) | static_cast<u32>(data[offset + 3]);
		}

		// The screenshot entry of a save state archive, as stored: a PNG file.
		std::optional<ToolResult> ReadScreenshotPNG(const std::string& path, std::vector<u8>* png)
		{
			zip_error_t ze = {};
			auto zf = zip_open_managed(path.c_str(), ZIP_RDONLY, &ze);
			if (!zf)
			{
				return ToolResult::Error(fmt::format(
					"'{}' could not be opened as a save state: {}", Path::GetFileName(path), zip_error_strerror(&ze)));
			}

			zip_stat_t st;
			zip_stat_init(&st);
			auto entry = zip_fopen_managed(zf.get(), SCREENSHOT_ENTRY, 0);
			if (!entry || zip_stat(zf.get(), SCREENSHOT_ENTRY, 0, &st) != 0 || !(st.valid & ZIP_STAT_SIZE))
				return ToolResult::Error(fmt::format("'{}' has no screenshot.", Path::GetFileName(path)));

			png->resize(static_cast<size_t>(st.size));
			if (zip_fread(entry.get(), png->data(), png->size()) != static_cast<zip_int64_t>(png->size()))
				return ToolResult::Error(fmt::format("The screenshot of '{}' could not be read.", Path::GetFileName(path)));

			static constexpr u8 PNG_SIGNATURE[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
			if (png->size() < 24 || !std::equal(std::begin(PNG_SIGNATURE), std::end(PNG_SIGNATURE), png->begin()))
				return ToolResult::Error(fmt::format("The screenshot of '{}' is not a PNG image.", Path::GetFileName(path)));

			return std::nullopt;
		}

		ToolResult GetScreenshot(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"slot", "file"}))
				return std::move(*refused);

			Target target;
			if (std::optional<ToolResult> refused = ReadTarget(arguments, &target))
				return std::move(*refused);

			std::optional<ToolResult> failure;
			std::string path;
			const bool ran = server.RunOnCPUThread([&target, &failure, &path]() {
				failure = ResolveTarget(target, ReadGame(), &path);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (failure.has_value())
				return std::move(*failure);

			VMManager::WaitForSaveStateFlush();
			if (!FileSystem::FileExists(path.c_str()))
			{
				return ToolResult::Error(target.slot.has_value() ?
											 fmt::format("Slot {} of the running game is empty.", target.slot.value()) :
											 fmt::format("There is no save state named '{}'.", Clip(target.file)));
			}

			std::vector<u8> png;
			if (std::optional<ToolResult> refused = ReadScreenshotPNG(path, &png))
				return std::move(*refused);

			// IHDR is the first chunk of every PNG: width and height follow its
			// length and type.
			const u32 width = ReadBigEndian32(png, 16);
			const u32 height = ReadBigEndian32(png, 20);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, "file", Path::GetFileName(path), allocator);
			result.AddMember("width", width, allocator);
			result.AddMember("height", height, allocator);
			AddString(result, "mime_type", "image/png", allocator);
			AddString(result, "png_base64", EncodeBase64(png), allocator);

			return ToolResult::Structured(std::move(result),
				fmt::format("Screenshot of '{}': PNG, {}x{} pixels, {} bytes, in structuredContent.png_base64.",
					Path::GetFileName(path), width, height, png.size()));
		}

		// The slot or file arguments every tool that names one save state takes.
		std::string TargetSchema(std::string_view action)
		{
			return fmt::format(R"({{"type":"object","properties":{{)"
							   R"("slot":{{"type":"integer","minimum":1,"maximum":{},)"
							   R"("description":"A save state slot of the running game, the same slots as the emulator's menus. Give this or 'file'."}},)"
							   R"("file":{{"type":"string","minLength":5,"maxLength":{},"pattern":"^[^./\\\\:<>\"|?*][^/\\\\:<>\"|?*]*\\.p2s$",)"
							   R"("description":"A file name ending in .p2s, inside the emulator's save state folder; no directory part. Give this or 'slot'. {}"}}}},)"
							   R"("additionalProperties":false}})",
				VMManager::NUM_SAVE_STATE_SLOTS, MAX_FILE_NAME, action);
		}
	} // namespace

	void RegisterStateTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"save_state",
			"Save a state",
			"Saves the whole emulated machine, with a screenshot of the screen, to a slot of the running game or to "
			"a named file in the emulator's save state folder, and answers once the file is written: 'file' (its "
			"name), 'slot' (null for a named file), 'modified' (UTC, ISO 8601), 'size' in bytes and 'has_screenshot'; "
			"the emulator leaves the screenshot out when it cannot take one, as when a paused machine is saved right "
			"after a load, before any frame ran (advance_frames first avoids that). Saving over an "
			"existing state keeps the old one as '<file>.backup' when the emulator's save state backup setting is on "
			"(it is by default). Works while the game runs or is paused. Exactly one of 'slot' or 'file'.",
			TargetSchema("An existing file of that name is replaced."),
			[&server](const Value& arguments) { return SaveState(server, arguments); },
		});

		tools.push_back({
			"load_state",
			"Load a state",
			"Puts the emulated machine back to a saved state, from a slot of the running game or a named file in the "
			"save state folder. Before loading, the machine as it is is kept in an undo file of the running game, so "
			"undo_load_state can return to it; that file is replaced by each load. Answers 'file', 'slot' (null for a "
			"named file), 'modified', 'size' and 'undo_file'. A paused machine stays paused. Fails when the slot or "
			"file is empty, in RetroAchievements hardcore mode, or while the memory card is being written; a named "
			"file that exists but cannot be loaded leaves the machine reset (undo_load_state still works). Exactly "
			"one of 'slot' or 'file'.",
			TargetSchema("It has to exist."),
			[&server](const Value& arguments) { return LoadState(server, arguments); },
		});

		tools.push_back({
			"undo_load_state",
			"Undo the last state load",
			"Puts the emulated machine back the way it was just before the last load_state of the running game, then "
			"removes the undo file, so a second call has nothing to undo until the next load. Answers "
			"'restored_from', the undo file that was loaded. Fails when there is no load to undo. Takes no arguments.",
			{},
			[&server](const Value& arguments) { return UndoLoadState(server, arguments); },
		});

		tools.push_back({
			"list_save_states",
			"List save states",
			"Lists the save states on disk. 'folder' is the save state folder; 'serial' and 'crc' identify the running "
			"game (empty strings when none). 'slots' has one entry per used slot of the running game: 'slot', "
			"'file', 'modified' (UTC, ISO 8601), 'size' in bytes and 'has_backup' (an older copy kept as "
			"'<file>.backup'). 'undo_available' tells whether undo_load_state has a load to undo. 'files' lists every "
			"*.p2s file in the folder, of any game, by name, with 'file', 'modified' and 'size'. Takes no arguments "
			"and changes nothing.",
			{},
			[&server](const Value& arguments) { return ListStates(server, arguments); },
		});

		tools.push_back({
			"remove_save_state",
			"Remove a save state",
			"Deletes the save state in a slot of the running game, or a named file in the save state folder, "
			"together with its '<file>.backup' copy when there is one. Answers 'removed', the names of the files "
			"deleted. Fails when there is nothing to delete. Exactly one of 'slot' or 'file'.",
			TargetSchema("It and its .backup copy are deleted."),
			[&server](const Value& arguments) { return RemoveState(server, arguments); },
		});

		tools.push_back({
			"get_save_state_screenshot",
			"Get a save state's screenshot",
			"Answers the screenshot stored inside a save state, taken when it was saved, as a PNG file: 'png_base64' "
			"(the PNG, base64), 'mime_type' (image/png), 'width' and 'height' in pixels, and 'file'. Changes "
			"nothing. Fails when the slot or file is empty or the state has no screenshot. Exactly one of 'slot' or "
			"'file'.",
			TargetSchema("It has to exist."),
			[&server](const Value& arguments) { return GetScreenshot(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the save state tools: {}", error));
	}
} // namespace MCP
