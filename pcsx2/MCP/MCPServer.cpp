// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPServer.h"

#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <utility>

namespace MCP
{
	namespace
	{
		using rapidjson::Value;
		using Allocator = rapidjson::Document::AllocatorType;

		// Keys of params._meta and result._meta (MCP 2026-07-28, base protocol, "_meta").
		constexpr const char* META_PROTOCOL_VERSION = "io.modelcontextprotocol/protocolVersion";
		constexpr const char* META_CLIENT_CAPABILITIES = "io.modelcontextprotocol/clientCapabilities";

		// How long a 2026-07-28 client may keep the answer of server/discover and
		// tools/list. The tool table cannot change while the server runs, so the
		// time only bounds how long a client keeps the table of a server that has
		// since been replaced on the same port.
		constexpr int CACHE_TTL_MS = 300000;
		constexpr const char* CACHE_SCOPE = "public";

		constexpr size_t MAX_TOOL_NAME_LENGTH = 128;
		constexpr size_t MAX_ECHO_LENGTH = 128;

		enum class Method
		{
			Discover,
			Initialize,
			Ping,
			ToolsList,
			ToolsCall,
		};

		struct MethodEntry
		{
			std::string_view name;
			Method method;
			bool modern; // Exists in 2026-07-28.
			bool legacy; // Exists in 2025-11-25.
		};

		constexpr MethodEntry METHODS[] = {
			{"server/discover", Method::Discover, true, false},
			{"initialize", Method::Initialize, false, true},
			{"ping", Method::Ping, false, true},
			{"tools/list", Method::ToolsList, true, true},
			{"tools/call", Method::ToolsCall, true, true},
		};

		const MethodEntry* FindMethod(std::string_view name)
		{
			for (const MethodEntry& entry : METHODS)
			{
				if (entry.name == name)
					return &entry;
			}

			return nullptr;
		}

		// What a request is answered with: the HTTP status and the value of the
		// "result" or "error" member.
		struct Reply
		{
			int status = 200;
			bool is_error = false;
			Value payload;
		};

		Value MakeString(std::string_view text, Allocator& allocator)
		{
			return Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator);
		}

		std::string_view GetString(const Value& value)
		{
			return std::string_view(value.GetString(), value.GetStringLength());
		}

		const Value* FindMember(const Value* object, const char* key)
		{
			if (!object || !object->IsObject())
				return nullptr;

			const Value::ConstMemberIterator it = object->FindMember(key);
			return (it != object->MemberEnd()) ? &it->value : nullptr;
		}

		std::string Serialize(const Value& value)
		{
			rapidjson::StringBuffer buffer;
			rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
			value.Accept(writer);
			return std::string(buffer.GetString(), buffer.GetSize());
		}

		// A value sent by the client, shortened for an error message. The cut
		// never lands inside a UTF-8 sequence.
		std::string Shortened(std::string_view text)
		{
			if (text.size() <= MAX_ECHO_LENGTH)
				return std::string(text);

			size_t length = MAX_ECHO_LENGTH;
			while (length > 0 && (static_cast<u8>(text[length]) & 0xC0) == 0x80)
				length--;

			return std::string(text.substr(0, length)) + "...";
		}

		std::string Quoted(std::string_view text)
		{
			return "'" + Shortened(text) + "'";
		}

		Reply MakeError(int status, int code, std::string_view message, Allocator& allocator)
		{
			Reply reply;
			reply.status = status;
			reply.is_error = true;
			reply.payload.SetObject();
			reply.payload.AddMember("code", code, allocator);
			reply.payload.AddMember("message", MakeString(message, allocator), allocator);
			return reply;
		}

		Reply MakeResult()
		{
			Reply reply;
			reply.payload.SetObject();
			return reply;
		}

		// Invalid parameters of a method the server does have. Neither revision
		// ties an HTTP status to it, so the error travels as a normal response.
		Reply MakeInvalidParams(std::string_view message, Allocator& allocator)
		{
			return MakeError(200, JSONRPC_INVALID_PARAMS, message, allocator);
		}

