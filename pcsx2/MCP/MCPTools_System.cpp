// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "Achievements.h"
#include "BuildVersion.h"
#include "Counters.h"
#include "Host.h"
#include "VMManager.h"

#include "common/Console.h"

#include "fmt/format.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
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

		// Execution control. Every change of the machine's state is made on the CPU
		// thread, the thread the GUI's own pause, resume and reset requests run on.
		//
		// The frame number reported is g_FrameCount: the vsync counter that frame
		// advance steps by (one vsync, one frame), that a reset sets back to zero
		// and that save states carry. It is read on the CPU thread.

		// Longest a handler waits for the machine to pause. Handlers run one at a
		// time, so this is also the longest the server stays busy with one call.
		constexpr s64 MAX_WAIT_MS = 10000;
		constexpr s64 MAX_ADVANCE_FRAMES = 600;
		constexpr s64 DEFAULT_ADVANCE_WAIT_MS = 5000;
		constexpr auto PAUSE_POLL_INTERVAL = std::chrono::milliseconds(5);

		struct Execution
		{
			VMState state = VMState::Shutdown;
			u32 frame = 0;
		};

		// On the CPU thread.
		Execution ReadExecution()
		{
			return Execution{VMManager::GetState(), static_cast<u32>(g_FrameCount)};
		}

		ToolResult ExecutionResult(const Execution& execution)
		{
			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, "state", GetVMStateName(execution.state));
			result.AddMember("frame", execution.frame, result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}

		// Pause, resume and frame advance only act on a machine that is running or
		// paused: changing the state of one that is starting, resetting or
		// stopping would cancel what it is doing.
		bool IsControllable(VMState state)
		{
			return (state == VMState::Running || state == VMState::Paused);
		}

		ToolResult NotControllable(VMState state)
		{
			if (state == VMState::Shutdown)
				return ToolResult::Error("No game is running: start one first.");

			return ToolResult::Error(fmt::format(
				"The virtual machine is {}; this works only while it is running or paused. Try again shortly.",
				GetVMStateName(state)));
		}

		std::string_view ArgumentName(const Value& name)
		{
			const std::string_view text(name.GetString(), name.GetStringLength());
			return text.substr(0, 64);
		}

		// Refuses an argument the tool does not take, so a misspelt name is not
		// silently ignored.
		std::optional<ToolResult> RejectUnknownArguments(const Value& arguments, std::initializer_list<std::string_view> known)
		{
			for (auto it = arguments.MemberBegin(); it != arguments.MemberEnd(); ++it)
			{
				const std::string_view name(it->name.GetString(), it->name.GetStringLength());
				if (std::find(known.begin(), known.end(), name) != known.end())
					continue;

				if (known.size() == 0)
					return ToolResult::Error(fmt::format("Unknown argument '{}': this tool takes no arguments.", ArgumentName(it->name)));

				return ToolResult::Error(fmt::format("Unknown argument '{}'.", ArgumentName(it->name)));
			}

			return std::nullopt;
		}

		// Reads the whole-number argument `name` into `value`, `fallback` when it
		// is absent and the argument is optional.
		std::optional<ToolResult> ReadInteger(const Value& arguments, const char* name, s64 min, s64 max,
			std::optional<s64> fallback, s64* value)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
			{
				if (!fallback.has_value())
					return ToolResult::Error(fmt::format("Missing argument '{}', a whole number from {} to {}.", name, min, max));

				*value = fallback.value();
				return std::nullopt;
			}

			if (!it->value.IsInt64() || it->value.GetInt64() < min || it->value.GetInt64() > max)
				return ToolResult::Error(fmt::format("'{}' has to be a whole number from {} to {}.", name, min, max));

			*value = it->value.GetInt64();
			return std::nullopt;
		}

		enum class WaitOutcome
		{
			Paused,
			TimedOut,
			Stopped,
			Unavailable,
		};

		// Polls the machine until it is paused, it goes away, or `timeout_ms`
		// passes. Each poll goes through RunOnCPUThread(), which also ends the wait
		// as soon as the server starts stopping. With `reason`, the poll that
		// finds the machine paused also writes there why it paused.
		WaitOutcome WaitUntilPaused(const MCPServer& server, s64 timeout_ms, Execution* execution,
			rapidjson::Document* reason = nullptr)
		{
			using Clock = std::chrono::steady_clock;
			const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
			for (;;)
			{
				const bool ran = server.RunOnCPUThread([execution, reason]() {
					*execution = ReadExecution();
					if (reason && execution->state == VMState::Paused)
						WritePauseReason(*reason, reason->GetAllocator());
				});
				if (!ran)
					return WaitOutcome::Unavailable;

				if (execution->state == VMState::Paused)
					return WaitOutcome::Paused;
				if (execution->state == VMState::Shutdown || execution->state == VMState::Stopping)
					return WaitOutcome::Stopped;

				const Clock::time_point now = Clock::now();
				if (now >= deadline)
					return WaitOutcome::TimedOut;

				std::this_thread::sleep_for(std::min<Clock::duration>(deadline - now, PAUSE_POLL_INTERVAL));
			}
		}

		ToolResult SetPaused(const MCPServer& server, const Value& arguments, bool paused)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			VMState before = VMState::Shutdown;
			Execution after;
			const bool ran = server.RunOnCPUThread([&before, &after, paused]() {
				before = VMManager::GetState();
				if (IsControllable(before))
					VMManager::SetPaused(paused);
				after = ReadExecution();
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!IsControllable(before))
				return NotControllable(before);

			// A pause requested from inside a frame lets the CPU finish the code it
			// is running, which can still end that frame. The frame is read again
			// once the CPU thread has come back for more work, so the number
			// answered is the one the machine stays on.
			if (paused && !server.RunOnCPUThread([&after]() { after = ReadExecution(); }))
				return CPUThreadUnavailable();

			return ExecutionResult(after);
		}

		ToolResult Reset(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			VMState before = VMState::Shutdown;
			bool accepted = false;
			Execution after;
			const bool ran = server.RunOnCPUThread([&before, &accepted, &after]() {
				before = VMManager::GetState();
				if (before == VMState::Resetting)
					accepted = true;
				else if (IsControllable(before))
					accepted = VMManager::RequestReset();
				after = ReadExecution();
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (before != VMState::Resetting && !IsControllable(before))
				return NotControllable(before);
			if (!accepted)
				return ToolResult::Error("The reset was cancelled: the memory card is being written. Try again shortly.");

			return ExecutionResult(after);
		}

		ToolResult AdvanceFrames(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"count", "timeout_ms"}))
				return std::move(*refused);

			s64 count = 0;
			s64 timeout_ms = 0;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "count", 1, MAX_ADVANCE_FRAMES, 1, &count))
				return std::move(*refused);
			if (std::optional<ToolResult> refused =
					ReadInteger(arguments, "timeout_ms", 1, MAX_WAIT_MS, DEFAULT_ADVANCE_WAIT_MS, &timeout_ms))
				return std::move(*refused);

			VMState before = VMState::Shutdown;
			bool hardcore = false;
			u32 first_frame = 0;
			const bool ran = server.RunOnCPUThread([&before, &hardcore, &first_frame, count]() {
				before = VMManager::GetState();
				if (!IsControllable(before))
					return;

				// FrameAdvance() refuses quietly in hardcore mode, it only shows a message.
				hardcore = Achievements::IsHardcoreModeActive();
				if (hardcore)
					return;

				first_frame = static_cast<u32>(g_FrameCount);
				VMManager::FrameAdvance(static_cast<u32>(count));
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!IsControllable(before))
				return NotControllable(before);
			if (hardcore)
				return ToolResult::Error("Frame advance is not allowed while RetroAchievements hardcore mode is active.");

			Execution after;
			switch (WaitUntilPaused(server, timeout_ms, &after))
			{
				case WaitOutcome::Paused:
					break;
				case WaitOutcome::TimedOut:
					return ToolResult::Error(fmt::format(
						"The machine did not finish advancing {} frame(s) within {} ms (now at frame {}). It goes on "
						"and pauses by itself when done; wait_for_pause waits for that.",
						count, timeout_ms, after.frame));
				case WaitOutcome::Stopped:
					return ToolResult::Error("The virtual machine stopped while advancing frames.");
				case WaitOutcome::Unavailable:
					return CPUThreadUnavailable();
			}

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, "state", GetVMStateName(after.state));
			result.AddMember("previous_frame", first_frame, result.GetAllocator());
			result.AddMember("frame", after.frame, result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}

		ToolResult WaitForPause(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"timeout_ms"}))
				return std::move(*refused);

			s64 timeout_ms = 0;
			if (std::optional<ToolResult> refused = ReadInteger(arguments, "timeout_ms", 1, MAX_WAIT_MS, std::nullopt, &timeout_ms))
				return std::move(*refused);

			Execution after;
			rapidjson::Document reason;
			switch (WaitUntilPaused(server, timeout_ms, &after, &reason))
			{
				case WaitOutcome::Paused:
				{
					rapidjson::Document result(rapidjson::kObjectType);
					AddString(result, "state", GetVMStateName(after.state));
					result.AddMember("frame", after.frame, result.GetAllocator());
					result.AddMember("reason", rapidjson::Value(reason, result.GetAllocator()), result.GetAllocator());
					return ToolResult::Structured(std::move(result));
				}
				case WaitOutcome::TimedOut:
					return ToolResult::Error(fmt::format(
						"Timed out after {} ms: the machine is still {} (frame {}).", timeout_ms, GetVMStateName(after.state), after.frame));
				case WaitOutcome::Stopped:
					return NotControllable(after.state);
				case WaitOutcome::Unavailable:
					break;
			}

			return CPUThreadUnavailable();
		}

		// Reads the optional true/false argument `name` into `value`, `fallback`
		// when it is absent.
		std::optional<ToolResult> ReadBoolean(const Value& arguments, const char* name, bool fallback, bool* value)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd())
			{
				*value = fallback;
				return std::nullopt;
			}

			if (!it->value.IsBool())
				return ToolResult::Error(fmt::format("'{}' has to be true or false.", name));

			*value = it->value.GetBool();
			return std::nullopt;
		}

		// Shutting down goes through the host, the way the emulator's own
		// "Shut Down" does, so the window and the CPU thread's loop follow. The
		// request only marks the machine as stopping; the CPU thread tears it
		// down once it is back in its loop, which is waited for here.
		ToolResult Shutdown(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"save_resume_state"}))
				return std::move(*refused);

			bool save_resume_state = false;
			if (std::optional<ToolResult> refused = ReadBoolean(arguments, "save_resume_state", false, &save_resume_state))
				return std::move(*refused);

			VMState before = VMState::Shutdown;
			const bool ran = server.RunOnCPUThread([&before, save_resume_state]() {
				before = VMManager::GetState();
				if (IsControllable(before))
					Host::RequestVMShutdown(false, save_resume_state, save_resume_state);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (before != VMState::Stopping && !IsControllable(before))
				return NotControllable(before);

			using Clock = std::chrono::steady_clock;
			const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(MAX_WAIT_MS);
			VMState after = before;
			for (;;)
			{
				if (!server.RunOnCPUThread([&after]() { after = VMManager::GetState(); }))
					return CPUThreadUnavailable();
				if (after == VMState::Shutdown)
					break;
				if (Clock::now() >= deadline)
				{
					return ToolResult::Error(fmt::format(
						"The virtual machine was asked to shut down but is still {} after {} ms.", GetVMStateName(after), MAX_WAIT_MS));
				}

				std::this_thread::sleep_for(PAUSE_POLL_INTERVAL);
			}

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, "state", GetVMStateName(after));
			result.AddMember("resume_state_saved", save_resume_state, result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}

		// Emulation speed. Each limiter mode has its own target, a fraction of the
		// console's real speed held in EmuConfig.EmulationSpeed; the speed hotkeys
		// change the same fields. A change lives in the running configuration
		// only: it is not written to the settings file, and the next reload of the
		// settings (boot, the game's executable starting, a disc change, shutdown)
		// brings back the saved targets.
		constexpr double MIN_SPEED_PERCENT = 5.0;
		constexpr double MAX_SPEED_PERCENT = 1000.0;

		struct SpeedMode
		{
			const char* name;
			LimiterModeType type;
		};

		constexpr SpeedMode SPEED_MODES[] = {
			{"normal", LimiterModeType::Nominal},
			{"turbo", LimiterModeType::Turbo},
			{"slow_motion", LimiterModeType::Slomo},
			{"unlimited", LimiterModeType::Unlimited},
		};

		const char* GetSpeedModeName(LimiterModeType type)
		{
			for (const SpeedMode& mode : SPEED_MODES)
			{
				if (mode.type == type)
					return mode.name;
			}

			return "unknown";
		}

		// The target of a mode, or nullptr for unlimited, which has none.
		float* GetSpeedScalar(LimiterModeType type)
		{
			switch (type)
			{
				case LimiterModeType::Nominal:
					return &EmuConfig.EmulationSpeed.NominalScalar;
				case LimiterModeType::Turbo:
					return &EmuConfig.EmulationSpeed.TurboScalar;
				case LimiterModeType::Slomo:
					return &EmuConfig.EmulationSpeed.SlomoScalar;
				default:
					return nullptr;
			}
		}

		double ToPercent(float scalar)
		{
			return std::round(static_cast<double>(scalar) * 1000.0) / 10.0;
		}

		ToolResult SetSpeed(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"mode", "percent"}))
				return std::move(*refused);

			std::optional<LimiterModeType> mode;
			if (const auto it = arguments.FindMember("mode"); it != arguments.MemberEnd())
			{
				if (it->value.IsString())
				{
					const std::string_view name(it->value.GetString(), it->value.GetStringLength());
					for (const SpeedMode& known : SPEED_MODES)
					{
						if (name == known.name)
							mode = known.type;
					}
				}
				if (!mode.has_value())
					return ToolResult::Error("'mode' has to be one of: normal, turbo, slow_motion, unlimited.");
			}

			std::optional<double> percent;
			if (const auto it = arguments.FindMember("percent"); it != arguments.MemberEnd())
			{
				if (!it->value.IsNumber() || !(it->value.GetDouble() >= MIN_SPEED_PERCENT) ||
					!(it->value.GetDouble() <= MAX_SPEED_PERCENT))
				{
					return ToolResult::Error(
						fmt::format("'percent' has to be a number from {} to {}.", MIN_SPEED_PERCENT, MAX_SPEED_PERCENT));
				}
				percent = it->value.GetDouble();
			}

			if (!mode.has_value() && !percent.has_value())
				return ToolResult::Error("Give 'mode', 'percent' or both.");
			if (percent.has_value() && mode == LimiterModeType::Unlimited)
				return ToolResult::Error("The unlimited mode has no target speed: leave 'percent' out.");

			VMState state = VMState::Shutdown;
			std::optional<ToolResult> failure;
			LimiterModeType active = LimiterModeType::Nominal;
			float target = 0.0f;
			float scalars[3] = {};
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!IsControllable(state))
					return;

				const LimiterModeType chosen = mode.value_or(VMManager::GetLimiterMode());
				if (percent.has_value())
				{
					float* scalar = GetSpeedScalar(chosen);
					if (!scalar)
					{
						failure = ToolResult::Error(
							"The emulator is in the unlimited mode, which has no target speed: give 'mode' as well.");
						return;
					}
					if (percent.value() < 100.0 && Achievements::IsHardcoreModeActive())
					{
						failure = ToolResult::Error("Speeds below 100% are not allowed in RetroAchievements hardcore mode.");
						return;
					}

					*scalar = static_cast<float>(percent.value() / 100.0);
				}

				// SetLimiterMode() does nothing when the mode stays the same, so the
				// target is worked out again for a new percentage.
				if (chosen != VMManager::GetLimiterMode())
					VMManager::SetLimiterMode(chosen);
				else
					VMManager::UpdateTargetSpeed();

				active = VMManager::GetLimiterMode();
				target = VMManager::GetTargetSpeed();
				scalars[0] = EmuConfig.EmulationSpeed.NominalScalar;
				scalars[1] = EmuConfig.EmulationSpeed.TurboScalar;
				scalars[2] = EmuConfig.EmulationSpeed.SlomoScalar;
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!IsControllable(state))
				return NotControllable(state);
			if (failure.has_value())
				return std::move(*failure);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, "mode", GetSpeedModeName(active));
			result.AddMember("target_percent", ToPercent(target), allocator);
			result.AddMember("normal_percent", ToPercent(scalars[0]), allocator);
			result.AddMember("turbo_percent", ToPercent(scalars[1]), allocator);
			result.AddMember("slow_motion_percent", ToPercent(scalars[2]), allocator);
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

		tools.push_back({
			"pause",
			"Pause emulation",
			"Freezes the virtual machine where it is; nothing is lost and resume carries on from there. Pausing a "
			"machine that is already paused changes nothing. Answers 'state' (paused) and 'frame', the number of "
			"video frames (vsyncs) emulated since the last boot or reset. Fails when no game is running, or while "
			"the machine is starting, resetting or stopping. Takes no arguments.",
			{},
			[&server](const Value& arguments) { return SetPaused(server, arguments, true); },
		});

		tools.push_back({
			"resume",
			"Resume emulation",
			"Lets a paused virtual machine run again. Resuming one that is already running changes nothing. Answers "
			"'state' (running) and 'frame', the number of video frames emulated since the last boot or reset. Fails "
			"when no game is running, or while the machine is starting, resetting or stopping. Takes no arguments.",
			{},
			[&server](const Value& arguments) { return SetPaused(server, arguments, false); },
		});

		tools.push_back({
			"reset",
			"Reset the console",
			"Restarts the emulated console as if its reset button were pressed: the game boots again from the "
			"start, and unsaved progress in it is lost. A paused machine is reset at once and stays paused; a running "
			"one answers 'state' resetting and is back to running a moment later. 'frame' counts again from 0 after "
			"the reset. Refused while the memory card is being written, and when no game is running. Takes no "
			"arguments.",
			{},
			[&server](const Value& arguments) { return Reset(server, arguments); },
		});

		tools.push_back({
			"advance_frames",
			"Advance frames",
			"Runs the virtual machine for 'count' video frames (vsyncs) and pauses it again, then answers "
			"'previous_frame' and 'frame', the frame number before and after, and 'state' (paused). Works on a paused "
			"or a running machine; a running one is paused at the end. Waits at most 'timeout_ms' for the frames to "
			"be emulated; when that runs out the answer is an error, and the machine still pauses by itself once the "
			"frames are done. Not allowed in RetroAchievements hardcore mode.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("count":{{"type":"integer","minimum":1,"maximum":{},"default":1,"description":"How many frames to run."}},)"
						R"("timeout_ms":{{"type":"integer","minimum":1,"maximum":{},"default":{},)"
						R"("description":"Longest wait for the frames, in milliseconds."}}}},)"
						R"("additionalProperties":false}})",
				MAX_ADVANCE_FRAMES, MAX_WAIT_MS, DEFAULT_ADVANCE_WAIT_MS),
			[&server](const Value& arguments) { return AdvanceFrames(server, arguments); },
		});

		tools.push_back({
			"wait_for_pause",
			"Wait until paused",
			"Blocks until the virtual machine is paused, for at most 'timeout_ms' milliseconds, then answers 'state' "
			"(paused), 'frame' and 'reason', why it paused. Answers at once when it is already paused. Useful to wait "
			"for a breakpoint or watchpoint, after advance_frames ran out of time, or for a pause made in the "
			"emulator's window. 'reason' has 'kind' and a readable 'description'. Kinds: \"breakpoint\" ('cpu', the "
			"breakpoint's 'address', 'pc' where the CPU stopped, 'condition'); \"watchpoint\" ('cpu', the watched "
			"'address', 'size' and 'type', 'condition', 'access' read or write, 'access_address' and 'access_size' of "
			"the access, 'value' (what a store is about to write, in hexadecimal, or null for a load or a store that "
			"merges with memory such as swl), 'pc', and 'instruction_address' and 'instruction' of the load or "
			"store, which has not run yet); \"step\" (a step tool stopped, 'cpu' and 'pc'); \"requested\" (pause, "
			"advance_frames, the emulator's window, or anything else that is not a breakpoint). When the time runs out "
			"the answer is an error telling the state the machine is in; the machine itself is not touched. Fails at "
			"once when no game is running.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("timeout_ms":{{"type":"integer","minimum":1,"maximum":{},)"
						R"("description":"Longest wait, in milliseconds."}}}},)"
						R"("required":["timeout_ms"],"additionalProperties":false}})",
				MAX_WAIT_MS),
			[&server](const Value& arguments) { return WaitForPause(server, arguments); },
		});

		tools.push_back({
			"shutdown",
			"Shut down the virtual machine",
			"Stops the game and destroys the virtual machine, as the emulator's Shut Down command does, without "
			"asking for confirmation; unsaved progress in the game is lost. PCSX2 itself stays open and the MCP server "
			"keeps answering, with get_status reporting 'state' shutdown; boot starts a game again. With "
			"'save_resume_state' true the machine is first saved to the game's resume save state, as the emulator "
			"does on exit when that is enabled. Waits until the machine is gone (at most 10 seconds) and answers "
			"'state' (shutdown) and 'resume_state_saved'. Fails when no game is running, or while the machine is "
			"starting or resetting. When PCSX2 was started in batch mode it exits after the shutdown.",
			R"({"type":"object","properties":{)"
			R"("save_resume_state":{"type":"boolean","default":false,)"
			R"("description":"Save the game's resume state before shutting down."}},)"
			R"("additionalProperties":false})",
			[&server](const Value& arguments) { return Shutdown(server, arguments); },
		});

		tools.push_back({
			"set_speed",
			"Set the emulation speed",
			"Chooses how fast the virtual machine runs, as a percentage of the real console's speed. PCSX2 has four "
			"speed modes, the same ones its hotkeys switch between: normal, turbo, slow_motion (each with its own "
			"target percentage, by default 100, 200 and 50) and unlimited (as fast as the host can go). 'mode' makes "
			"that mode the active one; 'percent' (5 to 1000) sets the target of 'mode', or of the active mode when "
			"'mode' is left out. For example {\"percent\":200} runs the game at double speed in normal mode. Targets are "
			"not saved to the settings: the emulator reloads them, bringing back the saved ones, whenever a game boots "
			"or its executable starts after the BIOS, the disc changes, the machine shuts down or a setting is "
			"changed; the active mode lasts until the next boot. Answers the active 'mode', its 'target_percent' (0 for unlimited; 100 can "
			"show as a value close to it when the speed is synchronised with the host's refresh rate) and the "
			"targets 'normal_percent', 'turbo_percent' and 'slow_motion_percent'. Works while a game is running or "
			"paused; speeds below 100% are refused in RetroAchievements hardcore mode.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("mode":{{"type":"string","enum":["normal","turbo","slow_motion","unlimited"],)"
						R"("description":"Speed mode to make active."}},)"
						R"("percent":{{"type":"number","minimum":{},"maximum":{},)"
						R"("description":"Target speed of the mode, in percent of the real console."}}}},)"
						R"("minProperties":1,"additionalProperties":false}})",
				MIN_SPEED_PERCENT, MAX_SPEED_PERCENT),
			[&server](const Value& arguments) { return SetSpeed(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the system tools: {}", error));
	}
} // namespace MCP
