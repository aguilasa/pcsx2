// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "DebugTools/Debug.h"
#include "DebugTools/DebugInterface.h"
#include "MTVU.h"
#include "R3000A.h"
#include "R5900.h"
#include "VMManager.h"
#include "VU.h"

#include "common/Console.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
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
	} // namespace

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

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the CPU register tools: {}", error));
	}
} // namespace MCP