		// MCP 2026-07-28, Streamable HTTP, "Server Validation".
		Reply MakeHeaderMismatch(std::string_view message, Allocator& allocator)
		{
			return MakeError(400, MCP_HEADER_MISMATCH, message, allocator);
		}

		Value MakeServerInfo(const ServerInfo& info, Allocator& allocator)
		{
			Value value(rapidjson::kObjectType);
			value.AddMember("name", MakeString(info.name, allocator), allocator);
			if (!info.title.empty())
				value.AddMember("title", MakeString(info.title, allocator), allocator);
			value.AddMember("version", MakeString(info.version, allocator), allocator);
			return value;
		}

		// Only what exists is announced: tools, with a table that does not change
		// while the server runs (so no listChanged).
		Value MakeCapabilities(Allocator& allocator)
		{
			Value capabilities(rapidjson::kObjectType);
			capabilities.AddMember("tools", Value(rapidjson::kObjectType), allocator);
			return capabilities;
		}

		HTTPResponse MakeJSONResponse(int status, const Value& message)
		{
			HTTPResponse response;
			response.status = status;
			response.SetHeader("Content-Type", "application/json");
			response.body = Serialize(message);
			return response;
		}

		// `id` is null when the request's id could not be read: the error then
		// goes out without one.
		HTTPResponse MakeRPCResponse(Reply reply, const Value* id, Allocator& allocator)
		{
			Value message(rapidjson::kObjectType);
			message.AddMember("jsonrpc", Value("2.0"), allocator);
			if (id)
				message.AddMember("id", Value(*id, allocator), allocator);
			if (reply.is_error)
				message.AddMember("error", reply.payload, allocator);
			else
				message.AddMember("result", reply.payload, allocator);
			return MakeJSONResponse(reply.status, message);
		}

		// The value of a header that has to appear exactly once and hold nothing
		// but printable ASCII. Empty otherwise.
		std::optional<std::string_view> GetSingleHeader(const HTTPRequest& request, std::string_view name)
		{
			if (request.CountHeader(name) != 1)
				return std::nullopt;

			const std::string_view value = *request.GetHeader(name);
			for (const char ch : value)
			{
				const u8 byte = static_cast<u8>(ch);
				if (byte != '\t' && (byte < 0x20 || byte > 0x7E))
					return std::nullopt;
			}

			return value;
		}

		std::optional<std::string> DecodeBase64(std::string_view text)
		{
			while (!text.empty() && text.back() == '=')
				text.remove_suffix(1);

			if ((text.size() % 4) == 1)
				return std::nullopt;

			std::string out;
			out.reserve((text.size() * 3) / 4);

			u32 bits = 0;
			u32 bit_count = 0;
			for (const char ch : text)
			{
				u32 value;
				if (ch >= 'A' && ch <= 'Z')
					value = static_cast<u32>(ch - 'A');
				else if (ch >= 'a' && ch <= 'z')
					value = static_cast<u32>(ch - 'a') + 26;
				else if (ch >= '0' && ch <= '9')
					value = static_cast<u32>(ch - '0') + 52;
				else if (ch == '+')
					value = 62;
				else if (ch == '/')
					value = 63;
				else
					return std::nullopt;

				bits = (bits << 6) | value;
				bit_count += 6;
				if (bit_count >= 8)
				{
					bit_count -= 8;
					out.push_back(static_cast<char>((bits >> bit_count) & 0xFF));
				}
			}

			return out;
		}

