// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "CDVD/CDVD.h"
#include "CDVD/CDVDcommon.h"
#include "GameDatabase.h"
#include "GameList.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

#include <algorithm>
#include <cctype>
#include <initializer_list>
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
		using Allocator = rapidjson::Document::AllocatorType;

		constexpr u32 DEFAULT_GAME_PAGE = 100;
		constexpr u32 MAX_GAME_PAGE = 500;
		constexpr size_t MAX_TEXT_ARGUMENT = 4096;

		std::string_view Clip(std::string_view text)
		{
			return text.substr(0, 64);
		}

		std::string_view StringOf(const Value& value)
		{
			return std::string_view(value.GetString(), value.GetStringLength());
		}

		void AddString(Value& object, const char* key, std::string_view text, Allocator& allocator)
		{
			object.AddMember(rapidjson::StringRef(key),
				Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator), allocator);
		}

		// CRCs are written the way the rest of PCSX2 shows them.
		std::string FormatCRC(u32 crc)
		{
			return fmt::format("{:08X}", crc);
		}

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

		bool IsControllable(VMState state)
		{
			return (state == VMState::Running || state == VMState::Paused);
		}

		ToolResult NotControllable(VMState state)
		{
			if (state == VMState::Shutdown)
				return ToolResult::Error("No game is running: start one first with boot.");

			return ToolResult::Error(fmt::format(
				"The virtual machine is {}; this works only while it is running or paused. Try again shortly.",
				GetVMStateName(state)));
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

		// Reads the optional text argument `name`; an empty text counts as wrong.
		std::optional<ToolResult> ReadText(const Value& arguments, const char* name, std::optional<std::string>* text)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
				return std::nullopt;

			if (!it->value.IsString() || it->value.GetStringLength() == 0 || it->value.GetStringLength() > MAX_TEXT_ARGUMENT)
				return ToolResult::Error(fmt::format("'{}' has to be a text of 1 to {} characters.", name, MAX_TEXT_ARGUMENT));

			*text = std::string(StringOf(it->value));
			return std::nullopt;
		}

		std::optional<ToolResult> ReadInteger(const Value& arguments, const char* name, s64 min, s64 max, s64 fallback, s64* value)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
			{
				*value = fallback;
				return std::nullopt;
			}

			if (!it->value.IsInt64() || it->value.GetInt64() < min || it->value.GetInt64() > max)
				return ToolResult::Error(fmt::format("'{}' has to be a whole number from {} to {}.", name, min, max));

			*value = it->value.GetInt64();
			return std::nullopt;
		}

		std::optional<ToolResult> ReadBoolean(const Value& arguments, const char* name, std::optional<bool>* value)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
				return std::nullopt;

			if (!it->value.IsBool())
				return ToolResult::Error(fmt::format("'{}' has to be true or false.", name));

			*value = it->value.GetBool();
			return std::nullopt;
		}

		// A file the emulator is asked to open is named by its full path: the
		// working directory of PCSX2 says nothing to the client. The file itself
		// is only opened by the emulator's disc readers, which read it and never
		// write to it.
		std::optional<ToolResult> CheckFilePath(const std::string& path, const char* name)
		{
			if (!Path::IsAbsolute(path))
				return ToolResult::Error(fmt::format("'{}' has to be an absolute path, '{}' is not.", name, Clip(path)));

			FILESYSTEM_STAT_DATA data;
			if (!FileSystem::StatFile(path.c_str(), &data))
				return ToolResult::Error(fmt::format("There is no file at '{}'.", path));
			if (data.Attributes & FILESYSTEM_FILE_ATTRIBUTE_DIRECTORY)
				return ToolResult::Error(fmt::format("'{}' is a folder, not a disc image or executable.", path));

			return std::nullopt;
		}

		bool ContainsNoCase(std::string_view text, std::string_view part)
		{
			const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
			return std::search(text.begin(), text.end(), part.begin(), part.end(),
					   [&lower](char a, char b) { return lower(a) == lower(b); }) != text.end();
		}

		// "PS2 Disc", "PS1 Disc", "ELF" as the game list writes them, untranslated.
		void DescribeEntry(const GameList::Entry& entry, Value& out, Allocator& allocator)
		{
			out.SetObject();
			AddString(out, "path", entry.path, allocator);
			AddString(out, "serial", entry.serial, allocator);
			AddString(out, "title", entry.GetTitle(false), allocator);
			AddString(out, "title_en", entry.GetTitle(true), allocator);
			AddString(out, "crc", FormatCRC(entry.crc), allocator);
			AddString(out, "type", GameList::EntryTypeToString(entry.type, false), allocator);
			AddString(out, "region", GameList::RegionToString(entry.region, false), allocator);
			AddString(out, "compatibility", GameList::EntryCompatibilityRatingToString(entry.compatibility_rating, false), allocator);
			out.AddMember("size_bytes", static_cast<uint64_t>(entry.total_size), allocator);
		}

		// The game list is the emulator's own: the folders chosen in its settings,
		// scanned when PCSX2 starts and whenever its window asks for a refresh. It
		// is read here under its lock, never rescanned.
		ToolResult ListGames(const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"filter", "offset", "limit"}))
				return std::move(*refused);

			std::optional<std::string> filter;
			s64 offset = 0, limit = 0;
			if (std::optional<ToolResult> refused = ReadText(arguments, "filter", &filter))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "offset", 0, 1000000, 0, &offset))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "limit", 1, MAX_GAME_PAGE, DEFAULT_GAME_PAGE, &limit))
				return std::move(*refused);

			rapidjson::Document result(rapidjson::kObjectType);
			Allocator& allocator = result.GetAllocator();
			Value games(rapidjson::kArrayType);
			u32 total = 0, matched = 0;
			{
				const auto lock = GameList::GetLock();
				total = GameList::GetEntryCount();
				for (u32 i = 0; i < total; i++)
				{
					const GameList::Entry* entry = GameList::GetEntryByIndex(i);
					if (!entry)
						continue;

					if (filter.has_value() && !ContainsNoCase(entry->GetTitle(false), *filter) &&
						!ContainsNoCase(entry->GetTitle(true), *filter) && !ContainsNoCase(entry->serial, *filter) &&
						!ContainsNoCase(Path::GetFileName(entry->path), *filter))
					{
						continue;
					}

					if (matched >= offset && games.Size() < limit)
					{
						Value game;
						DescribeEntry(*entry, game, allocator);
						games.PushBack(game, allocator);
					}
					matched++;
				}
			}

			result.AddMember("total", total, allocator);
			result.AddMember("matched", matched, allocator);
			result.AddMember("offset", static_cast<int64_t>(offset), allocator);
			result.AddMember("games", games, allocator);
			return ToolResult::Structured(std::move(result));
		}

		// Finds the one game list entry with `serial` (and `crc`, when given).
		std::optional<ToolResult> FindEntry(const std::string& serial, const std::optional<u32>& crc, GameList::Entry* found)
		{
			const auto lock = GameList::GetLock();
			std::vector<const GameList::Entry*> matches;
			const u32 count = GameList::GetEntryCount();
			for (u32 i = 0; i < count; i++)
			{
				const GameList::Entry* entry = GameList::GetEntryByIndex(i);
				if (entry && StringUtil::compareNoCase(entry->serial, serial) && (!crc.has_value() || entry->crc == crc.value()))
					matches.push_back(entry);
			}

			if (matches.empty())
			{
				return ToolResult::Error(fmt::format("No game in the game list has serial '{}'{}; list_games shows what it holds.",
					Clip(serial), crc.has_value() ? fmt::format(" and CRC {}", FormatCRC(crc.value())) : std::string()));
			}

			if (matches.size() > 1)
			{
				std::string choices;
				for (const GameList::Entry* entry : matches)
					choices += fmt::format("\n  {} (CRC {})", entry->path, FormatCRC(entry->crc));
				return ToolResult::Error(fmt::format(
					"{} games in the game list have serial '{}'. Give 'crc' or 'path' to choose one:{}", matches.size(),
					Clip(serial), choices));
			}

			*found = *matches.front();
			return std::nullopt;
		}

		std::optional<ToolResult> ReadCRC(const Value& arguments, std::optional<u32>* crc)
		{
			const auto it = arguments.FindMember("crc");
			if (it == arguments.MemberEnd())
				return std::nullopt;

			if (it->value.IsString() && it->value.GetStringLength() >= 1 && it->value.GetStringLength() <= 8)
			{
				std::string_view rest;
				const std::optional<u32> value = StringUtil::FromChars<u32>(StringOf(it->value), 16, &rest);
				if (value.has_value() && rest.empty())
				{
					*crc = value;
					return std::nullopt;
				}
			}

			return ToolResult::Error("'crc' has to be the CRC as list_games writes it, 1 to 8 hexadecimal digits.");
		}

		const char* BootFailureText(VMBootResult result)
		{
			switch (result)
			{
				case VMBootResult::MissingBIOS:
					return "No PS2 BIOS is set up in this PCSX2: choose one in its settings first.";
				case VMBootResult::PromptDisableHardcoreMode:
					return "This boot needs RetroAchievements hardcore mode off; turn it off in the emulator first.";
				default:
					return "The game could not be started.";
			}
		}

		// Booting runs on the CPU thread, as the emulator's own start does:
		// VMManager::Initialize() builds the machine, which is then set running.
		// It is not done through the window's start command, so a failure comes
		// back as the answer and no error dialog waits for a click.
		ToolResult Boot(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"path", "serial", "crc", "fast_boot"}))
				return std::move(*refused);

			std::optional<std::string> path, serial;
			std::optional<u32> crc;
			std::optional<bool> fast_boot;
			if (std::optional<ToolResult> refused = ReadText(arguments, "path", &path))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadText(arguments, "serial", &serial))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadCRC(arguments, &crc))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadBoolean(arguments, "fast_boot", &fast_boot))
				return std::move(*refused);

			if (path.has_value() == serial.has_value())
				return ToolResult::Error("Give either 'path' (a disc image or executable) or 'serial' (a game list entry).");
			if (crc.has_value() && !serial.has_value())
				return ToolResult::Error("'crc' only goes with 'serial'.");

			std::optional<GameList::Entry> entry;
			if (path.has_value())
			{
				if (std::optional<ToolResult> refused = CheckFilePath(*path, "path"))
					return std::move(*refused);
			}
			else
			{
				GameList::Entry found;
				if (std::optional<ToolResult> refused = FindEntry(*serial, crc, &found))
					return std::move(*refused);
				if (std::optional<ToolResult> refused = CheckFilePath(found.path, "path"))
					return std::move(*refused);
				entry = std::move(found);
			}

			VMState before = VMState::Shutdown;
			VMBootResult boot_result = VMBootResult::StartupFailure;
			Error error;
			VMState after = VMState::Shutdown;
			std::string title, booted_serial, disc_path;
			u32 disc_crc = 0;
			const bool ran = server.RunOnCPUThread([&]() {
				before = VMManager::GetState();
				if (before != VMState::Shutdown)
					return;

				VMBootParameters params;
				if (entry.has_value())
					GameList::FillBootParametersForEntry(&params, &entry.value());
				else
					params.filename = *path;
				params.fast_boot = fast_boot;

				boot_result = VMManager::Initialize(params, &error);
				if (boot_result == VMBootResult::StartupSuccess)
					VMManager::SetState(VMState::Running);

				after = VMManager::GetState();
				title = VMManager::GetTitle(false);
				booted_serial = VMManager::GetDiscSerial();
				disc_path = VMManager::GetDiscPath();
				disc_crc = VMManager::GetDiscCRC();
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (before != VMState::Shutdown)
			{
				return ToolResult::Error(fmt::format(
					"A virtual machine already exists ({}): shut it down first, or use set_disc to change the disc.",
					GetVMStateName(before)));
			}
			if (boot_result != VMBootResult::StartupSuccess)
			{
				std::string message = BootFailureText(boot_result);
				if (error.IsValid())
					message += fmt::format(" {}", error.GetDescription());
				return ToolResult::Error(std::move(message));
			}

			rapidjson::Document result(rapidjson::kObjectType);
			Allocator& allocator = result.GetAllocator();
			AddString(result, "state", GetVMStateName(after), allocator);
			AddString(result, "title", title, allocator);
			AddString(result, "serial", booted_serial, allocator);
			AddString(result, "disc_crc", FormatCRC(disc_crc), allocator);
			AddString(result, "disc_path", disc_path, allocator);
			return ToolResult::Structured(std::move(result));
		}

		struct GameInfo
		{
			VMState state = VMState::Shutdown;
			std::string title, title_en, serial, version, disc_path, disc_elf, current_elf;
			u32 disc_crc = 0, current_crc = 0;
			bool in_database = false;
			std::string db_name, db_name_en, db_region;
			GameDatabaseSchema::Compatibility db_compat = GameDatabaseSchema::Compatibility::Unknown;
		};

		ToolResult GetGameInfo(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			GameInfo info;
			const bool ran = server.RunOnCPUThread([&info]() {
				info.state = VMManager::GetState();
				if (!VMManager::HasValidVM())
					return;

				info.title = VMManager::GetTitle(false);
				info.title_en = VMManager::GetTitle(true);
				info.serial = VMManager::GetDiscSerial();
				info.version = VMManager::GetDiscVersion();
				info.disc_path = VMManager::GetDiscPath();
				info.disc_elf = VMManager::GetDiscELF();
				info.current_elf = VMManager::GetCurrentELF();
				info.disc_crc = VMManager::GetDiscCRC();
				info.current_crc = VMManager::GetCurrentCRC();
				if (!info.serial.empty())
				{
					if (const GameDatabaseSchema::GameEntry* game = GameDatabase::findGame(info.serial))
					{
						info.in_database = true;
						info.db_name = game->name;
						info.db_name_en = game->name_en;
						info.db_region = game->region;
						info.db_compat = game->compat;
					}
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (info.state == VMState::Shutdown)
				return NotControllable(info.state);

			rapidjson::Document result(rapidjson::kObjectType);
			Allocator& allocator = result.GetAllocator();
			AddString(result, "state", GetVMStateName(info.state), allocator);
			AddString(result, "title", info.title, allocator);
			AddString(result, "title_en", info.title_en, allocator);
			AddString(result, "serial", info.serial, allocator);
			AddString(result, "version", info.version, allocator);
			AddString(result, "disc_crc", FormatCRC(info.disc_crc), allocator);
			AddString(result, "current_crc", FormatCRC(info.current_crc), allocator);
			AddString(result, "disc_path", info.disc_path, allocator);
			AddString(result, "disc_executable", info.disc_elf, allocator);
			AddString(result, "running_executable", info.current_elf, allocator);

			Value database(rapidjson::kNullType);
			if (info.in_database)
			{
				database.SetObject();
				AddString(database, "name", info.db_name, allocator);
				AddString(database, "name_en", info.db_name_en, allocator);
				AddString(database, "region", info.db_region, allocator);
				AddString(database, "compatibility", GameList::EntryCompatibilityRatingToString(info.db_compat, false), allocator);
			}
			result.AddMember("database", database, allocator);

			Value listed(rapidjson::kNullType);
			if (!info.disc_path.empty())
			{
				const auto lock = GameList::GetLock();
				if (const GameList::Entry* entry = GameList::GetEntryForPath(info.disc_path.c_str()))
					DescribeEntry(*entry, listed, allocator);
			}
			result.AddMember("game_list_entry", listed, allocator);
			return ToolResult::Structured(std::move(result));
		}

		const char* GetSourceName(CDVD_SourceType source)
		{
			switch (source)
			{
				case CDVD_SourceType::Iso:
					return "image";
				case CDVD_SourceType::Disc:
					return "drive";
				case CDVD_SourceType::NoDisc:
					return "none";
			}

			return "unknown";
		}

		const char* GetMediaName(s32 type)
		{
			switch (type)
			{
				case CDVD_TYPE_NODISC:
					return "none";
				case CDVD_TYPE_DETCT:
				case CDVD_TYPE_DETCTCD:
				case CDVD_TYPE_DETCTDVDS:
				case CDVD_TYPE_DETCTDVDD:
					return "detecting";
				case CDVD_TYPE_PSCD:
					return "ps1_cd";
				case CDVD_TYPE_PSCDDA:
					return "ps1_cd_with_audio";
				case CDVD_TYPE_PS2CD:
					return "ps2_cd";
				case CDVD_TYPE_PS2CDDA:
					return "ps2_cd_with_audio";
				case CDVD_TYPE_PS2DVD:
					return "ps2_dvd";
				case CDVD_TYPE_CDDA:
					return "audio_cd";
				case CDVD_TYPE_DVDV:
					return "dvd_video";
				case CDVD_TYPE_ILLEGAL:
					return "illegal";
				default:
					return "unknown";
			}
		}

		// The tray the emulated console sees. A disc change opens it for about a
		// second so the game notices the new disc.
		const char* GetTrayName(TrayStates tray)
		{
			switch (tray)
			{
				case CDVD_DISC_ENGAGED:
					return "closed";
				case CDVD_DISC_DETECTING:
					return "detecting";
				case CDVD_DISC_SEEKING:
					return "seeking";
				case CDVD_DISC_EJECT:
					return "ejecting";
				case CDVD_DISC_OPEN:
					return "open";
			}

			return "unknown";
		}

		struct DiscInfo
		{
			VMState state = VMState::Shutdown;
			CDVD_SourceType source = CDVD_SourceType::NoDisc;
			std::string path, serial, title, version, elf;
			s32 media = CDVD_TYPE_NODISC;
			std::optional<u32> sectors;
			TrayStates tray = CDVD_DISC_ENGAGED;
			u32 crc = 0;
		};

		// On the CPU thread, with a virtual machine.
		void ReadDisc(DiscInfo* info)
		{
			info->state = VMManager::GetState();
			info->source = CDVDsys_GetSourceType();
			info->tray = cdvd.Tray.trayState;

			// With the drive empty the emulator names the BIOS as what runs, and
			// keeps the executable of the disc that was taken out: neither is a disc.
			if (info->source != CDVD_SourceType::NoDisc)
			{
				info->path = CDVDsys_GetFile(info->source);
				info->serial = VMManager::GetDiscSerial();
				info->title = VMManager::GetTitle(false);
				info->version = VMManager::GetDiscVersion();
				info->elf = VMManager::GetDiscELF();
				info->crc = VMManager::GetDiscCRC();

				// The same queries the emulated drive makes: the cached disc type
				// and the size of the medium, with no sector read.
				info->media = DoCDVDdetectDiskType();
				cdvdTD td = {};
				if (CDVD && CDVD->getTD(0, &td) == 0)
					info->sectors = td.lsn;
			}
		}

		void WriteDisc(const DiscInfo& info, rapidjson::Document& result)
		{
			Allocator& allocator = result.GetAllocator();
			AddString(result, "state", GetVMStateName(info.state), allocator);
			AddString(result, "source", GetSourceName(info.source), allocator);
			AddString(result, "path", info.path, allocator);
			AddString(result, "media", GetMediaName(info.media), allocator);
			AddString(result, "tray", GetTrayName(info.tray), allocator);
			if (info.sectors.has_value())
				result.AddMember("sectors", info.sectors.value(), allocator);
			else
				result.AddMember("sectors", Value(rapidjson::kNullType), allocator);

			if (info.source == CDVD_SourceType::Iso && !info.path.empty())
			{
				const s64 size = FileSystem::GetPathFileSize(info.path.c_str());
				if (size >= 0)
					result.AddMember("file_size_bytes", static_cast<int64_t>(size), allocator);
			}

			AddString(result, "serial", info.serial, allocator);
			AddString(result, "title", info.title, allocator);
			AddString(result, "version", info.version, allocator);
			AddString(result, "executable", info.elf, allocator);
			AddString(result, "crc", FormatCRC(info.crc), allocator);
		}

		ToolResult GetDiscInfo(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			DiscInfo info;
			const bool ran = server.RunOnCPUThread([&info]() {
				info.state = VMManager::GetState();
				if (IsControllable(info.state))
					ReadDisc(&info);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!IsControllable(info.state))
				return NotControllable(info.state);

			rapidjson::Document result(rapidjson::kObjectType);
			WriteDisc(info, result);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult SetDisc(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"path", "eject"}))
				return std::move(*refused);

			std::optional<std::string> path;
			std::optional<bool> eject;
			if (std::optional<ToolResult> refused = ReadText(arguments, "path", &path))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadBoolean(arguments, "eject", &eject))
				return std::move(*refused);
			if (eject.has_value() && !eject.value())
				return ToolResult::Error("'eject' can only be true; leave it out to insert a disc with 'path'.");
			if (path.has_value() == eject.has_value())
				return ToolResult::Error("Give either 'path' (the disc image to insert) or 'eject': true.");
			if (path.has_value())
			{
				if (std::optional<ToolResult> refused = CheckFilePath(*path, "path"))
					return std::move(*refused);
			}

			VMState before = VMState::Shutdown;
			bool changed = false;
			DiscInfo info;
			const bool ran = server.RunOnCPUThread([&]() {
				before = VMManager::GetState();
				if (!IsControllable(before))
					return;

				if (path.has_value())
					changed = VMManager::ChangeDisc(CDVD_SourceType::Iso, *path);
				else
					changed = VMManager::ChangeDisc(CDVD_SourceType::NoDisc, std::string());
				ReadDisc(&info);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!IsControllable(before))
				return NotControllable(before);
			if (!changed)
			{
				return ToolResult::Error(fmt::format("PCSX2 could not open '{}' as a disc. The drive now holds: {}.",
					path.value_or(std::string()), info.path.empty() ? std::string("no disc") : info.path));
			}

			rapidjson::Document result(rapidjson::kObjectType);
			WriteDisc(info, result);
			return ToolResult::Structured(std::move(result));
		}
	} // namespace

	void RegisterGameTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"list_games",
			"List known games",
			"Lists the games in PCSX2's game list: the disc images and executables found in the folders chosen in its "
			"settings, scanned when the emulator starts and when its window refreshes the list (this tool does not "
			"rescan). Each game has 'path', 'serial', 'title', 'title_en' (the English title when the database has "
			"one), 'crc' (8 hexadecimal digits), 'type' (PS2 Disc, PS1 Disc or ELF), 'region', 'compatibility' (from "
			"PCSX2's game database) and 'size_bytes'. 'filter' keeps the games whose title, serial or file name "
			"contains it, ignoring case. 'offset' and 'limit' page through a long list. Answers 'total' (games in the "
			"list), 'matched' (games that pass the filter), 'offset' and 'games'. A game is started with boot, by its "
			"'path' or its 'serial'. Works with or without a game running.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("filter":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Text to look for in title, serial or file name."}},)"
						R"("offset":{{"type":"integer","minimum":0,"maximum":1000000,"default":0,)"
						R"("description":"How many matching games to skip."}},)"
						R"("limit":{{"type":"integer","minimum":1,"maximum":{},"default":{},)"
						R"("description":"Most games to answer."}}}},)"
						R"("additionalProperties":false}})",
				MAX_TEXT_ARGUMENT, MAX_GAME_PAGE, DEFAULT_GAME_PAGE),
			[](const Value& arguments) { return ListGames(arguments); },
		});

		tools.push_back({
			"boot",
			"Boot a game",
			"Starts a new virtual machine with a game, when none exists (get_status 'state' shutdown). Give 'path', "
			"the absolute path of a disc image (ISO, CHD, CSO, ...) or PS2 executable, or 'serial', a game of the "
			"game list (list_games), with 'crc' to choose between entries that share a serial. 'fast_boot' true "
			"skips the BIOS start-up screens, false shows them; left out, the emulator's setting decides. The image "
			"is only read. Answers once the machine is running: 'state', 'title', 'serial', 'disc_crc' and "
			"'disc_path'; the game's own executable starts a moment later (get_status shows 'current_crc' equal to "
			"'disc_crc' then). Fails, with the emulator's reason, when the file cannot be booted, no BIOS is set up, "
			"or a machine already exists (shutdown first, or set_disc to swap the disc of the running one).",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("path":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Absolute path of the disc image or executable."}},)"
						R"("serial":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Serial of a game in the game list, for example SLUS-20002."}},)"
						R"("crc":{{"type":"string","pattern":"^[0-9A-Fa-f]{{1,8}}$",)"
						R"("description":"CRC of the game list entry, as list_games writes it."}},)"
						R"("fast_boot":{{"type":"boolean","description":"Skip the BIOS start-up screens."}}}},)"
						R"("additionalProperties":false}})",
				MAX_TEXT_ARGUMENT, MAX_TEXT_ARGUMENT),
			[&server](const Value& arguments) { return Boot(server, arguments); },
		});

		tools.push_back({
			"get_game_info",
			"Running game",
			"Describes the game of the current virtual machine: 'title', 'title_en', 'serial', 'version' (from the "
			"disc's boot configuration), 'disc_crc' and 'current_crc' (CRC of the disc's boot executable and of the "
			"executable running now, 8 hexadecimal digits), 'disc_path', 'disc_executable' (the boot executable on the "
			"disc, for example cdrom0:\\SCUS_971.02;1) and 'running_executable'. 'database' is PCSX2's game database "
			"entry for the serial ('name', 'name_en', 'region', 'compatibility'), null when it has none; "
			"'game_list_entry' is the disc's entry in the game list, as list_games describes it, null when the list "
			"does not hold it. Fails when no game is running. Takes no arguments.",
			{},
			[&server](const Value& arguments) { return GetGameInfo(server, arguments); },
		});

		tools.push_back({
			"get_disc_info",
			"Disc in the drive",
			"Describes the disc in the emulated DVD drive of the running virtual machine: 'source' (image, drive for "
			"a physical drive, none), 'path' of the image or drive, 'media' as the emulated drive reports it "
			"(ps2_dvd, ps2_cd, ps2_cd_with_audio, ps1_cd, ps1_cd_with_audio, audio_cd, dvd_video, detecting, illegal, "
			"none, unknown), 'tray' as the console sees it (closed, open, ejecting, detecting, seeking), 'sectors' "
			"(size of the medium in sectors, null when unknown), 'file_size_bytes' for an image, and the disc's "
			"'serial', 'title', 'version', 'executable' (its boot executable) and 'crc' (8 hexadecimal digits), empty "
			"texts and 00000000 when the drive is empty. Reads no sector of the disc. Fails when no game is running. Takes no arguments.",
			{},
			[&server](const Value& arguments) { return GetDiscInfo(server, arguments); },
		});

		tools.push_back({
			"set_disc",
			"Change the disc",
			"Swaps the disc in the emulated DVD drive of the running virtual machine, as the emulator's Change Disc "
			"does, without restarting it: 'path' inserts the disc image at that absolute path, 'eject': true leaves "
			"the drive empty. The console sees its tray open for about a second and then the new disc, which is how "
			"multi-disc games are told to go on. The image is only read. When the new image cannot be opened the "
			"answer is an error and the drive goes back to the disc it had. Answers the disc now in the drive, as "
			"get_disc_info does. Works while a game is running or paused.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("path":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Absolute path of the disc image to insert."}},)"
						R"("eject":{{"type":"boolean","enum":[true],"description":"Remove the disc and leave the drive empty."}}}},)"
						R"("minProperties":1,"maxProperties":1,"additionalProperties":false}})",
				MAX_TEXT_ARGUMENT),
			[&server](const Value& arguments) { return SetDisc(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the game tools: {}", error));
	}
} // namespace MCP
