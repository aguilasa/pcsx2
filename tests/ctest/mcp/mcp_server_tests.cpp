// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/MCPServer.h"

#include "common/Error.h"

#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

using namespace MCP;

namespace
{
	const char* const META =
		"\"_meta\":{"
		"\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
		"\"io.modelcontextprotocol/clientInfo\":{\"name\":\"test-client\",\"version\":\"1.0\"},"
		"\"io.modelcontextprotocol/clientCapabilities\":{}}";

	ServerInfo TestInfo()
	{
		return ServerInfo{"pcsx2", "PCSX2", "9.8.7-test"};
	}

	HTTPRequest Post(std::string body, std::vector<HTTPHeader> headers = {})
	{
		HTTPRequest request;
		request.method = "POST";
		request.target = "/mcp";
		request.path = "/mcp";
		request.headers.push_back({"Host", "127.0.0.1:1234"});
		request.headers.push_back({"Content-Type", "application/json"});
		request.headers.push_back({"Accept", "application/json, text/event-stream"});
		for (HTTPHeader& header : headers)
			request.headers.push_back(std::move(header));
		request.body = std::move(body);
		return request;
	}

	std::string RequestBody(std::string_view method, std::string_view params)
	{
		std::string body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"";
		body.append(method);
		body.append("\"");
		if (!params.empty())
		{
			body.append(",\"params\":{");
			body.append(params);
			body.append("}");
		}
		body.append("}");
		return body;
	}

	// A 2025-11-25 request: no metadata headers, no _meta.
	HTTPRequest Legacy(std::string_view method, std::string_view params = {})
	{
		return Post(RequestBody(method, params));
	}

	// A well-formed 2026-07-28 request. The header names are in lower case, the
	// way a real client was seen to send them.
	HTTPRequest Modern(std::string_view method, std::string_view params = {}, std::string_view name = {})
	{
		std::string all_params(params);
		if (!all_params.empty())
			all_params.append(",");
		all_params.append(META);

		std::vector<HTTPHeader> headers;
		headers.push_back({"mcp-protocol-version", "2026-07-28"});
		headers.push_back({"mcp-method", std::string(method)});
		if (!name.empty())
			headers.push_back({"mcp-name", std::string(name)});
		return Post(RequestBody(method, all_params), std::move(headers));
	}

	void SetHeader(HTTPRequest& request, std::string_view name, std::string value)
	{
		for (HTTPHeader& header : request.headers)
		{
			if (header.name == name)
			{
				header.value = std::move(value);
				return;
			}
		}

		request.headers.push_back({std::string(name), std::move(value)});
	}

	void RemoveHeader(HTTPRequest& request, std::string_view name)
	{
		for (size_t i = 0; i < request.headers.size(); i++)
		{
			if (request.headers[i].name == name)
			{
				request.headers.erase(request.headers.begin() + i);
				return;
			}
		}
	}

	std::string Dump(const rapidjson::Value& value)
	{
		rapidjson::StringBuffer buffer;
		rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
		value.Accept(writer);
		return std::string(buffer.GetString(), buffer.GetSize());
	}

	struct Answer
	{
		HTTPResponse http;
		rapidjson::Document json;

		bool IsJSONRPC() const
		{
			return json.IsObject() && json.HasMember("jsonrpc") && json["jsonrpc"].IsString() &&
				   std::string_view(json["jsonrpc"].GetString()) == "2.0";
		}

		bool HasResult() const { return IsJSONRPC() && json.HasMember("result") && !json.HasMember("error"); }

		const rapidjson::Value& Result() const { return json["result"]; }

		// Zero when the answer is not a JSON-RPC error.
		int ErrorCode() const
		{
			if (!IsJSONRPC() || !json.HasMember("error") || json.HasMember("result"))
				return 0;

			const rapidjson::Value& error = json["error"];
			if (!error.IsObject() || !error.HasMember("code") || !error["code"].IsInt() || !error.HasMember("message") ||
				!error["message"].IsString())
			{
				return 0;
			}

			return error["code"].GetInt();
		}

		std::string ErrorMessage() const { return ErrorCode() ? json["error"]["message"].GetString() : ""; }

		std::string ContentType() const
		{
			for (const HTTPHeader& header : http.headers)
			{
				if (header.name == "Content-Type")
					return header.value;
			}

			return {};
		}

		// The text of the first content block of a tools/call result.
		std::string Text() const
		{
			if (!HasResult() || !Result().HasMember("content") || Result()["content"].Empty())
				return {};

			return Result()["content"][0]["text"].GetString();
		}
	};

	Answer Ask(const MCPServer& server, const HTTPRequest& request)
	{
		Answer answer;
		answer.http = server.HandleHTTPRequest(request);
		if (!answer.http.body.empty())
			answer.json.Parse(answer.http.body.data(), answer.http.body.size());
		return answer;
	}

	// Status and error code in one value, so a failed expectation prints both.
	std::string Outcome(const Answer& answer)
	{
		return std::to_string(answer.http.status) + " " + std::to_string(answer.ErrorCode());
	}

	std::string Outcome(const MCPServer& server, const HTTPRequest& request)
	{
		return Outcome(Ask(server, request));
	}

	ToolDefinition EchoTool(std::string name = "echo")
	{
		ToolDefinition tool;
		tool.name = std::move(name);
		tool.title = "Echo";
		tool.description = "Returns the text it was given.";
		tool.input_schema = R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})";
		tool.handler = [](const rapidjson::Value& arguments) {
			if (!arguments.HasMember("text") || !arguments["text"].IsString())
				return ToolResult::Error("'text' has to be a string");
			return ToolResult::Text(std::string("echo: ") + arguments["text"].GetString());
		};
		return tool;
	}

	// A tool whose answer is its own name.
	ToolDefinition NamedTool(std::string name)
	{
		ToolDefinition tool;
		tool.name = name;
		tool.description = "Answers with its own name.";
		tool.handler = [name](const rapidjson::Value&) { return ToolResult::Text(name); };
		return tool;
	}

	ToolDefinition StructuredTool(std::string name, std::string json, std::string text = {})
	{
		ToolDefinition tool;
		tool.name = std::move(name);
		tool.description = "Answers with a fixed JSON value.";
		tool.handler = [json, text](const rapidjson::Value&) {
			rapidjson::Document value;
			value.Parse(json.data(), json.size());
			return ToolResult::Structured(std::move(value), text);
		};
		return tool;
	}

	std::string CallParams(std::string_view name, std::string_view arguments = {})
	{
		std::string params = "\"name\":\"";
		params.append(name);
		params.append("\"");
		if (!arguments.empty())
		{
			params.append(",\"arguments\":");
			params.append(arguments);
		}
		return params;
	}
} // namespace

// ------------------------------------------------------------------------------------------------
// Routing
// ------------------------------------------------------------------------------------------------

TEST(MCPRouting, OtherPathIs404)
{
	const MCPServer server(TestInfo());

	for (const char* path : {"/", "/mcp/", "/mcp2", "/MCP", "/sse"})
	{
		HTTPRequest request = Legacy("ping");
		request.target = path;
		request.path = path;
		EXPECT_EQ(server.HandleHTTPRequest(request).status, 404) << path;
	}
}

