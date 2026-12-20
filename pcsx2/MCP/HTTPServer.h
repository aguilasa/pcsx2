// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Defs.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Error;

// A minimal HTTP/1.1 server for the built-in MCP endpoint.
//
// The request parser, the Origin check and the response serializer are pure
// functions, so they can be tested without a socket. HTTPServer puts them
// behind a loopback-only listener that runs on its own thread.
//
// This layer only speaks HTTP: it knows nothing about what the bodies mean.
namespace MCP
{
	struct HTTPHeader
	{
		std::string name;
		std::string value;
	};

	struct HTTPLimits
	{
		// Request line plus header fields, including the blank line that ends them.
		size_t max_header_bytes = 16 * 1024;
		size_t max_header_count = 100;
		size_t max_body_bytes = 4 * 1024 * 1024;
	};

	struct HTTPRequest
	{
		std::string method; // Case-sensitive, as sent ("GET", "POST", ...).
		std::string target; // Request target exactly as sent.
		std::string path; // Target without the query ("/mcp").
		std::string query; // Text after '?', empty if there is none.
		int version_minor = 1; // 0 for HTTP/1.0, 1 for HTTP/1.1.
		std::vector<HTTPHeader> headers; // In the order received, values trimmed.
		std::string body;

		// Whether the client allows another request on the same connection.
		bool keep_alive = true;

		// Identifies the connection the request arrived on. Filled by HTTPServer,
		// zero when the request comes straight from the parser.
		u64 connection_id = 0;

		// Header names are compared without regard to case. GetHeader() returns
		// the first field with that name.
		std::optional<std::string_view> GetHeader(std::string_view name) const;
		size_t CountHeader(std::string_view name) const;
	};

	struct HTTPResponse
	{
		int status = 200;

		// Content-Length, Connection and Transfer-Encoding are written by the
		// serializer and are dropped if they appear here.
		std::vector<HTTPHeader> headers;
		std::string body;

		// Close the connection after this response even if the client asked to
		// keep it.
		bool close = false;

		// Leave the response open after the headers (for text/event-stream).
		// No Content-Length is sent, `body` goes out as the first bytes, and the
		// rest is written with HTTPServer::WriteStream() using the request's
		// connection_id until HTTPServer::CloseStream() or the client ends it.
		bool streaming = false;

		void SetHeader(std::string name, std::string value);
	};

	enum class HTTPParseState
	{
		Incomplete, // More bytes are needed.
		Complete, // A request was parsed, `consumed` bytes belong to it.
		Error, // The bytes are not an acceptable request, answer `error_status`.
	};

	struct HTTPParseResult
	{
		HTTPParseState state = HTTPParseState::Incomplete;
		size_t consumed = 0;
		int error_status = 0;

		// Incomplete only: the header section is in and valid, no body byte has
		// arrived and the client is waiting for "100 Continue" before sending it.
		bool expects_continue = false;
	};

	// Parses one request from the start of `data`. The function keeps no state:
	// call it again with the whole buffer when more bytes arrive. `request` is
	// written only when the result is Complete.
	//
	// Status codes on error:
	//   400 malformed request line or header field, bare CR or LF, control
	//       characters, missing or repeated Host, bad or repeated Content-Length
	//   411 POST, PUT or PATCH without Content-Length
	//   413 Content-Length above limits.max_body_bytes
	//   417 Expect other than 100-continue
	//   431 header section above limits.max_header_bytes or max_header_count
	//   501 any Transfer-Encoding (chunked bodies are not implemented)
	//   505 HTTP version other than 1.x
	HTTPParseResult ParseHTTPRequest(std::string_view data, const HTTPLimits& limits, HTTPRequest* request);

	// True if `origin` is "http://127.0.0.1:<port>" or "http://localhost:<port>".
	bool IsOriginAllowed(std::string_view origin, u16 port);

	// A request without an Origin header passes. With one, it has to be the
	// only one and satisfy IsOriginAllowed(). The caller answers 403 otherwise.
	bool IsRequestOriginAllowed(const HTTPRequest& request, u16 port);

	// Reason phrase for a status code ("Not Found"), "Unknown" if not listed.
	const char* GetHTTPStatusReason(int status);

	// A text/plain response whose body is the reason phrase. 204 and 304 get no body.
	HTTPResponse MakeHTTPStatusResponse(int status);

	// Builds the bytes of a response. Content-Length is always written, also
	// for an empty body, except where HTTP forbids it (1xx, 204) and for a
	// streaming response. `head_only` leaves the body bytes out, for HEAD.
	std::string SerializeHTTPResponse(const HTTPResponse& response, bool keep_alive, bool head_only = false);

	class HTTPServer
	{
	public:
		// Called on the server thread, one request at a time. While it runs no
		// other connection is served, and Stop() waits for it to return.
		using Handler = std::function<HTTPResponse(const HTTPRequest&)>;

		HTTPServer();
		~HTTPServer();

		HTTPServer(const HTTPServer&) = delete;
		HTTPServer& operator=(const HTTPServer&) = delete;

		// Listens on 127.0.0.1:`port` and starts the server thread. Port 0 asks
		// the system for a free port, see GetPort(). Requests with an Origin
		// that is not this server's are answered 403 without reaching `handler`.
		bool Start(u16 port, Handler handler, const HTTPLimits& limits = HTTPLimits(), Error* error = nullptr);

		// Closes every connection and joins the thread. Must not be called from
		// the handler.
		void Stop();

		bool IsRunning() const;

		// The port being listened on, zero when not running.
		u16 GetPort() const;

		// The IPv4 address the listening socket is bound to, as getsockname()
		// reports it ("127.0.0.1"). Empty when not running.
		std::string GetListenAddress() const;

		// Queues bytes for a streaming response. Safe from any thread. A stream
		// exists from the moment the handler that opened it returns. False means
		// the stream is gone: the client left, it was closed, or the server stopped.
		bool WriteStream(u64 connection_id, std::string_view data);

		// Ends a streaming response once what was queued has been sent.
		void CloseStream(u64 connection_id);

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
} // namespace MCP