		// Well-formed UTF-8 as RFC 3629 defines it: no overlong forms, no UTF-16
		// surrogates, nothing above U+10FFFF, no sequence cut short.
		bool IsValidUTF8(std::string_view text)
		{
			size_t i = 0;
			while (i < text.size())
			{
				const u8 lead = static_cast<u8>(text[i]);
				if (lead < 0x80)
				{
					i++;
					continue;
				}

				size_t length;
				u8 low = 0x80;
				u8 high = 0xBF;
				if (lead >= 0xC2 && lead <= 0xDF)
					length = 2;
				else if (lead >= 0xE0 && lead <= 0xEF)
				{
					length = 3;
					if (lead == 0xE0)
						low = 0xA0;
					else if (lead == 0xED)
						high = 0x9F;
				}
				else if (lead >= 0xF0 && lead <= 0xF4)
				{
					length = 4;
					if (lead == 0xF0)
						low = 0x90;
					else if (lead == 0xF4)
						high = 0x8F;
				}
				else
					return false;

				if (text.size() - i < length)
					return false;

				// The second byte carries the range limits of the lead byte.
				const u8 second = static_cast<u8>(text[i + 1]);
				if (second < low || second > high)
					return false;

				for (size_t j = 2; j < length; j++)
				{
					if ((static_cast<u8>(text[i + j]) & 0xC0) != 0x80)
						return false;
				}

				i += length;
			}

			return true;
		}

		// MCP 2026-07-28, Streamable HTTP, "Value Encoding": a name that is not
		// plain ASCII arrives as "=?base64?<Base64 of the UTF-8 text>?=". Bytes
		// that are not UTF-8 make the header malformed, so they never reach an
		// error message.
		std::optional<std::string> DecodeNameHeader(std::string_view value)
		{
			constexpr std::string_view PREFIX = "=?base64?";
			constexpr std::string_view SUFFIX = "?=";

			if (value.size() >= PREFIX.size() + SUFFIX.size() &&
				value.substr(0, PREFIX.size()) == PREFIX &&
				value.substr(value.size() - SUFFIX.size()) == SUFFIX)
			{
				std::optional<std::string> decoded =
					DecodeBase64(value.substr(PREFIX.size(), value.size() - PREFIX.size() - SUFFIX.size()));
				if (!decoded || !IsValidUTF8(*decoded))
					return std::nullopt;

				return decoded;
			}

			return std::string(value);
		}

		// The body member that Mcp-Name mirrors, null for methods without one.
		const char* GetNameMember(std::string_view method)
		{
			if (method == "tools/call" || method == "prompts/get")
				return "name";
			if (method == "resources/read")
				return "uri";
			return nullptr;
		}

		bool IsValidToolName(std::string_view name)
		{
			if (name.empty() || name.size() > MAX_TOOL_NAME_LENGTH)
				return false;

			for (const char ch : name)
			{
				const bool valid = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
								   ch == '_' || ch == '-' || ch == '.';
				if (!valid)
					return false;
			}

			return true;
		}