TEST(MCPRouting, OnlyPostIsAllowed)
{
	const MCPServer server(TestInfo());

	for (const char* method : {"GET", "DELETE", "PUT", "HEAD", "OPTIONS"})
	{
		HTTPRequest request = Legacy("ping");
		request.method = method;
		const Answer answer = Ask(server, request);
		EXPECT_EQ(answer.http.status, 405) << method;

		std::string allow;
		for (const HTTPHeader& header : answer.http.headers)
		{
			if (header.name == "Allow")
				allow = header.value;
		}
		EXPECT_EQ(allow, "POST") << method;
	}
}

TEST(MCPRouting, QueryDoesNotChangeTheEndpoint)
{
	const MCPServer server(TestInfo());

	HTTPRequest request = Legacy("ping");
	request.target = "/mcp?x=1";
	request.query = "x=1";
	EXPECT_EQ(Outcome(server, request), "200 0");
}

// ------------------------------------------------------------------------------------------------
// JSON-RPC envelope
// ------------------------------------------------------------------------------------------------

TEST(JSONRPC, InvalidJSONIsParseError)
{
	const MCPServer server(TestInfo());

	for (const char* body : {"", "{", "{\"jsonrpc\":\"2.0\",", "not json", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"} trailing",
			 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"pi\xFFng\"}"})
	{
		const Answer answer = Ask(server, Post(body));
		EXPECT_EQ(Outcome(answer), "400 -32700") << body;
		EXPECT_EQ(answer.ContentType(), "application/json") << body;
		EXPECT_FALSE(answer.json.IsObject() && answer.json.HasMember("id")) << body;
	}
}

TEST(JSONRPC, ParseErrorIsTheSameWithModernHeaders)
{
	const MCPServer server(TestInfo());

	HTTPRequest request = Modern("tools/list");
	request.body = "{\"jsonrpc\":";
	EXPECT_EQ(Outcome(server, request), "400 -32700");
}

TEST(JSONRPC, BatchIsInvalidRequest)
{
	const MCPServer server(TestInfo());

	EXPECT_EQ(Outcome(server, Post("[]")), "400 -32600");
	EXPECT_EQ(Outcome(server, Post("[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}]")), "400 -32600");
}

TEST(JSONRPC, MalformedEnvelopeIsInvalidRequest)
{
	const MCPServer server(TestInfo());

	for (const char* body : {
			 "1",
			 "\"ping\"",
			 "null",
			 "{}",
			 "{\"id\":1,\"method\":\"ping\"}",
			 "{\"jsonrpc\":\"1.0\",\"id\":1,\"method\":\"ping\"}",
			 "{\"jsonrpc\":2.0,\"id\":1,\"method\":\"ping\"}",
			 "{\"jsonrpc\":\"2.0\",\"id\":1}",
			 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":7}",
			 "{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}",
			 "{\"jsonrpc\":\"2.0\",\"id\":1.5,\"method\":\"ping\"}",
			 "{\"jsonrpc\":\"2.0\",\"id\":[1],\"method\":\"ping\"}",
			 "{\"jsonrpc\":\"2.0\",\"id\":true,\"method\":\"ping\"}",
			 // A response, which a client has no reason to send.
			 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}",
		 })
	{
		EXPECT_EQ(Outcome(server, Post(body)), "400 -32600") << body;
	}
}

TEST(JSONRPC, ErrorCarriesTheIdOnlyWhenItCouldBeRead)
{
	const MCPServer server(TestInfo());

	const Answer with_id = Ask(server, Post("{\"jsonrpc\":\"2.0\",\"id\":\"abc\"}"));
	ASSERT_EQ(Outcome(with_id), "400 -32600");
	EXPECT_EQ(Dump(with_id.json["id"]), "\"abc\"");

	const Answer without_id = Ask(server, Post("{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}"));
	ASSERT_EQ(Outcome(without_id), "400 -32600");
	EXPECT_FALSE(without_id.json.HasMember("id"));
}

TEST(JSONRPC, ResponseRepeatsTheId)
{
	const MCPServer server(TestInfo());

	for (const char* id : {"0", "1", "-7", "9007199254740993", "18446744073709551615", "\"server-discover-probe-1\"", "\"\"",
			 "\"caf\\u00e9\""})
	{
		const std::string body = std::string("{\"jsonrpc\":\"2.0\",\"id\":") + id + ",\"method\":\"ping\"}";
		const Answer answer = Ask(server, Post(body));
		ASSERT_EQ(Outcome(answer), "200 0") << id;

		rapidjson::Document expected;
		expected.Parse(id);
		EXPECT_TRUE(answer.json["id"] == expected) << id << " came back as " << Dump(answer.json["id"]);
	}
}

