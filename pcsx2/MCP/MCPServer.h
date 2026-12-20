// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "MCP/HTTPServer.h"

#include "common/Pcsx2Defs.h"

#include "rapidjson/document.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class Error;

// The Model Context Protocol layer of the built-in server: JSON-RPC 2.0 over
// the single HTTP endpoint "/mcp".
//
// The server implements two revisions of the MCP specification side by side:
//
//   2026-07-28  Every request carries its own metadata (the MCP-Protocol-Version,
//               Mcp-Method and Mcp-Name headers, and params._meta). There is no
//               handshake and no session. Entry point: server/discover.
//   2025-11-25  The initialize handshake, notifications/initialized and ping.
//               No session id is issued.
//
// Both offer tools/list and tools/call. Which revision answers is decided for
// each request on its own, nothing is remembered between requests:
//
//   - method "initialize"                                        -> 2025-11-25
//   - params._meta has "io.modelcontextprotocol/protocolVersion",
//     or the MCP-Protocol-Version header is 2026-07-28           -> 2026-07-28
//   - anything else                                              -> 2025-11-25
namespace MCP
{
	inline constexpr std::string_view MODERN_PROTOCOL_VERSION = "2026-07-28";
	inline constexpr std::string_view LEGACY_PROTOCOL_VERSION = "2025-11-25";
	inline constexpr std::string_view ENDPOINT_PATH = "/mcp";

	// JSON-RPC 2.0 error codes, plus the ones MCP 2026-07-28 allocates.
	enum JSONRPCErrorCode : int
	{
		JSONRPC_PARSE_ERROR = -32700,
		JSONRPC_INVALID_REQUEST = -32600,
		JSONRPC_METHOD_NOT_FOUND = -32601,
		JSONRPC_INVALID_PARAMS = -32602,
		JSONRPC_INTERNAL_ERROR = -32603,
		MCP_HEADER_MISMATCH = -32020,
		MCP_MISSING_REQUIRED_CLIENT_CAPABILITY = -32021,
		MCP_UNSUPPORTED_PROTOCOL_VERSION = -32022,
	};

	// How the server names itself: "serverInfo" in the initialize result, and
	// _meta["io.modelcontextprotocol/serverInfo"] of every 2026-07-28 result.
	struct ServerInfo
	{
		std::string name; // Program name, "pcsx2".
		std::string title; // Name for display, left out of the answer when empty.
		std::string version;
	};

	// What a tool hands back. `text` becomes a text content block. `structured`
	// becomes "structuredContent"; when there is no text, its JSON text is also
	// sent as the text block, for clients that only read content. Keep
	// `structured` a JSON object: 2025-11-25 allows nothing else, so any other
	// value reaches only 2026-07-28 clients.
	//
	// `is_error` reports a failure of the tool itself (bad argument value, the
	// machine is not running, ...) as a result the model can read and act on.
	struct ToolResult
	{
		std::string text;
		rapidjson::Document structured;
		bool has_structured = false;
		bool is_error = false;

		static ToolResult Text(std::string text);
		static ToolResult Error(std::string message);
		static ToolResult Structured(rapidjson::Document value, std::string text = {});
	};

	// `arguments` is always a JSON object, empty when the client sent none. It
	// is not checked against the tool's input schema: the handler validates
	// what it reads and answers ToolResult::Error() for a bad value.
	//
	// Handlers run on the HTTP server thread, one at a time. A handler that
	// reads or changes the emulated machine hands that work to the CPU thread
	// with MCPServer::RunOnCPUThread(). It must not call MCPServer::Stop().
	using ToolHandler = std::function<ToolResult(const rapidjson::Value& arguments)>;

	struct ToolDefinition
	{
		// 1 to 128 characters out of A-Z a-z 0-9 '_' '-' '.', unique in the server.
		std::string name;

		// Name for display, optional.
		std::string title;

		std::string description;

		// JSON Schema of the arguments as JSON text. It has to be an object whose
		// "type" is "object". Empty means a tool without arguments.
		std::string input_schema;

		ToolHandler handler;
	};

	class MCPServer
	{
	public:
		explicit MCPServer(ServerInfo info);
		~MCPServer();

		MCPServer(const MCPServer&) = delete;
		MCPServer& operator=(const MCPServer&) = delete;