		bool Refuse(std::string* error, std::string message)
		{
			if (error)
				*error = std::move(message);
			return false;
		}
	} // namespace

	// ------------------------------------------------------------------------------------------------
	// Tool results
	// ------------------------------------------------------------------------------------------------

	ToolResult ToolResult::Text(std::string text)
	{
		ToolResult result;
		result.text = std::move(text);
		return result;
	}

	ToolResult ToolResult::Error(std::string message)
	{
		ToolResult result;
		result.text = std::move(message);
		result.is_error = true;
		return result;
	}

	ToolResult ToolResult::Structured(rapidjson::Document value, std::string text)
	{
		ToolResult result;
		result.text = std::move(text);
		result.structured = std::move(value);
		result.has_structured = true;
		return result;
	}

	// ------------------------------------------------------------------------------------------------
	// Methods
	// ------------------------------------------------------------------------------------------------

	struct MCPServerMethods
	{
		// MCP 2026-07-28, "Discovery".
		static Reply Discover(Allocator& allocator)
		{
			Reply reply = MakeResult();

			Value versions(rapidjson::kArrayType);
			versions.PushBack(MakeString(MODERN_PROTOCOL_VERSION, allocator), allocator);
			reply.payload.AddMember("supportedVersions", versions, allocator);
			reply.payload.AddMember("capabilities", MakeCapabilities(allocator), allocator);
			reply.payload.AddMember("ttlMs", CACHE_TTL_MS, allocator);
			reply.payload.AddMember("cacheScope", Value(rapidjson::StringRef(CACHE_SCOPE)), allocator);
			return reply;
		}

		// MCP 2025-11-25, "Lifecycle", "Initialization" and "Version Negotiation".
		static Reply Initialize(const MCPServer& server, const Value* params, Allocator& allocator)
		{
			const Value* requested = FindMember(params, "protocolVersion");
			if (!requested || !requested->IsString())
				return MakeInvalidParams("initialize needs a string 'protocolVersion'", allocator);

			// The one handshake revision implemented is offered whatever was asked
			// for. A client that cannot speak it disconnects.
			Reply reply = MakeResult();
			reply.payload.AddMember("protocolVersion", MakeString(LEGACY_PROTOCOL_VERSION, allocator), allocator);
			reply.payload.AddMember("capabilities", MakeCapabilities(allocator), allocator);
			reply.payload.AddMember("serverInfo", MakeServerInfo(server.m_info, allocator), allocator);
			return reply;
		}

		static Reply ToolsList(const MCPServer& server, const Value* params, bool modern, Allocator& allocator)
		{
			// Everything fits in one page, so no cursor is ever handed out.
			if (const Value* cursor = FindMember(params, "cursor"); cursor && !cursor->IsNull())
				return MakeInvalidParams("Invalid cursor", allocator);

			Value tools(rapidjson::kArrayType);
			for (const MCPServer::Tool& tool : server.m_tools)
			{
				Value entry(rapidjson::kObjectType);
				entry.AddMember("name", MakeString(tool.name, allocator), allocator);
				if (!tool.title.empty())
					entry.AddMember("title", MakeString(tool.title, allocator), allocator);
				entry.AddMember("description", MakeString(tool.description, allocator), allocator);
				entry.AddMember("inputSchema", Value(tool.input_schema, allocator), allocator);
				tools.PushBack(entry, allocator);
			}

			Reply reply = MakeResult();
			reply.payload.AddMember("tools", tools, allocator);
			if (modern)
			{
				reply.payload.AddMember("ttlMs", CACHE_TTL_MS, allocator);
				reply.payload.AddMember("cacheScope", Value(rapidjson::StringRef(CACHE_SCOPE)), allocator);
			}
			return reply;
		}

		// "Tools", "Error Handling" in both revisions: an unknown tool and a
		// malformed call are protocol errors (-32602), a tool that fails is a
		// result with isError.
		static Reply ToolsCall(const MCPServer& server, const Value* params, bool modern, Allocator& allocator)
		{
			const Value* name = FindMember(params, "name");
			if (!name || !name->IsString())
				return MakeInvalidParams("tools/call needs a string 'name'", allocator);

			const MCPServer::Tool* tool = server.FindTool(GetString(*name));
			if (!tool)
				return MakeInvalidParams("Unknown tool: " + Shortened(GetString(*name)), allocator);

			const Value empty_arguments(rapidjson::kObjectType);
			const Value* arguments = FindMember(params, "arguments");
			if (!arguments)
				arguments = &empty_arguments;
			else if (!arguments->IsObject())
				return MakeInvalidParams("'arguments' has to be an object", allocator);

			ToolResult result = tool->handler(*arguments);

			if (result.text.empty() && result.has_structured)
				result.text = Serialize(result.structured);

			Value content(rapidjson::kArrayType);
			if (!result.text.empty())
			{
				Value block(rapidjson::kObjectType);
				block.AddMember("type", Value("text"), allocator);
				block.AddMember("text", MakeString(result.text, allocator), allocator);
				content.PushBack(block, allocator);
			}

			Reply reply = MakeResult();
			reply.payload.AddMember("content", content, allocator);

			// 2025-11-25 defines structuredContent as an object, 2026-07-28 as any
			// JSON value.
			if (result.has_structured && (modern || result.structured.IsObject()))
				reply.payload.AddMember("structuredContent", Value(result.structured, allocator), allocator);

			reply.payload.AddMember("isError", result.is_error, allocator);
			return reply;
		}

		static Reply Call(const MCPServer& server, Method method, const Value* params, bool modern, Allocator& allocator)
		{
			switch (method)
			{
				case Method::Discover:
					return Discover(allocator);
				case Method::Initialize:
					return Initialize(server, params, allocator);
				case Method::Ping:
					return MakeResult();
				case Method::ToolsList:
					return ToolsList(server, params, modern, allocator);
				case Method::ToolsCall:
					return ToolsCall(server, params, modern, allocator);
			}

			return MakeError(200, JSONRPC_INTERNAL_ERROR, "Internal error", allocator);
		}

		// A request of revision 2026-07-28. Nothing here depends on an earlier
		// request (base protocol, "Statelessness").
		static Reply HandleModern(const MCPServer& server, const HTTPRequest& request, std::string_view method,
			const Value* params, Allocator& allocator)
		{
			// Streamable HTTP, "Request Metadata": the headers that have to be there.
			const std::optional<std::string_view> version_header = GetSingleHeader(request, "MCP-Protocol-Version");
			if (!version_header)
				return MakeHeaderMismatch("Header mismatch: MCP-Protocol-Version header is missing or malformed", allocator);

			const std::optional<std::string_view> method_header = GetSingleHeader(request, "Mcp-Method");
			if (!method_header)
				return MakeHeaderMismatch("Header mismatch: Mcp-Method header is missing or malformed", allocator);

			const char* name_member = GetNameMember(method);
			std::optional<std::string> name_header;
			if (name_member)
			{
				if (const std::optional<std::string_view> raw = GetSingleHeader(request, "Mcp-Name"))
					name_header = DecodeNameHeader(*raw);
				if (!name_header)
					return MakeHeaderMismatch("Header mismatch: Mcp-Name header is missing or malformed", allocator);
			}

			// Base protocol, "_meta": the per-request fields.
			const Value* meta = FindMember(params, "_meta");
			const Value* meta_version = FindMember(meta, META_PROTOCOL_VERSION);
			const Value* meta_capabilities = FindMember(meta, META_CLIENT_CAPABILITIES);
			if (!meta_version || !meta_version->IsString())
			{
				return MakeError(400, JSONRPC_INVALID_PARAMS,
					"Invalid params: _meta has no string 'io.modelcontextprotocol/protocolVersion'", allocator);
			}
			if (!meta_capabilities || !meta_capabilities->IsObject())
			{
				return MakeError(400, JSONRPC_INVALID_PARAMS,
					"Invalid params: _meta has no object 'io.modelcontextprotocol/clientCapabilities'", allocator);
			}

			// "Server Validation": every header agrees with the body.
			const std::string_view version = GetString(*meta_version);
			if (*version_header != version)
			{
				return MakeHeaderMismatch("Header mismatch: MCP-Protocol-Version header value " + Quoted(*version_header) +
											  " does not match body value " + Quoted(version),
					allocator);
			}

			if (*method_header != method)
			{
				return MakeHeaderMismatch("Header mismatch: Mcp-Method header value " + Quoted(*method_header) +
											  " does not match body value " + Quoted(method),
					allocator);
			}

			// A body without the name is left to the method, which refuses it.
			const Value* body_name = name_member ? FindMember(params, name_member) : nullptr;
			if (body_name && body_name->IsString())
			{
				if (*name_header != GetString(*body_name))
				{
					return MakeHeaderMismatch("Header mismatch: Mcp-Name header value " + Quoted(*name_header) +
												  " does not match body value " + Quoted(GetString(*body_name)),
						allocator);
				}
			}

			// "Protocol Version Header": a version that is not implemented.
			if (version != MODERN_PROTOCOL_VERSION)
			{
				Reply reply = MakeError(400, MCP_UNSUPPORTED_PROTOCOL_VERSION, "Unsupported protocol version", allocator);
				Value supported(rapidjson::kArrayType);
				supported.PushBack(MakeString(MODERN_PROTOCOL_VERSION, allocator), allocator);
				Value data(rapidjson::kObjectType);
				data.AddMember("supported", supported, allocator);
				data.AddMember("requested", MakeString(version, allocator), allocator);
				reply.payload.AddMember("data", data, allocator);
				return reply;
			}

			const MethodEntry* entry = FindMethod(method);
			if (!entry || !entry->modern)
				return MakeError(404, JSONRPC_METHOD_NOT_FOUND, "Method not found: " + Quoted(method), allocator);

			Reply reply = Call(server, entry->method, params, true, allocator);
			if (!reply.is_error)
			{
				// Base protocol, "Result Responses" and "_meta".
				reply.payload.AddMember("resultType", Value("complete"), allocator);
				Value result_meta(rapidjson::kObjectType);
				result_meta.AddMember("io.modelcontextprotocol/serverInfo", MakeServerInfo(server.m_info, allocator), allocator);
				reply.payload.AddMember("_meta", result_meta, allocator);
			}

			return reply;
		}

		// A request of revision 2025-11-25.
		static Reply HandleLegacy(const MCPServer& server, const HTTPRequest& request, std::string_view method,
			const Value* params, Allocator& allocator)
		{
			const MethodEntry* entry = FindMethod(method);

			// Transports, "Protocol Version Header": after the handshake the header
			// names the negotiated version, and an unsupported one is a 400. The
			// handshake itself comes before any negotiated version.
			if (!entry || entry->method != Method::Initialize)
			{
				const std::optional<std::string_view> version = request.GetHeader("MCP-Protocol-Version");
				if (version && *version != LEGACY_PROTOCOL_VERSION)
				{
					return MakeError(400, JSONRPC_INVALID_REQUEST,
						"Unsupported MCP-Protocol-Version; this server implements " + std::string(LEGACY_PROTOCOL_VERSION) +
							" and " + std::string(MODERN_PROTOCOL_VERSION),
						allocator);
				}
			}

			// This revision has no HTTP status for an unknown method, so it is a
			// plain JSON-RPC error response.
			if (!entry || !entry->legacy)
				return MakeError(200, JSONRPC_METHOD_NOT_FOUND, "Method not found: " + Quoted(method), allocator);

			return Call(server, entry->method, params, false, allocator);
		}
	};

	// ------------------------------------------------------------------------------------------------
	// Server
	// ------------------------------------------------------------------------------------------------

	// Shared with the functions queued on the CPU thread, which can outlive
	// both the call that queued them and the server.
	struct MCPServer::CPUThreadGate
	{
		enum class CallState
		{
			Pending, // Queued, not started.
			Running,
			Done,
			Withdrawn, // The caller gave up, the function must not run.
		};

		std::mutex mutex;
		std::condition_variable changed;

		// True while Stop() runs: no new call is taken.
		bool stopping = false;

		// Counts the calls to Stop(). A waiting call compares it with the value
		// it started with, so it cannot miss a Stop() that came and went before
		// it woke up.
		u64 stop_count = 0;
	};

	MCPServer::MCPServer(ServerInfo info)
		: m_info(std::move(info))
		, m_cpu_thread_gate(std::make_shared<CPUThreadGate>())
	{
	}

	MCPServer::~MCPServer()
	{
		Stop();
	}

	bool MCPServer::RegisterTool(ToolDefinition tool, std::string* error)
	{
		if (IsRunning())
			return Refuse(error, "Tools cannot be registered while the server is running");

		if (!IsValidToolName(tool.name))
			return Refuse(error, "Invalid tool name '" + tool.name + "'");

		if (m_tool_index.find(tool.name) != m_tool_index.end())
			return Refuse(error, "Tool '" + tool.name + "' is already registered");

		if (!tool.handler)
			return Refuse(error, "Tool '" + tool.name + "' has no handler");

		Tool entry;
		if (tool.input_schema.empty())
		{
			entry.input_schema.SetObject();
			entry.input_schema.AddMember("type", Value("object"), entry.input_schema.GetAllocator());
			entry.input_schema.AddMember("additionalProperties", false, entry.input_schema.GetAllocator());
		}
		else
		{
			entry.input_schema.Parse(tool.input_schema.data(), tool.input_schema.size());
			if (entry.input_schema.HasParseError())
				return Refuse(error, "The input schema of tool '" + tool.name + "' is not valid JSON");

			const Value* type = FindMember(&entry.input_schema, "type");
			if (!type || !type->IsString() || GetString(*type) != "object")
				return Refuse(error, "The input schema of tool '" + tool.name + "' is not an object of type \"object\"");
		}

		entry.name = std::move(tool.name);
		entry.title = std::move(tool.title);
		entry.description = std::move(tool.description);
		entry.handler = std::move(tool.handler);

		m_tool_index.emplace(entry.name, m_tools.size());
		m_tools.push_back(std::move(entry));
		return true;
	}

	bool MCPServer::RegisterTools(std::vector<ToolDefinition> tools, std::string* error)
	{
		for (ToolDefinition& tool : tools)
		{
			if (!RegisterTool(std::move(tool), error))
				return false;
		}

		return true;
	}

	size_t MCPServer::GetToolCount() const
	{
		return m_tools.size();
	}

	bool MCPServer::HasTool(std::string_view name) const
	{
		return FindTool(name) != nullptr;
	}

	const MCPServer::Tool* MCPServer::FindTool(std::string_view name) const
	{
		const auto it = m_tool_index.find(std::string(name));
		return (it != m_tool_index.end()) ? &m_tools[it->second] : nullptr;
	}

	HTTPResponse MCPServer::HandleHTTPRequest(const HTTPRequest& request) const
	{
		if (request.path != ENDPOINT_PATH)
			return MakeHTTPStatusResponse(404);

		// GET would open an event stream and DELETE would end a session; the
		// server has neither.
		if (request.method != "POST")
		{
			HTTPResponse response = MakeHTTPStatusResponse(405);
			response.SetHeader("Allow", "POST");
			return response;
		}

		// Holds the memory of everything that goes into the answer.
		rapidjson::Document out;
		Allocator& allocator = out.GetAllocator();

		// The iterative parser keeps a deeply nested body from using up the stack.
		rapidjson::Document message;
		message.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
			request.body.data(), request.body.size());
		if (message.HasParseError())
			return MakeRPCResponse(MakeError(400, JSONRPC_PARSE_ERROR, "Parse error", allocator), nullptr, allocator);

		// JSON-RPC batches were dropped from MCP in revision 2025-06-18.
		if (message.IsArray())
		{
			return MakeRPCResponse(
				MakeError(400, JSONRPC_INVALID_REQUEST, "Invalid Request: batches are not supported", allocator), nullptr, allocator);
		}

		if (!message.IsObject())
		{
			return MakeRPCResponse(
				MakeError(400, JSONRPC_INVALID_REQUEST, "Invalid Request: the body is not a JSON object", allocator), nullptr, allocator);
		}

		// An id is a string or an integer, never null.
		const Value* id = FindMember(&message, "id");
		const bool is_notification = (id == nullptr);
		if (id && !id->IsString() && !id->IsInt64() && !id->IsUint64())
		{
			return MakeRPCResponse(
				MakeError(400, JSONRPC_INVALID_REQUEST, "Invalid Request: 'id' has to be a string or an integer", allocator), nullptr,
				allocator);
		}

		const Value* version = FindMember(&message, "jsonrpc");
		if (!version || !version->IsString() || GetString(*version) != "2.0")
		{
			return MakeRPCResponse(
				MakeError(400, JSONRPC_INVALID_REQUEST, "Invalid Request: 'jsonrpc' has to be \"2.0\"", allocator), id, allocator);
		}

		// This also turns away a JSON-RPC response: the server never sends a
		// request that a client could be answering.
		const Value* method_value = FindMember(&message, "method");
		if (!method_value || !method_value->IsString())
		{
			return MakeRPCResponse(
				MakeError(400, JSONRPC_INVALID_REQUEST, "Invalid Request: 'method' has to be a string", allocator), id, allocator);
		}

		// Nothing the server does depends on a notification, so every one of
		// them is accepted and none is answered.
		if (is_notification)
		{
			HTTPResponse response;
			response.status = 202;
			return response;
		}

		const Value* params = FindMember(&message, "params");
		if (params && !params->IsObject())
		{
			return MakeRPCResponse(
				MakeError(400, JSONRPC_INVALID_PARAMS, "Invalid params: 'params' has to be an object", allocator), id, allocator);
		}

		const std::string_view method = GetString(*method_value);
		const std::optional<std::string_view> version_header = request.GetHeader("MCP-Protocol-Version");
		const bool has_modern_meta = FindMember(FindMember(params, "_meta"), META_PROTOCOL_VERSION) != nullptr;
		const bool modern = method != "initialize" &&
							(has_modern_meta || (version_header && *version_header == MODERN_PROTOCOL_VERSION));

		Reply reply = modern ? MCPServerMethods::HandleModern(*this, request, method, params, allocator) :
							   MCPServerMethods::HandleLegacy(*this, request, method, params, allocator);
		return MakeRPCResponse(std::move(reply), id, allocator);
	}

	void MCPServer::SetCPUThreadDispatcher(CPUThreadDispatcher dispatcher)
	{
		m_cpu_thread_dispatcher = std::move(dispatcher);
	}

	bool MCPServer::RunOnCPUThread(const std::function<void()>& function) const
	{
		using CallState = CPUThreadGate::CallState;

		if (!m_cpu_thread_dispatcher)
			return false;

		const std::shared_ptr<CPUThreadGate> gate = m_cpu_thread_gate;
		u64 stop_count;
		{
			std::unique_lock lock(gate->mutex);
			if (gate->stopping)
				return false;
			stop_count = gate->stop_count;
		}

		// `function` is only touched after the state left Pending, and from then
		// on this call does not return before the state is Done.
		const std::shared_ptr<CallState> state = std::make_shared<CallState>(CallState::Pending);
		m_cpu_thread_dispatcher([gate, state, &function]() {
			{
				std::unique_lock lock(gate->mutex);
				if (*state != CallState::Pending)
					return;
				*state = CallState::Running;
			}

			function();

			{
				std::unique_lock lock(gate->mutex);
				*state = CallState::Done;
			}
			gate->changed.notify_all();
		});

		std::unique_lock lock(gate->mutex);
		gate->changed.wait(lock, [&gate, &state, stop_count]() {
			return *state == CallState::Done || (*state == CallState::Pending && gate->stop_count != stop_count);
		});
		if (*state == CallState::Done)
			return true;

		*state = CallState::Withdrawn;
		return false;
	}

	bool MCPServer::Start(u16 port, Error* error)
	{
		return m_http.Start(
			port, [this](const HTTPRequest& request) { return HandleHTTPRequest(request); }, HTTPLimits(), error);
	}

	void MCPServer::Stop()
	{
		// Releases the handler that waits for the CPU thread, which may be the
		// thread this runs on, and turns away the ones that come before the join.
		{
			std::unique_lock lock(m_cpu_thread_gate->mutex);
			m_cpu_thread_gate->stopping = true;
			m_cpu_thread_gate->stop_count++;
		}
		m_cpu_thread_gate->changed.notify_all();

		m_http.Stop();

		std::unique_lock lock(m_cpu_thread_gate->mutex);
		m_cpu_thread_gate->stopping = false;
	}

	bool MCPServer::IsRunning() const
	{
		return m_http.IsRunning();
	}

	u16 MCPServer::GetPort() const
	{
		return m_http.GetPort();
	}
} // namespace MCP
