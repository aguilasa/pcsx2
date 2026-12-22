// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPTools.h"

#include "MTGS.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/Image.h"

#include "fmt/format.h"

#include <algorithm>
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

			// The GS centres the frame and never draws it smaller than the size
			// asked for, but a vertical stretch other than 100% can make it
			// taller (or wider): the middle of the picture is kept at that size.
			if (scaled && (width != requested_width.value() || height != requested_height.value()))
			{
				const u32 out_width = std::min(width, requested_width.value());
				const u32 out_height = std::min(height, requested_height.value());
				const u32 left = (width - out_width) / 2;
				const u32 top = (height - out_height) / 2;
				std::vector<u32> cropped(static_cast<size_t>(out_width) * out_height);
				for (u32 y = 0; y < out_height; y++)
				{
					std::copy_n(pixels.begin() + (static_cast<size_t>(top + y) * width + left), out_width,
						cropped.begin() + static_cast<size_t>(y) * out_width);
				}
				pixels = std::move(cropped);
				width = out_width;
				height = out_height;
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

		std::string error;
		if (!server.RegisterTools(std::move(tools), &error))
			Console.Error(fmt::format("MCP: Failed to register the screenshot and input tools: {}", error));
	}
} // namespace MCP
