// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "Achievements.h"
#include "Config.h"
#include "Counters.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "Input/InputManager.h"
#include "MTGS.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadBase.h"
#include "SIO/Pad/PadDualshock2.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Image.h"
#include "common/Path.h"
#include "common/StringUtil.h"

#include "fmt/format.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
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

		// A requested picture size is kept within what every renderer can hold
		// in one render target and what a client can take in one answer.
		constexpr u32 MIN_SCREENSHOT_SIDE = 16;
		constexpr u32 MAX_SCREENSHOT_SIDE = 4096;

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
				if (std::find(known.begin(), known.end(), name) == known.end())
					return ToolResult::Error(fmt::format("Unknown argument '{}'.", Clip(name)));
			}
			return std::nullopt;
		}

		// Reads an optional whole number in [MIN_SCREENSHOT_SIDE, MAX_SCREENSHOT_SIDE].
		std::optional<ToolResult> ReadSide(const Value& arguments, const char* name, std::optional<u32>* side)
		{
			const auto it = arguments.FindMember(name);
			if (it == arguments.MemberEnd() || it->value.IsNull())
				return std::nullopt;

			const Value& value = it->value;
			if (!value.IsInt64() || value.GetInt64() < MIN_SCREENSHOT_SIDE || value.GetInt64() > MAX_SCREENSHOT_SIDE)
			{
				return ToolResult::Error(fmt::format(
					"'{}' has to be a whole number of pixels from {} to {}.", name, MIN_SCREENSHOT_SIDE, MAX_SCREENSHOT_SIDE));
			}

			*side = static_cast<u32>(value.GetInt64());
			return std::nullopt;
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

		// Scales a width x height picture by the largest factor that fits it in
		// out_width x out_height (at most 1, so it only shrinks), averaging
		// each output pixel over the block of input pixels it covers, and
		// centres the result on black. Every byte channel is averaged on its
		// own, so the pixel layout does not matter.
		std::vector<u32> ShrinkToFit(const std::vector<u32>& pixels, u32 width, u32 height, u32 out_width, u32 out_height)
		{
			const double factor = std::min({1.0, static_cast<double>(out_width) / width,
				static_cast<double>(out_height) / height});
			const u32 fit_width = std::clamp(static_cast<u32>(std::lround(width * factor)), 1u, std::min(width, out_width));
			const u32 fit_height =
				std::clamp(static_cast<u32>(std::lround(height * factor)), 1u, std::min(height, out_height));
			const u32 left = (out_width - fit_width) / 2;
			const u32 top = (out_height - fit_height) / 2;

			std::vector<u32> out(static_cast<size_t>(out_width) * out_height, 0);
			for (u32 y = 0; y < fit_height; y++)
			{
				const u32 y0 = static_cast<u32>(static_cast<u64>(y) * height / fit_height);
				const u32 y1 = std::max(y0 + 1, static_cast<u32>(static_cast<u64>(y + 1) * height / fit_height));
				for (u32 x = 0; x < fit_width; x++)
				{
					const u32 x0 = static_cast<u32>(static_cast<u64>(x) * width / fit_width);
					const u32 x1 = std::max(x0 + 1, static_cast<u32>(static_cast<u64>(x + 1) * width / fit_width));
					u64 sum[4] = {};
					for (u32 sy = y0; sy < y1; sy++)
					{
						const u32* row = pixels.data() + static_cast<size_t>(sy) * width;
						for (u32 sx = x0; sx < x1; sx++)
						{
							for (u32 c = 0; c < 4; c++)
								sum[c] += (row[sx] >> (c * 8)) & 0xFFu;
						}
					}
					const u64 count = static_cast<u64>(y1 - y0) * (x1 - x0);
					u32 pixel = 0;
					for (u32 c = 0; c < 4; c++)
						pixel |= static_cast<u32>((sum[c] + count / 2) / count) << (c * 8);
					out[static_cast<size_t>(top + y) * out_width + left + x] = pixel;
				}
			}
			return out;
		}

		// The picture comes from the frame the GS last put on screen, read back
		// on the GS thread. Without a size it is that frame at the renderer's
		// internal resolution, pixel for pixel. With a size the frame is scaled
		// to fit inside it, keeping the game's aspect ratio, and centred on black.
		ToolResult TakeScreenshot(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"width", "height"}))
				return std::move(*refused);

			std::optional<u32> requested_width, requested_height;
			if (std::optional<ToolResult> refused = ReadSide(arguments, "width", &requested_width))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadSide(arguments, "height", &requested_height))
				return std::move(*refused);
			if (requested_width.has_value() != requested_height.has_value())
				return ToolResult::Error("Give both 'width' and 'height', or neither for the internal resolution.");

			const bool scaled = requested_width.has_value();
			VMState state = VMState::Shutdown;
			bool taken = false;
			u32 width = 0, height = 0;
			std::vector<u32> pixels;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (state != VMState::Running && state != VMState::Paused)
					return;

				taken = MTGS::SaveMemorySnapshot(scaled ? requested_width.value() : 0, scaled ? requested_height.value() : 0,
					scaled, false, &width, &height, &pixels);
			});
			if (!ran)
				return CPUThreadUnavailable();

			if (state == VMState::Shutdown)
				return ToolResult::Error("No game is running: start one first.");
			if (state != VMState::Running && state != VMState::Paused)
				return ToolResult::Error("The virtual machine is starting or stopping; try again shortly.");
			if (!taken || width == 0 || height == 0 || pixels.size() != static_cast<size_t>(width) * height)
			{
				return ToolResult::Error("The GS has no frame to capture yet, as right after a boot or a state load "
										 "while paused; let at least one frame run first.");
			}

			// The GS centres the frame on black and never makes the picture
			// smaller than the size asked for, but a vertical stretch other than
			// 100% can draw the frame taller (or wider) than that size. The whole
			// picture is then shrunk to fit and centred on black again.
			if (scaled && (width != requested_width.value() || height != requested_height.value()))
			{
				pixels = ShrinkToFit(pixels, width, height, requested_width.value(), requested_height.value());
				width = requested_width.value();
				height = requested_height.value();
			}

			// The frame's alpha channel is the GS's, not a transparency mask.
			for (u32& pixel : pixels)
				pixel |= 0xFF000000u;

			RGBA8Image image;
			image.SetPixels(width, height, std::move(pixels));
			std::optional<std::vector<u8>> png = image.SaveToBuffer("screenshot.png");
			if (!png.has_value())
				return ToolResult::Error("The captured frame could not be encoded as PNG.");

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			result.AddMember("width", width, allocator);
			result.AddMember("height", height, allocator);
			result.AddMember("internal_resolution", !scaled, allocator);
			result.AddMember("paused", state == VMState::Paused, allocator);
			AddString(result, "mime_type", "image/png", allocator);
			AddString(result, "png_base64", EncodeBase64(png.value()), allocator);

			return ToolResult::Structured(std::move(result),
				fmt::format("Screenshot of the {} game: PNG, {}x{} pixels{}, {} bytes, in structuredContent.png_base64.",
					(state == VMState::Paused) ? "paused" : "running", width, height,
					scaled ? "" : " (internal resolution)", png->size()));
		}

		// Controller input.
		//
		// The tools write into the emulated controllers the way a bound key or
		// gamepad does (Pad::SetControllerState(), here PadBase::Set() on the
		// pad found by index), on the CPU thread, where InputManager delivers
		// the host's input events too. Nothing is latched: the host's devices
		// only send changes, so a button released here, or the next key event
		// for it, gives the controller back to them.
		//
		// A controller is named by "pad", 1 to 8, the numbering of the [PadN]
		// sections of the settings: 1 and 2 are the console's two ports, 3 to 5
		// slots B to D of a multitap on port 1, 6 to 8 those of one on port 2.
		//
		// Buttons are named by the controller type's own binding names (Cross,
		// Start, L2, ...). Every press goes through ApplyButton() with a value
		// from 0 (released) to 1 (fully pressed). A press is 1 unless the
		// client gives a pressure, which only a DualShock 2's pressure-sensitive
		// buttons take: the d-pad, the four face buttons, L1, R1, L2 and R2.

		constexpr s64 MAX_PAD_NUMBER = static_cast<s64>(Pad::NUM_CONTROLLER_PORTS);
		constexpr size_t MAX_BUTTONS_PER_CALL = 32;
		constexpr size_t MAX_SEQUENCE_STEPS = 256;
		constexpr s64 MAX_INPUT_FRAMES = 600;
		constexpr float FULL_PRESS = 1.0f;
		constexpr s64 MAX_PRESSURE = 255;

		// A timed input gives up when the frames take longer than this: a fixed
		// margin plus what the frames would take at 10 frames per second.
		constexpr s64 FRAME_WAIT_MARGIN_MS = 2000;
		constexpr s64 FRAME_WAIT_PER_FRAME_MS = 100;
		constexpr auto FRAME_POLL_INTERVAL = std::chrono::milliseconds(1);

		bool IsStickDirection(GenericInputBinding binding)
		{
			switch (binding)
			{
				case GenericInputBinding::LeftStickUp:
				case GenericInputBinding::LeftStickRight:
				case GenericInputBinding::LeftStickDown:
				case GenericInputBinding::LeftStickLeft:
				case GenericInputBinding::RightStickUp:
				case GenericInputBinding::RightStickRight:
				case GenericInputBinding::RightStickDown:
				case GenericInputBinding::RightStickLeft:
					return true;
				default:
					return false;
			}
		}

		bool IsPressable(InputBindingInfo::Type type)
		{
			return type == InputBindingInfo::Type::Button || type == InputBindingInfo::Type::HalfAxis ||
				   type == InputBindingInfo::Type::Axis;
		}

		// What press_buttons and friends accept: buttons and triggers, not the
		// directions of the analog sticks, which set_analog_stick moves.
		bool IsButton(const InputBindingInfo& binding)
		{
			return IsPressable(binding.bind_type) && !IsStickDirection(binding.generic_mapping);
		}

		// Whether the console reads this button of this controller as a pressure
		// from 0 to 255 rather than only as pressed or released. `bind_index`
		// is that of a button binding: the motors' bindings reuse 0 and 1.
		bool IsPressureButton(const PadBase& pad, u32 bind_index)
		{
			if (pad.GetType() != Pad::ControllerType::DualShock2)
				return false;

			switch (bind_index)
			{
				case PadDualshock2::Inputs::PAD_UP:
				case PadDualshock2::Inputs::PAD_RIGHT:
				case PadDualshock2::Inputs::PAD_DOWN:
				case PadDualshock2::Inputs::PAD_LEFT:
				case PadDualshock2::Inputs::PAD_TRIANGLE:
				case PadDualshock2::Inputs::PAD_CIRCLE:
				case PadDualshock2::Inputs::PAD_CROSS:
				case PadDualshock2::Inputs::PAD_SQUARE:
				case PadDualshock2::Inputs::PAD_L1:
				case PadDualshock2::Inputs::PAD_R1:
				case PadDualshock2::Inputs::PAD_L2:
				case PadDualshock2::Inputs::PAD_R2:
					return true;
				default:
					return false;
			}
		}

		// A pressure of 0 to 255 as the value PadBase::Set() takes, which the
		// pad turns back into value * 255. 0 is a release.
		float PressureToValue(u8 pressure)
		{
			return static_cast<float>(pressure) / static_cast<float>(MAX_PRESSURE);
		}

		bool HasSticks(const PadBase& pad)
		{
			return pad.GetType() == Pad::ControllerType::DualShock2 || pad.GetType() == Pad::ControllerType::DualShock1;
		}

		// The stick position a released stick reads as.
		u8 StickCenter(const PadBase& pad)
		{
			return (pad.GetType() == Pad::ControllerType::DualShock1) ? 0x80 : Pad::ANALOG_NEUTRAL_POSITION;
		}

		// -1 .. 1 to the stick byte: -1 is 0, 0 is the centre, 1 is 255.
		u8 AxisToByte(double axis, u8 center)
		{
			const double offset = (axis < 0.0) ? axis * center : axis * (255 - center);
			return static_cast<u8>(std::clamp(std::lround(center + offset), 0l, 255l));
		}

		double ByteToAxis(u8 value, u8 center)
		{
			if (value < center)
				return -static_cast<double>(center - value) / center;
			return static_cast<double>(value - center) / (255 - center);
		}

		struct StickPosition
		{
			double x = 0.0;
			double y = 0.0;
		};

		// One state of the controller in a sequence, held for `frames` frames.
		struct InputStep
		{
			std::vector<std::string> buttons;
			std::optional<StickPosition> left;
			std::optional<StickPosition> right;
			u32 frames = 0;
		};

		// On the CPU thread: the controller in `index` (0-based), or null with
		// the reason in `error`.
		PadBase* FindPad(u32 index, std::string* error)
		{
			const VMState state = VMManager::GetState();
			if (state == VMState::Shutdown)
			{
				*error = "No game is running: start one first.";
				return nullptr;
			}
			if (state != VMState::Running && state != VMState::Paused)
			{
				*error = "The virtual machine is starting or stopping; try again shortly.";
				return nullptr;
			}
			if (!Pad::HasConnectedPad(static_cast<u8>(index)))
			{
				*error = fmt::format("Nothing is plugged into pad {}: its controller type is 'Not Connected' (or its "
									 "multitap is off) in the controller settings.",
					index + 1);
				return nullptr;
			}

			return Pad::GetPad(static_cast<u8>(index));
		}

		std::string ButtonNames(const PadBase& pad)
		{
			std::string names;
			for (const InputBindingInfo& binding : pad.GetInfo().bindings)
			{
				if (!IsButton(binding))
					continue;
				if (!names.empty())
					names += ", ";
				names += binding.name;
			}
			return names;
		}

		// On the CPU thread: the binding index of each name, or the reason one
		// is not a button of this controller.
		bool ResolveButtons(const PadBase& pad, const std::vector<std::string>& names, std::vector<u32>* indices, std::string* error)
		{
			for (const std::string& name : names)
			{
				const auto bindings = pad.GetInfo().bindings;
				const auto it = std::find_if(bindings.begin(), bindings.end(),
					[&name](const InputBindingInfo& binding) { return IsButton(binding) && StringUtil::compareNoCase(binding.name, name); });
				if (it == bindings.end())
				{
					*error = fmt::format("'{}' is not a button of this {} controller. Its buttons are: {}.", Clip(name),
						pad.GetInfo().name, ButtonNames(pad));
					return false;
				}
				indices->push_back(it->bind_index);
			}
			return true;
		}

		// The one place a button changes. A pressure-sensitive button is
		// written every time, since its state is its pressure and writing it
		// again with the same value changes nothing. Any other button is only
		// written when it goes down or up: on a DualShock 2, writing the
		// pressure modifier again rescales every other button's pressure once
		// more, and writing the analog button again toggles the analog mode.
		void ApplyButton(PadBase& pad, u32 bind_index, float value)
		{
			if (IsPressureButton(pad, bind_index))
			{
				pad.Set(bind_index, value);
				return;
			}

			const bool pressed = pad.GetRawInput(bind_index) != 0;
			if (pressed != (value > 0.0f))
				pad.Set(bind_index, value);
		}

		// On the CPU thread: why a pressure cannot be given for these buttons,
		// or empty when every one of them reads pressure.
		std::string RefusePressure(const PadBase& pad, const std::vector<u32>& indices)
		{
			for (const u32 bind_index : indices)
			{
				if (IsPressureButton(pad, bind_index))
					continue;

				const auto bindings = pad.GetInfo().bindings;
				const auto it = std::find_if(bindings.begin(), bindings.end(),
					[bind_index](const InputBindingInfo& binding) { return IsButton(binding) && binding.bind_index == bind_index; });
				const char* name = (it != bindings.end()) ? it->name : "?";
				if (pad.GetType() != Pad::ControllerType::DualShock2)
				{
					return fmt::format("'pressure' needs a DualShock 2; the {} in this pad has no pressure-sensitive "
									   "buttons. Leave 'pressure' out.",
						pad.GetInfo().name);
				}
				return fmt::format("'{}' is not pressure-sensitive, so 'pressure' cannot be given for it. On a "
								   "DualShock 2 only Up, Right, Down, Left, Triangle, Circle, Cross, Square, L1, R1, L2 "
								   "and R2 read pressure; press the others without it.",
					name);
			}
			return {};
		}

		// Moves both directions of each stick to zero, which puts the sticks
		// back in the centre, whatever moved them.
		void CenterSticks(PadBase& pad)
		{
			for (const InputBindingInfo& binding : pad.GetInfo().bindings)
			{
				if (IsPressable(binding.bind_type) && IsStickDirection(binding.generic_mapping))
					pad.Set(binding.bind_index, 0.0f);
			}
			// With the diagonal scale correction on, the pad maps all directions at zero to 126 instead of the
			// centre, so the centre is written directly.
			const u8 center = StickCenter(pad);
			pad.SetRawAnalogs({center, center}, {center, center});
		}

		void ReleaseEverything(PadBase& pad)
		{
			for (const InputBindingInfo& binding : pad.GetInfo().bindings)
			{
				if (IsButton(binding))
					ApplyButton(pad, binding.bind_index, 0.0f);
			}
			CenterSticks(pad);
		}

		void SetStick(PadBase& pad, bool left, const StickPosition& position)
		{
			const u8 center = StickCenter(pad);
			const std::tuple<u8, u8> moved = {AxisToByte(position.x, center), AxisToByte(position.y, center)};
			if (left)
				pad.SetRawAnalogs(moved, pad.GetRawRightAnalog());
			else
				pad.SetRawAnalogs(pad.GetRawLeftAnalog(), moved);
		}

		// What get_controller_state answers, read on the CPU thread.
		struct PadReading
		{
			u32 index = 0;
			std::string type;
			std::string type_name;
			std::vector<std::pair<std::string, u8>> buttons;
			std::vector<std::pair<std::string, u8>> pressures;
			bool has_sticks = false;
			u8 stick_center = 0;
			std::tuple<u8, u8> left = {};
			std::tuple<u8, u8> right = {};
			bool analog_light = false;
		};

		void ReadPad(u32 index, const PadBase& pad, PadReading* reading)
		{
			reading->index = index;
			reading->type = pad.GetInfo().name;
			reading->type_name = pad.GetInfo().display_name;
			for (const InputBindingInfo& binding : pad.GetInfo().bindings)
			{
				if (!IsButton(binding))
					continue;
				reading->buttons.emplace_back(binding.name, pad.GetRawInput(binding.bind_index));
				if (IsPressureButton(pad, binding.bind_index))
					reading->pressures.emplace_back(binding.name, pad.GetPressure(binding.bind_index));
			}
			reading->has_sticks = HasSticks(pad);
			reading->stick_center = StickCenter(pad);
			reading->left = pad.GetRawLeftAnalog();
			reading->right = pad.GetRawRightAnalog();
			reading->analog_light = pad.IsAnalogLightEnabled();
		}

		bool IsNeutral(const PadReading& reading)
		{
			for (const auto& [name, value] : reading.buttons)
			{
				if (value != 0)
					return false;
			}
			if (!reading.has_sticks)
				return true;

			const u8 c = reading.stick_center;
			return reading.left == std::tuple<u8, u8>(c, c) && reading.right == std::tuple<u8, u8>(c, c);
		}

		void AddStick(rapidjson::Document& result, const char* key, const std::tuple<u8, u8>& raw, u8 center)
		{
			auto& allocator = result.GetAllocator();
			Value stick(rapidjson::kObjectType);
			stick.AddMember("x", ByteToAxis(std::get<0>(raw), center), allocator);
			stick.AddMember("y", ByteToAxis(std::get<1>(raw), center), allocator);
			stick.AddMember("raw_x", static_cast<unsigned>(std::get<0>(raw)), allocator);
			stick.AddMember("raw_y", static_cast<unsigned>(std::get<1>(raw)), allocator);
			result.AddMember(rapidjson::StringRef(key), stick, allocator);
		}

		rapidjson::Document ReadingToJSON(const PadReading& reading)
		{
			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			result.AddMember("pad", reading.index + 1, allocator);
			AddString(result, "type", reading.type, allocator);
			AddString(result, "type_name", reading.type_name, allocator);

			Value pressed(rapidjson::kArrayType);
			Value values(rapidjson::kObjectType);
			for (const auto& [name, value] : reading.buttons)
			{
				if (value != 0)
					pressed.PushBack(Value(name.c_str(), allocator), allocator);
				Value key(name.c_str(), allocator);
				values.AddMember(key, Value(static_cast<unsigned>(value)), allocator);
			}
			result.AddMember("pressed", pressed, allocator);
			result.AddMember("button_values", values, allocator);

			if (!reading.pressures.empty())
			{
				Value pressures(rapidjson::kObjectType);
				for (const auto& [name, value] : reading.pressures)
				{
					Value key(name.c_str(), allocator);
					pressures.AddMember(key, Value(static_cast<unsigned>(value)), allocator);
				}
				result.AddMember("pressure", pressures, allocator);
			}

			if (reading.has_sticks)
			{
				AddStick(result, "left_stick", reading.left, reading.stick_center);
				AddStick(result, "right_stick", reading.right, reading.stick_center);
				result.AddMember("stick_center", static_cast<unsigned>(reading.stick_center), allocator);
				result.AddMember("analog_mode", reading.analog_light, allocator);
			}
			result.AddMember("neutral", IsNeutral(reading), allocator);
			return result;
		}

		// Argument readers, on the HTTP thread.

		std::optional<ToolResult> ReadPadNumber(const Value& arguments, u32* index)
		{
			*index = 0;
			const auto it = arguments.FindMember("pad");
			if (it == arguments.MemberEnd())
				return std::nullopt;
			if (!it->value.IsInt64() || it->value.GetInt64() < 1 || it->value.GetInt64() > MAX_PAD_NUMBER)
				return ToolResult::Error(fmt::format("'pad' has to be a whole number from 1 to {}.", MAX_PAD_NUMBER));

			*index = static_cast<u32>(it->value.GetInt64() - 1);
			return std::nullopt;
		}

		std::optional<ToolResult> ReadButtonList(const Value& value, std::string_view where, std::vector<std::string>* names)
		{
			if (!value.IsArray() || value.Empty() || value.Size() > MAX_BUTTONS_PER_CALL)
			{
				return ToolResult::Error(fmt::format("{} has to be a list of 1 to {} button names, such as [\"Cross\"].",
					where, MAX_BUTTONS_PER_CALL));
			}
			for (const Value& name : value.GetArray())
			{
				if (!name.IsString() || name.GetStringLength() == 0)
					return ToolResult::Error(fmt::format("Every entry of {} has to be a button name.", where));
				names->emplace_back(StringOf(name));
			}
			return std::nullopt;
		}

		std::optional<ToolResult> ReadFrames(const Value& value, std::string_view where, u32* frames)
		{
			if (!value.IsInt64() || value.GetInt64() < 1 || value.GetInt64() > MAX_INPUT_FRAMES)
				return ToolResult::Error(fmt::format("{} has to be a whole number of frames from 1 to {}.", where, MAX_INPUT_FRAMES));

			*frames = static_cast<u32>(value.GetInt64());
			return std::nullopt;
		}

		std::optional<ToolResult> ReadPressure(const Value& arguments, std::optional<u8>* pressure)
		{
			const auto it = arguments.FindMember("pressure");
			if (it == arguments.MemberEnd())
				return std::nullopt;
			if (!it->value.IsInt64() || it->value.GetInt64() < 0 || it->value.GetInt64() > MAX_PRESSURE)
				return ToolResult::Error(fmt::format("'pressure' has to be a whole number from 0 to {}.", MAX_PRESSURE));

			*pressure = static_cast<u8>(it->value.GetInt64());
			return std::nullopt;
		}

		std::optional<ToolResult> ReadAxis(const Value& stick, const char* name, std::string_view where, double* axis)
		{
			const auto it = stick.FindMember(name);
			if (it == stick.MemberEnd() || !it->value.IsNumber() || it->value.GetDouble() < -1.0 || it->value.GetDouble() > 1.0)
			{
				return ToolResult::Error(fmt::format("{} has to be a number from -1 to 1.",
					where.empty() ? fmt::format("'{}'", name) : fmt::format("{}.{}", where, name)));
			}

			*axis = it->value.GetDouble();
			return std::nullopt;
		}

		std::optional<ToolResult> ReadStickPosition(const Value& stick, std::string_view where, StickPosition* position)
		{
			if (!stick.IsObject())
				return ToolResult::Error(fmt::format("{} has to be an object with 'x' and 'y'.", where));
			for (auto it = stick.MemberBegin(); it != stick.MemberEnd(); ++it)
			{
				const std::string_view key = StringOf(it->name);
				if (key != "x" && key != "y")
					return ToolResult::Error(fmt::format("Unknown member '{}' in {}.", Clip(key), where));
			}
			if (std::optional<ToolResult> refused = ReadAxis(stick, "x", where, &position->x))
				return refused;
			return ReadAxis(stick, "y", where, &position->y);
		}

		// Runs a timed input on the CPU thread: apply(0), then after frames[0]
		// frames apply(1), and so on; finish() after the last span. apply()
		// answers an error text, empty when the controller took the input.
		//
		// On a running machine the frames are counted on g_FrameCount, and each
		// change is made at the first vsync at or past its frame. On a paused
		// machine each span is a frame advance of exactly its frames, and the
		// machine is left paused. Whatever stops the run (a pause, a reset, a
		// breakpoint, the time limit) calls finish() before answering.
		struct TimedRun
		{
			bool was_paused = false;
			u32 first_frame = 0;
			u32 last_frame = 0;
		};

		std::optional<ToolResult> RunTimed(const MCPServer& server, const std::vector<u32>& frames,
			const std::function<std::string(size_t)>& apply, const std::function<void()>& finish, TimedRun* run)
		{
			s64 total_frames = 0;
			for (const u32 count : frames)
				total_frames += count;
			const auto deadline = std::chrono::steady_clock::now() +
								  std::chrono::milliseconds(FRAME_WAIT_MARGIN_MS + total_frames * FRAME_WAIT_PER_FRAME_MS);

			std::string error;
			u32 target = 0;
			u32 last_seen = 0;
			bool ran = server.RunOnCPUThread([&]() {
				const VMState state = VMManager::GetState();
				if (state == VMState::Shutdown)
				{
					error = "No game is running: start one first.";
					return;
				}
				if (state != VMState::Running && state != VMState::Paused)
				{
					error = "The virtual machine is starting or stopping; try again shortly.";
					return;
				}
				run->was_paused = (state == VMState::Paused);
				if (run->was_paused && Achievements::IsHardcoreModeActive())
				{
					error = "The machine is paused, and timed input on a paused machine advances frames, which "
							"RetroAchievements hardcore mode does not allow. Resume it first.";
					return;
				}

				error = apply(0);
				if (!error.empty())
					return;

				run->first_frame = last_seen = static_cast<u32>(g_FrameCount);
				target = last_seen + frames[0];
				if (run->was_paused)
					VMManager::FrameAdvance(frames[0]);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!error.empty())
				return ToolResult::Error(std::move(error));

			size_t span = 0;
			bool done = false;
			while (!done)
			{
				if (std::chrono::steady_clock::now() > deadline)
				{
					error = fmt::format("The {} frame(s) did not pass within {} ms (the game runs too slowly, or the "
										"machine stopped advancing).",
						total_frames, FRAME_WAIT_MARGIN_MS + total_frames * FRAME_WAIT_PER_FRAME_MS);
					break;
				}

				std::this_thread::sleep_for(FRAME_POLL_INTERVAL);
				ran = server.RunOnCPUThread([&]() {
					const VMState state = VMManager::GetState();
					const u32 frame = static_cast<u32>(g_FrameCount);
					if (state != VMState::Running && state != VMState::Paused)
					{
						error = "The virtual machine stopped or was reset during the input.";
						return;
					}
					if (frame < last_seen)
					{
						error = "The virtual machine was reset or a save state was loaded during the input.";
						return;
					}
					last_seen = frame;

					if (run->was_paused)
					{
						// Still advancing.
						if (state == VMState::Running)
							return;
						if (frame < target)
						{
							error = fmt::format("The machine paused at frame {}, before the input's frame {} (a "
												"breakpoint or a pause request).",
								frame, target);
							return;
						}
					}
					else
					{
						if (state != VMState::Running)
						{
							error = fmt::format("The machine was paused at frame {}, before the input's frame {}.", frame, target);
							return;
						}
						if (frame < target)
							return;
					}

					span++;
					if (span == frames.size())
					{
						finish();
						run->last_frame = frame;
						done = true;
						return;
					}

					error = apply(span);
					if (!error.empty())
						return;
					target = frame + frames[span];
					if (run->was_paused)
						VMManager::FrameAdvance(frames[span]);
				});
				if (!ran)
					return CPUThreadUnavailable();
				if (!error.empty())
					break;
			}

			if (!done)
			{
				server.RunOnCPUThread(finish);
				return ToolResult::Error(error + " What the input had pressed was released.");
			}
			return std::nullopt;
		}

		void AddTimedRun(rapidjson::Document& result, const TimedRun& run)
		{
			auto& allocator = result.GetAllocator();
			result.AddMember("first_frame", run.first_frame, allocator);
			result.AddMember("last_frame", run.last_frame, allocator);
			result.AddMember("paused", run.was_paused, allocator);
		}

		// On the CPU thread: releases these buttons of the pad in `index`, if a
		// controller is still there.
		void ReleaseButtonsOf(u32 index, const std::vector<u32>& indices)
		{
			std::string ignored;
			if (PadBase* pad = FindPad(index, &ignored))
			{
				for (const u32 bind_index : indices)
					ApplyButton(*pad, bind_index, 0.0f);
			}
		}

		void ReleaseEverythingOf(u32 index)
		{
			std::string ignored;
			if (PadBase* pad = FindPad(index, &ignored))
				ReleaseEverything(*pad);
		}

		ToolResult PressButtons(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"buttons", "pad", "frames", "pressure"}))
				return std::move(*refused);

			u32 index = 0;
			if (std::optional<ToolResult> refused = ReadPadNumber(arguments, &index))
				return std::move(*refused);

			const auto buttons_it = arguments.FindMember("buttons");
			if (buttons_it == arguments.MemberEnd())
				return ToolResult::Error("Missing argument 'buttons', the list of buttons to press, such as [\"Start\"].");
			std::vector<std::string> names;
			if (std::optional<ToolResult> refused = ReadButtonList(buttons_it->value, "'buttons'", &names))
				return std::move(*refused);

			std::optional<u32> frames;
			if (const auto it = arguments.FindMember("frames"); it != arguments.MemberEnd())
			{
				u32 count = 0;
				if (std::optional<ToolResult> refused = ReadFrames(it->value, "'frames'", &count))
					return std::move(*refused);
				frames = count;
			}

			std::optional<u8> pressure;
			if (std::optional<ToolResult> refused = ReadPressure(arguments, &pressure))
				return std::move(*refused);
			const float value = pressure.has_value() ? PressureToValue(pressure.value()) : FULL_PRESS;

			std::vector<u32> indices;
			std::string error;
			PadReading reading;
			if (!frames.has_value())
			{
				const bool ran = server.RunOnCPUThread([&]() {
					PadBase* pad = FindPad(index, &error);
					if (!pad || !ResolveButtons(*pad, names, &indices, &error))
						return;
					if (pressure.has_value() && !(error = RefusePressure(*pad, indices)).empty())
						return;
					for (const u32 bind_index : indices)
						ApplyButton(*pad, bind_index, value);
					ReadPad(index, *pad, &reading);
				});
				if (!ran)
					return CPUThreadUnavailable();
				if (!error.empty())
					return ToolResult::Error(std::move(error));

				return ToolResult::Structured(ReadingToJSON(reading));
			}

			TimedRun run;
			const auto apply = [&](size_t) -> std::string {
				std::string why;
				PadBase* pad = FindPad(index, &why);
				if (!pad)
					return why;
				if (indices.empty() && !ResolveButtons(*pad, names, &indices, &why))
					return why;
				if (pressure.has_value() && !(why = RefusePressure(*pad, indices)).empty())
				{
					// Nothing was pressed, so nothing is released at the end.
					indices.clear();
					return why;
				}
				for (const u32 bind_index : indices)
					ApplyButton(*pad, bind_index, value);
				return {};
			};
			const auto finish = [&]() {
				ReleaseButtonsOf(index, indices);
				std::string ignored;
				if (const PadBase* pad = FindPad(index, &ignored))
					ReadPad(index, *pad, &reading);
			};
			if (std::optional<ToolResult> failed = RunTimed(server, {frames.value()}, apply, finish, &run))
				return std::move(*failed);

			rapidjson::Document result = ReadingToJSON(reading);
			result.AddMember("held_frames", frames.value(), result.GetAllocator());
			AddTimedRun(result, run);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult ReleaseButtons(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"buttons", "pad"}))
				return std::move(*refused);

			u32 index = 0;
			if (std::optional<ToolResult> refused = ReadPadNumber(arguments, &index))
				return std::move(*refused);

			std::vector<std::string> names;
			if (const auto it = arguments.FindMember("buttons"); it != arguments.MemberEnd())
			{
				if (std::optional<ToolResult> refused = ReadButtonList(it->value, "'buttons'", &names))
					return std::move(*refused);
			}

			std::string error;
			PadReading reading;
			const bool ran = server.RunOnCPUThread([&]() {
				PadBase* pad = FindPad(index, &error);
				if (!pad)
					return;
				if (names.empty())
				{
					ReleaseEverything(*pad);
				}
				else
				{
					std::vector<u32> indices;
					if (!ResolveButtons(*pad, names, &indices, &error))
						return;
					for (const u32 bind_index : indices)
						ApplyButton(*pad, bind_index, 0.0f);
				}
				ReadPad(index, *pad, &reading);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!error.empty())
				return ToolResult::Error(std::move(error));

			return ToolResult::Structured(ReadingToJSON(reading));
		}

		ToolResult SetAnalogStick(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"stick", "x", "y", "pad"}))
				return std::move(*refused);

			u32 index = 0;
			if (std::optional<ToolResult> refused = ReadPadNumber(arguments, &index))
				return std::move(*refused);

			const auto stick_it = arguments.FindMember("stick");
			if (stick_it == arguments.MemberEnd() || !stick_it->value.IsString() ||
				(StringOf(stick_it->value) != "left" && StringOf(stick_it->value) != "right"))
			{
				return ToolResult::Error("'stick' has to be \"left\" or \"right\".");
			}
			const bool left = (StringOf(stick_it->value) == "left");

			StickPosition position;
			if (std::optional<ToolResult> refused = ReadAxis(arguments, "x", {}, &position.x))
				return std::move(*refused);
			if (std::optional<ToolResult> refused = ReadAxis(arguments, "y", {}, &position.y))
				return std::move(*refused);

			std::string error;
			PadReading reading;
			const bool ran = server.RunOnCPUThread([&]() {
				PadBase* pad = FindPad(index, &error);
				if (!pad)
					return;
				if (!HasSticks(*pad))
				{
					error = fmt::format("The {} in pad {} has no analog sticks.", pad->GetInfo().name, index + 1);
					return;
				}
				SetStick(*pad, left, position);
				ReadPad(index, *pad, &reading);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!error.empty())
				return ToolResult::Error(std::move(error));

			return ToolResult::Structured(ReadingToJSON(reading));
		}

		std::optional<ToolResult> ReadStep(const Value& value, size_t number, InputStep* step)
		{
			const std::string where = fmt::format("steps[{}]", number);
			if (!value.IsObject())
				return ToolResult::Error(fmt::format("{} has to be an object with 'frames'.", where));

			for (auto it = value.MemberBegin(); it != value.MemberEnd(); ++it)
			{
				const std::string_view key = StringOf(it->name);
				if (key != "frames" && key != "buttons" && key != "left_stick" && key != "right_stick")
					return ToolResult::Error(fmt::format("Unknown member '{}' in {}.", Clip(key), where));
			}

			const auto frames_it = value.FindMember("frames");
			if (frames_it == value.MemberEnd())
				return ToolResult::Error(fmt::format("{} has no 'frames'.", where));
			if (std::optional<ToolResult> refused = ReadFrames(frames_it->value, where + ".frames", &step->frames))
				return refused;

			if (const auto it = value.FindMember("buttons"); it != value.MemberEnd())
			{
				// An empty list is a step with nothing pressed.
				if (!(it->value.IsArray() && it->value.Empty()))
				{
					if (std::optional<ToolResult> refused = ReadButtonList(it->value, where + ".buttons", &step->buttons))
						return refused;
				}
			}

			for (const char* key : {"left_stick", "right_stick"})
			{
				const auto it = value.FindMember(key);
				if (it == value.MemberEnd())
					continue;
				StickPosition position;
				if (std::optional<ToolResult> refused = ReadStickPosition(it->value, fmt::format("{}.{}", where, key), &position))
					return refused;
				(key[0] == 'l' ? step->left : step->right) = position;
			}

			return std::nullopt;
		}

		ToolResult PlayInputSequence(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"steps", "pad"}))
				return std::move(*refused);

			u32 index = 0;
			if (std::optional<ToolResult> refused = ReadPadNumber(arguments, &index))
				return std::move(*refused);

			const auto steps_it = arguments.FindMember("steps");
			if (steps_it == arguments.MemberEnd() || !steps_it->value.IsArray() || steps_it->value.Empty() ||
				steps_it->value.Size() > MAX_SEQUENCE_STEPS)
			{
				return ToolResult::Error(fmt::format("'steps' has to be a list of 1 to {} steps.", MAX_SEQUENCE_STEPS));
			}

			std::vector<InputStep> steps;
			std::vector<u32> frames;
			s64 total_frames = 0;
			for (const Value& value : steps_it->value.GetArray())
			{
				InputStep step;
				if (std::optional<ToolResult> refused = ReadStep(value, steps.size(), &step))
					return std::move(*refused);
				total_frames += step.frames;
				frames.push_back(step.frames);
				steps.push_back(std::move(step));
			}
			if (total_frames > MAX_INPUT_FRAMES)
				return ToolResult::Error(fmt::format("The steps add up to {} frames; at most {} are allowed in one sequence.",
					total_frames, MAX_INPUT_FRAMES));

			// Every name is checked against the controller before anything is
			// pressed, so a typo in the last step does not leave a half-played
			// sequence behind.
			std::vector<std::vector<u32>> pressed(steps.size());
			bool resolved = false;
			const auto apply = [&](size_t number) -> std::string {
				std::string why;
				PadBase* pad = FindPad(index, &why);
				if (!pad)
					return why;
				if (!resolved)
				{
					for (size_t i = 0; i < steps.size(); i++)
					{
						if (!ResolveButtons(*pad, steps[i].buttons, &pressed[i], &why))
							return fmt::format("steps[{}]: {}", i, why);
						if ((steps[i].left.has_value() || steps[i].right.has_value()) && !HasSticks(*pad))
							return fmt::format("steps[{}]: the {} in pad {} has no analog sticks.", i, pad->GetInfo().name, index + 1);
					}
					resolved = true;
				}

				// The step is the whole state of the controller: what it does not
				// press is released, and a stick it does not move is centred.
				for (const InputBindingInfo& binding : pad->GetInfo().bindings)
				{
					if (!IsButton(binding))
						continue;
					const auto& down = pressed[number];
					const bool press = std::find(down.begin(), down.end(), binding.bind_index) != down.end();
					ApplyButton(*pad, binding.bind_index, press ? FULL_PRESS : 0.0f);
				}
				if (HasSticks(*pad))
				{
					CenterSticks(*pad);
					if (steps[number].left.has_value())
						SetStick(*pad, true, steps[number].left.value());
					if (steps[number].right.has_value())
						SetStick(*pad, false, steps[number].right.value());
				}
				return {};
			};

			PadReading reading;
			const auto finish = [&]() {
				std::string ignored;
				if (PadBase* pad = FindPad(index, &ignored))
				{
					ReleaseEverything(*pad);
					ReadPad(index, *pad, &reading);
				}
			};

			TimedRun run;
			if (std::optional<ToolResult> failed = RunTimed(server, frames, apply, finish, &run))
				return std::move(*failed);

			rapidjson::Document result = ReadingToJSON(reading);
			result.AddMember("steps_played", static_cast<u32>(steps.size()), result.GetAllocator());
			result.AddMember("total_frames", static_cast<u32>(total_frames), result.GetAllocator());
			AddTimedRun(result, run);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult GetControllerState(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"pad"}))
				return std::move(*refused);

			u32 index = 0;
			if (std::optional<ToolResult> refused = ReadPadNumber(arguments, &index))
				return std::move(*refused);

			std::string error;
			PadReading reading;
			const bool ran = server.RunOnCPUThread([&]() {
				if (const PadBase* pad = FindPad(index, &error))
					ReadPad(index, *pad, &reading);
			});
			if (!ran)
				return CPUThreadUnavailable();
			if (!error.empty())
				return ToolResult::Error(std::move(error));

			return ToolResult::Structured(ReadingToJSON(reading));
		}

		ToolResult ListHotkeys(const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			Value hotkeys(rapidjson::kArrayType);
			for (const HotkeyInfo* hotkey : InputManager::GetHotkeyList())
			{
				Value entry(rapidjson::kObjectType);
				AddString(entry, "name", hotkey->name, allocator);
				AddString(entry, "category", hotkey->category, allocator);
				AddString(entry, "display_name", hotkey->display_name, allocator);
				hotkeys.PushBack(entry, allocator);
			}
			result.AddMember("count", hotkeys.Size(), allocator);
			result.AddMember("hotkeys", hotkeys, allocator);
			return ToolResult::Structured(std::move(result));
		}

		ToolResult TriggerHotkey(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"name", "action"}))
				return std::move(*refused);

			const auto name_it = arguments.FindMember("name");
			if (name_it == arguments.MemberEnd() || !name_it->value.IsString() || name_it->value.GetStringLength() == 0)
				return ToolResult::Error("Missing argument 'name', a hotkey name from list_hotkeys, such as \"TogglePause\".");
			const std::string_view name = StringOf(name_it->value);

			std::string_view action = "tap";
			if (const auto it = arguments.FindMember("action"); it != arguments.MemberEnd())
			{
				if (!it->value.IsString() ||
					(StringOf(it->value) != "tap" && StringOf(it->value) != "press" && StringOf(it->value) != "release"))
				{
					return ToolResult::Error("'action' has to be \"tap\", \"press\" or \"release\".");
				}
				action = StringOf(it->value);
			}

			const HotkeyInfo* found = nullptr;
			for (const HotkeyInfo* hotkey : InputManager::GetHotkeyList())
			{
				if (StringUtil::compareNoCase(hotkey->name, name))
				{
					found = hotkey;
					break;
				}
			}
			if (!found)
				return ToolResult::Error(fmt::format("There is no hotkey named '{}'; list_hotkeys has their names.", Clip(name)));

			// The handlers expect the CPU thread, as for a bound key: 1 when the
			// key goes down, 0 when it comes up.
			const bool ran = server.RunOnCPUThread([found, action]() {
				if (action != "release")
					found->handler(1);
				if (action != "press")
					found->handler(0);
			});
			if (!ran)
				return CPUThreadUnavailable();

			rapidjson::Document result(rapidjson::kObjectType);
			AddString(result, "name", found->name, result.GetAllocator());
			AddString(result, "action", action, result.GetAllocator());
			return ToolResult::Structured(std::move(result));
		}

		// Video capture.
		//
		// The tools drive the recorder PCSX2 already has (GSCapture, on top of
		// FFmpeg), the one the GUI's video capture action and its hotkey use:
		// whether it records video, audio or both, the container, the codecs
		// and the picture size all come from the capture settings. A capture
		// starts and stops on the GS thread, as in the GUI, and the CPU thread
		// waits for the GS before answering, so the file is open when a start
		// answers and finished when a stop answers.

		constexpr size_t MAX_CAPTURE_NAME_LENGTH = 128;

		// How many "_partNNN" files are followed to find the one being written.
		constexpr int MAX_CAPTURE_PARTS = 1000;

		// The file the last capture started here went into. The GS moves a
		// running capture on to a new file (name_part002.mp4, then _part003,
		// ...) when the machine is reset or the renderer changes, so the file
		// being written is found by following those names from this one.
		// Handlers run one at a time, so this needs no lock.
		std::string s_started_capture_file;

		// The name the GS gives to the part of a capture that follows `file`.
		std::string NextCapturePart(const std::string& file)
		{
			const std::string_view extension = Path::GetExtension(file);
			std::string_view title = Path::GetFileTitle(file);
			int part = 2;
			if (const size_t pos = title.rfind("_part"); pos != std::string_view::npos)
			{
				const std::string_view digits = title.substr(pos + 5);
				if (std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
				{
					part = StringUtil::FromChars<int>(digits).value_or(1) + 1;
					title = title.substr(0, pos);
				}
			}
			return Path::BuildRelativePath(file, fmt::format("{}_part{:03d}.{}", title, part, extension));
		}

		struct CaptureReading
		{
			bool capturing = false;
			bool video = false;
			bool audio = false;
			std::string next_part;
			std::string elapsed;
			s32 width = 0;
			s32 height = 0;
		};

		// On the CPU thread, with a machine running or paused: what the
		// recorder is doing, read on the GS thread.
		CaptureReading ReadCapture()
		{
			const auto reading = std::make_shared<CaptureReading>();
			MTGS::RunOnGSThread([reading]() {
				reading->capturing = GSCapture::IsCapturing();
				if (!reading->capturing)
					return;
				reading->video = GSCapture::IsCapturingVideo();
				reading->audio = GSCapture::IsCapturingAudio();
				reading->next_part = GSCapture::GetNextCaptureFileName();
				reading->elapsed = std::string(GSCapture::GetElapsedTime().view());
				const GSVector2i size = GSCapture::GetSize();
				reading->width = size.x;
				reading->height = size.y;
			});
			MTGS::WaitGS(false, false, false);
			return *reading;
		}

		// The file a running capture writes, when this server started it.
		// Captures started from the GUI or a hotkey are not known by name.
		std::optional<std::string> CurrentCaptureFile(const CaptureReading& reading)
		{
			if (!reading.capturing || s_started_capture_file.empty())
				return std::nullopt;

			std::string file = s_started_capture_file;
			for (int i = 0; i < MAX_CAPTURE_PARTS; i++)
			{
				std::string next = NextCapturePart(file);
				if (next == reading.next_part)
					return file;
				file = std::move(next);
			}
			return std::nullopt;
		}

		bool IsMachineUp(VMState state)
		{
			return state == VMState::Running || state == VMState::Paused;
		}

		void AddCaptureFile(Value& object, const std::optional<std::string>& file, rapidjson::Document::AllocatorType& allocator)
		{
			if (file.has_value())
				AddString(object, "file", file.value(), allocator);
			else
				object.AddMember("file", Value(rapidjson::kNullType), allocator);
		}

		void AddCaptureReading(Value& object, const CaptureReading& reading, rapidjson::Document::AllocatorType& allocator)
		{
			object.AddMember("video", reading.video, allocator);
			object.AddMember("audio", reading.audio, allocator);
			if (reading.video)
			{
				object.AddMember("width", reading.width, allocator);
				object.AddMember("height", reading.height, allocator);
			}
			AddString(object, "elapsed", reading.elapsed, allocator);
		}

		// A file name the capture may use: no folder, nothing a file system
		// on any platform refuses or reads as special.
		bool IsCaptureName(std::string_view name)
		{
			if (name.empty() || name.size() > MAX_CAPTURE_NAME_LENGTH || name.front() == '.' || name.front() == ' ' ||
				name.back() == '.' || name.back() == ' ')
			{
				return false;
			}
			return std::all_of(name.begin(), name.end(), [](char c) {
				return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
					   c == '-' || c == '.' || c == ' ' || c == '(' || c == ')';
			});
		}

		ToolResult StartVideoCapture(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {"file_name"}))
				return std::move(*refused);

			std::string name;
			if (const auto it = arguments.FindMember("file_name"); it != arguments.MemberEnd() && !it->value.IsNull())
			{
				if (!it->value.IsString() || !IsCaptureName(StringOf(it->value)))
				{
					return ToolResult::Error(fmt::format(
						"'file_name' has to be a file name of 1 to {} characters without a folder or extension: letters, "
						"digits, spaces and _ - . ( ), not starting or ending with a dot or a space.",
						MAX_CAPTURE_NAME_LENGTH));
				}
				name = StringOf(it->value);
			}

			VMState state = VMState::Shutdown;
			std::string error;
			std::string file;
			std::string container;
			bool started = false;
			CaptureReading reading;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!IsMachineUp(state))
					return;

				const CaptureReading before = ReadCapture();
				if (before.capturing)
				{
					const std::optional<std::string> current = CurrentCaptureFile(before);
					error = current.has_value() ?
								fmt::format("A video capture is already running into '{}'; stop it first.", current.value()) :
								std::string("A video capture started from the emulator's menu or a hotkey is already "
											"running; stop it first.");
					return;
				}
				if (!EmuConfig.GS.EnableVideoCapture && !EmuConfig.GS.EnableAudioCapture)
				{
					error = "The capture settings record neither video nor audio: turn on EnableVideoCapture or "
							"EnableAudioCapture in [EmuCore/GS] first.";
					return;
				}

				container = EmuConfig.GS.CaptureContainer;
				if (!name.empty() && StringUtil::compareNoCase(Path::GetExtension(name), container))
				{
					error = fmt::format("'file_name' ends in '.{}', the extension the capture adds itself; leave it out.",
						container);
					return;
				}
				file = name.empty() ? fmt::format("{}.{}", GSGetBaseVideoFilename(), container) :
									  Path::Combine(EmuFolders::Videos, fmt::format("{}.{}", name, container));
				if (FileSystem::FileExists(file.c_str()))
				{
					error = fmt::format("'{}' already exists; give another 'file_name'.", file);
					return;
				}

				const auto begun = std::make_shared<bool>(false);
				MTGS::RunOnGSThread([begun, file]() { *begun = GSBeginCapture(file); });
				MTGS::WaitGS(false, false, false);
				started = *begun;
				if (started)
					reading = ReadCapture();
			});
			if (!ran)
				return CPUThreadUnavailable();

			if (state == VMState::Shutdown)
				return ToolResult::Error("No game is running: start one first.");
			if (!IsMachineUp(state))
				return ToolResult::Error("The virtual machine is starting or stopping; try again shortly.");
			if (!error.empty())
				return ToolResult::Error(std::move(error));
			if (!started)
			{
				// FFmpeg is loaded at run time: no codec at all for the container
				// means its libraries could not be loaded, or it does not know
				// the container.
				if (GSCapture::GetVideoCodecList(container.c_str()).empty())
				{
					return ToolResult::Error(fmt::format(
						"The capture did not start: FFmpeg's libraries (libavcodec, libavformat, libavutil, libswscale, "
						"libswresample, in the version this build was made with) could not be loaded, or FFmpeg does not "
						"know the container '{}' set in CaptureContainer.",
						container));
				}
				return ToolResult::Error("The capture did not start: FFmpeg refused the capture settings (codec, pixel "
										 "format, size or parameters). The emulator's log says which.");
			}

			s_started_capture_file = file;

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddString(result, "file", file, allocator);
			AddString(result, "container", container, allocator);
			AddCaptureReading(result, reading, allocator);
			result.AddMember("paused", state == VMState::Paused, allocator);
			return ToolResult::Structured(std::move(result),
				fmt::format("Capturing {} into '{}'.{}",
					(reading.video && reading.audio) ? "video and audio" : (reading.video ? "video" : "audio"), file,
					(state == VMState::Paused) ? " The machine is paused: frames are recorded once it runs." : ""));
		}

		ToolResult StopVideoCapture(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			CaptureReading before;
			bool still_capturing = false;
			std::optional<std::string> file;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (!IsMachineUp(state))
					return;

				before = ReadCapture();
				if (!before.capturing)
					return;
				file = CurrentCaptureFile(before);
				MTGS::RunOnGSThread(&GSEndCapture);
				MTGS::WaitGS(false, false, false);
				still_capturing = ReadCapture().capturing;
			});
			if (!ran)
				return CPUThreadUnavailable();

			if (!before.capturing)
			{
				s_started_capture_file.clear();
				return ToolResult::Error("No video capture is running, so there is nothing to stop; start_video_capture "
										 "starts one.");
			}
			if (still_capturing)
				return ToolResult::Error("The video capture did not stop; the emulator's log may say why.");

			s_started_capture_file.clear();

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			AddCaptureFile(result, file, allocator);
			AddCaptureReading(result, before, allocator);
			if (file.has_value())
				result.AddMember("size_bytes", FileSystem::GetPathFileSize(file->c_str()), allocator);
			return ToolResult::Structured(std::move(result),
				file.has_value() ? fmt::format("Stopped the capture into '{}' after {}.", file.value(), before.elapsed) :
								   fmt::format("Stopped the capture started from the emulator's menu or a hotkey, after {}; "
											   "its file is in the videos folder.",
									   before.elapsed));
		}

		ToolResult GetVideoCaptureStatus(const MCPServer& server, const Value& arguments)
		{
			if (std::optional<ToolResult> refused = RejectUnknownArguments(arguments, {}))
				return std::move(*refused);

			VMState state = VMState::Shutdown;
			CaptureReading reading;
			const bool ran = server.RunOnCPUThread([&]() {
				state = VMManager::GetState();
				if (IsMachineUp(state))
					reading = ReadCapture();
			});
			if (!ran)
				return CPUThreadUnavailable();

			// A capture always ends with the machine, and the GUI may have
			// stopped the one started here.
			if (!reading.capturing)
				s_started_capture_file.clear();

			rapidjson::Document result(rapidjson::kObjectType);
			auto& allocator = result.GetAllocator();
			result.AddMember("capturing", reading.capturing, allocator);
			if (reading.capturing)
			{
				const std::optional<std::string> file = CurrentCaptureFile(reading);
				AddCaptureFile(result, file, allocator);
				result.AddMember("started_by_server", file.has_value(), allocator);
				AddCaptureReading(result, reading, allocator);
			}
			return ToolResult::Structured(std::move(result));
		}
	} // namespace

	void RegisterInputTools(MCPServer& server)
	{
		std::vector<ToolDefinition> tools;

		tools.push_back({
			"get_screenshot",
			"Take a screenshot",
			"Captures what the game shows right now and answers it as a PNG file: 'png_base64' (the PNG, base64), "
			"'mime_type' (image/png), 'width' and 'height' in pixels, 'internal_resolution' (true when no size was "
			"asked) and 'paused'. With no arguments the picture is the last frame at the renderer's internal "
			"resolution, pixel for pixel, without aspect correction. With 'width' and 'height' the picture is exactly "
			"that size: the frame is scaled to fit, keeping the game's aspect ratio, with black bars filling the rest. "
			"Works while the game runs or is paused; a paused machine gives the same picture each time. Fails when no "
			"game is running or no frame was shown yet. Changes nothing.",
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("width":{{"type":"integer","minimum":{0},"maximum":{1},)"
						R"("description":"Width of the picture in pixels. Give it together with 'height'."}},)"
						R"("height":{{"type":"integer","minimum":{0},"maximum":{1},)"
						R"("description":"Height of the picture in pixels. Give it together with 'width'."}}}},)"
						R"("dependentRequired":{{"width":["height"],"height":["width"]}},)"
						R"("additionalProperties":false}})",
				MIN_SCREENSHOT_SIDE, MAX_SCREENSHOT_SIDE),
			[&server](const Value& arguments) { return TakeScreenshot(server, arguments); },
		});

		// Pieces shared by the input schemas.
		const std::string pad_schema = fmt::format(
			R"("pad":{{"type":"integer","minimum":1,"maximum":{},"default":1,)"
			R"("description":"Which controller: 1 and 2 are the console's ports, 3 to 5 the multitap slots B to D on )"
			R"(port 1, 6 to 8 those on port 2."}})",
			MAX_PAD_NUMBER);
		const std::string buttons_schema = fmt::format(
			R"({{"type":"array","minItems":1,"maxItems":{},"items":{{"type":"string","minLength":1}},)"
			R"("description":"Button names, any case. On a DualShock 2: Up, Right, Down, Left, Triangle, Circle, Cross, )"
			R"(Square, Select, Start, L1, L2, R1, R2, L3, R3, Analog, Pressure. Other controller types use their own )"
			R"(names, listed by get_controller_state."}})",
			MAX_BUTTONS_PER_CALL);
		const std::string stick_schema =
			R"({"type":"object","properties":{)"
			R"("x":{"type":"number","minimum":-1,"maximum":1,"description":"-1 full left, 0 centre, 1 full right."},)"
			R"("y":{"type":"number","minimum":-1,"maximum":1,"description":"-1 full up, 0 centre, 1 full down."}},)"
			R"("required":["x","y"],"additionalProperties":false})";
		constexpr const char* state_answer =
			"'pressed' (names of the buttons held), 'button_values' (each button, 0 released to 255 fully pressed), "
			"'pressure' (on a DualShock 2 only: each pressure-sensitive button's pressure as the console reads it, 0 "
			"to 255), "
			"'left_stick' and 'right_stick' ('x' and 'y' from -1 to 1, 'raw_x' and 'raw_y' as the console reads them, "
			"0 to 255), 'stick_center', 'analog_mode' (the controller's analog light), 'type', 'type_name' and "
			"'neutral' (true when nothing is pressed and both sticks are centred). Sticks are left out for a "
			"controller without them.";

		tools.push_back({
			"press_buttons",
			"Press controller buttons",
			fmt::format("Presses one or more buttons of an emulated controller at once, as if a player held them. Without "
						"'frames' they stay down until release_buttons lets them go, or until the player's own key or "
						"gamepad changes that button. With 'frames' they are held for that many video frames and then "
						"released before the answer comes back: on a running game the frames are counted as they are "
						"shown, on a paused one the machine advances exactly that many frames and stays paused. Buttons "
						"are pressed all the way (255) unless 'pressure' says how hard, which only a DualShock 2's "
						"pressure-sensitive buttons take: Up, Right, Down, Left, Triangle, Circle, Cross, Square, L1, R1, "
						"L2 and R2. 'pressure' with any other button, or another controller type, fails and presses "
						"nothing; 0 leaves the buttons released, and the held Pressure button scales the pressure as it "
						"does for a key. Pressing a held button again sets its new pressure. Buttons not named are left "
						"as they are. Answers the controller's state afterwards: {}",
				state_answer),
			fmt::format(R"({{"type":"object","properties":{{"buttons":{},{},)"
						R"("frames":{{"type":"integer","minimum":1,"maximum":{},)"
						R"("description":"Hold the buttons this many frames, then release them. Leave out to keep them held."}},)"
						R"("pressure":{{"type":"integer","minimum":0,"maximum":{},)"
						R"("description":"How hard to press, from 0 (not at all) to {} (all the way, the default). DualShock 2 )"
						R"(pressure-sensitive buttons only."}}}},)"
						R"("required":["buttons"],"additionalProperties":false}})",
				buttons_schema, pad_schema, MAX_INPUT_FRAMES, MAX_PRESSURE, MAX_PRESSURE),
			[&server](const Value& arguments) { return PressButtons(server, arguments); },
		});

		tools.push_back({
			"release_buttons",
			"Release controller buttons",
			fmt::format("Lets go of buttons of an emulated controller. With 'buttons', only those are released. Without "
						"it, everything is let go: every button released and both analog sticks centred, which hands the "
						"controller back to the player's keyboard or gamepad. Releasing a button that is not held changes "
						"nothing. Answers the controller's state afterwards: {}",
				state_answer),
			fmt::format(R"({{"type":"object","properties":{{"buttons":{},{}}},"additionalProperties":false}})",
				buttons_schema, pad_schema),
			[&server](const Value& arguments) { return ReleaseButtons(server, arguments); },
		});

		tools.push_back({
			"set_analog_stick",
			"Move an analog stick",
			fmt::format("Puts the left or right analog stick of a DualShock 2 (or PS1 analog controller) at a position and "
						"keeps it there until it is moved again, release_buttons without 'buttons' centres it, or the "
						"player moves that stick. 'x' and 'y' go from -1 to 1: x -1 is full left and 1 full right, y -1 "
						"full up and 1 full down, 0 is the centre. Many games only read the sticks with the analog mode "
						"on ('analog_mode', toggled by the Analog button). Answers the controller's state afterwards: {}",
				state_answer),
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("stick":{{"type":"string","enum":["left","right"],"description":"Which stick to move."}},)"
						R"("x":{{"type":"number","minimum":-1,"maximum":1,"description":"-1 full left, 0 centre, 1 full right."}},)"
						R"("y":{{"type":"number","minimum":-1,"maximum":1,"description":"-1 full up, 0 centre, 1 full down."}},)"
						R"({}}},"required":["stick","x","y"],"additionalProperties":false}})",
				pad_schema),
			[&server](const Value& arguments) { return SetAnalogStick(server, arguments); },
		});

		tools.push_back({
			"play_input_sequence",
			"Play a timed input sequence",
			fmt::format("Plays a list of steps on an emulated controller, one after the other, and answers when the last "
						"one is over. Each step is the whole state of the controller for 'frames' video frames: the "
						"buttons it names are held, every other button is released, and each stick is at the position "
						"given or centred. After the last step everything is released and the sticks centred. On a "
						"running game the frames are counted as they are shown; on a paused one the machine advances "
						"exactly the frames of each step and stays paused at the end, which makes the timing exact. Every "
						"button name is checked before the first step plays. If the machine is paused, reset or stopped "
						"midway, or the frames take too long, the sequence stops, the controller is released and the "
						"call fails. At most {} steps and {} frames in all. Answers 'steps_played', 'total_frames', "
						"'first_frame' and 'last_frame' (the frame counter when it started and ended), 'paused' (it ran "
						"by frame advance), and the controller's state at the end: {}",
				MAX_SEQUENCE_STEPS, MAX_INPUT_FRAMES, state_answer),
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("steps":{{"type":"array","minItems":1,"maxItems":{},"items":{{"type":"object","properties":{{)"
						R"("frames":{{"type":"integer","minimum":1,"maximum":{},"description":"How long the step lasts, in video frames."}},)"
						R"("buttons":{{"type":"array","maxItems":{},"items":{{"type":"string","minLength":1}},)"
						R"("description":"Buttons held during the step; the rest are released. Leave out or empty for none."}},)"
						R"("left_stick":{},"right_stick":{}}},"required":["frames"],"additionalProperties":false}},)"
						R"("description":"The steps, played in order."}},)"
						R"({}}},"required":["steps"],"additionalProperties":false}})",
				MAX_SEQUENCE_STEPS, MAX_INPUT_FRAMES, MAX_BUTTONS_PER_CALL, stick_schema, stick_schema, pad_schema),
			[&server](const Value& arguments) { return PlayInputSequence(server, arguments); },
		});

		tools.push_back({
			"get_controller_state",
			"Read a controller's state",
			fmt::format("Reads what an emulated controller is sending to the game right now, whoever set it: these tools, "
						"the player's keyboard or gamepad. Answers 'pad' and {} Fails when no game is running or nothing "
						"is plugged into that pad. Changes nothing.",
				state_answer),
			fmt::format(R"({{"type":"object","properties":{{{}}},"additionalProperties":false}})", pad_schema),
			[&server](const Value& arguments) { return GetControllerState(server, arguments); },
		});

		tools.push_back({
			"list_hotkeys",
			"List hotkeys",
			"Lists the emulator's hotkeys, the actions a key can be bound to in the hotkey settings (toggle pause, save "
			"state to slot, toggle frame limit, screenshot, ...). Answers 'count' and 'hotkeys', each with 'name' (what "
			"trigger_hotkey takes), 'category' and 'display_name'. Whether a key is bound to it does not matter. Changes "
			"nothing.",
			{},
			[](const Value& arguments) { return ListHotkeys(arguments); },
		});

		tools.push_back({
			"trigger_hotkey",
			"Trigger a hotkey",
			"Runs one of the emulator's hotkeys as if its key were used, whether or not a key is bound to it. 'action' "
			"tap (the default) presses and releases it, which is what most hotkeys act on; press and release send only "
			"one half, for hotkeys that act while held (such as HoldTurbo). The hotkey does what it does in the GUI, "
			"including its own checks: one that needs a running game does nothing without one. Answers 'name' and "
			"'action'.",
			R"({"type":"object","properties":{)"
			R"("name":{"type":"string","minLength":1,"description":"The hotkey's name as list_hotkeys gives it, such as TogglePause. Any case."},)"
			R"("action":{"type":"string","enum":["tap","press","release"],"default":"tap","description":"What to do with the hotkey."}},)"
			R"("required":["name"],"additionalProperties":false})",
			[&server](const Value& arguments) { return TriggerHotkey(server, arguments); },
		});

		constexpr const char* capture_answer =
			"'video' and 'audio' (what is being recorded), 'width' and 'height' of the recorded picture when there is "
			"video, and 'elapsed' (recorded time, HH:MM:SS)";

		tools.push_back({
			"start_video_capture",
			"Start recording video",
			fmt::format("Starts recording the running game to a file with the emulator's own recorder (FFmpeg), as its "
						"video capture menu entry does. What is recorded (video, audio or both), the container, the "
						"codecs and the picture size come from the capture settings in [EmuCore/GS]. Without 'file_name' "
						"the file gets the name the emulator gives (game title, serial, date and time) in its videos "
						"folder; with it, that name plus the container's extension, in the same folder. An existing file "
						"is never overwritten. Recording goes on until stop_video_capture, the game stops, or the capture "
						"is stopped from the emulator; on a reset it continues in a new file named ..._part002 and so "
						"on. A paused machine records nothing until it runs or advances frames. Fails when no game is "
						"running, a capture is already running, or FFmpeg cannot start it. Answers 'file' (full path), "
						"'container', 'paused' and {}.",
				capture_answer),
			fmt::format(R"({{"type":"object","properties":{{)"
						R"("file_name":{{"type":"string","minLength":1,"maxLength":{},"pattern":"^[A-Za-z0-9_()-]([A-Za-z0-9 _.()-]*[A-Za-z0-9_()-])?$",)"
						R"("description":"Name of the file without folder or extension; the capture adds the container's extension and refuses a name already ending in it. Leave out for the emulator's own name."}}}},)"
						R"("additionalProperties":false}})",
				MAX_CAPTURE_NAME_LENGTH),
			[&server](const Value& arguments) { return StartVideoCapture(server, arguments); },
		});

		tools.push_back({
			"stop_video_capture",
			"Stop recording video",
			fmt::format("Stops the running video capture, whoever started it, and answers once the file is finished and "
						"closed. Answers 'file' (full path of the file just written, or null for a capture started from "
						"the emulator's menu or a hotkey), 'size_bytes' when the file is known, and {} at the moment it "
						"stopped. Fails when no capture is running.",
				capture_answer),
			{},
			[&server](const Value& arguments) { return StopVideoCapture(server, arguments); },
		});

		tools.push_back({
			"get_video_capture_status",
			"Read the video capture status",
			fmt::format("Tells whether a video capture is running. Answers 'capturing'; while one runs, also 'file' (full "
						"path of the file being written, or null for a capture started from the emulator's menu or a "
						"hotkey), 'started_by_server' and {}. Changes nothing.",
				capture_answer),
			{},
			[&server](const Value& arguments) { return GetVideoCaptureStatus(server, arguments); },
		});

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the screenshot, video capture and input tools: {}", error));
	}
} // namespace MCP