TEST(JSONRPC, NotificationGets202AndNoBody)
{
	const MCPServer server(TestInfo());

	std::vector<HTTPRequest> requests;
	requests.push_back(Post("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
	requests.push_back(Post("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", {{"mcp-protocol-version", "2025-11-25"}}));
	requests.push_back(Post("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":1}}"));
	requests.push_back(Post("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/unheard-of\"}"));
	// A method that would be answered if it had an id.
	requests.push_back(Post("{\"jsonrpc\":\"2.0\",\"method\":\"ping\"}"));
	requests.push_back(Post("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
		{{"mcp-protocol-version", "2026-07-28"}, {"mcp-method", "notifications/initialized"}}));

	for (const HTTPRequest& request : requests)
	{
		const HTTPResponse response = server.HandleHTTPRequest(request);
		EXPECT_EQ(response.status, 202) << request.body;
		EXPECT_TRUE(response.body.empty()) << request.body;
		EXPECT_FALSE(response.streaming) << request.body;
	}
}

TEST(JSONRPC, ParamsHaveToBeAnObject)
{
	const MCPServer server(TestInfo());

	EXPECT_EQ(Outcome(server, Post("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":[1,2]}")), "400 -32602");
	EXPECT_EQ(Outcome(server, Post("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":\"x\"}")), "400 -32602");
	EXPECT_EQ(Outcome(server, Post("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":{}}")), "200 0");
}

TEST(JSONRPC, DeeplyNestedBodyIsHandled)
{
	const MCPServer server(TestInfo());

	std::string body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":{\"x\":";
	body.append(200000, '[');
	body.append(200000, ']');
	body.append("}}");
	EXPECT_EQ(Outcome(server, Post(body)), "200 0");
}

// ------------------------------------------------------------------------------------------------
// Revision 2025-11-25
// ------------------------------------------------------------------------------------------------

TEST(MCPLegacy, InitializeAnswersTheHandshake)
{
	const MCPServer server(TestInfo());

	const Answer answer = Ask(server, Legacy("initialize",
								  "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{\"roots\":{\"listChanged\":true}},"
								  "\"clientInfo\":{\"name\":\"test-client\",\"version\":\"1.0\"}"));
	ASSERT_EQ(Outcome(answer), "200 0");
	EXPECT_EQ(answer.ContentType(), "application/json");

	const rapidjson::Value& result = answer.Result();
	EXPECT_EQ(Dump(result["protocolVersion"]), "\"2025-11-25\"");
	EXPECT_EQ(Dump(result["capabilities"]), "{\"tools\":{}}");
	EXPECT_EQ(Dump(result["serverInfo"]), "{\"name\":\"pcsx2\",\"title\":\"PCSX2\",\"version\":\"9.8.7-test\"}");

	// Nothing that only exists in the later revision, and no session.
	EXPECT_EQ(result.MemberCount(), 3u);
	for (const HTTPHeader& header : answer.http.headers)
		EXPECT_NE(header.name, "Mcp-Session-Id");
}

TEST(MCPLegacy, InitializeWithUnsupportedVersionOffersTheSupportedOne)
{
	const MCPServer server(TestInfo());

	for (const char* requested : {"2024-11-05", "2025-06-18", "2026-07-28", "1999-01-01", "nonsense"})
	{
		const std::string params = std::string("\"protocolVersion\":\"") + requested + "\",\"capabilities\":{}," +
								   "\"clientInfo\":{\"name\":\"test-client\",\"version\":\"1.0\"}";
		const Answer answer = Ask(server, Legacy("initialize", params));
		ASSERT_EQ(Outcome(answer), "200 0") << requested;
		EXPECT_EQ(Dump(answer.Result()["protocolVersion"]), "\"2025-11-25\"") << requested;
	}
}

TEST(MCPLegacy, InitializeIsLegacyWhateverTheMetadataSays)
{
	const MCPServer server(TestInfo());

	// Sent the 2026-07-28 way, initialize still gets the handshake answer.
	const Answer answer = Ask(server, Modern("initialize", "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{}"));
	ASSERT_EQ(Outcome(answer), "200 0");
	EXPECT_EQ(Dump(answer.Result()["protocolVersion"]), "\"2025-11-25\"");
	EXPECT_FALSE(answer.Result().HasMember("resultType"));
}

TEST(MCPLegacy, InitializeWithoutVersionIsInvalidParams)
{
	const MCPServer server(TestInfo());

	EXPECT_EQ(Outcome(server, Legacy("initialize")), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("initialize", "\"capabilities\":{}")), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("initialize", "\"protocolVersion\":20251125")), "200 -32602");
}

TEST(MCPLegacy, PingAnswersAnEmptyResult)
{
	const MCPServer server(TestInfo());

	const Answer answer = Ask(server, Legacy("ping"));
	ASSERT_EQ(Outcome(answer), "200 0");
	EXPECT_EQ(Dump(answer.Result()), "{}");
}

TEST(MCPLegacy, UnknownMethodIsMethodNotFound)
{
	const MCPServer server(TestInfo());

	for (const char* method : {"nope", "resources/list", "prompts/list", "logging/setLevel", "tools/unknown", "Ping", ""})
	{
		const Answer answer = Ask(server, Legacy(method));
		EXPECT_EQ(Outcome(answer), "200 -32601") << method;
		EXPECT_EQ(Dump(answer.json["id"]), "1") << method;
	}

	// Without its metadata, a 2026-07-28 method is just a method this revision
	// does not have.
	EXPECT_EQ(Outcome(server, Legacy("server/discover")), "200 -32601");
}

TEST(MCPLegacy, ProtocolVersionHeaderIsChecked)
{
	const MCPServer server(TestInfo());

	HTTPRequest request = Legacy("ping");
	SetHeader(request, "MCP-Protocol-Version", "2025-11-25");
	EXPECT_EQ(Outcome(server, request), "200 0");

	for (const char* version : {"2025-06-18", "2025-03-26", "2099-01-01", "", "2025-11-25 "})
	{
		SetHeader(request, "MCP-Protocol-Version", version);
		EXPECT_EQ(Outcome(server, request), "400 -32600") << version;
	}

	// The handshake comes before there is a negotiated version to send.
	HTTPRequest initialize = Legacy("initialize", "\"protocolVersion\":\"2025-06-18\",\"capabilities\":{}");
	SetHeader(initialize, "MCP-Protocol-Version", "2025-06-18");
	EXPECT_EQ(Outcome(server, initialize), "200 0");
}

TEST(MCPLegacy, ToolsListAndCallHaveNoModernFields)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	const Answer list = Ask(server, Legacy("tools/list"));
	ASSERT_EQ(Outcome(list), "200 0");
	EXPECT_EQ(list.Result().MemberCount(), 1u);
	ASSERT_EQ(list.Result()["tools"].Size(), 1u);
	EXPECT_EQ(Dump(list.Result()["tools"][0]),
		"{\"name\":\"echo\",\"title\":\"Echo\",\"description\":\"Returns the text it was given.\","
		"\"inputSchema\":{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}}");

	const Answer call = Ask(server, Legacy("tools/call", CallParams("echo", "{\"text\":\"hi\"}")));
	ASSERT_EQ(Outcome(call), "200 0");
	EXPECT_EQ(Dump(call.Result()), "{\"content\":[{\"type\":\"text\",\"text\":\"echo: hi\"}],\"isError\":false}");
}

// ------------------------------------------------------------------------------------------------
// Revision 2026-07-28
// ------------------------------------------------------------------------------------------------

TEST(MCPModern, DiscoverDescribesTheServer)
{
	const MCPServer server(TestInfo());

	const Answer answer = Ask(server, Modern("server/discover"));
	ASSERT_EQ(Outcome(answer), "200 0");
	EXPECT_EQ(answer.ContentType(), "application/json");
	EXPECT_EQ(Dump(answer.json["id"]), "1");

	const rapidjson::Value& result = answer.Result();
	EXPECT_EQ(Dump(result["resultType"]), "\"complete\"");
	EXPECT_EQ(Dump(result["supportedVersions"]), "[\"2026-07-28\"]");
	EXPECT_EQ(Dump(result["capabilities"]), "{\"tools\":{}}");
	ASSERT_TRUE(result["ttlMs"].IsInt());
	EXPECT_GE(result["ttlMs"].GetInt(), 0);
	EXPECT_EQ(Dump(result["cacheScope"]), "\"public\"");
	EXPECT_EQ(Dump(result["_meta"]),
		"{\"io.modelcontextprotocol/serverInfo\":{\"name\":\"pcsx2\",\"title\":\"PCSX2\",\"version\":\"9.8.7-test\"}}");
	EXPECT_EQ(result.MemberCount(), 6u);
}

TEST(MCPModern, ServerInfoLeavesOutAnEmptyTitle)
{
	const MCPServer server(ServerInfo{"pcsx2", "", "1.2.3"});

	const Answer answer = Ask(server, Modern("server/discover"));
	ASSERT_EQ(Outcome(answer), "200 0");
	EXPECT_EQ(Dump(answer.Result()["_meta"]), "{\"io.modelcontextprotocol/serverInfo\":{\"name\":\"pcsx2\",\"version\":\"1.2.3\"}}");
}

TEST(MCPModern, HeaderNamesAreNotCaseSensitive)
{
	const MCPServer server(TestInfo());

	HTTPRequest request = Modern("server/discover");
	RemoveHeader(request, "mcp-protocol-version");
	RemoveHeader(request, "mcp-method");
	SetHeader(request, "MCP-PROTOCOL-VERSION", "2026-07-28");
	SetHeader(request, "Mcp-Method", "server/discover");
	EXPECT_EQ(Outcome(server, request), "200 0");
}

TEST(MCPModern, ToolsListCarriesTheCachingFields)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	const Answer answer = Ask(server, Modern("tools/list"));
	ASSERT_EQ(Outcome(answer), "200 0");

	const rapidjson::Value& result = answer.Result();
	EXPECT_EQ(Dump(result["resultType"]), "\"complete\"");
	EXPECT_TRUE(result["ttlMs"].IsInt());
	EXPECT_EQ(Dump(result["cacheScope"]), "\"public\"");
	EXPECT_TRUE(result["_meta"].HasMember("io.modelcontextprotocol/serverInfo"));
	ASSERT_EQ(result["tools"].Size(), 1u);
	EXPECT_EQ(Dump(result["tools"][0]["name"]), "\"echo\"");
	EXPECT_FALSE(result.HasMember("nextCursor"));
	EXPECT_EQ(result.MemberCount(), 5u);
}

TEST(MCPModern, ToolsCallWithMatchingName)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	const Answer answer = Ask(server, Modern("tools/call", CallParams("echo", "{\"text\":\"hi\"}"), "echo"));
	ASSERT_EQ(Outcome(answer), "200 0");
	EXPECT_EQ(Dump(answer.Result()),
		"{\"content\":[{\"type\":\"text\",\"text\":\"echo: hi\"}],\"isError\":false,\"resultType\":\"complete\","
		"\"_meta\":{\"io.modelcontextprotocol/serverInfo\":{\"name\":\"pcsx2\",\"title\":\"PCSX2\",\"version\":\"9.8.7-test\"}}}");
}

TEST(MCPModern, MissingRequiredHeaderIsHeaderMismatch)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	// The version comes from _meta alone, so this is still a 2026-07-28 request.
	HTTPRequest no_version = Modern("server/discover");
	RemoveHeader(no_version, "mcp-protocol-version");
	EXPECT_EQ(Outcome(server, no_version), "400 -32020");

	HTTPRequest no_method = Modern("server/discover");
	RemoveHeader(no_method, "mcp-method");
	EXPECT_EQ(Outcome(server, no_method), "400 -32020");

	const std::string params = CallParams("echo", "{\"text\":\"hi\"}");
	EXPECT_EQ(Outcome(server, Modern("tools/call", params)), "400 -32020");
	EXPECT_EQ(Outcome(server, Modern("resources/read", "\"uri\":\"file:///x\"")), "400 -32020");
	EXPECT_EQ(Outcome(server, Modern("prompts/get", "\"name\":\"x\"")), "400 -32020");

	// The id is still repeated.
	const Answer answer = Ask(server, no_method);
	EXPECT_EQ(Dump(answer.json["id"]), "1");
}

