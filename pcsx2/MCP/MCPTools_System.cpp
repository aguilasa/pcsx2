// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "BuildVersion.h"
#include "VMManager.h"

#include "common/Console.h"

#include "fmt/format.h"

#include <string>
#include <string_view>
#include <utility>

namespace MCP
{
	namespace
	{
		using rapidjson::Value;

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

		void AddString(rapidjson::Document& document, const char* key, std::string_view text)
		{
			document.AddMember(rapidjson::StringRef(key),
				Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), document.GetAllocator()), document.GetAllocator());
		}

		// CRCs are written the way the rest of PCSX2 shows them.
		std::string FormatCRC(u32 crc)
		{
			return fmt::format("{:08X}", crc);
		}

		struct Status
		{
			VMState state = VMState::Shutdown;
			std::string title;
			std::string serial;
			std::string disc_version;
			u32 disc_crc = 0;
			u32 current_crc = 0;
		};

		// All of it is written by the CPU thread, and the CRC of the running
		// executable has no lock of its own, so it is read there: one consistent
		// picture, not six values read while a game is being started.
		ToolResult GetStatus(const MCPServer& server)
		{
			Status status;
			const bool ran = server.RunOnCPUThread([&status]() {
				status.state = VMManager::GetState();
				status.title = VMManager::GetTitle(true);
				status.serial = VMManager::GetDiscSerial();
				status.disc_version = VMManager::GetDiscVersion();
				status.disc_crc = VMManager::GetDiscCRC();
				status.current_crc = VMManager::GetCurrentCRC();
			});
			if (!ran)
				return CPUThreadUnavailable();

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, "state", GetVMStateName(status.state));
			AddString(result, "title", status.title);
			AddString(result, "serial", status.serial);
			AddString(result, "disc_version", status.disc_version);
			AddString(result, "disc_crc", FormatCRC(status.disc_crc));
			AddString(result, "current_crc", FormatCRC(status.current_crc));
			AddString(result, "emulator_version", BuildVersion::GitRev);
			return ToolResult::Structured(std::move(result));
		}
	} // namespace

	void RegisterSystemTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"get_status",
			"Emulator status",
			"Reports what PCSX2 is doing right now. 'state' is one of: shutdown (no game is loaded and no virtual "
			"machine exists), initializing, running, paused, resetting, stopping. 'title' and 'serial' (for example "
			"SLUS-20002) identify the disc and 'disc_version' is the version its boot configuration declares (for example "
			"1.10); all three are empty strings when there is none. 'disc_crc' is the CRC of the "
			"disc's boot executable and 'current_crc' the CRC of the executable that is running, both as 8 hexadecimal "
			"digits, 00000000 when unknown; they differ while the BIOS is still starting the game. 'emulator_version' "
			"is the PCSX2 build. Takes no arguments and changes nothing.",
			{},
			[&server](const Value&) { return GetStatus(server); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the system tools: {}", error));
	}
} // namespace MCP
