// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/HTTPServer.h"

#include "common/Error.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <string>
#include <string_view>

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
	struct Parsed
	{
		HTTPParseResult result;
		HTTPRequest request;
	};

	Parsed Parse(std::string_view data, const HTTPLimits& limits = HTTPLimits())
	{
		Parsed parsed;
		parsed.result = ParseHTTPRequest(data, limits, &parsed.request);
		return parsed;
	}

	// The status a parse error asks for, or 0 if the bytes were not refused.
	int ErrorStatus(std::string_view data, const HTTPLimits& limits = HTTPLimits())
	{
		const Parsed parsed = Parse(data, limits);
		return (parsed.result.state == HTTPParseState::Error) ? parsed.result.error_status : 0;
	}

	const std::string_view POST_REQUEST =
		"POST /mcp HTTP/1.1\r\n"
		"Host: 127.0.0.1:1234\r\n"
		"content-type: application/json\r\n"
		"mcp-protocol-version: 2026-07-28\r\n"
		"Content-Length: 13\r\n"
		"\r\n"
		"{\"jsonrpc\":1}";
} // namespace

// ------------------------------------------------------------------------------------------------
// Parser
// ------------------------------------------------------------------------------------------------

TEST(HTTPParser, ParsesPostWithBody)
{
	const Parsed parsed = Parse(POST_REQUEST);
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_EQ(parsed.result.consumed, POST_REQUEST.size());
	EXPECT_EQ(parsed.request.method, "POST");
	EXPECT_EQ(parsed.request.target, "/mcp");
	EXPECT_EQ(parsed.request.path, "/mcp");
	EXPECT_EQ(parsed.request.query, "");
	EXPECT_EQ(parsed.request.version_minor, 1);
	EXPECT_EQ(parsed.request.headers.size(), 4u);
	EXPECT_EQ(parsed.request.body, "{\"jsonrpc\":1}");
	EXPECT_TRUE(parsed.request.keep_alive);
}

TEST(HTTPParser, HeaderNamesAreCaseInsensitive)
{
	const Parsed parsed = Parse(POST_REQUEST);
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_EQ(parsed.request.GetHeader("MCP-Protocol-Version"), "2026-07-28");
	EXPECT_EQ(parsed.request.GetHeader("Mcp-protocol-version"), "2026-07-28");
	EXPECT_EQ(parsed.request.GetHeader("CONTENT-TYPE"), "application/json");
	EXPECT_EQ(parsed.request.CountHeader("host"), 1u);
	EXPECT_FALSE(parsed.request.GetHeader("Origin").has_value());
	EXPECT_EQ(parsed.request.CountHeader("Origin"), 0u);
}

TEST(HTTPParser, HeaderValuesAreTrimmed)
{
	const Parsed parsed = Parse("GET / HTTP/1.1\r\nHost:example\r\nX-Padded: \t a b \t\r\nX-Empty:\r\n\r\n");
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_EQ(parsed.request.GetHeader("Host"), "example");
	EXPECT_EQ(parsed.request.GetHeader("X-Padded"), "a b");
	EXPECT_EQ(parsed.request.GetHeader("X-Empty"), "");
}

TEST(HTTPParser, EveryPrefixIsIncomplete)
{
	for (size_t length = 0; length < POST_REQUEST.size(); length++)
	{
		const Parsed parsed = Parse(POST_REQUEST.substr(0, length));
		ASSERT_EQ(parsed.result.state, HTTPParseState::Incomplete) << "prefix of " << length << " bytes";
		ASSERT_EQ(parsed.result.consumed, 0u);
	}
}

TEST(HTTPParser, ConsumesOneRequestAtATime)
{
	const std::string first = "GET /a?x=1&y=2 HTTP/1.1\r\nHost: h\r\n\r\n";
	const std::string both = first + std::string(POST_REQUEST);

	const Parsed parsed = Parse(both);
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_EQ(parsed.result.consumed, first.size());
	EXPECT_EQ(parsed.request.method, "GET");
	EXPECT_EQ(parsed.request.target, "/a?x=1&y=2");
	EXPECT_EQ(parsed.request.path, "/a");
	EXPECT_EQ(parsed.request.query, "x=1&y=2");
	EXPECT_EQ(parsed.request.body, "");

	const Parsed second = Parse(std::string_view(both).substr(parsed.result.consumed));
	ASSERT_EQ(second.result.state, HTTPParseState::Complete);
	EXPECT_EQ(second.request.method, "POST");
	EXPECT_EQ(second.result.consumed, POST_REQUEST.size());
}

