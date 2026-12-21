// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "DebugTools/BiosDebugData.h"
#include "DebugTools/Breakpoints.h"
#include "DebugTools/Debug.h"
#include "DebugTools/DebugInterface.h"
#include "DebugTools/DisassemblyManager.h"
#include "DebugTools/MIPSAnalyst.h"
#include "DebugTools/MipsStackWalk.h"
#include "DebugTools/SymbolGuardian.h"
#include "MTVU.h"
#include "R3000A.h"
#include "R5900.h"
#include "R5900OpcodeTables.h"
#include "VMManager.h"
#include "VU.h"

#include "common/Console.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace MCP
{
	namespace
	{
		using rapidjson::Value;

		// Registers of the EE (R5900 with its FPU, VU0 and VU1) and of the IOP
		// (R3000). Each register belongs to one category; a category is listed
		// in full by read_registers and a register is named by category and name
		// in write_register.
		//
		// Values travel as hexadecimal strings, "0x" and one digit per 4 bits of
		// the register, so the number of digits always tells the width.
		//
		// All reads and writes run on the CPU thread. Writes are refused unless
		// the machine is paused: a running machine is only reached at a vsync, in
		// the middle of the game's code, and a register changed there could be
		// overwritten or half applied. While paused the CPUs are outside their
		// execution loops and every register is in memory.

		enum class CPU
		{
			EE,
			IOP,
		};

		enum class Category
		{
			EEGpr,
			EESpecial,
			EECop0,
			EEFpu,
			VU0Float,
			VU0Integer,
			VU1Float,
			VU1Integer,
			IOPGpr,
			IOPSpecial,
		};

		struct CategoryInfo
		{
			Category category;
			CPU cpu;
			std::string_view name;
		};

		constexpr std::array<CategoryInfo, 10> CATEGORIES = {{
			{Category::EEGpr, CPU::EE, "gpr"},
			{Category::EESpecial, CPU::EE, "special"},
			{Category::EECop0, CPU::EE, "cop0"},
			{Category::EEFpu, CPU::EE, "fpu"},
			{Category::VU0Float, CPU::EE, "vu0_vf"},
			{Category::VU0Integer, CPU::EE, "vu0_vi"},
			{Category::VU1Float, CPU::EE, "vu1_vf"},
			{Category::VU1Integer, CPU::EE, "vu1_vi"},
			{Category::IOPGpr, CPU::IOP, "gpr"},
			{Category::IOPSpecial, CPU::IOP, "special"},
		}};

		// Position in the category -> what the debug interface or the register
		// file calls it.
		constexpr std::array<const char*, 3> SPECIAL_NAMES = {"pc", "hi", "lo"};

		// FPU: f00..f31, then these.
		constexpr int FPU_ACC = 32;
		constexpr int FPU_FCR0 = 33;
		constexpr int FPU_FCR31 = 34;

		// Vector units: vf00..vf31, then the accumulator.
		constexpr int VU_FLOAT_ACC = 32;

		struct ControlRegister
		{
			const char* name;
			int index; // In VURegs::VI.
		};

		// Integer side of the vector units: vi00..vi15, then these control
		// registers. VU0's include the COP2 control registers the EE reaches
		// through it; VU1 has the P register of its elementary function unit.
		constexpr std::array<ControlRegister, 11> VU0_CONTROL = {{
			{"status", REG_STATUS_FLAG},
			{"mac", REG_MAC_FLAG},
			{"clip", REG_CLIP_FLAG},
			{"r", REG_R},
			{"i", REG_I},
			{"q", REG_Q},
			{"tpc", REG_TPC},
			{"cmsar0", REG_CMSAR0},
			{"fbrst", REG_FBRST},
			{"vpu_stat", REG_VPU_STAT},
			{"cmsar1", REG_CMSAR1},
		}};
		constexpr std::array<ControlRegister, 8> VU1_CONTROL = {{
			{"status", REG_STATUS_FLAG},
			{"mac", REG_MAC_FLAG},
			{"clip", REG_CLIP_FLAG},
			{"r", REG_R},
			{"i", REG_I},
			{"q", REG_Q},
			{"p", REG_P},
			{"tpc", REG_TPC},
		}};
		constexpr int VU_INTEGER_COUNT = 16;

		const char* CPUName(CPU cpu)
		{
			return (cpu == CPU::EE) ? "ee" : "iop";
		}

		int RegisterCount(Category category)
		{
			switch (category)
			{
				case Category::EEGpr:
				case Category::IOPGpr:
				case Category::EECop0:
					return 32;
				case Category::EESpecial:
				case Category::IOPSpecial:
					return static_cast<int>(SPECIAL_NAMES.size());
				case Category::EEFpu:
					return FPU_FCR31 + 1;
				case Category::VU0Float:
				case Category::VU1Float:
					return VU_FLOAT_ACC + 1;
				case Category::VU0Integer:
					return VU_INTEGER_COUNT + static_cast<int>(VU0_CONTROL.size());
				case Category::VU1Integer:
					return VU_INTEGER_COUNT + static_cast<int>(VU1_CONTROL.size());
			}
			return 0;
		}

		std::string RegisterName(Category category, int index)
		{
			switch (category)
			{
				case Category::EEGpr:
				case Category::IOPGpr:
					return R5900::GPR_REG[index];
				case Category::EESpecial:
				case Category::IOPSpecial:
					return SPECIAL_NAMES[index];
				case Category::EECop0:
					return StringUtil::toLower(R5900::COP0_REG[index]);
				case Category::EEFpu:
					if (index == FPU_ACC)
						return "acc";
					if (index == FPU_FCR0)
						return "fcr0";
					if (index == FPU_FCR31)
						return "fcr31";
					return fmt::format("f{:02}", index);
				case Category::VU0Float:
				case Category::VU1Float:
					return (index == VU_FLOAT_ACC) ? std::string("acc") : fmt::format("vf{:02}", index);
				case Category::VU0Integer:
					return (index < VU_INTEGER_COUNT) ? fmt::format("vi{:02}", index) : VU0_CONTROL[index - VU_INTEGER_COUNT].name;
				case Category::VU1Integer:
					return (index < VU_INTEGER_COUNT) ? fmt::format("vi{:02}", index) : VU1_CONTROL[index - VU_INTEGER_COUNT].name;
			}
			return {};
		}

		int RegisterBits(Category category, int index)
		{
			switch (category)
			{
				case Category::EEGpr:
				case Category::VU0Float:
				case Category::VU1Float:
					return 128;
				case Category::EESpecial:
					return (index == 0) ? 32 : 128; // pc, then hi and lo with their upper halves (HI1, LO1).
				case Category::VU0Integer:
				case Category::VU1Integer:
					return (index < VU_INTEGER_COUNT) ? 16 : 32;
				case Category::EECop0:
				case Category::EEFpu:
				case Category::IOPGpr:
				case Category::IOPSpecial:
					return 32;
			}
			return 0;
		}

		// Registers whose value is fixed by the hardware.
		const char* ReadOnlyReason(Category category, int index)
		{
			switch (category)
			{
				case Category::EEGpr:
				case Category::IOPGpr:
					return (index == 0) ? "it is always zero" : nullptr;
				case Category::EEFpu:
					return (index == FPU_FCR0) ? "it holds the FPU's revision number" : nullptr;
				case Category::VU0Float:
				case Category::VU1Float:
					return (index == 0) ? "it is always (0, 0, 0, 1)" : nullptr;
				case Category::VU0Integer:
				case Category::VU1Integer:
					return (index == 0) ? "it is always zero" : nullptr;
				default:
					return nullptr;
			}
		}

		int VUIndex(Category category, int index)
		{
			if (index < VU_INTEGER_COUNT)
				return index;
			return (category == Category::VU0Integer) ? VU0_CONTROL[index - VU_INTEGER_COUNT].index :
														VU1_CONTROL[index - VU_INTEGER_COUNT].index;
		}

		u128 Mask(u128 value, int bits)
		{
			if (bits <= 64)
			{
				value.hi = 0;
				if (bits < 64)
					value.lo &= (u64{1} << bits) - 1;
			}
			return value;
		}

		// On the CPU thread.
		u128 ReadRegister(Category category, int index)
		{
			switch (category)
			{
				case Category::EEGpr:
					return r5900Debug.getRegister(EECAT_GPR, index);
				case Category::EESpecial:
					if (index == 0)
						return u128::From32(r5900Debug.getPC());
					return (index == 1) ? r5900Debug.getHI() : r5900Debug.getLO();
				case Category::EECop0:
					return r5900Debug.getRegister(EECAT_CP0, index);
				case Category::EEFpu:
					if (index == FPU_ACC)
						return u128::From32(fpuRegs.ACC.UL);
					if (index == FPU_FCR0)
						return r5900Debug.getRegister(EECAT_FCR, 0);
					if (index == FPU_FCR31)
						return r5900Debug.getRegister(EECAT_FCR, 31);
					return r5900Debug.getRegister(EECAT_FPR, index);
				case Category::VU0Float:
					return r5900Debug.getRegister(EECAT_VU0F, index); // Index 32 is ACC there too.
				case Category::VU0Integer:
					return Mask(r5900Debug.getRegister(EECAT_VU0I, VUIndex(category, index)), RegisterBits(category, index));
				case Category::VU1Float:
					return (index == VU_FLOAT_ACC) ? VU1.ACC.UQ : VU1.VF[index].UQ;
				case Category::VU1Integer:
					return Mask(u128::From32(VU1.VI[VUIndex(category, index)].UL), RegisterBits(category, index));
				case Category::IOPGpr:
					return r3000Debug.getRegister(IOPCAT_GPR, index);
				case Category::IOPSpecial:
					if (index == 0)
						return u128::From32(r3000Debug.getPC());
					return (index == 1) ? r3000Debug.getHI() : r3000Debug.getLO();
			}
			return u128::From32(0);
		}

		// On the CPU thread, with the machine paused.
		void WriteRegister(Category category, int index, u128 value)
		{
			switch (category)
			{
				case Category::EEGpr:
					r5900Debug.setRegister(EECAT_GPR, index, value);
					break;
				case Category::EESpecial:
					r5900Debug.setRegister(EECAT_GPR, 32 + index, value); // 32 pc, 33 hi, 34 lo.
					break;
				case Category::EECop0:
					r5900Debug.setRegister(EECAT_CP0, index, value);
					break;
				case Category::EEFpu:
					if (index == FPU_ACC)
						fpuRegs.ACC.UL = value._u32[0];
					else if (index == FPU_FCR31)
						r5900Debug.setRegister(EECAT_FCR, 31, value);
					else
						r5900Debug.setRegister(EECAT_FPR, index, value);
					break;
				case Category::VU0Float:
					r5900Debug.setRegister(EECAT_VU0F, index, value);
					break;
				case Category::VU0Integer:
					r5900Debug.setRegister(EECAT_VU0I, VUIndex(category, index), value);
					break;
				case Category::VU1Float:
					if (index == VU_FLOAT_ACC)
						VU1.ACC.UQ = value;
					else
						VU1.VF[index].UQ = value;
					break;
				case Category::VU1Integer:
					VU1.VI[VUIndex(category, index)].UL = value._u32[0];
					break;
				case Category::IOPGpr:
					r3000Debug.setRegister(IOPCAT_GPR, index, value);
					break;
				case Category::IOPSpecial:
					r3000Debug.setRegister(IOPCAT_GPR, 32 + index, value);
					break;
			}
		}

		// VU1 may be run by its own thread; its registers are read once that
		// thread has finished the work it was given.
		void SyncVU1(Category category)
		{
			if ((category == Category::VU1Float || category == Category::VU1Integer) && THREAD_VU1)
				vu1Thread.WaitVU();
		}

		std::string FormatValue(u128 value, int bits)
		{
			if (bits > 64)
				return fmt::format("0x{:016x}{:016x}", value.hi, value.lo);
			return fmt::format("0x{:0{}x}", value.lo, bits / 4);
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
				"The virtual machine is {}; registers are reachable only while it is running or paused. Try again shortly.",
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

		// Reads the string argument `name`. Absent is left to the caller when
		// `required` is false.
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

		std::string CategoryNames(CPU cpu)
		{
			std::string names;
			for (const CategoryInfo& info : CATEGORIES)
			{
				if (info.cpu != cpu)
					continue;
				if (!names.empty())
					names += ", ";
				names += info.name;
			}
			return names;
		}

		std::optional<ToolResult> FindCategory(CPU cpu, std::string_view name, Category* category)
		{
			for (const CategoryInfo& info : CATEGORIES)
			{
				if (info.cpu == cpu && StringUtil::compareNoCase(info.name, name))
				{
					*category = info.category;
					return std::nullopt;
				}
			}
			return ToolResult::Error(fmt::format(
				"Unknown category '{}' for cpu \"{}\". Its categories are: {}.", Clip(name), CPUName(cpu), CategoryNames(cpu)));
		}

		// Parses "0x" followed by 1 to bits/4 hexadecimal digits.
		std::optional<ToolResult> ParseValue(std::string_view text, int bits, std::string_view register_name, u128* value)
		{
			const size_t max_digits = static_cast<size_t>(bits / 4);
			if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X'))
			{
				return ToolResult::Error(fmt::format(
					"'value' has to be a hexadecimal string starting with 0x, such as \"0x1f\" (at most {} digits for {}).",
					max_digits, register_name));
			}

			const std::string_view digits = text.substr(2);
			if (digits.size() > max_digits)
			{
				return ToolResult::Error(fmt::format("'value' has {} hexadecimal digits; {} is {} bits wide and takes at most {}.",
					digits.size(), register_name, bits, max_digits));
			}

			u128 result = u128::From32(0);
			for (const char c : digits)
			{
				u32 digit;
				if (c >= '0' && c <= '9')
					digit = static_cast<u32>(c - '0');
				else if (c >= 'a' && c <= 'f')
					digit = static_cast<u32>(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F')
					digit = static_cast<u32>(c - 'A' + 10);
				else
					return ToolResult::Error(fmt::format("'value' has a character that is not a hexadecimal digit: '{}'.", Clip(text)));

				result.hi = (result.hi << 4) | (result.lo >> 60);
				result.lo = (result.lo << 4) | digit;
			}

			*value = result;
			return std::nullopt;
		}

		void AddString(rapidjson::Document& document, Value& object, std::string_view key, std::string_view text)
		{
			auto& allocator = document.GetAllocator();
			object.AddMember(Value(key.data(), static_cast<rapidjson::SizeType>(key.size()), allocator),
				Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator), allocator);
		}

		struct ReadCategory
		{
			std::string_view name;
			std::vector<std::pair<std::string, std::string>> registers; // Name, value.
		};

		ToolResult ReadRegisters(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "category"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			std::optional<std::string_view> category_name;
			if (std::optional<ToolResult> refused = ReadString(arguments, "category", false, &category_name))
				return std::move(*refused);

			std::vector<Category> wanted;
			if (category_name.has_value())
			{
				Category category = Category::EEGpr;
				if (std::optional<ToolResult> refused = FindCategory(cpu, *category_name, &category))
					return std::move(*refused);
				wanted.push_back(category);
			}
			else
			{
				for (const CategoryInfo& info : CATEGORIES)
				{
					if (info.cpu == cpu)
						wanted.push_back(info.category);
				}
			}

			VMState state = VMState::Shutdown;
			std::vector<ReadCategory> read;
			const bool ran = server.RunOnCPUThread([&state, &read, &wanted]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;

				for (const Category category : wanted)
				{
					SyncVU1(category);
					ReadCategory& out = read.emplace_back();
					out.name = std::find_if(CATEGORIES.begin(), CATEGORIES.end(),
						[category](const CategoryInfo& info) { return info.category == category; })->name;
					const int count = RegisterCount(category);
					for (int index = 0; index < count; index++)
					{
						const int bits = RegisterBits(category, index);
						out.registers.emplace_back(RegisterName(category, index), FormatValue(ReadRegister(category, index), bits));
					}
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "state", GetVMStateName(state));
			Value categories(rapidjson::kObjectType);
			for (const ReadCategory& category : read)
			{
				Value registers(rapidjson::kObjectType);
				for (const auto& [name, value] : category.registers)
					AddString(result, registers, name, value);
				categories.AddMember(
					Value(category.name.data(), static_cast<rapidjson::SizeType>(category.name.size()), allocator), registers, allocator);
			}
			result.AddMember("categories", categories, allocator);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult WriteRegisterTool(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "category", "name", "value"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			std::optional<std::string_view> category_name;
			std::optional<std::string_view> register_name;
			std::optional<std::string_view> value_text;
			if (std::optional<ToolResult> refused = ReadString(arguments, "category", true, &category_name))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadString(arguments, "name", true, &register_name))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadString(arguments, "value", true, &value_text))
				return std::move(*refused);

			Category category = Category::EEGpr;
			if (std::optional<ToolResult> refused = FindCategory(cpu, *category_name, &category))
				return std::move(*refused);

			int index = -1;
			const int count = RegisterCount(category);
			for (int i = 0; i < count; i++)
			{
				if (StringUtil::compareNoCase(RegisterName(category, i), *register_name))
				{
					index = i;
					break;
				}
			}
			if (index < 0)
			{
				std::string names;
				for (int i = 0; i < count; i++)
				{
					if (i > 0)
						names += ", ";
					names += RegisterName(category, i);
				}
				return ToolResult::Error(fmt::format("Unknown register '{}' in category \"{}\" of cpu \"{}\". Its registers are: {}.",
					Clip(*register_name), *category_name, CPUName(cpu), names));
			}

			const std::string name = RegisterName(category, index);
			if (const char* reason = ReadOnlyReason(category, index))
				return ToolResult::Error(fmt::format("{} cannot be written: {}.", name, reason));

			const int bits = RegisterBits(category, index);
			u128 value = u128::From32(0);
			if (std::optional<ToolResult> refused = ParseValue(*value_text, bits, name, &value))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			u128 previous = u128::From32(0);
			u128 after = u128::From32(0);
			const bool ran = server.RunOnCPUThread([&state, &previous, &after, category, index, value]() {
				state = VMManager::GetState();
				if (state != VMState::Paused)
					return;

				SyncVU1(category);
				previous = ReadRegister(category, index);
				WriteRegister(category, index, value);
				after = ReadRegister(category, index);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (state != VMState::Paused)
				return ToolResult::Error("Registers are written only while the machine is paused: call pause first.");

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "category", std::find_if(CATEGORIES.begin(), CATEGORIES.end(), [category](const CategoryInfo& info) {
				return info.category == category;
			})->name);
			AddString(result, result, "name", name);
			AddString(result, result, "previous", FormatValue(previous, bits));
			AddString(result, result, "value", FormatValue(after, bits));
			return ToolResult::Structured(std::move(result));
		}

		// Disassembly, stepping and the call stack reuse what the debugger window
		// uses: DisassemblyManager for the text of each line, MIPSAnalyst for
		// where an instruction goes next and MipsStackWalk for the call stack, so
		// the answers match what the debugger shows for the same machine state.
		//
		// A step is what the debugger window's step buttons do: a temporary
		// breakpoint where the CPU is expected next, then a resume. The machine
		// runs (both CPUs) until that CPU reaches the breakpoint, which pauses it.

		constexpr s64 MAX_DISASSEMBLY_LINES = 256;
		constexpr s64 DEFAULT_DISASSEMBLY_LINES = 16;
		constexpr s64 MAX_STEP_WAIT_MS = 10000;
		constexpr s64 DEFAULT_STEP_WAIT_MS = 2000;
		constexpr s64 PAUSE_AFTER_TIMEOUT_MS = 2000;
		constexpr auto STEP_POLL_INTERVAL = std::chrono::milliseconds(2);

		DebugInterface& DebuggerOf(CPU cpu)
		{
			if (cpu == CPU::EE)
				return r5900Debug;
			return r3000Debug;
		}

		BreakPointCpu BreakPointCpuOf(CPU cpu)
		{
			return (cpu == CPU::EE) ? BREAKPOINT_EE : BREAKPOINT_IOP;
		}

		std::string FormatAddress(u32 address)
		{
			return fmt::format("0x{:08x}", address);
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

		// Reads the optional address argument `name`: "0x" and 1 to 8 hexadecimal digits.
		std::optional<ToolResult> ReadAddress(const Value& arguments, const char* name, std::optional<u32>* address)
		{
			std::optional<std::string_view> text;
			if (std::optional<ToolResult> refused = ReadString(arguments, name, false, &text))
				return refused;
			if (!text.has_value())
			{
				address->reset();
				return std::nullopt;
			}

			const std::string_view digits = (text->size() > 2) ? text->substr(2) : std::string_view();
			const bool prefixed = (text->size() > 2 && (*text)[0] == '0' && ((*text)[1] == 'x' || (*text)[1] == 'X'));
			std::optional<u32> parsed;
			std::string_view rest;
			if (prefixed && digits.size() <= 8 && (digits.front() != '+' && digits.front() != '-'))
				parsed = StringUtil::FromChars<u32>(digits, 16, &rest);
			if (!parsed.has_value() || !rest.empty())
			{
				return ToolResult::Error(fmt::format(
					"'{}' has to be a hexadecimal string of 1 to 8 digits starting with 0x, such as \"0x00100000\"; got '{}'.",
					name, Clip(*text)));
			}

			*address = parsed;
			return std::nullopt;
		}

		// Memory that can hold code. Hardware registers are left out: reading
		// some of them changes the hardware's state.
		bool IsCodeAddress(CPU cpu, u32 address)
		{
			if (cpu == CPU::EE)
				return (address >> 28) != 1 && r5900Debug.isValidAddress(address);

			const u32 physical = address & 0x1fffffff;
			if ((physical >= 0x1d000000 && physical < 0x1e000000) || (physical >= 0x1f400000 && physical < 0x1fa00000))
				return false;
			return r3000Debug.isValidAddress(address);
		}

		// A DisassemblyManager owns the entries it builds; it has no destructor
		// that frees them.
		struct Disassembler
		{
			DisassemblyManager manager;

			explicit Disassembler(DebugInterface& debug) { manager.setCpu(&debug); }
			~Disassembler() { manager.clear(); }
			Disassembler(const Disassembler&) = delete;
			Disassembler& operator=(const Disassembler&) = delete;
		};

		// The instruction column of the debugger's disassembly view, without its
		// trailing marks: the mnemonic padded to 8 characters, a space, the
		// operands.
		std::string LineText(const DisassemblyLineInfo& line)
		{
			std::string text = fmt::format("{:<8} {}", line.name, line.params);
			while (!text.empty() && text.back() == ' ')
				text.pop_back();
			return text;
		}

		// On the CPU thread.
		std::string InstructionText(CPU cpu, u32 address)
		{
			if (!IsCodeAddress(cpu, address))
				return {};
			Disassembler disassembler(DebuggerOf(cpu));
			DisassemblyLineInfo line;
			disassembler.manager.getLine(address, true, line);
			return LineText(line);
		}

		struct DisassembledLine
		{
			u32 address = 0;
			u32 size = 0;
			std::string code;
			std::string mnemonic;
			std::string operands;
			std::string text;
			bool conditional = false;
			bool condition_met = false;
		};

		ToolResult Disassemble(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "address", "count"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			std::optional<u32> address;
			if (std::optional<ToolResult> refused = ReadAddress(arguments, "address", &address))
				return std::move(*refused);
			if (address.has_value() && (*address % 4) != 0)
				return ToolResult::Error(fmt::format("'address' {} is not a multiple of 4: instructions are 4-byte aligned.", FormatAddress(*address)));

			s64 count = 0;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "count", 1, MAX_DISASSEMBLY_LINES, DEFAULT_DISASSEMBLY_LINES, &count))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			u32 pc = 0;
			u32 start = 0;
			bool readable = false;
			std::string function;
			std::vector<DisassembledLine> lines;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;

				DebugInterface& debug = DebuggerOf(cpu);
				pc = debug.getPC();
				start = address.value_or(pc);
				readable = IsCodeAddress(cpu, start);
				if (!readable)
					return;

				function = debug.GetSymbolGuardian().FunctionOverlappingAddress(start).name;

				Disassembler disassembler(debug);
				u32 at = start;
				for (s64 i = 0; i < count && IsCodeAddress(cpu, at); i++)
				{
					DisassemblyLineInfo info;
					disassembler.manager.getLine(at, true, info);
					if (info.totalSize == 0)
						break;

					DisassembledLine& line = lines.emplace_back();
					line.address = at;
					line.size = info.totalSize;
					for (u32 offset = 0; offset < info.totalSize; offset += 4)
					{
						if (!line.code.empty())
							line.code += ' ';
						line.code += fmt::format("{:08x}", debug.Read32((at + offset) & ~3u));
					}
					line.mnemonic = info.name;
					line.operands = info.params;
					line.text = LineText(info);
					line.conditional = (at == pc && info.info.isConditional);
					line.condition_met = info.info.conditionMet;

					if (at + info.totalSize < at)
						break;
					at += info.totalSize;
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (!readable)
			{
				return ToolResult::Error(fmt::format(
					"{} is not code memory of the {}: it is unmapped or a hardware register.", FormatAddress(start), CPUName(cpu)));
			}

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "state", GetVMStateName(state));
			AddString(result, result, "pc", FormatAddress(pc));
			AddString(result, result, "address", FormatAddress(start));
			AddString(result, result, "function", function);
			Value out(rapidjson::kArrayType);
			for (const DisassembledLine& line : lines)
			{
				Value entry(rapidjson::kObjectType);
				AddString(result, entry, "address", FormatAddress(line.address));
				entry.AddMember("size", line.size, allocator);
				AddString(result, entry, "code", line.code);
				AddString(result, entry, "mnemonic", line.mnemonic);
				AddString(result, entry, "operands", line.operands);
				AddString(result, entry, "text", line.text);
				entry.AddMember("is_pc", line.address == pc, allocator);
				if (line.conditional)
					entry.AddMember("condition_met", line.condition_met, allocator);
				out.PushBack(entry, allocator);
			}
			result.AddMember("lines", out, allocator);
			return ToolResult::Structured(std::move(result));
		}

		// On the CPU thread. The call stack of the thread the CPU is running, the
		// way the debugger's stack view finds it; without one, a best effort
		// from the registers.
		std::vector<MipsStackWalk::StackFrame> CallStack(DebugInterface& debug, std::optional<u32>* thread_id)
		{
			std::unique_ptr<BiosThread> running;
			for (std::unique_ptr<BiosThread>& thread : debug.GetThreadList())
			{
				if (thread->Status() == ThreadStatus::THS_RUN)
				{
					running = std::move(thread);
					break;
				}
			}
			if (running)
				*thread_id = running->TID();
			else
				thread_id->reset();
			std::vector<MipsStackWalk::StackFrame> frames = debug.StackTrace(running.get());
			if (frames.empty())
			{
				// The walk stops before its first frame when the CPU sits on the
				// running thread's entry point: the current function starts at
				// the pc and has not moved the stack pointer yet.
				MipsStackWalk::StackFrame& current = frames.emplace_back();
				current.entry = debug.getPC();
				current.pc = current.entry;
				current.sp = debug.getRegister(0, 29);
				current.stackSize = 0;
			}
			return frames;
		}

		struct Frame
		{
			MipsStackWalk::StackFrame frame;
			std::string function;
			std::string instruction;
		};

		ToolResult GetBacktrace(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			u32 pc = 0;
			std::optional<u32> thread_id;
			std::vector<Frame> frames;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;

				DebugInterface& debug = DebuggerOf(cpu);
				pc = debug.getPC();
				for (const MipsStackWalk::StackFrame& walked : CallStack(debug, &thread_id))
				{
					Frame& frame = frames.emplace_back();
					frame.frame = walked;
					frame.function = debug.GetSymbolGuardian().FunctionStartingAtAddress(walked.entry).name;
					frame.instruction = InstructionText(cpu, walked.pc);
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "state", GetVMStateName(state));
			AddString(result, result, "pc", FormatAddress(pc));
			if (thread_id.has_value())
				result.AddMember("thread", *thread_id, allocator);
			else
				result.AddMember("thread", Value(rapidjson::kNullType), allocator);
			Value out(rapidjson::kArrayType);
			for (const Frame& frame : frames)
			{
				Value entry(rapidjson::kObjectType);
				AddString(result, entry, "entry", FormatAddress(frame.frame.entry));
				AddString(result, entry, "function", frame.function);
				AddString(result, entry, "pc", FormatAddress(frame.frame.pc));
				AddString(result, entry, "instruction", frame.instruction);
				AddString(result, entry, "sp", FormatAddress(frame.frame.sp));
				entry.AddMember("stack_size", frame.frame.stackSize, allocator);
				out.PushBack(entry, allocator);
			}
			result.AddMember("frames", out, allocator);
			return ToolResult::Structured(std::move(result));
		}

		enum class StepKind
		{
			Into,
			Over,
			Out,
		};

		// On the CPU thread, paused. Where the step's temporary breakpoint goes,
		// the same address the debugger window's step buttons choose.
		std::optional<u32> StepTarget(DebugInterface& debug, StepKind kind, std::string* refusal)
		{
			const u32 pc = debug.getPC();

			if (kind == StepKind::Out)
			{
				std::optional<u32> thread_id;
				const std::vector<MipsStackWalk::StackFrame> frames = CallStack(debug, &thread_id);
				if (frames.size() < 2)
				{
					*refusal = "There is no caller to return to: the call stack has only the current function.";
					return std::nullopt;
				}
				return frames[1].pc;
			}

			const MIPSAnalyst::MipsOpcodeInfo info = MIPSAnalyst::GetOpcodeInfo(&debug, pc);
			u32 target = pc + 4;
			if (info.isSyscall)
			{
				// The handler returns to the instruction after the syscall; step
				// into follows it into the exception vector.
				target = (kind == StepKind::Into) ? info.branchTarget : pc + 4;
			}
			else if (info.isBranch)
			{
				if (!info.isConditional)
				{
					// A call is stepped over with its delay slot.
					target = (kind == StepKind::Over && info.isLinkedBranch) ? pc + 8 : info.branchTarget;
				}
				else
				{
					target = info.conditionMet ? info.branchTarget : pc + 8;
				}
			}
			return target;
		}

		enum class StepWait
		{
			Paused,
			TimedOut,
			Stopped,
			Unavailable,
		};

		StepWait WaitForPause(const MCPServer& server, s64 timeout_ms, VMState* state)
		{
			using Clock = std::chrono::steady_clock;
			const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
			for (;;)
			{
				if (!server.RunOnCPUThread([state]() { *state = VMManager::GetState(); }))
					return StepWait::Unavailable;
				if (*state == VMState::Paused)
					return StepWait::Paused;
				if (!HasMachine(*state))
					return StepWait::Stopped;

				const Clock::time_point now = Clock::now();
				if (now >= deadline)
					return StepWait::TimedOut;
				std::this_thread::sleep_for(std::min<Clock::duration>(deadline - now, STEP_POLL_INTERVAL));
			}
		}

		ToolResult Step(const MCPServer& server, const Value& arguments, StepKind kind)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "timeout_ms"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			s64 timeout_ms = 0;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "timeout_ms", 1, MAX_STEP_WAIT_MS, DEFAULT_STEP_WAIT_MS, &timeout_ms))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			u32 from = 0;
			u32 target = 0;
			bool started = false;
			std::string refusal;
			bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (state != VMState::Paused)
					return;

				DebugInterface& debug = DebuggerOf(cpu);
				from = debug.getPC();
				const std::optional<u32> where = StepTarget(debug, kind, &refusal);
				if (!where.has_value())
					return;

				target = *where;
				const BreakPointCpu breakpoint_cpu = BreakPointCpuOf(cpu);
				CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_IOP_AND_EE);
				// A breakpoint at the current instruction must not stop the step
				// before it begins.
				CBreakPoints::SetSkipFirst(breakpoint_cpu, from);
				CBreakPoints::AddBreakPoint(breakpoint_cpu, target, true, true, true);
				VMManager::SetPaused(false);
				started = true;
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (state != VMState::Paused)
				return ToolResult::Error("Stepping works only while the machine is paused: call pause first.");
			if (!started)
				return ToolResult::Error(refusal);

			StepWait outcome = WaitForPause(server, timeout_ms, &state);
			if (outcome == StepWait::Unavailable)
				return CPUThreadUnavailable();
			if (outcome == StepWait::Stopped)
				return ToolResult::Error("The virtual machine stopped during the step.");

			const bool timed_out = (outcome == StepWait::TimedOut);
			if (timed_out)
			{
				ran = server.RunOnCPUThread([]() {
					if (VMManager::GetState() == VMState::Running)
						VMManager::SetPaused(true);
				});
				if (!ran)
					return CPUThreadUnavailable();
				outcome = WaitForPause(server, PAUSE_AFTER_TIMEOUT_MS, &state);
				if (outcome == StepWait::Unavailable)
					return CPUThreadUnavailable();
				if (outcome == StepWait::Stopped)
					return ToolResult::Error("The virtual machine stopped during the step.");
			}

			// Once paused the step's breakpoint is removed and, as after any
			// breakpoint, the instruction each CPU stopped at is skipped by the
			// breakpoint check when the machine runs again.
			u32 pc = 0;
			std::string instruction;
			ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				CBreakPoints::ClearTemporaryBreakPoints();
				CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_IOP_AND_EE);
				if (state != VMState::Paused)
					return;
				CBreakPoints::SetSkipFirst(BREAKPOINT_EE, r5900Debug.getPC());
				CBreakPoints::SetSkipFirst(BREAKPOINT_IOP, r3000Debug.getPC());
				pc = DebuggerOf(cpu).getPC();
				instruction = InstructionText(cpu, pc);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return ToolResult::Error("The virtual machine stopped during the step.");
			if (state != VMState::Paused)
			{
				return ToolResult::Error(fmt::format(
					"The {} did not reach {} within {} ms and the machine could not be paused afterwards; it is {}.",
					CPUName(cpu), FormatAddress(target), timeout_ms, GetVMStateName(state)));
			}
			if (timed_out)
			{
				return ToolResult::Error(fmt::format(
					"The {} did not reach {} within {} ms. The machine was paused at pc {} instead and the step's breakpoint was removed.",
					CPUName(cpu), FormatAddress(target), timeout_ms, FormatAddress(pc)));
			}

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "state", GetVMStateName(state));
			AddString(result, result, "previous_pc", FormatAddress(from));
			AddString(result, result, "target", FormatAddress(target));
			AddString(result, result, "pc", FormatAddress(pc));
			result.AddMember("reached", pc == target, result.GetAllocator());
			AddString(result, result, "instruction", instruction);
			return ToolResult::Structured(std::move(result));
		}

		// Breakpoints and watchpoints are the ones of CBreakPoints, the same
		// list the debugger window shows and edits. A breakpoint stops a CPU
		// before it runs the instruction at its address; a watchpoint stops it
		// before a load or store that touches the watched bytes runs. Either
		// one pauses the whole machine. Temporary breakpoints (those of the
		// step tools and the debugger's own stepping) are left out of every
		// tool here.
		//
		// Conditions are expressions of the debugger's expression parser,
		// compiled once when they are set and evaluated by the CPU each time it
		// reaches the breakpoint.

		constexpr size_t MAX_CONDITION_LENGTH = 512;
		constexpr s64 MAX_WATCH_SIZE = 0x02000000;
		constexpr s64 DEFAULT_WATCH_SIZE = 4;

		// The address the breakpoint code compares, for each CPU.
		u32 BreakpointAddress(CPU cpu, u32 address)
		{
			return (cpu == CPU::EE) ? standardizeBreakpointAddress(address) : address;
		}

		bool IsBranchOpcode(u32 op)
		{
			// Syscall and eret count as branches for the disassembler but have no
			// delay slot, as in isBranchOrJump().
			const R5900::OPCODE& opcode = R5900::GetInstruction(op);
			if (opcode.flags == (IS_BRANCH | BRANCHTYPE_SYSCALL) || opcode.flags == (IS_BRANCH | BRANCHTYPE_ERET))
				return false;
			return (opcode.flags & IS_BRANCH) != 0;
		}

		// The load or store a CPU is about to run: the instruction at its pc,
		// or the one in the delay slot when the pc is on a branch, worked out
		// the way the breakpoint code of the recompilers does.
		struct MemoryAccess
		{
			u32 instruction_address = 0;
			u32 op = 0;
			bool store = false;
			u32 address = 0;
			u32 size = 0;
		};

		// On the CPU thread.
		std::optional<MemoryAccess> PendingAccess(CPU cpu)
		{
			DebugInterface& debug = DebuggerOf(cpu);
			const u32 pc = debug.getPC();
			u32 at = pc;
			if (IsBranchOpcode(debug.Read32(pc)))
				at += 4;

			const u32 op = debug.Read32(at);
			const R5900::OPCODE& opcode = R5900::GetInstruction(op);
			if (!(opcode.flags & IS_MEMORY))
				return std::nullopt;

			u32 bits = 0;
			switch (opcode.flags & MEMTYPE_MASK)
			{
				case MEMTYPE_BYTE:
					bits = 8;
					break;
				case MEMTYPE_HALF:
					bits = 16;
					break;
				case MEMTYPE_WORD:
					bits = 32;
					break;
				case MEMTYPE_DWORD:
					bits = 64;
					break;
				case MEMTYPE_QWORD:
					bits = 128;
					break;
				default:
					return std::nullopt;
			}

			const u32 base = (op >> 21) & 0x1f;
			u32 address = ((cpu == CPU::EE) ? cpuRegs.GPR.r[base].UL[0] : psxRegs.GPR.r[base]) + static_cast<u32>(static_cast<s16>(op));
			if (bits == 128)
				address &= ~0x0fu;

			MemoryAccess access;
			access.instruction_address = at;
			access.op = op;
			access.store = (opcode.flags & IS_STORE) != 0;
			access.address = BreakpointAddress(cpu, address);
			access.size = bits / 8;
			return access;
		}

		bool Overlaps(CPU cpu, const MemCheck& check, const MemoryAccess& access)
		{
			const u32 start = BreakpointAddress(cpu, check.start);
			const u32 end = BreakpointAddress(cpu, check.end);
			return access.address < end && start < access.address + access.size;
		}

		// On the CPU thread. The enabled watchpoints the access stops at.
		std::vector<MemCheck> WatchpointsHit(CPU cpu, const MemoryAccess& access)
		{
			std::vector<MemCheck> hit;
			for (const MemCheck& check : CBreakPoints::GetMemChecks(BreakPointCpuOf(cpu)))
			{
				if (!(check.result & MEMCHECK_BREAK))
					continue;
				if (!(check.memCond & (access.store ? MEMCHECK_WRITE : MEMCHECK_READ)))
					continue;
				if (!Overlaps(cpu, check, access))
					continue;
				if (check.hasCond && !check.cond.Evaluate())
					continue;
				hit.push_back(check);
			}
			return hit;
		}

		// On the CPU thread. The bytes a store is about to write, when they
		// come straight from one register; false for the stores that merge
		// with memory (swl, swr, sdl, sdr) and any other.
		bool StoredBytes(CPU cpu, const MemoryAccess& access, std::array<u8, 16>* bytes)
		{
			const R5900::OPCODE& opcode = R5900::GetInstruction(access.op);
			const u32 source = (access.op >> 16) & 0x1f;
			const std::string_view name = opcode.Name;
			if (cpu == CPU::IOP)
			{
				if (name != "SB" && name != "SH" && name != "SW")
					return false;
				std::memcpy(bytes->data(), &psxRegs.GPR.r[source], sizeof(u32));
				return true;
			}

			if (name == "SB" || name == "SH" || name == "SW" || name == "SD" || name == "SQ")
				std::memcpy(bytes->data(), &cpuRegs.GPR.r[source], sizeof(GPR_reg));
			else if (name == "SWC1")
				std::memcpy(bytes->data(), &fpuRegs.fpr[source].UL, sizeof(u32));
			else if (name == "SQC2")
				std::memcpy(bytes->data(), &VU0.VF[source], sizeof(VECTOR));
			else
				return false;
			return true;
		}

		// On the CPU thread, before the store runs: whether it writes a value
		// different from the one in the watched bytes it touches.
		bool StoreChangesWatchedBytes(CPU cpu, const MemoryAccess& access, const MemCheck& check)
		{
			std::array<u8, 16> bytes = {};
			if (!StoredBytes(cpu, access, &bytes))
				return true;

			DebugInterface& debug = DebuggerOf(cpu);
			const u32 first = std::max(access.address, BreakpointAddress(cpu, check.start));
			const u32 end = std::min(access.address + access.size, BreakpointAddress(cpu, check.end));
			for (u32 at = first; at < end; at++)
			{
				if (debug.Read8(at) != bytes[at - access.address])
					return true;
			}
			return false;
		}

		bool IsWatchOnChange(const MemCheck& check)
		{
			return (check.memCond & MEMCHECK_WRITE) && (check.memCond & MEMCHECK_WRITE_ONCHANGE);
		}

		// On the CPU thread. The address of the breakpoint (temporary ones
		// included when `temporary`) that stops the CPU at its current pc,
		// either on the pc or in the delay slot of the branch there.
		std::optional<u32> BreakpointAtPC(CPU cpu, bool temporary)
		{
			DebugInterface& debug = DebuggerOf(cpu);
			const BreakPointCpu breakpoint_cpu = BreakPointCpuOf(cpu);
			const u32 pc = debug.getPC();
			auto is_breakpoint = [breakpoint_cpu, temporary](u32 address) {
				return temporary ? CBreakPoints::IsTempBreakPoint(breakpoint_cpu, address) :
								   CBreakPoints::IsAddressBreakPoint(breakpoint_cpu, address);
			};
			if (is_breakpoint(pc))
				return pc;
			if (IsBranchOpcode(debug.Read32(pc)) && is_breakpoint(pc + 4))
				return pc + 4;
			return std::nullopt;
		}

		std::optional<CPU> TriggeredCPU()
		{
			if (!CBreakPoints::GetBreakpointTriggered())
				return std::nullopt;
			switch (CBreakPoints::GetBreakpointTriggeredCpu())
			{
				case BREAKPOINT_EE:
					return CPU::EE;
				case BREAKPOINT_IOP:
					return CPU::IOP;
				default:
					return std::nullopt;
			}
		}

		enum class PauseKind
		{
			Requested,
			Breakpoint,
			Watchpoint,
			Step,
		};

		// Why the machine last paused, written on the CPU thread when it pauses
		// and read there by the tools.
		struct PauseRecord
		{
			PauseKind kind = PauseKind::Requested;
			CPU cpu = CPU::EE;
			u32 pc = 0;
			u32 address = 0; // Breakpoint address, or the first watched byte.
			u32 size = 0; // Watched bytes.
			std::string condition;
			std::string watch_type;
			MemoryAccess access;
			std::string stored; // What a store is about to write, when known.
		};

		PauseRecord s_pause;

		const char* WatchType(u32 condition)
		{
			const bool read = (condition & MEMCHECK_READ) != 0;
			const bool write = (condition & MEMCHECK_WRITE) != 0;
			const bool change = write && (condition & MEMCHECK_WRITE_ONCHANGE) != 0;
			if (read && change)
				return "read_change";
			if (read && write)
				return "read_write";
			if (read)
				return "read";
			if (change)
				return "change";
			if (write)
				return "write";
			return "none";
		}

		std::optional<ToolResult> ReadCondition(const Value& arguments, std::optional<std::string>* condition)
		{
			std::optional<std::string_view> text;
			if (std::optional<ToolResult> refused = ReadString(arguments, "condition", false, &text))
				return refused;
			if (!text.has_value())
			{
				condition->reset();
				return std::nullopt;
			}
			if (text->empty() || text->size() > MAX_CONDITION_LENGTH)
			{
				return ToolResult::Error(fmt::format(
					"'condition' has to be an expression of 1 to {} characters; leave it out for none.", MAX_CONDITION_LENGTH));
			}
			*condition = std::string(*text);
			return std::nullopt;
		}

		// On the CPU thread.
		bool CompileCondition(CPU cpu, const std::string& text, BreakPointCond* condition, std::string* error)
		{
			DebugInterface& debug = DebuggerOf(cpu);
			condition->debug = &debug;
			condition->expressionString = text;
			return debug.initExpression(text.c_str(), condition->expression, *error);
		}

		std::optional<ToolResult> ReadRequiredAddress(const Value& arguments, u32* address)
		{
			std::optional<u32> parsed;
			if (std::optional<ToolResult> refused = ReadAddress(arguments, "address", &parsed))
				return refused;
			if (!parsed.has_value())
				return ToolResult::Error("Missing argument 'address'.");
			*address = *parsed;
			return std::nullopt;
		}

		ToolResult SetBreakpoint(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "address", "condition"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			u32 address = 0;
			if (std::optional<ToolResult> refused = ReadRequiredAddress(arguments, &address))
				return std::move(*refused);
			if ((address % 4) != 0)
				return ToolResult::Error(fmt::format("'address' {} is not a multiple of 4: instructions are 4-byte aligned.", FormatAddress(address)));

			std::optional<std::string> condition_text;
			if (std::optional<ToolResult> refused = ReadCondition(arguments, &condition_text))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			bool code = false;
			bool replaced = false;
			std::string error;
			std::string instruction;
			std::string function;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;
				code = IsCodeAddress(cpu, address);
				if (!code)
					return;

				BreakPointCond condition;
				if (condition_text.has_value() && !CompileCondition(cpu, *condition_text, &condition, &error))
					return;

				const BreakPointCpu breakpoint_cpu = BreakPointCpuOf(cpu);
				for (const BreakPoint& existing : CBreakPoints::GetBreakpoints(breakpoint_cpu, false))
					replaced |= (BreakpointAddress(cpu, existing.addr) == BreakpointAddress(cpu, address));

				CBreakPoints::AddBreakPoint(breakpoint_cpu, address);
				if (condition_text.has_value())
					CBreakPoints::ChangeBreakPointAddCond(breakpoint_cpu, address, condition);
				else
					CBreakPoints::ChangeBreakPointRemoveCond(breakpoint_cpu, address);

				instruction = InstructionText(cpu, address);
				function = DebuggerOf(cpu).GetSymbolGuardian().FunctionOverlappingAddress(address).name;
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (!code)
			{
				return ToolResult::Error(fmt::format(
					"{} is not code memory of the {}: it is unmapped or a hardware register.", FormatAddress(address), CPUName(cpu)));
			}
			if (!error.empty())
				return ToolResult::Error(fmt::format("'condition' is not a valid expression: {}", error));

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "address", FormatAddress(address));
			if (condition_text.has_value())
				AddString(result, result, "condition", *condition_text);
			else
				result.AddMember("condition", Value(rapidjson::kNullType), allocator);
			result.AddMember("replaced", replaced, allocator);
			AddString(result, result, "instruction", instruction);
			AddString(result, result, "function", function);
			return ToolResult::Structured(std::move(result));
		}

		struct WatchKind
		{
			std::string_view name;
			MemCheckCondition condition;
		};

		constexpr std::array<WatchKind, 3> WATCH_KINDS = {{
			{"read", MEMCHECK_READ},
			{"write", MEMCHECK_WRITE},
			{"change", static_cast<MemCheckCondition>(MEMCHECK_WRITE | MEMCHECK_WRITE_ONCHANGE)},
		}};

		// On the CPU thread. Whether every byte of the range can be read.
		bool IsWatchableRange(CPU cpu, u32 address, u32 size)
		{
			DebugInterface& debug = DebuggerOf(cpu);
			return debug.isValidAddress(address) && debug.isValidAddress(address + size - 1);
		}

		// The watchpoint on exactly start..end, as CBreakPoints matches them.
		const MemCheck* FindWatchpoint(CPU cpu, const std::vector<MemCheck>& checks, u32 start, u32 end)
		{
			for (const MemCheck& check : checks)
			{
				if (BreakpointAddress(cpu, check.start) == BreakpointAddress(cpu, start) &&
					BreakpointAddress(cpu, check.end) == BreakpointAddress(cpu, end))
					return &check;
			}
			return nullptr;
		}

		ToolResult SetWatchpoint(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "address", "size", "type", "condition"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			u32 address = 0;
			if (std::optional<ToolResult> refused = ReadRequiredAddress(arguments, &address))
				return std::move(*refused);

			s64 size = 0;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "size", 1, MAX_WATCH_SIZE, DEFAULT_WATCH_SIZE, &size))
				return std::move(*refused);
			if (static_cast<u64>(address) + static_cast<u64>(size) > 0x100000000ull)
				return ToolResult::Error(fmt::format("The range {} + {} goes past the end of the address space.", FormatAddress(address), size));

			std::optional<std::string_view> type_name;
			if (std::optional<ToolResult> refused = ReadString(arguments, "type", true, &type_name))
				return std::move(*refused);
			const auto kind = std::find_if(WATCH_KINDS.begin(), WATCH_KINDS.end(), [&type_name](const WatchKind& k) { return k.name == *type_name; });
			if (kind == WATCH_KINDS.end())
				return ToolResult::Error(fmt::format("Unknown type '{}': it has to be \"read\", \"write\" or \"change\".", Clip(*type_name)));

			std::optional<std::string> condition_text;
			if (std::optional<ToolResult> refused = ReadCondition(arguments, &condition_text))
				return std::move(*refused);

			const u32 end = address + static_cast<u32>(size);
			VMState state = VMState::Shutdown;
			bool watchable = false;
			bool replaced = false;
			std::string error;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!HasMachine(state))
					return;
				watchable = IsWatchableRange(cpu, address, static_cast<u32>(size));
				if (!watchable)
					return;

				BreakPointCond condition;
				if (condition_text.has_value() && !CompileCondition(cpu, *condition_text, &condition, &error))
					return;

				const BreakPointCpu breakpoint_cpu = BreakPointCpuOf(cpu);
				const std::vector<MemCheck> checks = CBreakPoints::GetMemChecks(breakpoint_cpu);
				if (const MemCheck* existing = FindWatchpoint(cpu, checks, address, end))
				{
					// Set again with exactly this type: AddMemCheck() would add it to the old one.
					replaced = true;
					CBreakPoints::ChangeMemCheck(breakpoint_cpu, existing->start, existing->end, kind->condition, MEMCHECK_BREAK);
				}
				else
				{
					CBreakPoints::AddMemCheck(breakpoint_cpu, address, end, kind->condition, MEMCHECK_BREAK);
				}
				if (condition_text.has_value())
					CBreakPoints::ChangeMemCheckAddCond(breakpoint_cpu, address, end, condition);
				else
					CBreakPoints::ChangeMemCheckRemoveCond(breakpoint_cpu, address, end);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!HasMachine(state))
				return NoMachine(state);
			if (!watchable)
			{
				return ToolResult::Error(fmt::format(
					"{} to {} is not memory of the {}.", FormatAddress(address), FormatAddress(end - 1), CPUName(cpu)));
			}
			if (!error.empty())
				return ToolResult::Error(fmt::format("'condition' is not a valid expression: {}", error));

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "address", FormatAddress(address));
			result.AddMember("size", static_cast<u32>(size), allocator);
			AddString(result, result, "type", kind->name);
			if (condition_text.has_value())
				AddString(result, result, "condition", *condition_text);
			else
				result.AddMember("condition", Value(rapidjson::kNullType), allocator);
			result.AddMember("replaced", replaced, allocator);
			return ToolResult::Structured(std::move(result));
		}

		// Reads the optional cpu argument of the tools that act on both CPUs
		// when it is left out.
		std::optional<ToolResult> ReadOptionalCPU(const Value& arguments, std::vector<CPU>* cpus)
		{
			if (arguments.FindMember("cpu") == arguments.MemberEnd())
			{
				*cpus = {CPU::EE, CPU::IOP};
				return std::nullopt;
			}
			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return refused;
			*cpus = {cpu};
			return std::nullopt;
		}

		struct ListedBreakpoint
		{
			CPU cpu;
			BreakPoint breakpoint;
			std::string instruction;
		};

		struct ListedWatchpoint
		{
			CPU cpu;
			MemCheck check;
		};

		ToolResult ListBreakpoints(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu"}))
				return std::move(*refused);

			std::vector<CPU> cpus;
			if (std::optional<ToolResult> refused = ReadOptionalCPU(arguments, &cpus))
				return std::move(*refused);

			std::vector<ListedBreakpoint> breakpoints;
			std::vector<ListedWatchpoint> watchpoints;
			const bool ran = server.RunOnCPUThread([&]() {
				const bool machine = HasMachine(VMManager::GetState());
				for (const CPU cpu : cpus)
				{
					for (const BreakPoint& breakpoint : CBreakPoints::GetBreakpoints(BreakPointCpuOf(cpu), false))
						breakpoints.push_back({cpu, breakpoint, machine ? InstructionText(cpu, breakpoint.addr) : std::string()});
					for (const MemCheck& check : CBreakPoints::GetMemChecks(BreakPointCpuOf(cpu)))
						watchpoints.push_back({cpu, check});
				}
			});
			if (!ran)
				return CPUThreadUnavailable();

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			Value out_breakpoints(rapidjson::kArrayType);
			for (const ListedBreakpoint& listed : breakpoints)
			{
				const BreakPoint& breakpoint = listed.breakpoint;
				Value entry(rapidjson::kObjectType);
				AddString(result, entry, "cpu", CPUName(listed.cpu));
				AddString(result, entry, "address", FormatAddress(breakpoint.addr));
				if (breakpoint.hasCond)
					AddString(result, entry, "condition", breakpoint.cond.expressionString);
				else
					entry.AddMember("condition", Value(rapidjson::kNullType), allocator);
				entry.AddMember("enabled", breakpoint.enabled, allocator);
				entry.AddMember("hits", breakpoint.totalHits, allocator);
				AddString(result, entry, "instruction", listed.instruction);
				AddString(result, entry, "description", breakpoint.description);
				out_breakpoints.PushBack(entry, allocator);
			}
			Value out_watchpoints(rapidjson::kArrayType);
			for (const ListedWatchpoint& listed : watchpoints)
			{
				const MemCheck& check = listed.check;
				Value entry(rapidjson::kObjectType);
				AddString(result, entry, "cpu", CPUName(listed.cpu));
				AddString(result, entry, "address", FormatAddress(check.start));
				entry.AddMember("size", check.end - check.start, allocator);
				AddString(result, entry, "type", WatchType(check.memCond));
				if (check.hasCond)
					AddString(result, entry, "condition", check.cond.expressionString);
				else
					entry.AddMember("condition", Value(rapidjson::kNullType), allocator);
				entry.AddMember("enabled", (check.result & MEMCHECK_BREAK) != 0, allocator);
				entry.AddMember("hits", check.totalHits, allocator);
				AddString(result, entry, "description", check.description);
				out_watchpoints.PushBack(entry, allocator);
			}
			result.AddMember("breakpoints", out_breakpoints, allocator);
			result.AddMember("watchpoints", out_watchpoints, allocator);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult RemoveBreakpoint(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu", "kind", "address", "size"}))
				return std::move(*refused);

			CPU cpu = CPU::EE;
			if (std::optional<ToolResult> refused = ReadCPU(arguments, &cpu))
				return std::move(*refused);

			std::optional<std::string_view> kind;
			if (std::optional<ToolResult> refused = ReadString(arguments, "kind", true, &kind))
				return std::move(*refused);
			const bool watchpoint = (*kind == "watchpoint");
			if (!watchpoint && *kind != "breakpoint")
				return ToolResult::Error(fmt::format("Unknown kind '{}': it has to be \"breakpoint\" or \"watchpoint\".", Clip(*kind)));

			u32 address = 0;
			if (std::optional<ToolResult> refused = ReadRequiredAddress(arguments, &address))
				return std::move(*refused);

			s64 size = 0;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "size", 1, MAX_WATCH_SIZE, DEFAULT_WATCH_SIZE, &size))
				return std::move(*refused);
			if (!watchpoint && arguments.HasMember("size"))
				return ToolResult::Error("'size' belongs to watchpoints only; a breakpoint is named by its address.");

			bool found = false;
			const bool ran = server.RunOnCPUThread([&]() {
				const BreakPointCpu breakpoint_cpu = BreakPointCpuOf(cpu);
				if (watchpoint)
				{
					const std::vector<MemCheck> checks = CBreakPoints::GetMemChecks(breakpoint_cpu);
					if (const MemCheck* existing = FindWatchpoint(cpu, checks, address, address + static_cast<u32>(size)))
					{
						found = true;
						CBreakPoints::RemoveMemCheck(breakpoint_cpu, existing->start, existing->end);
					}
					return;
				}

				for (const BreakPoint& existing : CBreakPoints::GetBreakpoints(breakpoint_cpu, false))
				{
					if (BreakpointAddress(cpu, existing.addr) == BreakpointAddress(cpu, address))
					{
						found = true;
						CBreakPoints::RemoveBreakPoint(breakpoint_cpu, existing.addr);
						break;
					}
				}
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!found)
			{
				if (watchpoint)
					return ToolResult::Error(fmt::format("The {} has no watchpoint on {} with size {}; list_breakpoints shows them.",
						CPUName(cpu), FormatAddress(address), size));
				return ToolResult::Error(fmt::format("The {} has no breakpoint at {}; list_breakpoints shows them.", CPUName(cpu), FormatAddress(address)));
			}

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, result, "cpu", CPUName(cpu));
			AddString(result, result, "kind", *kind);
			AddString(result, result, "address", FormatAddress(address));
			if (watchpoint)
				result.AddMember("size", static_cast<u32>(size), result.GetAllocator());
			result.AddMember("removed", true, result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}

		ToolResult RemoveAllBreakpoints(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"cpu"}))
				return std::move(*refused);

			std::vector<CPU> cpus;
			if (std::optional<ToolResult> refused = ReadOptionalCPU(arguments, &cpus))
				return std::move(*refused);

			u32 breakpoints = 0;
			u32 watchpoints = 0;
			const bool ran = server.RunOnCPUThread([&]() {
				for (const CPU cpu : cpus)
				{
					const BreakPointCpu breakpoint_cpu = BreakPointCpuOf(cpu);
					for (const BreakPoint& breakpoint : CBreakPoints::GetBreakpoints(breakpoint_cpu, false))
					{
						CBreakPoints::RemoveBreakPoint(breakpoint_cpu, breakpoint.addr);
						breakpoints++;
					}
					for (const MemCheck& check : CBreakPoints::GetMemChecks(breakpoint_cpu))
					{
						CBreakPoints::RemoveMemCheck(breakpoint_cpu, check.start, check.end);
						watchpoints++;
					}
				}
			});
			if (!ran)
				return CPUThreadUnavailable();

			rapidjson::Document result(rapidjson::kObjectType);
			result.AddMember("breakpoints_removed", breakpoints, result.GetAllocator());
			result.AddMember("watchpoints_removed", watchpoints, result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}
	} // namespace

	bool IsUnchangingWatchedStore()
	{
		const std::optional<CPU> cpu = TriggeredCPU();
		if (!cpu.has_value() || BreakpointAtPC(*cpu, false).has_value())
			return false;

		const std::optional<MemoryAccess> access = PendingAccess(*cpu);
		if (!access.has_value() || !access->store)
			return false;

		const std::vector<MemCheck> hit = WatchpointsHit(*cpu, *access);
		if (hit.empty())
			return false;
		for (const MemCheck& check : hit)
		{
			if (!IsWatchOnChange(check) || StoreChangesWatchedBytes(*cpu, *access, check))
				return false;
		}

		// The breakpoint check of the instruction lets it run on its next try.
		CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_IOP_AND_EE);
		CBreakPoints::SetSkipFirst(BreakPointCpuOf(*cpu), DebuggerOf(*cpu).getPC());
		return true;
	}

	void OnMachinePaused()
	{
		s_pause = PauseRecord();
		const std::optional<CPU> cpu = TriggeredCPU();
		if (!cpu.has_value())
			return;

		s_pause.cpu = *cpu;
		s_pause.pc = DebuggerOf(*cpu).getPC();
		if (const std::optional<u32> temporary = BreakpointAtPC(*cpu, true))
		{
			s_pause.kind = PauseKind::Step;
			s_pause.address = *temporary;
		}
		else if (const std::optional<u32> address = BreakpointAtPC(*cpu, false))
		{
			s_pause.kind = PauseKind::Breakpoint;
			s_pause.address = *address;
			if (const BreakPointCond* condition = CBreakPoints::GetBreakPointCondition(BreakPointCpuOf(*cpu), *address))
				s_pause.condition = condition->expressionString;
		}
		else if (const std::optional<MemoryAccess> access = PendingAccess(*cpu))
		{
			const std::vector<MemCheck> hit = WatchpointsHit(*cpu, *access);
			if (!hit.empty())
			{
				s_pause.kind = PauseKind::Watchpoint;
				s_pause.address = hit.front().start;
				s_pause.size = hit.front().end - hit.front().start;
				s_pause.watch_type = WatchType(hit.front().memCond);
				if (hit.front().hasCond)
					s_pause.condition = hit.front().cond.expressionString;
				s_pause.access = *access;
				std::array<u8, 16> bytes = {};
				if (access->store && StoredBytes(*cpu, *access, &bytes))
				{
					s_pause.stored = "0x";
					for (u32 i = access->size; i > 0; i--)
						s_pause.stored += fmt::format("{:02x}", bytes[i - 1]);
				}
			}
		}

		// Each CPU's stop is skipped by the breakpoint check when the machine
		// runs again, or it would stop there at once.
		CBreakPoints::SetSkipFirst(BREAKPOINT_EE, r5900Debug.getPC());
		CBreakPoints::SetSkipFirst(BREAKPOINT_IOP, r3000Debug.getPC());
	}

	void OnMachineResumed()
	{
		s_pause = PauseRecord();
		CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_IOP_AND_EE);
	}

	void WritePauseReason(rapidjson::Value& out, rapidjson::Document::AllocatorType& allocator)
	{
		out.SetObject();
		auto add = [&out, &allocator](const char* key, std::string_view text) {
			out.AddMember(rapidjson::StringRef(key), Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator), allocator);
		};

		const PauseRecord& pause = s_pause;
		switch (pause.kind)
		{
			case PauseKind::Requested:
				add("kind", "requested");
				add("description", "Paused on request (pause, advance_frames, the emulator's window or a tool that pauses), "
								   "not by a breakpoint.");
				return;
			case PauseKind::Step:
				add("kind", "step");
				add("cpu", CPUName(pause.cpu));
				add("pc", FormatAddress(pause.pc));
				add("description", fmt::format("A step of the {} stopped at {}.", CPUName(pause.cpu), FormatAddress(pause.address)));
				return;
			case PauseKind::Breakpoint:
				add("kind", "breakpoint");
				add("cpu", CPUName(pause.cpu));
				add("address", FormatAddress(pause.address));
				add("pc", FormatAddress(pause.pc));
				if (pause.condition.empty())
					out.AddMember("condition", Value(rapidjson::kNullType), allocator);
				else
					add("condition", pause.condition);
				add("description", fmt::format("Breakpoint of the {} at {}{}.", CPUName(pause.cpu), FormatAddress(pause.address),
									   (pause.address == pause.pc) ? std::string() :
																	 fmt::format(", the delay slot of the branch at pc {}", FormatAddress(pause.pc))));
				return;
			case PauseKind::Watchpoint:
				add("kind", "watchpoint");
				add("cpu", CPUName(pause.cpu));
				add("address", FormatAddress(pause.address));
				out.AddMember("size", pause.size, allocator);
				add("type", pause.watch_type);
				if (pause.condition.empty())
					out.AddMember("condition", Value(rapidjson::kNullType), allocator);
				else
					add("condition", pause.condition);
				add("access", pause.access.store ? "write" : "read");
				add("access_address", FormatAddress(pause.access.address));
				out.AddMember("access_size", pause.access.size, allocator);
				if (pause.stored.empty())
					out.AddMember("value", Value(rapidjson::kNullType), allocator);
				else
					add("value", pause.stored);
				add("pc", FormatAddress(pause.pc));
				add("instruction_address", FormatAddress(pause.access.instruction_address));
				add("instruction", InstructionText(pause.cpu, pause.access.instruction_address));
				add("description", fmt::format("Watchpoint of the {} on {} ({} bytes): the {} at {} is about to {} {} byte(s) at {}.",
									   CPUName(pause.cpu), FormatAddress(pause.address), pause.size, CPUName(pause.cpu),
									   FormatAddress(pause.access.instruction_address), pause.access.store ? "write" : "read",
									   pause.access.size, FormatAddress(pause.access.address)));
				return;
		}
	}

	void RegisterCpuTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"read_registers",
			"Read CPU registers",
			"Reads the registers of one of the two processors, 'cpu': \"ee\" (the Emotion Engine, the main CPU, with "
			"its FPU and the vector units VU0 and VU1) or \"iop\" (the I/O processor). Without 'category' every "
			"category of that CPU is read; with it, only that one. EE categories: gpr (the 32 general purpose "
			"registers, 128 bits each), special (pc 32 bits; hi and lo 128 bits, the upper half being HI1 and LO1), "
			"cop0 (system control, 32 bits), fpu (f00-f31, acc, fcr0 and fcr31, 32 bits), vu0_vf and vu1_vf (vf00-vf31 "
			"and acc, 128 bits, the w component in the high 32 bits and x in the low ones), vu0_vi and vu1_vi (vi00-vi15 "
			"16 bits, then the control registers, 32 bits). IOP categories: gpr and special (pc, hi, lo), all 32 bits. "
			"Answers 'cpu', 'state' and 'categories', an object of categories each mapping register names to "
			"values written as 0x and one hexadecimal digit per 4 bits, so the number of digits is the width. Works "
			"while the machine is running (a snapshot taken at a frame boundary) or paused; fails when no game is "
			"running. Changes nothing.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Which processor."},)"
			R"("category":{"type":"string","enum":["gpr","special","cop0","fpu","vu0_vf","vu0_vi","vu1_vf","vu1_vi"],)"
			R"("description":"Only this category. The IOP has only gpr and special."}},)"
			R"("required":["cpu"],"additionalProperties":false})",
			[&server](const Value& arguments) { return ReadRegisters(server, arguments); },
		});

		tools.push_back({
			"write_register",
			"Write a CPU register",
			"Sets one register of the EE or the IOP, named by 'cpu', 'category' and 'name' as read_registers lists "
			"them (names are matched without regard to case). 'value' is a hexadecimal string starting with 0x with at "
			"most one digit per 4 bits of the register (32 digits for a 128-bit register); fewer digits are zero "
			"extended. Only allowed while the machine is paused: call pause first. The value is stored as is, without "
			"the side effects the game's own write would have (writing cmsar1 or fbrst does not start or reset a "
			"vector unit). Registers fixed by the hardware (zero, vf00, vi00, fcr0) are refused. Answers the "
			"register's 'previous' value and the 'value' read back after the write.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Which processor."},)"
			R"("category":{"type":"string","enum":["gpr","special","cop0","fpu","vu0_vf","vu0_vi","vu1_vf","vu1_vi"],)"
			R"("description":"Category of the register. The IOP has only gpr and special."},)"
			R"("name":{"type":"string","description":"Register name, such as a0, sp, pc, status, f12, vf05 or vi03."},)"
			R"("value":{"type":"string","pattern":"^0[xX][0-9a-fA-F]{1,32}$","description":"New value in hexadecimal."}},)"
			R"("required":["cpu","category","name","value"],"additionalProperties":false})",
			[&server](const Value& arguments) { return WriteRegisterTool(server, arguments); },
		});

		tools.push_back({
			"disassemble",
			"Disassemble code",
			"Turns the machine code of the EE or the IOP ('cpu') into assembly text, the same lines the PCSX2 debugger's "
			"disassembly view shows, including the function names it puts in place of call targets. Starts at 'address' "
			"(a multiple of 4), or at the CPU's program counter when it is left out, and answers up to 'count' lines. "
			"A line is usually one instruction (4 bytes); a line the debugger shows as a pseudo-instruction that "
			"combines two instructions, such as li, is 8 bytes. Each line has 'address', 'size' in bytes, 'code' (the "
			"32-bit words, in hexadecimal), 'mnemonic', 'operands', 'text' (the mnemonic padded to 8 characters, a space, "
			"the operands) and 'is_pc'; the line at the program counter of a conditional branch also has "
			"'condition_met', whether the branch will be taken. Also answers 'pc', the start 'address' and 'function', "
			"the name of the function the start address is in (empty when unknown). Stops early at the end of code "
			"memory; an address that is unmapped or a hardware register is refused. Works while the machine is running "
			"(a snapshot at a frame boundary) or paused. Changes nothing.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("cpu":{{"type":"string","enum":["ee","iop"],"description":"Which processor."}},)"
						R"("address":{{"type":"string","pattern":"^0[xX][0-9a-fA-F]{{1,8}}$",)"
						R"("description":"First address, in hexadecimal. Default: the program counter."}},)"
						R"("count":{{"type":"integer","minimum":1,"maximum":{},"default":{},"description":"How many lines."}}}},)"
						R"("required":["cpu"],"additionalProperties":false}})",
				MAX_DISASSEMBLY_LINES, DEFAULT_DISASSEMBLY_LINES),
			[&server](const Value& arguments) { return Disassemble(server, arguments); },
		});

		const std::string step_schema = fmt::format(R"({{"type":"object","properties":{{)"
													R"("cpu":{{"type":"string","enum":["ee","iop"],"description":"Which processor steps."}},)"
													R"("timeout_ms":{{"type":"integer","minimum":1,"maximum":{},"default":{},)"
													R"("description":"Longest wait for the step to finish, in milliseconds."}}}},)"
													R"("required":["cpu"],"additionalProperties":false}})",
			MAX_STEP_WAIT_MS, DEFAULT_STEP_WAIT_MS);
		const char* const step_common =
			" Only allowed while the machine is paused: call pause first. The step runs the whole machine (both CPUs) until "
			"the chosen one reaches the next stop and pauses it there; when that takes longer than 'timeout_ms' the machine "
			"is paused wherever it is and the answer is an error giving that pc. Answers 'previous_pc', 'target' (where "
			"the step was meant to stop), 'pc' (where it stopped), 'reached' (false when something else, such as "
			"another breakpoint or a pause from the emulator's window, stopped it first), 'instruction' (the "
			"disassembly at 'pc') and 'state' (paused).";

		tools.push_back({
			"step_into",
			"Step into",
			std::string("Runs one instruction of the EE or the IOP ('cpu') and stops at the next one it executes. A jump or "
						"branch is run together with its delay slot and stops at the instruction the branch leads to, so "
						"a call (jal, jalr) stops at the first instruction of the called function; a syscall stops at "
						"the exception handler.") +
				step_common,
			step_schema,
			[&server](const Value& arguments) { return Step(server, arguments, StepKind::Into); },
		});

		tools.push_back({
			"step_over",
			"Step over",
			std::string("Like step_into, except that a call (jal, jalr) and a syscall are run to their end: the "
						"step stops at the instruction after the call's delay slot (the call's address + 8), or after "
						"the syscall, instead of inside the called code.") +
				step_common,
			step_schema,
			[&server](const Value& arguments) { return Step(server, arguments, StepKind::Over); },
		});

		tools.push_back({
			"step_out",
			"Step out",
			std::string("Runs the EE or the IOP ('cpu') until the current function returns, stopping at the return "
						"address in its caller, the 'pc' of the second frame get_backtrace lists. Refused when the call "
						"stack has no caller.") +
				step_common,
			step_schema,
			[&server](const Value& arguments) { return Step(server, arguments, StepKind::Out); },
		});

		tools.push_back({
			"get_backtrace",
			"Get the call stack",
			"Answers the call stack of the EE or the IOP ('cpu'), worked out the way the PCSX2 debugger's stack view "
			"does: from the program counter, the return address register and the stack pointer of the thread the CPU "
			"is running, following the stack frames found by analysing the code. The result is a best guess. "
			"'frames' starts with the current function and is never empty: on a thread's entry point it holds that "
			"one function, with 'stack_size' 0; each frame has 'entry' (where the function starts) and "
			"'function' (its name, empty when unknown), 'pc' (where it is: the current instruction in the first frame, "
			"the return address in the others), 'instruction' (the disassembly at 'pc'), 'sp' and 'stack_size' (bytes). "
			"Also answers 'pc' and 'thread', the id of the running thread or null when none was found. Works while the "
			"machine is running (a snapshot at a frame boundary) or paused. Changes nothing.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Which processor."}},)"
			R"("required":["cpu"],"additionalProperties":false})",
			[&server](const Value& arguments) { return GetBacktrace(server, arguments); },
		});

		const char* const condition_help =
			"Optional expression of the PCSX2 debugger's expression parser; the stop happens only when it is not zero. "
			"Numbers are hexadecimal unless written otherwise (10 is sixteen; 0x10 works too). Registers by name (a0, "
			"v0, sp, ra, r0-r31, f0-f31, pc, hi, lo; only their low 64 bits), [address] reads 4 bytes of memory and "
			"[address,size] reads 1, 2, 4 or 8, and the operators of C (+ - * / % << >> & | ^ ~ ! == != < <= > >= && || "
			"?:). Function and variable names of the symbol table stand for their addresses.";

		tools.push_back({
			"set_breakpoint",
			"Set a breakpoint",
			"Sets an execution breakpoint: the machine pauses when the chosen CPU ('cpu', \"ee\" or \"iop\") is about to "
			"run the instruction at 'address', before it runs. With 'condition' it pauses only when the expression is "
			"true at that moment. A breakpoint already at that address is replaced, with this condition or none. "
			"Breakpoints stay until removed, through pauses and resets; they are shared with the PCSX2 debugger window. "
			"The address has to be a multiple of 4 in the CPU's code memory. Works while the machine is running or "
			"paused; a running machine keeps running. After a breakpoint pauses the machine, wait_for_pause tells which "
			"one, and resume carries on without stopping again at the same instruction. Answers 'cpu', 'address', "
			"'condition' (null for none), 'replaced', 'instruction' (the disassembly at the address) and 'function'. "
			"A condition that does not parse is refused.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("cpu":{{"type":"string","enum":["ee","iop"],"description":"Which processor."}},)"
						R"("address":{{"type":"string","pattern":"^0[xX][0-9a-fA-F]{{1,8}}$","description":"Instruction address, in hexadecimal."}},)"
						R"("condition":{{"type":"string","minLength":1,"maxLength":{},"description":"{}"}}}},)"
						R"("required":["cpu","address"],"additionalProperties":false}})",
				MAX_CONDITION_LENGTH, condition_help),
			[&server](const Value& arguments) { return SetBreakpoint(server, arguments); },
		});

		tools.push_back({
			"set_watchpoint",
			"Set a watchpoint",
			"Sets a memory watchpoint on 'size' bytes from 'address' of the chosen CPU's address space ('cpu'): the "
			"machine pauses when that CPU is about to run a load or store instruction that touches any of those bytes, "
			"before the access happens. 'type' says which accesses stop it: \"read\" (loads), \"write\" (stores) or "
			"\"change\" (stores that would write a value different from the one in the watched bytes). Only the CPU's "
			"own load and store instructions are watched: DMA transfers and the MCP's write_memory do not stop it. "
			"With 'condition' it stops only when the expression is true. A watchpoint on the same address and size is "
			"replaced. They stay until removed and are shared with the PCSX2 debugger window. The EE treats an address "
			"and its mirrors (such as 0x00100000 and 0x80100000) as the same; the IOP compares addresses as written. "
			"After a watchpoint pauses the machine, wait_for_pause tells which one, the address accessed and the pc "
			"of the instruction. Works while the machine is running or paused. Answers 'cpu', 'address', 'size', "
			"'type', 'condition' (null for none) and 'replaced'.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("cpu":{{"type":"string","enum":["ee","iop"],"description":"Which processor's accesses."}},)"
						R"("address":{{"type":"string","pattern":"^0[xX][0-9a-fA-F]{{1,8}}$","description":"First watched byte, in hexadecimal."}},)"
						R"("size":{{"type":"integer","minimum":1,"maximum":{},"default":{},"description":"How many bytes are watched."}},)"
						R"("type":{{"type":"string","enum":["read","write","change"],"description":"Which accesses stop the machine."}},)"
						R"("condition":{{"type":"string","minLength":1,"maxLength":{},"description":"{}"}}}},)"
						R"("required":["cpu","address","type"],"additionalProperties":false}})",
				MAX_WATCH_SIZE, DEFAULT_WATCH_SIZE, MAX_CONDITION_LENGTH, condition_help),
			[&server](const Value& arguments) { return SetWatchpoint(server, arguments); },
		});

		tools.push_back({
			"list_breakpoints",
			"List breakpoints and watchpoints",
			"Lists the execution breakpoints and the memory watchpoints of the CPU named by 'cpu', or of both when it is "
			"left out, including those set in the PCSX2 debugger window. 'breakpoints' has 'cpu', 'address', "
			"'condition' (null for none), 'enabled', 'hits' (times it was reached with its condition true), "
			"'instruction' and 'description'; 'watchpoints' has 'cpu', 'address', 'size', 'type' (read, write, change, "
			"or read_write and read_change for ones made in the debugger window), 'condition', 'enabled', 'hits' (for "
			"a change watchpoint every store counts, also one that changed nothing) and 'description'. The temporary "
			"breakpoints of the step tools are not listed. Works with or without a game running. Changes nothing.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Only this processor's. Default: both."}},)"
			R"("additionalProperties":false})",
			[&server](const Value& arguments) { return ListBreakpoints(server, arguments); },
		});

		tools.push_back({
			"remove_breakpoint",
			"Remove a breakpoint or watchpoint",
			"Removes one breakpoint or watchpoint of the CPU 'cpu'. 'kind' is \"breakpoint\", named by its 'address', "
			"or \"watchpoint\", named by its 'address' and 'size' (default 4) as list_breakpoints shows them. Fails "
			"when there is no such breakpoint or watchpoint. Answers what was removed.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("cpu":{{"type":"string","enum":["ee","iop"],"description":"Which processor."}},)"
						R"("kind":{{"type":"string","enum":["breakpoint","watchpoint"],"description":"What to remove."}},)"
						R"("address":{{"type":"string","pattern":"^0[xX][0-9a-fA-F]{{1,8}}$","description":"Its address, in hexadecimal."}},)"
						R"("size":{{"type":"integer","minimum":1,"maximum":{},"default":{},"description":"Watched bytes of a watchpoint."}}}},)"
						R"("required":["cpu","kind","address"],"additionalProperties":false}})",
				MAX_WATCH_SIZE, DEFAULT_WATCH_SIZE),
			[&server](const Value& arguments) { return RemoveBreakpoint(server, arguments); },
		});

		tools.push_back({
			"remove_all_breakpoints",
			"Remove all breakpoints and watchpoints",
			"Removes every execution breakpoint and memory watchpoint of the CPU named by 'cpu', or of both when it is "
			"left out, those of the PCSX2 debugger window included. A paused machine stays paused. Answers "
			"'breakpoints_removed' and 'watchpoints_removed', how many there were.",
			R"({"type":"object","properties":{)"
			R"("cpu":{"type":"string","enum":["ee","iop"],"description":"Only this processor's. Default: both."}},)"
			R"("additionalProperties":false})",
			[&server](const Value& arguments) { return RemoveAllBreakpoints(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the CPU tools: {}", error));
	}
} // namespace MCP
