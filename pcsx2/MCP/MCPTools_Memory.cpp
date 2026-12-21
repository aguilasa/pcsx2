// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "IopMem.h"
#include "MTVU.h"
#include "R3000A.h"
#include "R5900.h"
#include "VMManager.h"
#include "vtlb.h"

#include "common/Console.h"

#include "fmt/format.h"

#include <algorithm>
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

		// Memory of the EE and of the IOP, reached through each CPU's own address
		// space as its code sees it.
		//
		// Only plain memory is touched: RAM, scratchpad, VU memory and the like,
		// copied with the same page-safe routines the debugger uses. Addresses
		// served by a hardware handler (I/O registers, unmapped space) are
		// refused instead of being read or written, so a call never has the side
		// effects of a register access and never faults. The BIOS ROM is not
		// writable.
		//
		// Everything runs on the CPU thread, while the machine is running (at a
		// frame boundary) or paused. After a write the recompilers drop any code
		// they had translated from the bytes that changed.

		// Most bytes one call reads or writes.
		constexpr u32 MAX_LENGTH = 4096;

		// Accesses are split at this boundary so that a failure names the first
		// unreachable address.
		constexpr u32 PAGE_SIZE = 0x1000;

		enum class CPU
		{
			EE,
			IOP,
		};

		const char* CPUName(CPU cpu)
		{
			return (cpu == CPU::EE) ? "ee" : "iop";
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

		bool HasMachine(VMState state)
		{
			return (state == VMState::Running || state == VMState::Paused);
		}

		ToolResult NoMachine(VMState state)
		{
			if (state == VMState::Shutdown)
				return ToolResult::Error("No game is running: start one first.");

			return ToolResult::Error(fmt::format(
				"The virtual machine is {}; memory is reachable only while it is running or paused. Try again shortly.",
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

		std::optional<ToolResult> RejectUnknownArguments(const Value& arguments, std::initializer_list<std::string_view> known)
		{
			for (auto it = arguments.MemberBegin(); it != arguments.MemberEnd(); ++it)
			{
				const std::string_view name = StringOf(it->name);
				if (std::find(known.begin(), known.end(), name) == known.end())
					return ToolResult::Error(fmt::format("Unknown argument '{}'.", Clip(name)));
			}
			return std::nullopt;
		}

		std::optional<ToolResult> ReadString(const Value& arguments, const char* name, bool required, std::optional<std::string_view>* text)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
			{
				if (required)
					return ToolResult::Error(fmt::format("Missing argument '{}'.", name));
				text->reset();
				return std::nullopt;
			}
			if (!it->value.IsString())
				return ToolResult::Error(fmt::format("'{}' has to be a string.", name));

			*text = StringOf(it->value);
			return std::nullopt;
		}

		// Reads the whole number argument `name`. Absent is left to the caller
		// when `required` is false.
		std::optional<ToolResult> ReadInteger(const Value& arguments, const char* name, bool required, std::optional<s64>* number)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
			{
				if (required)
					return ToolResult::Error(fmt::format("Missing argument '{}'.", name));
				number->reset();
				return std::nullopt;
			}
			if (!it->value.IsInt64())
				return ToolResult::Error(fmt::format("'{}' has to be a whole number.", name));

			*number = it->value.GetInt64();
			return std::nullopt;
		}

		std::optional<ToolResult> ReadCPU(const Value& arguments, CPU* cpu)
		{
			std::optional<std::string_view> text;
			if (std::optional<ToolResult> refused = ReadString(arguments, "cpu", true, &text))
				return refused;

			if (*text == "ee")
				*cpu = CPU::EE;
			else if (*text == "iop")
				*cpu = CPU::IOP;
			else
				return ToolResult::Error(fmt::format("Unknown cpu '{}': it has to be \"ee\" or \"iop\".", Clip(*text)));
			return std::nullopt;
		}

		int HexDigit(char c)
		{
			if (c >= '0' && c <= '9')
				return c - '0';
			if (c >= 'a' && c <= 'f')
				return c - 'a' + 10;
			if (c >= 'A' && c <= 'F')
				return c - 'A' + 10;
			return -1;
		}

		// Parses "0x" followed by 1 to max_digits hexadecimal digits.
		std::optional<ToolResult> ParseHexNumber(std::string_view text, const char* name, size_t max_digits, u64* number)
		{
			if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X'))
			{
				return ToolResult::Error(fmt::format(
					"'{}' has to be a hexadecimal string starting with 0x, such as \"0x00100000\" (at most {} digits).",
					name, max_digits));
			}

			const std::string_view digits = text.substr(2);
			if (digits.size() > max_digits)
				return ToolResult::Error(fmt::format("'{}' has {} hexadecimal digits; at most {} are allowed.", name, digits.size(), max_digits));

			u64 result = 0;
			for (const char c : digits)
			{
				const int digit = HexDigit(c);
				if (digit < 0)
					return ToolResult::Error(fmt::format("'{}' has a character that is not a hexadecimal digit: '{}'.", name, Clip(text)));
				result = (result << 4) | static_cast<u64>(digit);
			}

			*number = result;
			return std::nullopt;
		}

		std::optional<ToolResult> ReadAddress(const Value& arguments, u32* address)
		{
			std::optional<std::string_view> text;
			if (std::optional<ToolResult> refused = ReadString(arguments, "address", true, &text))
				return refused;

			u64 number = 0;
			if (std::optional<ToolResult> refused = ParseHexNumber(*text, "address", 8, &number))
				return refused;

			*address = static_cast<u32>(number);
			return std::nullopt;
		}

		// Width in bits of the values: 8, 16, 32 or 64.
		std::optional<ToolResult> ReadWidth(const Value& arguments, bool required, u32* width)
		{
			std::optional<s64> number;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "width", required, &number))
				return refused;
			if (!number.has_value())
				return std::nullopt;

			if (*number != 8 && *number != 16 && *number != 32 && *number != 64)
				return ToolResult::Error(fmt::format("'width' is {}; it has to be 8, 16, 32 or 64 (bits).", *number));

			*width = static_cast<u32>(*number);
			return std::nullopt;
		}

		std::optional<ToolResult> CheckRange(u32 address, u32 length, u32 width)
		{
			const u32 unit = width / 8;
			if ((address % unit) != 0)
				return ToolResult::Error(fmt::format("'address' 0x{:08x} is not aligned to the {}-bit width: it has to be a multiple of {}.", address, width, unit));
			if ((length % unit) != 0)
				return ToolResult::Error(fmt::format("'length' {} is not a whole number of {}-bit values: it has to be a multiple of {}.", length, width, unit));
			if (static_cast<u64>(address) + length > 0x100000000ull)
				return ToolResult::Error(fmt::format("The range 0x{:08x} + {} bytes goes past the end of the 32-bit address space.", address, length));
			return std::nullopt;
		}

		// IOP addresses repeat every 512 MB (kuseg, kseg0, kseg1).
		u32 IOPAddress(u32 address)
		{
			return address & 0x1fffffff;
		}

		// The IOP's tables map its hardware registers, the parallel port and the
		// SIF registers as plain pages; they are left alone like the EE's.
		bool IsIOPDevice(u32 address)
		{
			const u32 page = IOPAddress(address) >> 16;
			return (page == 0x1f80 || page == 0x1f00 || page == 0x1d00);
		}

		bool IsROM(u32 address)
		{
			const u32 physical = address & 0x1fffffff;
			return (physical >= 0x1e000000 && physical < 0x20000000);
		}

		// VU1 may run on its own thread; its memory is touched once that thread
		// has finished the work it was given.
		void SyncVU1(CPU cpu, u32 address, u32 length)
		{
			if (cpu != CPU::EE || !THREAD_VU1)
				return;
			const u64 end = static_cast<u64>(address) + length;
			if (address < 0x11010000u && end > 0x11000000u)
				vu1Thread.WaitVU();
		}

		// On the CPU thread. Returns the first address that could not be read,
		// or nothing when every byte was read.
		std::optional<u32> ReadBytes(CPU cpu, u32 address, u8* data, u32 length)
		{
			u32 done = 0;
			while (done < length)
			{
				const u32 at = address + done;
				const u32 chunk = std::min(PAGE_SIZE - (at % PAGE_SIZE), length - done);
				const bool ok = (cpu == CPU::EE) ? vtlb_memSafeReadBytes(at, data + done, chunk) :
												   (!IsIOPDevice(at) && iopMemSafeReadBytes(IOPAddress(at), data + done, chunk));
				if (!ok)
					return at;
				done += chunk;
			}
			return std::nullopt;
		}

		// On the CPU thread. Returns the first address that cannot be written
		// (checked before anything is written), or nothing when every byte was.
		std::optional<u32> WriteBytes(CPU cpu, u32 address, const u8* data, u32 length)
		{
			for (u32 done = 0; done < length;)
			{
				const u32 at = address + done;
				if (IsROM(at))
					return at;
				if (cpu == CPU::IOP && (IsIOPDevice(at) || !iopVirtMemW<u8>(IOPAddress(at))))
					return at;
				done += std::min(PAGE_SIZE - (at % PAGE_SIZE), length - done);
			}

			u32 done = 0;
			while (done < length)
			{
				const u32 at = address + done;
				const u32 chunk = std::min(PAGE_SIZE - (at % PAGE_SIZE), length - done);
				const bool ok = (cpu == CPU::EE) ? vtlb_memSafeWriteBytes(at, data + done, chunk) :
												   iopMemSafeWriteBytes(IOPAddress(at), data + done, chunk);
				if (!ok)
					return at;
				done += chunk;
			}

			// Code translated from the changed words is translated again.
			const u32 first_word = address & ~3u;
			const u32 words = static_cast<u32>(((static_cast<u64>(address) + length + 3) & ~3ull) - first_word) / 4;
			if (cpu == CPU::EE)
				Cpu->Clear(first_word, words);
			else
				psxCpu->Clear(IOPAddress(first_word), words);
			return std::nullopt;
		}

		ToolResult Unreachable(CPU cpu, u32 address, bool write)
		{
			if (write && IsROM(address))
				return ToolResult::Error(fmt::format("0x{:08x} is in the BIOS ROM, which is read-only.", address));

			return ToolResult::Error(fmt::format(
				"0x{:08x} on cpu \"{}\" cannot be {}: nothing is mapped there, or it belongs to hardware registers, which "
				"these tools do not touch. Nothing was {}.",
				address, CPUName(cpu), write ? "written" : "read", write ? "written" : "returned"));
		}

		std::string FormatBytes(const std::vector<u8>& data)
		{
			std::string text;
			text.reserve(data.size() * 2);
			for (const u8 byte : data)
				fmt::format_to(std::back_inserter(text), "{:02x}", byte);
			return text;
		}

		u64 LittleEndian(const u8* data, u32 bytes)
		{
			u64 value = 0;
			for (u32 i = bytes; i > 0; i--)
				value = (value << 8) | data[i - 1];
			return value;
		}

		void AddString(rapidjson::Document& document, Value& object, std::string_view key, std::string_view text)
		{
			auto& allocator = document.GetAllocator();
			object.AddMember(Value(key.data(), static_cast<rapidjson::SizeType>(key.size()), allocator),
				Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator), allocator);
		}

		ToolResult ReadMemory(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "address", "length", "width"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			u32 address = 0;
			if (std::optional<ToolResult> refused = ReadAddress(arguments, &address))
				return std::move(*refused);

			std::optional<s64> requested;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "length", true, &requested))
				return std::move(*refused);
			if (*requested < 1 || *requested > MAX_LENGTH)
				return ToolResult::Error(fmt::format("'length' is {}; read_memory reads from 1 to {} bytes per call.", *requested, MAX_LENGTH));
			const u32 length = static_cast<u32>(*requested);

			u32 width = 8;
			if (std::optional<ToolResult> refused = ReadWidth(arguments, false, &width))
				return std::move(*refused);

			if (std::optional<ToolResult> refused = CheckRange(address, length, width))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			std::vector<u8> data(length);
			std::optional<u32> failed;
			const bool ran = server.RunOnCPUThread([&state, &data, &failed, cpu, address, length]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;

				SyncVU1(cpu, address, length);
				failed = ReadBytes(cpu, address, data.data(), length);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (failed.has_value())
				return Unreachable(cpu, *failed, false);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "address", fmt::format("0x{:08x}", address));
			result.AddMember("length", length, allocator);
			result.AddMember("width", width, allocator);
			AddString(result, result, "bytes", FormatBytes(data));
			if (width > 8)
			{
				const u32 unit = width / 8;
				Value values(rapidjson::kArrayType);
				for (u32 offset = 0; offset < length; offset += unit)
				{
					const std::string text = fmt::format("0x{:0{}x}", LittleEndian(data.data() + offset, unit), unit * 2);
					values.PushBack(Value(text.c_str(), static_cast<rapidjson::SizeType>(text.size()), allocator), allocator);
				}
				result.AddMember("values", values, allocator);
			}
			return ToolResult::Structured(std::move(result));
		}

		ToolResult WriteMemory(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "address", "bytes", "value", "width"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			u32 address = 0;
			if (std::optional<ToolResult> refused = ReadAddress(arguments, &address))
				return std::move(*refused);

			std::optional<std::string_view> bytes_text;
			std::optional<std::string_view> value_text;
			if (std::optional<ToolResult> refused = ReadString(arguments, "bytes", false, &bytes_text))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadString(arguments, "value", false, &value_text))
				return std::move(*refused);
			if (bytes_text.has_value() == value_text.has_value())
				return ToolResult::Error("Give either 'bytes' or 'value' (with 'width'), not both and not neither.");

			std::vector<u8> data;
			u32 width = 8;
			if (bytes_text.has_value())
			{
				if (arguments.HasMember("width"))
					return ToolResult::Error("'width' goes with 'value'; 'bytes' are written one byte at a time in the order given.");

				const std::string_view text = *bytes_text;
				if (text.empty() || (text.size() % 2) != 0)
				{
					return ToolResult::Error(fmt::format(
						"'bytes' has {} hexadecimal digits; it needs two per byte, such as \"deadbeef\" for 4 bytes.", text.size()));
				}
				if (text.size() / 2 > MAX_LENGTH)
				{
					return ToolResult::Error(fmt::format(
						"'bytes' holds {} bytes; write_memory writes at most {} bytes per call.", text.size() / 2, MAX_LENGTH));
				}
				data.reserve(text.size() / 2);
				for (size_t i = 0; i < text.size(); i += 2)
				{
					const int high = HexDigit(text[i]);
					const int low = HexDigit(text[i + 1]);
					if (high < 0 || low < 0)
						return ToolResult::Error(fmt::format("'bytes' has a character that is not a hexadecimal digit: '{}'.", Clip(text)));
					data.push_back(static_cast<u8>((high << 4) | low));
				}
			}
			else
			{
				if (std::optional<ToolResult> refused = ReadWidth(arguments, true, &width))
					return std::move(*refused);

				u64 value = 0;
				if (std::optional<ToolResult> refused = ParseHexNumber(*value_text, "value", width / 4, &value))
					return std::move(*refused);

				for (u32 i = 0; i < width / 8; i++)
					data.push_back(static_cast<u8>(value >> (i * 8)));
			}

			const u32 length = static_cast<u32>(data.size());
			if (std::optional<ToolResult> refused = CheckRange(address, length, width))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			std::vector<u8> previous(length);
			std::vector<u8> after(length);
			std::optional<u32> failed;
			bool wrote = false;
			const bool ran = server.RunOnCPUThread([&state, &data, &previous, &after, &failed, &wrote, cpu, address, length]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;

				SyncVU1(cpu, address, length);
				failed = ReadBytes(cpu, address, previous.data(), length);
				if (failed.has_value())
					return;
				failed = WriteBytes(cpu, address, data.data(), length);
				if (failed.has_value())
					return;
				wrote = true;
				failed = ReadBytes(cpu, address, after.data(), length);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (!wrote)
				return Unreachable(cpu, *failed, true);
			if (failed.has_value())
				return ToolResult::Error(fmt::format("The bytes were written, but reading them back failed at 0x{:08x}.", *failed));

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "address", fmt::format("0x{:08x}", address));
			result.AddMember("length", length, allocator);
			AddString(result, result, "previous", FormatBytes(previous));
			AddString(result, result, "bytes", FormatBytes(after));
			return ToolResult::Structured(std::move(result));
		}
	} // namespace

	void RegisterMemoryTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"read_memory",
			"Read memory",
			"Reads 'length' bytes, 1 to 4096, starting at 'address' in the address space of 'cpu': \"ee\" (the Emotion "
			"Engine: main RAM at 0x00000000, its kseg0/kseg1 views at 0x80000000/0xa0000000, scratchpad at 0x70000000, "
			"VU memory at 0x11000000, the BIOS ROM at 0x1fc00000) or \"iop\" (the I/O processor: its RAM at 0x00000000, the BIOS ROM at "
			"0x1fc00000). "
			"Only plain memory is read; a range that touches unmapped space or hardware registers fails as a whole, "
			"naming the first such address. Answers 'bytes', two hexadecimal digits per byte in memory order. With "
			"'width' 16, 32 or 64 it also answers 'values', the range split into little-endian numbers of that many "
			"bits, each written as 0x and width/4 digits; 'address' and 'length' then have to be multiples of width/8. "
			"Works while the machine is running (a snapshot at a frame boundary) or paused; fails when no game is "
			"running. Changes nothing.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Whose address space."},)"
			R"("address":{"type":"string","pattern":"^0[xX][0-9a-fA-F]{1,8}$","description":"First byte, in hexadecimal."},)"
			R"("length":{"type":"integer","minimum":1,"maximum":4096,"description":"Number of bytes."},)"
			R"("width":{"type":"integer","enum":[8,16,32,64],"description":"Bits per value in 'values'. Default 8 (bytes only)."}},)"
			R"("required":["cpu","address","length"],"additionalProperties":false})",
			[&server](const Value& arguments) { return ReadMemory(server, arguments); },
		});

		tools.push_back({
			"write_memory",
			"Write memory",
			"Writes at 'address' in the address space of 'cpu' (\"ee\" or \"iop\", as in read_memory). Give either "
			"'bytes', a string of two hexadecimal digits per byte stored in the order given (\"0a0b\" puts 0x0a at "
			"'address' and 0x0b after it), at most 4096 bytes, or 'value', a 0x hexadecimal number of at most width/4 "
			"digits, together with 'width' 8, 16, 32 or 64, stored little-endian as the CPU would at an address that is "
			"a multiple of width/8. Only plain memory is written: if any byte of the range is unmapped, a hardware "
			"register or the BIOS ROM, nothing is written. Works while the machine is running (applied at a frame "
			"boundary) or paused. Answers the 'previous' bytes and the 'bytes' read back after the write.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Whose address space."},)"
			R"("address":{"type":"string","pattern":"^0[xX][0-9a-fA-F]{1,8}$","description":"First byte, in hexadecimal."},)"
			R"("bytes":{"type":"string","pattern":"^([0-9a-fA-F]{2}){1,4096}$","description":"Bytes in memory order."},)"
			R"("value":{"type":"string","pattern":"^0[xX][0-9a-fA-F]{1,16}$","description":"Number to store; needs 'width'."},)"
			R"("width":{"type":"integer","enum":[8,16,32,64],"description":"Bits of 'value'."}},)"
			R"("required":["cpu","address"],"additionalProperties":false})",
			[&server](const Value& arguments) { return WriteMemory(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the memory tools: {}", error));
	}
} // namespace MCP
