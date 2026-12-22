// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "Host.h"
#include "INISettingsInterface.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

#include <algorithm>
#include <initializer_list>
#include <list>
#include <mutex>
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

		constexpr size_t MAX_NAME_ARGUMENT = 256;
		constexpr size_t MAX_VALUE_ARGUMENT = 4096;

		// Keys this server does not change, compared ignoring case as the ini
		// file does. Each one can switch the server off or move it to another
		// port, which would cut the client off in the middle of its own request:
		// the server's own switch and port, and RetroAchievements hardcore mode,
		// which turns the server off while it is active.
		struct ProtectedKey
		{
			std::string_view section;
			std::string_view key;
		};
		constexpr ProtectedKey PROTECTED_KEYS[] = {
			{"EmuCore", "EnableMCP"},
			{"EmuCore", "MCPPort"},
			{"Achievements", "Enabled"},
			{"Achievements", "ChallengeMode"},
		};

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

		bool HasControlCharacter(std::string_view text)
		{
			return std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
		}

		bool IsProtected(std::string_view section, std::string_view key)
		{
			return std::any_of(std::begin(PROTECTED_KEYS), std::end(PROTECTED_KEYS), [&](const ProtectedKey& entry) {
				return StringUtil::compareNoCase(entry.section, section) && StringUtil::compareNoCase(entry.key, key);
			});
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

		// A section or key name: 1 to MAX_NAME_ARGUMENT characters, all on one
		// line. A missing name is an error only when `required`.
		std::optional<ToolResult> ReadName(const Value& arguments, const char* name, bool required, std::optional<std::string>* text)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
			{
				if (required)
					return ToolResult::Error(fmt::format("'{}' is required.", name));
				return std::nullopt;
			}

			if (!it->value.IsString() || it->value.GetStringLength() == 0 || it->value.GetStringLength() > MAX_NAME_ARGUMENT ||
				HasControlCharacter(StringOf(it->value)))
			{
				return ToolResult::Error(fmt::format("'{}' has to be a text of 1 to {} characters on one line.", name, MAX_NAME_ARGUMENT));
			}

			*text = std::string(StringOf(it->value));
			return std::nullopt;
		}

		// The new value as the ini file will hold it. true and false are written
		// the way PCSX2 writes its own switches, numbers in decimal.
		std::optional<ToolResult> ReadValue(const Value& arguments, std::string* text)
		{
			const auto it = arguments.FindMember("value");
			if (it == arguments.MemberEnd())
				return ToolResult::Error("'value' is required.");

			const Value& value = it->value;
			if (value.IsBool())
				*text = value.GetBool() ? "true" : "false";
			else if (value.IsInt64())
				*text = fmt::format("{}", value.GetInt64());
			else if (value.IsUint64())
				*text = fmt::format("{}", value.GetUint64());
			else if (value.IsDouble())
				*text = fmt::format("{}", value.GetDouble());
			else if (value.IsString() && value.GetStringLength() <= MAX_VALUE_ARGUMENT && !HasControlCharacter(StringOf(value)))
				*text = std::string(StringOf(value));
			else
			{
				return ToolResult::Error(fmt::format(
					"'value' has to be true, false, a number, or a text of at most {} characters on one line.", MAX_VALUE_ARGUMENT));
			}

			return std::nullopt;
		}

		// What a value in the ini file looks like, which is all the file says
		// about the type of a key.
		enum class ValueKind
		{
			Boolean,
			Integer,
			Number,
			Text,
		};

		ValueKind KindOf(std::string_view text)
		{
			if (StringUtil::compareNoCase(text, "true") || StringUtil::compareNoCase(text, "false"))
				return ValueKind::Boolean;

			if (!text.empty())
			{
				std::string_view rest;
				if (StringUtil::FromChars<s64>(text, 10, &rest).has_value() && rest.empty())
					return ValueKind::Integer;
				if (StringUtil::FromChars<double>(text, &rest).has_value() && rest.empty())
					return ValueKind::Number;
			}

			return ValueKind::Text;
		}

		// A new value has to look like the one it replaces, so that a switch
		// stays a switch and a number a number. A whole number may replace a
		// number with a fraction; anything may replace a text.
		bool Fits(ValueKind old_kind, ValueKind new_kind)
		{
			switch (old_kind)
			{
				case ValueKind::Boolean:
					return (new_kind == ValueKind::Boolean);
				case ValueKind::Integer:
					return (new_kind == ValueKind::Integer);
				case ValueKind::Number:
					return (new_kind == ValueKind::Integer || new_kind == ValueKind::Number);
				case ValueKind::Text:
					return true;
			}

			return false;
		}

		const char* KindName(ValueKind kind)
		{
			switch (kind)
			{
				case ValueKind::Boolean:
					return "true or false";
				case ValueKind::Integer:
					return "a whole number";
				case ValueKind::Number:
					return "a number";
				case ValueKind::Text:
					return "a text";
			}

			return "a text";
		}

		// The values of one key, in file order: a key can appear more than once
		// in a section (a list such as the game list folders). Settings lock held.
		std::vector<std::string> ValuesOf(const std::vector<std::pair<std::string, std::string>>& entries, std::string_view key)
		{
			std::vector<std::string> values;
			for (const auto& [name, value] : entries)
			{
				if (StringUtil::compareNoCase(name, key))
					values.push_back(value);
			}
			return values;
		}

		// The key as the file spells it, for a key matched without regard to
		// case. Settings lock held.
		std::string StoredKeyName(const std::vector<std::pair<std::string, std::string>>& entries, const std::string& key)
		{
			for (const auto& [name, value] : entries)
			{
				if (StringUtil::compareNoCase(name, key))
					return name;
			}
			return key;
		}

		// The section as the file spells it. The settings interface has no list
		// of its sections, so the name comes from the file as last saved.
		// Settings lock held.
		std::string StoredSectionName(const SettingsInterface* base, const std::string& section)
		{
			const INISettingsInterface* ini = dynamic_cast<const INISettingsInterface*>(base);
			if (!ini)
				return section;
			const std::optional<std::string> data = FileSystem::ReadFileToString(ini->GetFileName().c_str());
			CSimpleIniA file(false, true, true);
			if (!data.has_value() || file.LoadData(data->data(), data->size()) < 0)
				return section;
			CSimpleIniA::TNamesDepend names;
			file.GetAllSections(names);
			for (const CSimpleIniA::Entry& name : names)
			{
				if (StringUtil::compareNoCase(name.pItem, section))
					return name.pItem;
			}
			return section;
		}

		// The value the emulator uses for a key: the base setting, unless the
		// running game's own settings or an input profile override it.
		std::string EffectiveValue(const std::string& section, const std::string& key)
		{
			return Host::GetStringSettingValue(section.c_str(), key.c_str(), "");
		}

		ToolResult NoBaseSettings()
		{
			return ToolResult::Error("The emulator has no settings file loaded.");
		}

		ToolResult NoSection(const std::string& section)
		{
			return ToolResult::Error(fmt::format(
				"PCSX2.ini has no section '{}'. list_setting_sections lists the sections there are.", Clip(section)));
		}

		ToolResult NoKey(const std::string& section, const std::string& key)
		{
			return ToolResult::Error(fmt::format(
				"Section '{}' of PCSX2.ini has no key '{}'. get_setting with only 'section' lists its keys.", Clip(section), Clip(key)));
		}

		ToolResult ListSettingSections(const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			rapidjson::Document result(rapidjson::kObjectType);
			Allocator& allocator = result.GetAllocator();
			Value sections(rapidjson::kArrayType);
			std::string path;
			{
				auto lock = Host::GetSettingsLock();
				const INISettingsInterface* ini = dynamic_cast<const INISettingsInterface*>(Host::Internal::GetBaseSettingsLayer());
				if (!ini)
					return NoBaseSettings();

				// The settings interface has no list of its sections, so their
				// names and order come from the file as last saved (saving replaces
				// the file at once, under this lock). The keys are counted in the
				// settings the emulator holds now.
				path = ini->GetFileName();
				const std::optional<std::string> data = FileSystem::ReadFileToString(path.c_str());
				CSimpleIniA file(false, true, true);
				if (!data.has_value() || file.LoadData(data->data(), data->size()) < 0)
					return ToolResult::Error(fmt::format("PCSX2 could not read its settings file '{}'.", path));

				CSimpleIniA::TNamesDepend names;
				file.GetAllSections(names);
				names.sort(CSimpleIniA::Entry::LoadOrder());
				for (const CSimpleIniA::Entry& name : names)
				{
					const size_t count = ini->GetKeyValueList(name.pItem).size();
					if (count == 0)
						continue;

					Value entry(rapidjson::kObjectType);
					AddString(entry, "name", name.pItem, allocator);
					entry.AddMember("keys", static_cast<uint64_t>(count), allocator);
					sections.PushBack(entry, allocator);
				}
			}

			AddString(result, "file", path, allocator);
			result.AddMember("count", sections.Size(), allocator);
			result.AddMember("sections", sections, allocator);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult GetSetting(const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"section", "key"}))
				return std::move(*refused);

			std::optional<std::string> section, key;
			if (std::optional<ToolResult> refused = ReadName(arguments, "section", true, &section))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadName(arguments, "key", false, &key))
				return std::move(*refused);

			std::vector<std::pair<std::string, std::string>> entries;
			{
				auto lock = Host::GetSettingsLock();
				const SettingsInterface* base = Host::Internal::GetBaseSettingsLayer();
				if (!base)
					return NoBaseSettings();
				entries = base->GetKeyValueList(section->c_str());
			}
			if (entries.empty())
				return NoSection(*section);

			rapidjson::Document result(rapidjson::kObjectType);
			Allocator& allocator = result.GetAllocator();
			AddString(result, "section", *section, allocator);

			if (!key.has_value())
			{
				// Every key of the section, a key that repeats as a list.
				Value keys(rapidjson::kObjectType);
				for (const auto& [name, value] : entries)
				{
					auto it = keys.FindMember(Value(rapidjson::StringRef(name.c_str(), name.size())));
					if (it == keys.MemberEnd())
					{
						keys.AddMember(Value(name.c_str(), static_cast<rapidjson::SizeType>(name.size()), allocator),
							Value(value.c_str(), static_cast<rapidjson::SizeType>(value.size()), allocator), allocator);
						continue;
					}

					if (!it->value.IsArray())
					{
						Value first(std::move(it->value));
						it->value.SetArray();
						it->value.PushBack(first, allocator);
					}
					it->value.PushBack(Value(value.c_str(), static_cast<rapidjson::SizeType>(value.size()), allocator), allocator);
				}
				result.AddMember("count", keys.MemberCount(), allocator);
				result.AddMember("keys", keys, allocator);
				return ToolResult::Structured(std::move(result));
			}

			const std::vector<std::string> values = ValuesOf(entries, *key);
			if (values.empty())
				return NoKey(*section, *key);

			AddString(result, "key", *key, allocator);
			AddString(result, "value", values.front(), allocator);
			if (values.size() > 1)
			{
				Value list(rapidjson::kArrayType);
				for (const std::string& value : values)
					list.PushBack(Value(value.c_str(), static_cast<rapidjson::SizeType>(value.size()), allocator), allocator);
				result.AddMember("values", list, allocator);
			}
			AddString(result, "effective_value", EffectiveValue(*section, *key), allocator);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult SetSetting(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"section", "key", "value"}))
				return std::move(*refused);

			std::optional<std::string> section, key;
			std::string value;
			if (std::optional<ToolResult> refused = ReadName(arguments, "section", true, &section))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadName(arguments, "key", true, &key))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadValue(arguments, &value))
				return std::move(*refused);
			if (IsProtected(*section, *key))
			{
				return ToolResult::Error(fmt::format(
					"[{}] {} is not changed through this server: it can switch the server off or move it while the "
					"client is talking to it. Change it in PCSX2's settings.",
					Clip(*section), Clip(*key)));
			}

			// The change, the save and the reload run as one piece on the CPU
			// thread, which is where the emulator reloads its settings.
			std::optional<ToolResult> failure;
			std::string previous, effective;
			const bool ran = server.RunOnCPUThread([&]() {
				{
					auto lock = Host::GetSettingsLock();
					SettingsInterface* base = Host::Internal::GetBaseSettingsLayer();
					if (!base)
					{
						failure = NoBaseSettings();
						return;
					}

					const std::vector<std::pair<std::string, std::string>> entries = base->GetKeyValueList(section->c_str());
					if (entries.empty())
					{
						failure = NoSection(*section);
						return;
					}

					const std::vector<std::string> values = ValuesOf(entries, *key);
					if (values.empty())
					{
						failure = NoKey(*section, *key);
						return;
					}
					if (values.size() > 1)
					{
						failure = ToolResult::Error(fmt::format(
							"[{}] {} holds a list of {} values; this tool changes only keys with one value.",
							Clip(*section), Clip(*key), values.size()));
						return;
					}

					previous = values.front();
					// The file keeps the spelling it has: writing under the
					// client's spelling would replace the line with it.
					*key = StoredKeyName(entries, *key);
					*section = StoredSectionName(base, *section);
					const ValueKind old_kind = KindOf(previous);
					if (!Fits(old_kind, KindOf(value)))
					{
						failure = ToolResult::Error(fmt::format("[{}] {} holds {} ('{}'); '{}' is not one.",
							Clip(*section), Clip(*key), KindName(old_kind), Clip(previous), Clip(value)));
						return;
					}

					base->SetStringValue(section->c_str(), key->c_str(), value.c_str());

					Error error;
					if (!base->Save(&error))
					{
						base->SetStringValue(section->c_str(), key->c_str(), previous.c_str());
						failure = ToolResult::Error(fmt::format(
							"PCSX2 could not save its settings file, the key keeps '{}': {}", Clip(previous), error.GetDescription()));
						return;
					}
				}

				// Outside the lock: reloading takes it again.
				VMManager::ApplySettings();
				effective = EffectiveValue(*section, *key);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (failure.has_value())
				return std::move(*failure);

			rapidjson::Document result(rapidjson::kObjectType);
			Allocator& allocator = result.GetAllocator();
			AddString(result, "section", *section, allocator);
			AddString(result, "key", *key, allocator);
			AddString(result, "previous_value", previous, allocator);
			AddString(result, "value", value, allocator);
			AddString(result, "effective_value", effective, allocator);
			result.AddMember("saved", true, allocator);
			result.AddMember("applied", true, allocator);
			return ToolResult::Structured(std::move(result));
		}
	} // namespace

	void RegisterConfigTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"list_setting_sections",
			"List settings sections",
			"Lists the sections of PCSX2's main settings file (PCSX2.ini in the 'inis' folder of the emulator's data "
			"folder), in file order. Each section has 'name' (for example EmuCore, EmuCore/GS, SPU2/Output, Pad1) and "
			"'keys', how many entries it holds. Answers 'file' (the path of PCSX2.ini), 'count' and 'sections'. "
			"get_setting with only 'section' shows the keys of one. Per-game settings files are not included. Works "
			"with or without a game running. Takes no arguments.",
			{},
			[](const Value& arguments) { return ListSettingSections(arguments); },
		});

		tools.push_back({
			"get_setting",
			"Read a setting",
			"Reads PCSX2's main settings (PCSX2.ini). With 'section' and 'key' it answers 'value', the text the file "
			"holds (true and false for switches, numbers in decimal), 'values' as well when the key repeats as a list, "
			"and 'effective_value', what the emulator uses now: it differs when the running game's own settings or an "
			"input profile override the key. With only 'section' it answers 'keys', every key of the section with its "
			"value (a list for a key that repeats), and 'count'. Section and key names are not case-sensitive. Fails "
			"when the section or the key does not exist. Works with or without a game running.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("section":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Section of PCSX2.ini, as list_setting_sections names it."}},)"
						R"("key":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Key in the section. Left out, every key of the section is answered."}}}},)"
						R"("required":["section"],"additionalProperties":false}})",
				MAX_NAME_ARGUMENT, MAX_NAME_ARGUMENT),
			[](const Value& arguments) { return GetSetting(arguments); },
		});

		tools.push_back({
			"set_setting",
			"Change a setting",
			"Changes a key that already exists in PCSX2's main settings (PCSX2.ini), saves the file and has the "
			"emulator reload its settings at once, as its settings window does: most keys take effect immediately, "
			"some only when the next game boots or when PCSX2 restarts, and a key the running game's own settings "
			"override keeps that game's value until it stops. 'value' is true or false, a number, or a text; it has to "
			"look like the value it replaces (a switch stays true or false, a whole number stays whole). Section and "
			"key names are not case-sensitive. Never creates a section or a key, never changes a key that holds a "
			"list, and refuses the keys that could switch this server off or move it: [EmuCore] EnableMCP and "
			"MCPPort, [Achievements] Enabled and ChallengeMode. Answers 'previous_value', 'value', 'effective_value' "
			"(what the emulator uses now, as get_setting does), 'saved' and 'applied'. Works with or without a game "
			"running.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("section":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Section of PCSX2.ini, as list_setting_sections names it."}},)"
						R"("key":{{"type":"string","minLength":1,"maxLength":{},)"
						R"("description":"Existing key in the section."}},)"
						R"("value":{{"type":["boolean","number","string"],)"
						R"("description":"New value; a text is at most {} characters on one line."}}}},)"
						R"("required":["section","key","value"],"additionalProperties":false}})",
				MAX_NAME_ARGUMENT, MAX_NAME_ARGUMENT, MAX_VALUE_ARGUMENT),
			[&server](const Value& arguments) { return SetSetting(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the settings tools: {}", error));
	}
} // namespace MCP