TEST(MCPModern, RepeatedOrMalformedHeaderIsHeaderMismatch)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	HTTPRequest twice = Modern("server/discover");
	twice.headers.push_back({"Mcp-Method", "server/discover"});
	EXPECT_EQ(Outcome(server, twice), "400 -32020");

	// Bytes outside ASCII have to come in the Base64 form.
	const std::string params = CallParams("echo", "{\"text\":\"hi\"}");
	EXPECT_EQ(Outcome(server, Modern("tools/call", params, "ech\xC3\xB3")), "400 -32020");
	EXPECT_EQ(Outcome(server, Modern("tools/call", params, "=?base64?###?=")), "400 -32020");
	EXPECT_EQ(Outcome(server, Modern("tools/call", params, "=?base64?ZWNob?=")), "400 -32020");
}

TEST(MCPModern, HeaderThatDiffersFromTheBodyIsHeaderMismatch)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));
	ASSERT_TRUE(server.RegisterTool(EchoTool("echo2")));

	HTTPRequest version = Modern("server/discover");
	SetHeader(version, "mcp-protocol-version", "2025-11-25");
	EXPECT_EQ(Outcome(server, version), "400 -32020");

	HTTPRequest method = Modern("server/discover");
	SetHeader(method, "mcp-method", "tools/list");
	EXPECT_EQ(Outcome(server, method), "400 -32020");

	// Values are case-sensitive.
	SetHeader(method, "mcp-method", "Server/Discover");
	EXPECT_EQ(Outcome(server, method), "400 -32020");

	const std::string params = CallParams("echo", "{\"text\":\"hi\"}");
	const Answer name = Ask(server, Modern("tools/call", params, "echo2"));
	EXPECT_EQ(Outcome(name), "400 -32020");
	EXPECT_EQ(name.ErrorMessage(), "Header mismatch: Mcp-Name header value 'echo2' does not match body value 'echo'");
	EXPECT_EQ(Outcome(server, Modern("tools/call", params, "Echo")), "400 -32020");

	// "ZWNobzI=" is "echo2".
	EXPECT_EQ(Outcome(server, Modern("tools/call", params, "=?base64?ZWNobzI=?=")), "400 -32020");
}

TEST(MCPModern, NameHeaderIsDecodedFromBase64)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	// "ZWNobw==" is "echo", with and without the padding.
	const std::string params = CallParams("echo", "{\"text\":\"hi\"}");
	for (const char* header : {"=?base64?ZWNobw==?=", "=?base64?ZWNobw?="})
	{
		const Answer answer = Ask(server, Modern("tools/call", params, header));
		ASSERT_EQ(Outcome(answer), "200 0") << header;
		EXPECT_EQ(answer.Text(), "echo: hi") << header;
	}

	// The markers are lower case only: this one is a plain name, and it differs.
	EXPECT_EQ(Outcome(server, Modern("tools/call", params, "=?BASE64?ZWNobw==?=")), "400 -32020");

	// "Y2Fmw6k=" is "café" in UTF-8. The header agrees with the body, so the
	// request gets as far as the tool lookup.
	const Answer unknown = Ask(server, Modern("tools/call", CallParams("caf\xC3\xA9"), "=?base64?Y2Fmw6k=?="));
	EXPECT_EQ(Outcome(unknown), "200 -32602");
	EXPECT_EQ(unknown.ErrorMessage(), "Unknown tool: caf\xC3\xA9");
}

TEST(MCPModern, NameHeaderThatIsNotUTF8IsRefusedWithoutEchoingIt)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	const std::string params = CallParams("echo", "{\"text\":\"hi\"}");

	// Each one decodes to bytes that are not UTF-8: a lone 0xFF, a lead byte
	// cut short at the end, an overlong '/', a UTF-16 surrogate, a code point
	// above U+10FFFF, a three-byte sequence missing its last byte, and a lone
	// continuation byte.
	for (const char* header : {"=?base64?/w==?=", "=?base64?ZWNoww==?=", "=?base64?wK8=?=", "=?base64?7aCA?=",
			 "=?base64?9JCAgA==?=", "=?base64?4oI=?=", "=?base64?gA==?="})
	{
		const HTTPResponse response = server.HandleHTTPRequest(Modern("tools/call", params, header));
		EXPECT_EQ(response.status, 400) << header;

		rapidjson::Document json;
		json.Parse<rapidjson::kParseValidateEncodingFlag>(response.body.data(), response.body.size());
		ASSERT_FALSE(json.HasParseError()) << header;
		ASSERT_TRUE(json.IsObject() && json.HasMember("error") && json["error"].IsObject()) << header;
		EXPECT_EQ(json["error"]["code"].GetInt(), -32020) << header;
		for (const char byte : response.body)
			ASSERT_LT(static_cast<unsigned char>(byte), 0x80) << header;
	}

	// A four-byte sequence is UTF-8, so it is still compared with the body and
	// echoed in the mismatch message. "8J+YgA==" is U+1F600.
	const Answer valid = Ask(server, Modern("tools/call", params, "=?base64?8J+YgA==?="));
	EXPECT_EQ(Outcome(valid), "400 -32020");
	EXPECT_EQ(valid.ErrorMessage(),
		"Header mismatch: Mcp-Name header value '\xF0\x9F\x98\x80' does not match body value 'echo'");
}