		// Adds a tool to the one table that both tools/list and tools/call read.
		// Refused, with the reason in `error`, when the name is invalid or taken,
		// the schema is not acceptable, there is no handler, or the server is
		// running.
		//
		// The table is filled before Start() and is read-only while the server
		// runs, which is why it needs no lock.
		bool RegisterTool(ToolDefinition tool, std::string* error = nullptr);

		// Registers every entry, stopping at the first one refused.
		bool RegisterTools(std::vector<ToolDefinition> tools, std::string* error = nullptr);

		// Queues a function on the CPU thread and returns at once, without
		// waiting for it to run. Functions run in the order they were queued.
		using CPUThreadDispatcher = std::function<void(std::function<void()>)>;

		// How RunOnCPUThread() reaches the CPU thread. Set before Start().
		void SetCPUThreadDispatcher(CPUThreadDispatcher dispatcher);

		// For tool handlers: runs `function` on the CPU thread and waits for it.
		// True means it ran to the end. False means it did not run and never
		// will: the server is stopping, or there is no dispatcher. The handler
		// then answers ToolResult::Error().
		//
		// The wait is what keeps Stop() safe to call from the CPU thread. Blocking
		// the handler on the CPU thread directly would hang both: Stop() joins the
		// server thread, which would be waiting for the thread Stop() is on.
		// Here Stop() first withdraws every function that has not started.
		//
		// `function` must not stop or destroy the server.
		bool RunOnCPUThread(const std::function<void()>& function) const;

		size_t GetToolCount() const;
		bool HasTool(std::string_view name) const;

		// The whole protocol as a function of one HTTP request, with no socket
		// involved. The Origin check is not repeated here, HTTPServer does it.
		//
		//   path other than /mcp                         404
		//   method other than POST                       405, "Allow: POST"
		//   body is not JSON                             400, -32700
		//   body is not one JSON-RPC request or
		//   notification (a batch array included)        400, -32600
		//   notification                                 202, no body
		//
		// 2026-07-28 requests, checked in this order:
		//   MCP-Protocol-Version, Mcp-Method or (for tools/call, resources/read
		//   and prompts/get) Mcp-Name missing, repeated or malformed
		//                                                400, -32020
		//   params._meta without protocolVersion or clientCapabilities
		//                                                400, -32602
		//   a header that differs from the body          400, -32020
		//   version other than 2026-07-28                400, -32022
		//   unknown method (initialize excepted, ping included)
		//                                                404, -32601
		//
		// 2025-11-25 requests:
		//   MCP-Protocol-Version present and not 2025-11-25 (initialize excepted)
		//                                                400, -32600
		//   unknown method                               200, -32601
		//
		// Both: invalid parameters of a known method (tools/call without a name,
		// unknown tool, arguments that are not an object) are 200 with -32602.
		// A tool that fails answers 200 with a result whose isError is true.
		HTTPResponse HandleHTTPRequest(const HTTPRequest& request) const;

		// Serves HandleHTTPRequest() on 127.0.0.1:`port`. Port 0 asks the system
		// for a free port, see GetPort().
		bool Start(u16 port, Error* error = nullptr);

		// Joins the server thread. Must not be called from a tool handler, nor
		// from a function given to RunOnCPUThread(). A handler waiting in
		// RunOnCPUThread() for a function that has not started is released first.
		void Stop();

		bool IsRunning() const;
		u16 GetPort() const;

		const ServerInfo& GetServerInfo() const { return m_info; }

	private:
		struct Tool
		{
			std::string name;
			std::string title;
			std::string description;
			rapidjson::Document input_schema;
			ToolHandler handler;
		};

		// What RunOnCPUThread() and Stop() share. Defined in the source file.
		struct CPUThreadGate;

		const Tool* FindTool(std::string_view name) const;

		ServerInfo m_info;
		std::vector<Tool> m_tools; // In registration order, the order of tools/list.
		std::unordered_map<std::string, size_t> m_tool_index;
		CPUThreadDispatcher m_cpu_thread_dispatcher;
		std::shared_ptr<CPUThreadGate> m_cpu_thread_gate;
		HTTPServer m_http;

		// Defined in the source file, where the request handlers live.
		friend struct MCPServerMethods;
	};
} // namespace MCP