TEST(HTTPParser, SkipsEmptyLinesBeforeTheRequestLine)
{
	const std::string data = "\r\n\r\nGET / HTTP/1.1\r\nHost: h\r\n\r\n";
	const Parsed parsed = Parse(data);
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_EQ(parsed.result.consumed, data.size());
	EXPECT_EQ(parsed.request.path, "/");
}

TEST(HTTPParser, AbsoluteFormTargetKeepsOnlyThePath)
{
	const Parsed parsed = Parse("GET http://127.0.0.1:1234/mcp?a=b HTTP/1.1\r\nHost: h\r\n\r\n");
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_EQ(parsed.request.path, "/mcp");
	EXPECT_EQ(parsed.request.query, "a=b");

	const Parsed bare = Parse("GET http://127.0.0.1:1234 HTTP/1.1\r\nHost: h\r\n\r\n");
	ASSERT_EQ(bare.result.state, HTTPParseState::Complete);
	EXPECT_EQ(bare.request.path, "/");
}

TEST(HTTPParser, MalformedRequestLineIs400)
{
	EXPECT_EQ(ErrorStatus("GET /\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET  / HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1 \r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET /a b HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET\t/\tHTTP/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("G(T / HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus(" / HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET mcp HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.x\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / http/1.1\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/11\r\nHost: h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("this is not http\r\n\r\n"), 400);
}

TEST(HTTPParser, MalformedHeaderIs400)
{
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\r\nno colon here\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost : h\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\r\n: empty name\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\r\nX-Folded: a\r\n b\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\r\nX-Bad(Name): a\r\n\r\n"), 400);
}

TEST(HTTPParser, BareLineEndingsAndControlCharactersAre400)
{
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\nHost: h\n\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\rX: y\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus(std::string_view("GET / HTTP/1.1\r\nHost: h\r\nX: a\0b\r\n\r\n", 35)), 400);

	// Refused as soon as it is seen, without waiting for the end of the headers.
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\nHost"), 400);
	EXPECT_EQ(ErrorStatus(std::string_view("\x16\x03\x01\x02\x00", 5)), 400);
}

TEST(HTTPParser, HostIsRequiredOnceInHTTP11)
{
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nAccept: */*\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: a\r\nhost: b\r\n\r\n"), 400);

	const Parsed old = Parse("GET / HTTP/1.0\r\n\r\n");
	ASSERT_EQ(old.result.state, HTTPParseState::Complete);
	EXPECT_EQ(old.request.version_minor, 0);
}

TEST(HTTPParser, BodyLargerThanTheLimitIs413)
{
	HTTPLimits limits;
	limits.max_body_bytes = 8;

	EXPECT_EQ(ErrorStatus("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 9\r\n\r\n123456789", limits), 413);

	// The declared length is enough, the body does not have to arrive first.
	EXPECT_EQ(ErrorStatus("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 9\r\n\r\n", limits), 413);
	EXPECT_EQ(ErrorStatus("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 99999999999999999999999999\r\n\r\n", limits), 413);

	const Parsed at_limit = Parse("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 8\r\n\r\n12345678", limits);
	ASSERT_EQ(at_limit.result.state, HTTPParseState::Complete);
	EXPECT_EQ(at_limit.request.body, "12345678");
}

TEST(HTTPParser, MissingContentLengthIs411ForMethodsWithBody)
{
	EXPECT_EQ(ErrorStatus("POST /mcp HTTP/1.1\r\nHost: h\r\n\r\n"), 411);
	EXPECT_EQ(ErrorStatus("PUT /mcp HTTP/1.1\r\nHost: h\r\n\r\n"), 411);
	EXPECT_EQ(ErrorStatus("PATCH /mcp HTTP/1.1\r\nHost: h\r\n\r\n"), 411);

	EXPECT_EQ(Parse("GET /mcp HTTP/1.1\r\nHost: h\r\n\r\n").result.state, HTTPParseState::Complete);
	EXPECT_EQ(Parse("DELETE /mcp HTTP/1.1\r\nHost: h\r\n\r\n").result.state, HTTPParseState::Complete);

	const Parsed empty = Parse("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 0\r\n\r\n");
	ASSERT_EQ(empty.result.state, HTTPParseState::Complete);
	EXPECT_EQ(empty.request.body, "");
}

TEST(HTTPParser, InvalidContentLengthIs400)
{
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: abc\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: -1\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1, 1\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nContent-Length:\r\n\r\n"), 400);
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\ncontent-length: 1\r\n\r\nx"), 400);
}

TEST(HTTPParser, TransferEncodingIs501)
{
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"), 501);
	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\ntransfer-encoding: gzip\r\n\r\nx"), 501);
}

TEST(HTTPParser, HeaderSectionAboveTheLimitIs431)
{
	HTTPLimits limits;
	limits.max_header_bytes = 64;

	const std::string fits = "GET / HTTP/1.1\r\nHost: h\r\nX-Fill: " + std::string(27, 'a') + "\r\n\r\n";
	ASSERT_EQ(fits.size(), 64u);
	EXPECT_EQ(Parse(fits, limits).result.state, HTTPParseState::Complete);

	const std::string too_long = "GET / HTTP/1.1\r\nHost: h\r\nX-Fill: " + std::string(28, 'a') + "\r\n\r\n";
	EXPECT_EQ(ErrorStatus(too_long, limits), 431);

	// Still arriving, already too long.
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\r\nX-Fill: " + std::string(100, 'a'), limits), 431);

	// The body does not count towards the header limit.
	const std::string with_body = "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 100\r\n\r\n" + std::string(100, 'b');
	EXPECT_EQ(Parse(with_body, limits).result.state, HTTPParseState::Complete);
}

TEST(HTTPParser, TooManyHeadersIs431)
{
	HTTPLimits limits;
	limits.max_header_count = 2;

	EXPECT_EQ(Parse("GET / HTTP/1.1\r\nHost: h\r\nA: 1\r\n\r\n", limits).result.state, HTTPParseState::Complete);
	EXPECT_EQ(ErrorStatus("GET / HTTP/1.1\r\nHost: h\r\nA: 1\r\nB: 2\r\n\r\n", limits), 431);
}

TEST(HTTPParser, OtherMajorVersionIs505)
{
	EXPECT_EQ(ErrorStatus("GET / HTTP/2.0\r\nHost: h\r\n\r\n"), 505);
	EXPECT_EQ(ErrorStatus("GET / HTTP/0.9\r\n\r\n"), 505);
}

TEST(HTTPParser, ConnectionHeaderDecidesKeepAlive)
{
	EXPECT_TRUE(Parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n").request.keep_alive);
	EXPECT_TRUE(Parse("GET / HTTP/1.1\r\nHost: h\r\nConnection: keep-alive\r\n\r\n").request.keep_alive);
	EXPECT_FALSE(Parse("GET / HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n").request.keep_alive);
	EXPECT_FALSE(Parse("GET / HTTP/1.1\r\nHost: h\r\nconnection: Upgrade, CLOSE\r\n\r\n").request.keep_alive);
	EXPECT_FALSE(Parse("GET / HTTP/1.0\r\n\r\n").request.keep_alive);
	EXPECT_TRUE(Parse("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n").request.keep_alive);
}

TEST(HTTPParser, ExpectContinueIsReportedUntilTheBodyStarts)
{
	const std::string head = "POST / HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n";

	const Parsed waiting = Parse(head);
	EXPECT_EQ(waiting.result.state, HTTPParseState::Incomplete);
	EXPECT_TRUE(waiting.result.expects_continue);

	const Parsed started = Parse(head + "a");
	EXPECT_EQ(started.result.state, HTTPParseState::Incomplete);
	EXPECT_FALSE(started.result.expects_continue);

	EXPECT_EQ(Parse(head + "ab").result.state, HTTPParseState::Complete);

	// Not asked for.
	EXPECT_FALSE(Parse("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 2\r\n\r\n").result.expects_continue);

	EXPECT_EQ(ErrorStatus("POST / HTTP/1.1\r\nHost: h\r\nExpect: something\r\nContent-Length: 0\r\n\r\n"), 417);
}

// ------------------------------------------------------------------------------------------------
// Origin
// ------------------------------------------------------------------------------------------------

TEST(HTTPOrigin, AcceptsOnlyTheLoopbackOriginsOfThePort)
{
	EXPECT_TRUE(IsOriginAllowed("http://127.0.0.1:28012", 28012));
	EXPECT_TRUE(IsOriginAllowed("http://localhost:28012", 28012));
	EXPECT_TRUE(IsOriginAllowed("HTTP://LocalHost:28012", 28012));
	EXPECT_TRUE(IsOriginAllowed("http://localhost", 80));

	EXPECT_FALSE(IsOriginAllowed("http://127.0.0.1:28013", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://localhost", 28012));
	EXPECT_FALSE(IsOriginAllowed("https://127.0.0.1:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://evil.example:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://127.0.0.1.evil.example:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://localhost.evil.example:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://127.0.0.2:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://[::1]:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://127.0.0.1:28012/", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://127.0.0.1:", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://127.0.0.1:028012x", 28012));
	EXPECT_FALSE(IsOriginAllowed("http://user@127.0.0.1:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("127.0.0.1:28012", 28012));
	EXPECT_FALSE(IsOriginAllowed("null", 28012));
	EXPECT_FALSE(IsOriginAllowed("", 28012));
}

TEST(HTTPOrigin, RequestWithoutOriginPasses)
{
	const Parsed parsed = Parse(POST_REQUEST);
	ASSERT_EQ(parsed.result.state, HTTPParseState::Complete);
	EXPECT_TRUE(IsRequestOriginAllowed(parsed.request, 1234));
}

TEST(HTTPOrigin, RequestOriginIsChecked)
{
	const Parsed own = Parse("GET / HTTP/1.1\r\nHost: h\r\norigin: http://localhost:1234\r\n\r\n");
	ASSERT_EQ(own.result.state, HTTPParseState::Complete);
	EXPECT_TRUE(IsRequestOriginAllowed(own.request, 1234));
	EXPECT_FALSE(IsRequestOriginAllowed(own.request, 1235));

	const Parsed foreign = Parse("GET / HTTP/1.1\r\nHost: h\r\nOrigin: https://evil.example\r\n\r\n");
	ASSERT_EQ(foreign.result.state, HTTPParseState::Complete);
	EXPECT_FALSE(IsRequestOriginAllowed(foreign.request, 1234));

	const Parsed empty = Parse("GET / HTTP/1.1\r\nHost: h\r\nOrigin:\r\n\r\n");
	ASSERT_EQ(empty.result.state, HTTPParseState::Complete);
	EXPECT_FALSE(IsRequestOriginAllowed(empty.request, 1234));

	// A good one does not make up for a second one.
	const Parsed twice = Parse("GET / HTTP/1.1\r\nHost: h\r\nOrigin: http://localhost:1234\r\nOrigin: https://evil.example\r\n\r\n");
	ASSERT_EQ(twice.result.state, HTTPParseState::Complete);
	EXPECT_FALSE(IsRequestOriginAllowed(twice.request, 1234));
}

// ------------------------------------------------------------------------------------------------
// Response
// ------------------------------------------------------------------------------------------------

TEST(HTTPResponse, SerializesStatusHeadersAndBody)
{
	HTTPResponse response;
	response.SetHeader("Content-Type", "application/json");
	response.body = "{\"ok\":true}";

	EXPECT_EQ(SerializeHTTPResponse(response, true),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: application/json\r\n"
		"Content-Length: 11\r\n"
		"Connection: keep-alive\r\n"
		"\r\n"
		"{\"ok\":true}");
}

TEST(HTTPResponse, EmptyBodyStillHasContentLength)
{
	HTTPResponse accepted;
	accepted.status = 202;
	EXPECT_EQ(SerializeHTTPResponse(accepted, true), "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n");

	HTTPResponse not_allowed;
	not_allowed.status = 405;
	not_allowed.SetHeader("Allow", "POST");
	EXPECT_EQ(SerializeHTTPResponse(not_allowed, false),
		"HTTP/1.1 405 Method Not Allowed\r\nAllow: POST\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
}

TEST(HTTPResponse, NoContentHasNoLengthAndNoBody)
{
	HTTPResponse response;
	response.status = 204;
	response.body = "dropped";
	EXPECT_EQ(SerializeHTTPResponse(response, true), "HTTP/1.1 204 No Content\r\nConnection: keep-alive\r\n\r\n");
}

TEST(HTTPResponse, HeadOnlyKeepsTheLengthAndDropsTheBody)
{
	HTTPResponse response;
	response.body = "12345";
	EXPECT_EQ(SerializeHTTPResponse(response, true, true), "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\n");
}

TEST(HTTPResponse, FramingHeadersComeFromTheSerializer)
{
	HTTPResponse response;
	response.headers.push_back({"content-length", "999"});
	response.headers.push_back({"Connection", "keep-alive"});
	response.headers.push_back({"Transfer-Encoding", "chunked"});
	response.headers.push_back({"X-Split", "a\r\nInjected: 1"});
	response.headers.push_back({"Bad Name", "a"});
	response.headers.push_back({"X-Kept", "yes"});
	response.body = "abc";

	EXPECT_EQ(SerializeHTTPResponse(response, false), "HTTP/1.1 200 OK\r\nX-Kept: yes\r\nContent-Length: 3\r\nConnection: close\r\n\r\nabc");
}

TEST(HTTPResponse, SetHeaderReplacesWithoutRegardToCase)
{
	HTTPResponse response;
	response.SetHeader("Content-Type", "text/plain");
	response.SetHeader("content-type", "application/json");
	ASSERT_EQ(response.headers.size(), 1u);
	EXPECT_EQ(response.headers[0].value, "application/json");
}

TEST(HTTPResponse, StreamingHasNoLengthAndClosesTheConnection)
{
	HTTPResponse response;
	response.streaming = true;
	response.SetHeader("Content-Type", "text/event-stream");
	response.body = ": open\n\n";

	EXPECT_EQ(SerializeHTTPResponse(response, true), "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n: open\n\n");
}

TEST(HTTPResponse, StatusResponseCarriesTheReason)
{
	const HTTPResponse forbidden = MakeHTTPStatusResponse(403);
	EXPECT_EQ(forbidden.status, 403);
	EXPECT_EQ(forbidden.body, "Forbidden\n");

	EXPECT_EQ(MakeHTTPStatusResponse(204).body, "");
	EXPECT_STREQ(GetHTTPStatusReason(413), "Content Too Large");
	EXPECT_STREQ(GetHTTPStatusReason(799), "Unknown");

	HTTPResponse out_of_range;
	out_of_range.status = 42;
	EXPECT_TRUE(SerializeHTTPResponse(out_of_range, true).starts_with("HTTP/1.1 500 Internal Server Error\r\n"));
}

// ------------------------------------------------------------------------------------------------
// Server, listening address
// ------------------------------------------------------------------------------------------------

TEST(HTTPServer, ListensOnLoopbackOnly)
{
	HTTPServer server;
	EXPECT_EQ(server.GetListenAddress(), "");

	Error error;
	ASSERT_TRUE(server.Start(0, [](const HTTPRequest&) { return MakeHTTPStatusResponse(204); }, HTTPLimits(), &error))
		<< error.GetDescription();
	EXPECT_EQ(server.GetListenAddress(), "127.0.0.1");

	server.Stop();
	EXPECT_EQ(server.GetListenAddress(), "");
}

// ------------------------------------------------------------------------------------------------
// Server, over a real loopback socket
// ------------------------------------------------------------------------------------------------

#ifndef _WIN32

namespace
{
	class Client
	{
	public:
		explicit Client(u16 port)
		{
			m_fd = socket(AF_INET, SOCK_STREAM, 0);

			// A server that does not answer fails the test instead of hanging it.
			timeval timeout = {};
			timeout.tv_sec = 10;
			setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

			sockaddr_in address = {};
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			address.sin_port = htons(port);
			m_connected = (connect(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
		}

		~Client()
		{
			if (m_fd >= 0)
				close(m_fd);
		}

		bool IsConnected() const { return m_connected; }

		bool Send(std::string_view data)
		{
			while (!data.empty())
			{
				const ssize_t sent = send(m_fd, data.data(), data.size(), MSG_NOSIGNAL);
				if (sent <= 0)
					return false;
				data.remove_prefix(static_cast<size_t>(sent));
			}

			return true;
		}

		// Reads one response: the headers, then as many bytes as Content-Length says.
		// Returns an empty string if the connection ends or stalls first.
		std::string ReadResponse()
		{
			size_t head_end;
			while ((head_end = m_buffer.find("\r\n\r\n")) == std::string::npos)
			{
				if (!ReadMore())
					return {};
			}

			size_t length = 0;
			const std::string_view head = std::string_view(m_buffer).substr(0, head_end + 2);
			if (const size_t pos = head.find("\r\nContent-Length: "); pos != std::string_view::npos)
				length = static_cast<size_t>(std::strtoul(head.data() + pos + 18, nullptr, 10));

			const size_t total = head_end + 4 + length;
			while (m_buffer.size() < total)
			{
				if (!ReadMore())
					return {};
			}

			std::string response = m_buffer.substr(0, total);
			m_buffer.erase(0, total);
			return response;
		}

		// Everything the server sends until it closes the connection.
		std::string ReadUntilClosed()
		{
			while (ReadMore())
				;
			return std::move(m_buffer);
		}

	private:
		bool ReadMore()
		{
			char chunk[4096];
			const ssize_t received = recv(m_fd, chunk, sizeof(chunk), 0);
			if (received <= 0)
				return false;

			m_buffer.append(chunk, static_cast<size_t>(received));
			return true;
		}

		int m_fd = -1;
		bool m_connected = false;
		std::string m_buffer;
	};

	// Answers with the method, the path and the body, so a test can see what arrived.
	HTTPResponse Echo(const HTTPRequest& request)
	{
		HTTPResponse response;
		response.SetHeader("Content-Type", "text/plain");
		response.body = request.method + " " + request.path + " [" + request.body + "]";
		return response;
	}

	std::string Port(const HTTPServer& server)
	{
		return std::to_string(server.GetPort());
	}
} // namespace

TEST(HTTPServer, StartsOnAFreePortAndStops)
{
	HTTPServer server;
	EXPECT_FALSE(server.IsRunning());
	EXPECT_EQ(server.GetPort(), 0);

	Error error;
	ASSERT_TRUE(server.Start(0, Echo, HTTPLimits(), &error)) << error.GetDescription();
	EXPECT_TRUE(server.IsRunning());
	EXPECT_NE(server.GetPort(), 0);

	EXPECT_FALSE(server.Start(0, Echo));

	server.Stop();
	EXPECT_FALSE(server.IsRunning());
	EXPECT_EQ(server.GetPort(), 0);

	// And it can be started again.
	ASSERT_TRUE(server.Start(0, Echo));
	server.Stop();
}

TEST(HTTPServer, PortInUseFailsToStart)
{
	HTTPServer first;
	ASSERT_TRUE(first.Start(0, Echo));

	HTTPServer second;
	Error error;
	EXPECT_FALSE(second.Start(first.GetPort(), Echo, HTTPLimits(), &error));
	EXPECT_TRUE(error.IsValid());
	EXPECT_FALSE(second.IsRunning());
}

TEST(HTTPServer, AnswersSeveralRequestsOnOneConnection)
{
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, Echo));

	Client client(server.GetPort());
	ASSERT_TRUE(client.IsConnected());

	ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\nContent-Length: 5\r\n\r\nfirst"));
	EXPECT_EQ(client.ReadResponse(),
		"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 17\r\nConnection: keep-alive\r\n\r\nPOST /mcp [first]");

	// The second request arrives in pieces.
	for (const std::string_view piece : {"POST /mc", "p HTTP/1.1\r\nHost: 127.0.0.1\r", "\nContent-Length: 6\r\n\r\nsec", "ond"})
	{
		ASSERT_TRUE(client.Send(piece));
		usleep(20000);
	}
	EXPECT_EQ(client.ReadResponse(),
		"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 18\r\nConnection: keep-alive\r\n\r\nPOST /mcp [second]");

	// Two requests in one write, the last one asking to close.
	ASSERT_TRUE(client.Send("GET /a HTTP/1.1\r\nHost: h\r\n\r\nGET /b HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"));
	EXPECT_EQ(client.ReadUntilClosed(),
		"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 9\r\nConnection: keep-alive\r\n\r\nGET /a []"
		"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 9\r\nConnection: close\r\n\r\nGET /b []");
}

TEST(HTTPServer, ServesAnotherConnectionWhileOneIsIdle)
{
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, Echo));

	Client idle(server.GetPort());
	ASSERT_TRUE(idle.IsConnected());
	ASSERT_TRUE(idle.Send("GET /idle HTTP/1.1\r\nHost: h\r\n\r\n"));
	EXPECT_NE(idle.ReadResponse().find("GET /idle []"), std::string::npos);

	Client half(server.GetPort());
	ASSERT_TRUE(half.IsConnected());
	ASSERT_TRUE(half.Send("GET /half HTTP/1.1\r\nHo"));

	Client other(server.GetPort());
	ASSERT_TRUE(other.IsConnected());
	ASSERT_TRUE(other.Send("GET /other HTTP/1.1\r\nHost: h\r\n\r\n"));
	EXPECT_NE(other.ReadResponse().find("GET /other []"), std::string::npos);
}

TEST(HTTPServer, InvalidOriginGets403WithoutReachingTheHandler)
{
	std::atomic_int calls{0};
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, [&calls](const HTTPRequest& request) {
		calls++;
		return Echo(request);
	}));

	Client client(server.GetPort());
	ASSERT_TRUE(client.IsConnected());

	ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: h\r\nOrigin: https://evil.example\r\nContent-Length: 2\r\n\r\n{}"));
	EXPECT_EQ(client.ReadResponse(),
		"HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 10\r\nConnection: keep-alive\r\n\r\nForbidden\n");
	EXPECT_EQ(calls.load(), 0);

	// Same connection, this server's own origin.
	ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: h\r\nOrigin: http://localhost:" + Port(server) + "\r\nContent-Length: 2\r\n\r\n{}"));
	EXPECT_NE(client.ReadResponse().find("POST /mcp [{}]"), std::string::npos);
	EXPECT_EQ(calls.load(), 1);

	// The same port on another host name is still foreign.
	ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: h\r\nOrigin: http://evil.example:" + Port(server) + "\r\nContent-Length: 2\r\n\r\n{}"));
	EXPECT_TRUE(client.ReadResponse().starts_with("HTTP/1.1 403 Forbidden\r\n"));
	EXPECT_EQ(calls.load(), 1);
}

TEST(HTTPServer, ParseErrorsAreAnsweredAndCloseTheConnection)
{
	std::atomic_int calls{0};
	HTTPLimits limits;
	limits.max_body_bytes = 16;

	HTTPServer server;
	ASSERT_TRUE(server.Start(0, [&calls](const HTTPRequest& request) {
		calls++;
		return Echo(request);
	}, limits));

	{
		Client client(server.GetPort());
		ASSERT_TRUE(client.IsConnected());
		ASSERT_TRUE(client.Send("nonsense\r\n\r\n"));
		EXPECT_EQ(client.ReadUntilClosed(),
			"HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 12\r\nConnection: close\r\n\r\nBad Request\n");
	}
	{
		Client client(server.GetPort());
		ASSERT_TRUE(client.IsConnected());
		ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 17\r\n\r\n"));
		EXPECT_TRUE(client.ReadUntilClosed().starts_with("HTTP/1.1 413 Content Too Large\r\n"));
	}
	{
		Client client(server.GetPort());
		ASSERT_TRUE(client.IsConnected());
		ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: h\r\n\r\n"));
		EXPECT_TRUE(client.ReadUntilClosed().starts_with("HTTP/1.1 411 Length Required\r\n"));
	}

	EXPECT_EQ(calls.load(), 0);
}

TEST(HTTPServer, SendsContinueWhenTheClientWaitsForIt)
{
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, Echo));

	Client client(server.GetPort());
	ASSERT_TRUE(client.IsConnected());
	ASSERT_TRUE(client.Send("POST /mcp HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n"));
	EXPECT_EQ(client.ReadResponse(), "HTTP/1.1 100 Continue\r\n\r\n");
	ASSERT_TRUE(client.Send("body"));
	EXPECT_NE(client.ReadResponse().find("POST /mcp [body]"), std::string::npos);
}

TEST(HTTPServer, StopClosesOpenConnections)
{
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, Echo));

	Client idle(server.GetPort());
	Client half(server.GetPort());
	ASSERT_TRUE(idle.IsConnected());
	ASSERT_TRUE(half.IsConnected());
	ASSERT_TRUE(half.Send("POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 100\r\n\r\npartial"));

	// Let the server take both in before it is told to stop.
	ASSERT_TRUE(idle.Send("GET / HTTP/1.1\r\nHost: h\r\n\r\n"));
	ASSERT_FALSE(idle.ReadResponse().empty());

	server.Stop();
	EXPECT_FALSE(server.IsRunning());
	EXPECT_EQ(idle.ReadUntilClosed(), "");
	EXPECT_EQ(half.ReadUntilClosed(), "");
}

TEST(HTTPServer, StreamingResponseStaysOpenForWrites)
{
	std::atomic<u64> stream_id{0};
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, [&stream_id](const HTTPRequest& request) {
		HTTPResponse response;
		response.streaming = true;
		response.SetHeader("Content-Type", "text/event-stream");
		response.body = ": open\n\n";
		stream_id = request.connection_id;
		return response;
	}));

	EXPECT_FALSE(server.WriteStream(12345, "nobody"));

	Client client(server.GetPort());
	ASSERT_TRUE(client.IsConnected());
	ASSERT_TRUE(client.Send("GET /mcp HTTP/1.1\r\nHost: h\r\nAccept: text/event-stream\r\n\r\n"));

	// The stream can be written to once the handler has returned.
	const u64 id = [&]() {
		for (int i = 0; i < 500; i++)
		{
			if (stream_id.load() != 0 && server.WriteStream(stream_id.load(), "data: one\n\n"))
				return stream_id.load();
			usleep(10000);
		}
		return u64(0);
	}();
	ASSERT_NE(id, 0u);

	EXPECT_TRUE(server.WriteStream(id, "data: two\n\n"));
	server.CloseStream(id);
	EXPECT_FALSE(server.WriteStream(id, "data: late\n\n"));

	EXPECT_EQ(client.ReadUntilClosed(),
		"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n: open\n\ndata: one\n\ndata: two\n\n");
}

TEST(HTTPServer, StreamIsForgottenWhenTheClientLeaves)
{
	std::atomic<u64> stream_id{0};
	HTTPServer server;
	ASSERT_TRUE(server.Start(0, [&stream_id](const HTTPRequest& request) {
		HTTPResponse response;
		response.streaming = true;
		stream_id = request.connection_id;
		return response;
	}));

	{
		Client client(server.GetPort());
		ASSERT_TRUE(client.IsConnected());
		ASSERT_TRUE(client.Send("GET /mcp HTTP/1.1\r\nHost: h\r\n\r\n"));
		ASSERT_TRUE(client.ReadResponse().starts_with("HTTP/1.1 200 OK\r\n"));
	}

	bool gone = false;
	for (int i = 0; i < 500 && !gone; i++)
	{
		gone = !server.WriteStream(stream_id.load(), "data: x\n\n");
		usleep(10000);
	}
	EXPECT_TRUE(gone);
}

#endif // _WIN32