TEST(MCPModern, MissingMetaFieldIsInvalidParams)
{
	const MCPServer server(TestInfo());

	const std::vector<HTTPHeader> headers = {{"mcp-protocol-version", "2026-07-28"}, {"mcp-method", "server/discover"}};

	// No params, no _meta, _meta of the wrong type, and each required field missing or of the wrong type.
	for (const char* params : {
			 "",
			 "\"x\":1",
			 "\"_meta\":7",
			 "\"_meta\":{}",
			 "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}",
			 "\"_meta\":{\"io.modelcontextprotocol/clientCapabilities\":{}}",
			 "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":20260728,\"io.modelcontextprotocol/clientCapabilities\":{}}",
			 "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\",\"io.modelcontextprotocol/clientCapabilities\":[]}",
		 })
	{
		const Answer answer = Ask(server, Post(RequestBody("server/discover", params), headers));
		EXPECT_EQ(Outcome(answer), "400 -32602") << params;
		EXPECT_EQ(Dump(answer.json["id"]), "1") << params;
	}

	// clientInfo is optional.
	EXPECT_EQ(Outcome(server, Post(RequestBody("server/discover",
								  "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
								  "\"io.modelcontextprotocol/clientCapabilities\":{}}"),
						  headers)),
		"200 0");
}

TEST(MCPModern, UnsupportedVersionListsTheSupportedOnes)
{
	const MCPServer server(TestInfo());

	for (const char* version : {"2099-01-01", "2025-11-25", "draft"})
	{
		const std::string params = std::string("\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"") + version +
								   "\",\"io.modelcontextprotocol/clientCapabilities\":{}}";
		const Answer answer = Ask(server,
			Post(RequestBody("server/discover", params), {{"mcp-protocol-version", version}, {"mcp-method", "server/discover"}}));
		ASSERT_EQ(Outcome(answer), "400 -32022") << version;
		EXPECT_EQ(Dump(answer.json["error"]["data"]),
			std::string("{\"supported\":[\"2026-07-28\"],\"requested\":\"") + version + "\"}");
		EXPECT_EQ(Dump(answer.json["id"]), "1") << version;
	}
}

TEST(MCPModern, UnknownMethodIs404)
{
	const MCPServer server(TestInfo());

	// ping and the handshake notification were removed in this revision.
	for (const char* method : {"nope", "ping", "resources/list", "prompts/list", "logging/setLevel", "notifications/initialized"})
	{
		const Answer answer = Ask(server, Modern(method));
		EXPECT_EQ(Outcome(answer), "404 -32601") << method;
		EXPECT_EQ(answer.ContentType(), "application/json") << method;
		EXPECT_EQ(Dump(answer.json["id"]), "1") << method;
	}
}

TEST(MCPModern, ValidationOrder)
{
	const MCPServer server(TestInfo());

	// A missing header is reported before a missing _meta field.
	EXPECT_EQ(Outcome(server, Post(RequestBody("server/discover", ""), {{"mcp-protocol-version", "2026-07-28"}})), "400 -32020");

	// An unsupported version is reported before an unknown method.
	const char* params = "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2099-01-01\","
						 "\"io.modelcontextprotocol/clientCapabilities\":{}}";
	EXPECT_EQ(Outcome(server, Post(RequestBody("nope", params), {{"mcp-protocol-version", "2099-01-01"}, {"mcp-method", "nope"}})),
		"400 -32022");
}

TEST(MCPModern, NothingIsRememberedBetweenRequests)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	// A handshake does not turn later requests into legacy ones, nor the other way round.
	ASSERT_EQ(Outcome(server, Legacy("initialize", "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{}")), "200 0");
	const Answer modern = Ask(server, Modern("tools/list"));
	ASSERT_EQ(Outcome(modern), "200 0");
	EXPECT_TRUE(modern.Result().HasMember("resultType"));

	const Answer legacy = Ask(server, Legacy("tools/list"));
	ASSERT_EQ(Outcome(legacy), "200 0");
	EXPECT_FALSE(legacy.Result().HasMember("resultType"));
	EXPECT_EQ(Outcome(server, Modern("ping")), "404 -32601");
	EXPECT_EQ(Outcome(server, Legacy("ping")), "200 0");
}

// ------------------------------------------------------------------------------------------------
// Tools
// ------------------------------------------------------------------------------------------------

TEST(MCPTools, ListAndCallReadTheSameTable)
{
	const std::vector<std::string> names = {"alpha", "beta.one", "gamma-2", "DELTA_3", "e"};

	MCPServer server(TestInfo());
	for (const std::string& name : names)
		ASSERT_TRUE(server.RegisterTool(NamedTool(name)));
	ASSERT_EQ(server.GetToolCount(), names.size());

	for (const bool modern : {false, true})
	{
		const Answer list = Ask(server, modern ? Modern("tools/list") : Legacy("tools/list"));
		ASSERT_EQ(Outcome(list), "200 0");

		// Exactly the registered tools, in registration order.
		std::vector<std::string> listed;
		for (const rapidjson::Value& tool : list.Result()["tools"].GetArray())
			listed.push_back(tool["name"].GetString());
		EXPECT_EQ(listed, names);

		// Every listed tool can be called, and the handler that runs is its own.
		for (const std::string& name : listed)
		{
			const Answer call = Ask(server, modern ? Modern("tools/call", CallParams(name), name) : Legacy("tools/call", CallParams(name)));
			ASSERT_EQ(Outcome(call), "200 0") << name;
			EXPECT_EQ(call.Text(), name);
			EXPECT_EQ(Dump(call.Result()["isError"]), "false") << name;
		}

		// And nothing that is not listed can.
		for (const char* name : {"zeta", "Alpha", "alpha ", "alph", "", "tools/list", "ping"})
		{
			// An empty name can only be put in the header in its Base64 form.
			const char* header = name[0] ? name : "=?base64?" "?=";
			const Answer call =
				Ask(server, modern ? Modern("tools/call", CallParams(name), header) : Legacy("tools/call", CallParams(name)));
			EXPECT_EQ(Outcome(call), "200 -32602") << "'" << name << "'";
		}
	}
}

TEST(MCPTools, EmptyTableListsNothing)
{
	const MCPServer server(TestInfo());

	const Answer list = Ask(server, Legacy("tools/list"));
	ASSERT_EQ(Outcome(list), "200 0");
	EXPECT_EQ(Dump(list.Result()), "{\"tools\":[]}");
	EXPECT_EQ(Outcome(server, Legacy("tools/call", CallParams("echo"))), "200 -32602");
}

TEST(MCPTools, UnknownToolIsInvalidParams)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	const Answer legacy = Ask(server, Legacy("tools/call", CallParams("missing")));
	EXPECT_EQ(Outcome(legacy), "200 -32602");
	EXPECT_EQ(legacy.ErrorMessage(), "Unknown tool: missing");

	const Answer modern = Ask(server, Modern("tools/call", CallParams("missing"), "missing"));
	EXPECT_EQ(Outcome(modern), "200 -32602");
	EXPECT_EQ(modern.ErrorMessage(), "Unknown tool: missing");
}

TEST(MCPTools, MalformedCallIsInvalidParams)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	EXPECT_EQ(Outcome(server, Legacy("tools/call")), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("tools/call", "\"arguments\":{\"text\":\"hi\"}")), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("tools/call", "\"name\":7")), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("tools/call", CallParams("echo", "[1]"))), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("tools/call", CallParams("echo", "\"hi\""))), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("tools/call", CallParams("echo", "null"))), "200 -32602");

	// The same body sent the 2026-07-28 way, with the header it requires.
	EXPECT_EQ(Outcome(server, Modern("tools/call", "\"arguments\":{\"text\":\"hi\"}", "echo")), "200 -32602");
	EXPECT_EQ(Outcome(server, Modern("tools/call", CallParams("echo", "[1]"), "echo")), "200 -32602");
}

TEST(MCPTools, ListRefusesACursor)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	EXPECT_EQ(Outcome(server, Legacy("tools/list", "\"cursor\":\"page-2\"")), "200 -32602");
	EXPECT_EQ(Outcome(server, Modern("tools/list", "\"cursor\":\"page-2\"")), "200 -32602");
	EXPECT_EQ(Outcome(server, Legacy("tools/list", "\"cursor\":null")), "200 0");
}

TEST(MCPTools, ToolFailureIsAResultWithIsError)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	// The echo tool refuses a missing or non-string "text" itself.
	for (const bool modern : {false, true})
	{
		const std::string params = CallParams("echo", "{\"text\":5}");
		const Answer answer = Ask(server, modern ? Modern("tools/call", params, "echo") : Legacy("tools/call", params));
		ASSERT_EQ(Outcome(answer), "200 0");
		EXPECT_EQ(Dump(answer.Result()["isError"]), "true");
		EXPECT_EQ(answer.Text(), "'text' has to be a string");
	}
}

TEST(MCPTools, ArgumentsDefaultToAnEmptyObject)
{
	MCPServer server(TestInfo());

	std::string seen;
	ToolDefinition tool = NamedTool("probe");
	tool.handler = [&seen](const rapidjson::Value& arguments) {
		seen = Dump(arguments);
		return ToolResult::Text("ok");
	};
	ASSERT_TRUE(server.RegisterTool(std::move(tool)));

	ASSERT_EQ(Outcome(server, Legacy("tools/call", CallParams("probe"))), "200 0");
	EXPECT_EQ(seen, "{}");

	ASSERT_EQ(Outcome(server, Modern("tools/call", CallParams("probe", "{\"a\":[1,{\"b\":null}],\"c\":\"d\"}"), "probe")), "200 0");
	EXPECT_EQ(seen, "{\"a\":[1,{\"b\":null}],\"c\":\"d\"}");
}

TEST(MCPTools, StructuredContent)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(StructuredTool("object", "{\"pc\":1048576}")));
	ASSERT_TRUE(server.RegisterTool(StructuredTool("object_with_text", "{\"pc\":1048576}", "pc is 0x100000")));
	ASSERT_TRUE(server.RegisterTool(StructuredTool("array", "[1,2]")));

	// Without a text of its own, the JSON text is what the content block says.
	const Answer object = Ask(server, Legacy("tools/call", CallParams("object")));
	ASSERT_EQ(Outcome(object), "200 0");
	EXPECT_EQ(Dump(object.Result()),
		"{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"pc\\\":1048576}\"}],\"structuredContent\":{\"pc\":1048576},\"isError\":false}");

	const Answer with_text = Ask(server, Legacy("tools/call", CallParams("object_with_text")));
	ASSERT_EQ(Outcome(with_text), "200 0");
	EXPECT_EQ(with_text.Text(), "pc is 0x100000");
	EXPECT_EQ(Dump(with_text.Result()["structuredContent"]), "{\"pc\":1048576}");

	// Only 2026-07-28 allows a structured value that is not an object.
	const Answer legacy_array = Ask(server, Legacy("tools/call", CallParams("array")));
	ASSERT_EQ(Outcome(legacy_array), "200 0");
	EXPECT_FALSE(legacy_array.Result().HasMember("structuredContent"));
	EXPECT_EQ(legacy_array.Text(), "[1,2]");

	const Answer modern_array = Ask(server, Modern("tools/call", CallParams("array"), "array"));
	ASSERT_EQ(Outcome(modern_array), "200 0");
	EXPECT_EQ(Dump(modern_array.Result()["structuredContent"]), "[1,2]");
	EXPECT_EQ(modern_array.Text(), "[1,2]");
}

TEST(MCPTools, ToolWithoutSchemaTakesNoArguments)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(NamedTool("bare")));

	const Answer list = Ask(server, Legacy("tools/list"));
	ASSERT_EQ(Outcome(list), "200 0");
	ASSERT_EQ(list.Result()["tools"].Size(), 1u);
	EXPECT_EQ(Dump(list.Result()["tools"][0]),
		"{\"name\":\"bare\",\"description\":\"Answers with its own name.\","
		"\"inputSchema\":{\"type\":\"object\",\"additionalProperties\":false}}");
}

// ------------------------------------------------------------------------------------------------
// Registry
// ------------------------------------------------------------------------------------------------

TEST(MCPRegistry, DuplicateNameIsRefused)
{
	MCPServer server(TestInfo());

	std::string error;
	ASSERT_TRUE(server.RegisterTool(NamedTool("one"), &error)) << error;
	EXPECT_TRUE(error.empty());

	// The second one would answer differently if it got in.
	ToolDefinition impostor = NamedTool("one");
	impostor.handler = [](const rapidjson::Value&) { return ToolResult::Text("impostor"); };
	EXPECT_FALSE(server.RegisterTool(std::move(impostor), &error));
	EXPECT_EQ(error, "Tool 'one' is already registered");
	EXPECT_EQ(server.GetToolCount(), 1u);
	EXPECT_EQ(Ask(server, Legacy("tools/call", CallParams("one"))).Text(), "one");

	// Names are case-sensitive.
	EXPECT_TRUE(server.RegisterTool(NamedTool("One")));
	EXPECT_TRUE(server.HasTool("One"));
	EXPECT_FALSE(server.HasTool("ONE"));
}

TEST(MCPRegistry, InvalidDefinitionIsRefused)
{
	MCPServer server(TestInfo());

	for (const std::string& name : {std::string(), std::string("has space"), std::string("slash/name"), std::string("caf\xC3\xA9"),
			 std::string("comma,name"), std::string(129, 'a')})
	{
		std::string error;
		EXPECT_FALSE(server.RegisterTool(NamedTool(name), &error)) << name;
		EXPECT_FALSE(error.empty()) << name;
	}
	EXPECT_TRUE(server.RegisterTool(NamedTool(std::string(128, 'a'))));

	for (const char* schema : {"{", "[]", "\"object\"", "{}", "{\"type\":\"string\"}", "{\"type\":[\"object\"]}"})
	{
		ToolDefinition tool = NamedTool("bad_schema");
		tool.input_schema = schema;
		std::string error;
		EXPECT_FALSE(server.RegisterTool(std::move(tool), &error)) << schema;
		EXPECT_FALSE(error.empty()) << schema;
	}

	ToolDefinition no_handler = NamedTool("no_handler");
	no_handler.handler = nullptr;
	EXPECT_FALSE(server.RegisterTool(std::move(no_handler)));

	// None of the refused ones is listed.
	EXPECT_EQ(server.GetToolCount(), 1u);
	EXPECT_EQ(Ask(server, Legacy("tools/list")).Result()["tools"].Size(), 1u);
}

TEST(MCPRegistry, RegisterToolsStopsAtTheFirstRefusal)
{
	MCPServer server(TestInfo());

	std::vector<ToolDefinition> tools;
	tools.push_back(NamedTool("first"));
	tools.push_back(NamedTool("second"));
	tools.push_back(NamedTool("first"));
	tools.push_back(NamedTool("third"));

	std::string error;
	EXPECT_FALSE(server.RegisterTools(std::move(tools), &error));
	EXPECT_EQ(error, "Tool 'first' is already registered");
	EXPECT_TRUE(server.HasTool("second"));
	EXPECT_FALSE(server.HasTool("third"));

	std::vector<ToolDefinition> more;
	more.push_back(NamedTool("third"));
	more.push_back(NamedTool("fourth"));
	EXPECT_TRUE(server.RegisterTools(std::move(more)));
	EXPECT_EQ(server.GetToolCount(), 4u);
}

// ------------------------------------------------------------------------------------------------
// Work handed to the CPU thread
// ------------------------------------------------------------------------------------------------

namespace
{
	// Stands in for the CPU thread: what the dispatcher queues runs only when
	// the test says so, on the thread that calls RunQueued().
	class FakeCPUThread
	{
	public:
		MCPServer::CPUThreadDispatcher Dispatcher()
		{
			return [this](std::function<void()> function) {
				std::unique_lock lock(m_mutex);
				m_queue.push_back(std::move(function));
			};
		}

		size_t RunQueued()
		{
			std::vector<std::function<void()>> queue;
			{
				std::unique_lock lock(m_mutex);
				queue.swap(m_queue);
			}

			for (std::function<void()>& function : queue)
				function();
			return queue.size();
		}

		// False if nothing was queued within five seconds.
		bool WaitForQueued()
		{
			for (int i = 0; i < 5000; i++)
			{
				{
					std::unique_lock lock(m_mutex);
					if (!m_queue.empty())
						return true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}

			return false;
		}

	private:
		std::mutex m_mutex;
		std::vector<std::function<void()>> m_queue;
	};

	// Waits for work started with std::async that may be stuck behind the CPU
	// thread. If it has not returned within five seconds the queued work is run
	// to let it finish, so a wait that is never released fails the test instead
	// of hanging it.
	bool ReturnsWithin(std::future<void>& work, FakeCPUThread& cpu_thread)
	{
		const bool returned = work.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
		if (!returned)
			cpu_thread.RunQueued();
		work.get();
		return returned;
	}

	// Stop() on a thread of its own, see ReturnsWithin().
	bool StopReturns(MCPServer& server, FakeCPUThread& cpu_thread)
	{
		std::future<void> stopped = std::async(std::launch::async, [&server]() { server.Stop(); });
		return ReturnsWithin(stopped, cpu_thread);
	}
} // namespace

TEST(MCPCPUThread, WithoutADispatcherNothingRuns)
{
	const MCPServer server(TestInfo());

	bool ran = false;
	EXPECT_FALSE(server.RunOnCPUThread([&ran]() { ran = true; }));
	EXPECT_FALSE(ran);
}

TEST(MCPCPUThread, RunsOnTheOtherThreadAndWaitsForIt)
{
	MCPServer server(TestInfo());
	FakeCPUThread cpu_thread;
	server.SetCPUThreadDispatcher(cpu_thread.Dispatcher());

	std::thread::id ran_on;
	std::atomic_bool returned{false};
	bool result = false;
	std::future<void> caller = std::async(std::launch::async, [&]() {
		result = server.RunOnCPUThread([&ran_on]() { ran_on = std::this_thread::get_id(); });
		returned.store(true);
	});

	EXPECT_TRUE(cpu_thread.WaitForQueued());
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	EXPECT_FALSE(returned.load());

	EXPECT_EQ(cpu_thread.RunQueued(), 1u);
	EXPECT_TRUE(ReturnsWithin(caller, cpu_thread));
	EXPECT_TRUE(result);
	EXPECT_EQ(ran_on, std::this_thread::get_id());
}

TEST(MCPCPUThread, StopWithdrawsWhatHasNotStarted)
{
	MCPServer server(TestInfo());
	FakeCPUThread cpu_thread;
	server.SetCPUThreadDispatcher(cpu_thread.Dispatcher());

	int runs = 0;
	bool result = true;
	std::future<void> caller = std::async(std::launch::async, [&]() { result = server.RunOnCPUThread([&runs]() { runs++; }); });
	EXPECT_TRUE(cpu_thread.WaitForQueued());

	// The thread that would run the function is the one that stops the server.
	// Stop() alone has to release the caller, nothing else runs the queue.
	EXPECT_TRUE(StopReturns(server, cpu_thread));
	EXPECT_TRUE(ReturnsWithin(caller, cpu_thread));
	EXPECT_FALSE(result);

	// The function is still queued, and running the queue now must not reach it.
	EXPECT_EQ(cpu_thread.RunQueued(), 1u);
	EXPECT_EQ(runs, 0);

	// A stopped server can be used again.
	caller = std::async(std::launch::async, [&]() { result = server.RunOnCPUThread([&runs]() { runs++; }); });
	EXPECT_TRUE(cpu_thread.WaitForQueued());
	EXPECT_EQ(cpu_thread.RunQueued(), 1u);
	EXPECT_TRUE(ReturnsWithin(caller, cpu_thread));
	EXPECT_TRUE(result);
	EXPECT_EQ(runs, 1);
}

TEST(MCPCPUThread, QueuedWorkMayOutliveTheServer)
{
	FakeCPUThread cpu_thread;
	int runs = 0;
	{
		MCPServer server(TestInfo());
		server.SetCPUThreadDispatcher(cpu_thread.Dispatcher());
		std::future<void> caller = std::async(std::launch::async, [&]() { server.RunOnCPUThread([&runs]() { runs++; }); });
		EXPECT_TRUE(cpu_thread.WaitForQueued());
		EXPECT_TRUE(StopReturns(server, cpu_thread));
		EXPECT_TRUE(ReturnsWithin(caller, cpu_thread));
	}

	EXPECT_EQ(cpu_thread.RunQueued(), 1u);
	EXPECT_EQ(runs, 0);
}

// ------------------------------------------------------------------------------------------------
// Over a real loopback socket
// ------------------------------------------------------------------------------------------------

#ifndef _WIN32

namespace
{
	// Sends one request on a new connection and returns the whole response.
	std::string Exchange(u16 port, const std::string& request)
	{
		const int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			return {};

		// A server that does not answer fails the test instead of hanging it.
		timeval timeout = {};
		timeout.tv_sec = 10;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

		sockaddr_in address = {};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = htons(port);

		std::string response;
		if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
			send(fd, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()))
		{
			char chunk[4096];
			ssize_t received;
			while ((received = recv(fd, chunk, sizeof(chunk), 0)) > 0)
				response.append(chunk, static_cast<size_t>(received));
		}

		close(fd);
		return response;
	}

	std::string RawPost(u16 port, const std::string& extra_headers, const std::string& body)
	{
		return "POST /mcp HTTP/1.1\r\n"
			   "Host: 127.0.0.1:" + std::to_string(port) + "\r\n"
			   "Content-Type: application/json\r\n"
			   "Accept: application/json, text/event-stream\r\n"
			   "Connection: close\r\n" +
			   extra_headers +
			   "Content-Length: " + std::to_string(body.size()) + "\r\n"
			   "\r\n" +
			   body;
	}

	bool StartsWith(const std::string& text, std::string_view prefix)
	{
		return std::string_view(text).substr(0, prefix.size()) == prefix;
	}

	std::string BodyOf(const std::string& response)
	{
		const size_t pos = response.find("\r\n\r\n");
		return (pos == std::string::npos) ? std::string() : response.substr(pos + 4);
	}
} // namespace

TEST(MCPServerSocket, ServesBothRevisionsOnOnePort)
{
	MCPServer server(TestInfo());
	ASSERT_TRUE(server.RegisterTool(EchoTool()));

	Error error;
	ASSERT_TRUE(server.Start(0, &error)) << error.GetDescription();
	ASSERT_TRUE(server.IsRunning());
	const u16 port = server.GetPort();
	ASSERT_NE(port, 0);

	// The table is closed while the server runs.
	std::string refusal;
	EXPECT_FALSE(server.RegisterTool(NamedTool("late"), &refusal));
	EXPECT_EQ(refusal, "Tools cannot be registered while the server is running");

	// 2025-11-25: handshake, notification, a call.
	std::string response = Exchange(port,
		RawPost(port, "", "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\","
						  "\"capabilities\":{},\"clientInfo\":{\"name\":\"test-client\",\"version\":\"1.0\"}}}"));
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 200 OK\r\n")) << response;
	EXPECT_NE(response.find("\r\nContent-Type: application/json\r\n"), std::string::npos) << response;
	EXPECT_NE(BodyOf(response).find("\"protocolVersion\":\"2025-11-25\""), std::string::npos) << response;

	response = Exchange(port,
		RawPost(port, "MCP-Protocol-Version: 2025-11-25\r\n", "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 202 Accepted\r\n")) << response;
	EXPECT_NE(response.find("\r\nContent-Length: 0\r\n"), std::string::npos) << response;
	EXPECT_EQ(BodyOf(response), "");

	response = Exchange(port, RawPost(port, "MCP-Protocol-Version: 2025-11-25\r\n",
								  "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"echo\","
								  "\"arguments\":{\"text\":\"over tcp\"}}}"));
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 200 OK\r\n")) << response;
	EXPECT_EQ(BodyOf(response),
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"echo: over tcp\"}],\"isError\":false}}");

	// The event stream a 2025-11-25 client asks for does not exist.
	response = Exchange(port, "GET /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
								  "\r\nAccept: text/event-stream\r\nConnection: close\r\n\r\n");
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 405 ")) << response;
	EXPECT_NE(response.find("\r\nAllow: POST\r\n"), std::string::npos) << response;

	// 2026-07-28: discovery, and an unknown method.
	const std::string meta = std::string("\"params\":{") + META + "}";
	response = Exchange(port, RawPost(port, "mcp-protocol-version: 2026-07-28\r\nmcp-method: server/discover\r\n",
								  "{\"jsonrpc\":\"2.0\",\"id\":\"probe\",\"method\":\"server/discover\"," + meta + "}"));
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 200 OK\r\n")) << response;
	EXPECT_NE(BodyOf(response).find("\"supportedVersions\":[\"2026-07-28\"]"), std::string::npos) << response;

	response = Exchange(port, RawPost(port, "mcp-protocol-version: 2026-07-28\r\nmcp-method: ping\r\n",
								  "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"," + meta + "}"));
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 404 Not Found\r\n")) << response;
	EXPECT_NE(BodyOf(response).find("\"code\":-32601"), std::string::npos) << response;

	// A foreign Origin does not get as far as the protocol.
	response = Exchange(port, RawPost(port, "Origin: http://example.com\r\n", "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}"));
	EXPECT_TRUE(StartsWith(response, "HTTP/1.1 403 ")) << response;

	server.Stop();
	EXPECT_FALSE(server.IsRunning());
	EXPECT_EQ(server.GetPort(), 0);

	// Stopped, the table opens again.
	EXPECT_TRUE(server.RegisterTool(NamedTool("late")));
}

TEST(MCPServerSocket, StopDoesNotWaitForAToolThatWaitsForTheCPUThread)
{
	MCPServer server(TestInfo());
	FakeCPUThread cpu_thread;
	server.SetCPUThreadDispatcher(cpu_thread.Dispatcher());

	int runs = 0;
	ToolDefinition tool;
	tool.name = "read_machine";
	tool.description = "Reads something on the CPU thread.";
	tool.handler = [&server, &runs](const rapidjson::Value&) {
		if (!server.RunOnCPUThread([&runs]() { runs++; }))
			return ToolResult::Error("not run");
		return ToolResult::Text("run");
	};
	ASSERT_TRUE(server.RegisterTool(std::move(tool)));

	Error error;
	ASSERT_TRUE(server.Start(0, &error)) << error.GetDescription();
	const u16 port = server.GetPort();

	const std::string call = RawPost(port, "", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"read_machine\"}}");

	// Served: the handler waits, the CPU thread runs the function, the answer goes out.
	std::string response;
	std::future<void> client = std::async(std::launch::async, [&]() { response = Exchange(port, call); });
	EXPECT_TRUE(cpu_thread.WaitForQueued());
	EXPECT_EQ(cpu_thread.RunQueued(), 1u);
	EXPECT_TRUE(ReturnsWithin(client, cpu_thread));
	EXPECT_EQ(BodyOf(response),
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"run\"}],\"isError\":false}}");
	EXPECT_EQ(runs, 1);

	// Stopped from the thread the handler waits for: Stop() joins the server
	// thread, so it only returns if the handler is released first.
	client = std::async(std::launch::async, [&]() { response = Exchange(port, call); });
	EXPECT_TRUE(cpu_thread.WaitForQueued());
	EXPECT_TRUE(StopReturns(server, cpu_thread));
	EXPECT_TRUE(ReturnsWithin(client, cpu_thread));
	EXPECT_FALSE(server.IsRunning());

	EXPECT_EQ(cpu_thread.RunQueued(), 1u);
	EXPECT_EQ(runs, 1);
}

#endif // _WIN32
