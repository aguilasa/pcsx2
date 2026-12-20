// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MCP/HTTPServer.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/Threading.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#include "common/RedtapeWindows.h"
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

// ------------------------------------------------------------------------------------------------
// Text helpers
// ------------------------------------------------------------------------------------------------

namespace
{
	char ToLowerASCII(char c)
	{
		return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
	}

	bool EqualsNoCase(std::string_view a, std::string_view b)
	{
		if (a.size() != b.size())
			return false;

		for (size_t i = 0; i < a.size(); i++)
		{
			if (ToLowerASCII(a[i]) != ToLowerASCII(b[i]))
				return false;
		}

		return true;
	}

	bool IsDigit(char c)
	{
		return c >= '0' && c <= '9';
	}

	// "tchar" of RFC 9110 section 5.6.2: what a method or a header name is made of.
	bool IsTokenChar(char c)
	{
		if (IsDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
			return true;

		switch (c)
		{
			case '!':
			case '#':
			case '$':
			case '%':
			case '&':
			case '\'':
			case '*':
			case '+':
			case '-':
			case '.':
			case '^':
			case '_':
			case '`':
			case '|':
			case '~':
				return true;

			default:
				return false;
		}
	}

	bool IsToken(std::string_view text)
	{
		return !text.empty() && std::all_of(text.begin(), text.end(), IsTokenChar);
	}

	std::string_view TrimOptionalWhitespace(std::string_view text)
	{
		while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
			text.remove_prefix(1);
		while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
			text.remove_suffix(1);
		return text;
	}

	// Whether a comma-separated header value has `token` as one of its members.
	bool ListHasToken(std::string_view list, std::string_view token)
	{
		while (!list.empty())
		{
			const size_t comma = list.find(',');
			const std::string_view member = TrimOptionalWhitespace(list.substr(0, comma));
			if (EqualsNoCase(member, token))
				return true;
			if (comma == std::string_view::npos)
				break;
			list.remove_prefix(comma + 1);
		}

		return false;
	}

	MCP::HTTPParseResult ParseError(int status)
	{
		MCP::HTTPParseResult result;
		result.state = MCP::HTTPParseState::Error;
		result.error_status = status;
		return result;
	}
} // namespace

// ------------------------------------------------------------------------------------------------
// Request
// ------------------------------------------------------------------------------------------------

std::optional<std::string_view> MCP::HTTPRequest::GetHeader(std::string_view name) const
{
	for (const HTTPHeader& header : headers)
	{
		if (EqualsNoCase(header.name, name))
			return std::string_view(header.value);
	}

	return std::nullopt;
}

size_t MCP::HTTPRequest::CountHeader(std::string_view name) const
{
	size_t count = 0;
	for (const HTTPHeader& header : headers)
	{
		if (EqualsNoCase(header.name, name))
			count++;
	}

	return count;
}

MCP::HTTPParseResult MCP::ParseHTTPRequest(std::string_view data, const HTTPLimits& limits, HTTPRequest* request)
{
	// A client may send empty lines before the request line (RFC 9112 section 2.2).
	size_t start = 0;
	while (data.substr(start).starts_with("\r\n"))
		start += 2;

	const size_t terminator = data.find("\r\n\r\n", start);
	const bool have_head = (terminator != std::string_view::npos);

	// The header section, up to and including the CRLF of its last line.
	const std::string_view head = have_head ? data.substr(start, terminator + 2 - start) : data.substr(start);
	const size_t head_bytes = have_head ? (terminator + 4) : data.size();
	if (head_bytes > limits.max_header_bytes)
		return ParseError(431);

	// Lines end in CRLF only. A lone CR or LF and any other control character
	// are refused right away, also when the section is still arriving, so
	// that a peer that is not speaking HTTP is not waited for.
	for (size_t i = 0; i < head.size(); i++)
	{
		const char c = head[i];
		if (c == '\r')
		{
			if (i + 1 == head.size())
			{
				if (have_head)
					return ParseError(400);
			}
			else if (head[i + 1] != '\n')
			{
				return ParseError(400);
			}
		}
		else if (c == '\n')
		{
			if (i == 0 || head[i - 1] != '\r')
				return ParseError(400);
		}
		else if (c != '\t' && (static_cast<unsigned char>(c) < 0x20 || c == 0x7F))
		{
			return ParseError(400);
		}
	}

	if (!have_head)
		return HTTPParseResult();

	HTTPRequest parsed;

	// Request line: method SP request-target SP HTTP-version.
	const size_t request_line_end = head.find("\r\n");
	const std::string_view request_line = head.substr(0, request_line_end);
	{
		const size_t first_space = request_line.find(' ');
		const size_t second_space = (first_space == std::string_view::npos) ? first_space : request_line.find(' ', first_space + 1);
		if (second_space == std::string_view::npos || request_line.find(' ', second_space + 1) != std::string_view::npos ||
			request_line.find('\t') != std::string_view::npos)
		{
			return ParseError(400);
		}

		const std::string_view method = request_line.substr(0, first_space);
		const std::string_view target = request_line.substr(first_space + 1, second_space - first_space - 1);
		const std::string_view version = request_line.substr(second_space + 1);
		if (!IsToken(method) || target.empty())
			return ParseError(400);

		if (version.size() != 8 || !version.starts_with("HTTP/") || !IsDigit(version[5]) || version[6] != '.' || !IsDigit(version[7]))
			return ParseError(400);
		if (version[5] != '1')
			return ParseError(505);

		// Origin form ("/path?query"), the asterisk of OPTIONS, or the absolute
		// form a client sends to a proxy, from which only the path is kept.
		std::string_view path_and_query;
		if (target.front() == '/' || target == "*")
		{
			path_and_query = target;
		}
		else if (target.size() > 7 && EqualsNoCase(target.substr(0, 7), "http://"))
		{
			const size_t path_start = target.find_first_of("/?", 7);
			if (path_start == 7)
				return ParseError(400);
			if (path_start != std::string_view::npos)
				path_and_query = target.substr(path_start);
		}
		else
		{
			return ParseError(400);
		}

		const size_t question = path_and_query.find('?');
		parsed.method = method;
		parsed.target = target;
		parsed.path = path_and_query.substr(0, question);
		if (question != std::string_view::npos)
			parsed.query = path_and_query.substr(question + 1);
		if (parsed.path.empty())
			parsed.path = "/";

		// A later 1.x minor version is handled as 1.1.
		parsed.version_minor = (version[7] == '0') ? 0 : 1;
	}

	// Header fields: name ":" optional whitespace, value, optional whitespace.
	std::string_view lines = head.substr(request_line_end + 2);
	while (!lines.empty())
	{
		const size_t line_end = lines.find("\r\n");
		const std::string_view line = lines.substr(0, line_end);
		lines.remove_prefix(line_end + 2);

		// No whitespace is allowed before the colon, and a line that starts
		// with whitespace is the obsolete line folding (RFC 9112 section 5).
		const size_t colon = line.find(':');
		if (colon == std::string_view::npos || !IsToken(line.substr(0, colon)))
			return ParseError(400);

		if (parsed.headers.size() >= limits.max_header_count)
			return ParseError(431);

		HTTPHeader header;
		header.name = line.substr(0, colon);
		header.value = TrimOptionalWhitespace(line.substr(colon + 1));
		parsed.headers.push_back(std::move(header));
	}

	// RFC 9112 section 3.2: a 1.1 request has exactly one Host field.
	const size_t host_count = parsed.CountHeader("Host");
	if (host_count > 1 || (host_count == 0 && parsed.version_minor >= 1))
		return ParseError(400);

	// Chunked request bodies are not implemented. RFC 9112 section 6.1 has
	// 501 for a transfer coding the server does not understand.
	if (parsed.CountHeader("Transfer-Encoding") != 0)
		return ParseError(501);

	size_t content_length = 0;
	const size_t content_length_count = parsed.CountHeader("Content-Length");
	if (content_length_count > 1)
	{
		return ParseError(400);
	}
	else if (content_length_count == 1)
	{
		const std::string_view value = *parsed.GetHeader("Content-Length");
		if (value.empty() || !std::all_of(value.begin(), value.end(), IsDigit))
			return ParseError(400);

		u64 length = 0;
		for (const char c : value)
		{
			length = length * 10 + static_cast<u64>(c - '0');
			if (length > limits.max_body_bytes)
				return ParseError(413);
		}

		content_length = static_cast<size_t>(length);
	}
	else if (parsed.method == "POST" || parsed.method == "PUT" || parsed.method == "PATCH")
	{
		// Without Content-Length the body would be empty (RFC 9112 section 6.3),
		// which is never what these methods mean here. RFC 9110 section
		// 15.5.12 gives 411 to a server that insists on a declared length.
		return ParseError(411);
	}

	bool expects_continue = false;
	if (const std::optional<std::string_view> expect = parsed.GetHeader("Expect"); expect.has_value())
	{
		if (parsed.CountHeader("Expect") != 1 || !EqualsNoCase(*expect, "100-continue"))
			return ParseError(417);
		expects_continue = true;
	}

	bool keep_alive = (parsed.version_minor >= 1);
	for (const HTTPHeader& header : parsed.headers)
	{
		if (!EqualsNoCase(header.name, "Connection"))
			continue;
		if (ListHasToken(header.value, "close"))
			keep_alive = false;
		else if (parsed.version_minor == 0 && ListHasToken(header.value, "keep-alive"))
			keep_alive = true;
	}
	parsed.keep_alive = keep_alive;

	const size_t body_start = terminator + 4;
	const size_t body_available = data.size() - body_start;
	if (body_available < content_length)
	{
		HTTPParseResult result;
		result.expects_continue = (expects_continue && body_available == 0);
		return result;
	}

	parsed.body = data.substr(body_start, content_length);
	*request = std::move(parsed);

	HTTPParseResult result;
	result.state = HTTPParseState::Complete;
	result.consumed = body_start + content_length;
	return result;
}

// ------------------------------------------------------------------------------------------------
// Origin
// ------------------------------------------------------------------------------------------------

bool MCP::IsOriginAllowed(std::string_view origin, u16 port)
{
	static constexpr std::string_view scheme = "http://";
	if (origin.size() <= scheme.size() || !EqualsNoCase(origin.substr(0, scheme.size()), scheme))
		return false;

	origin.remove_prefix(scheme.size());

	// An origin leaves the port out when it is the default of the scheme.
	const size_t colon = origin.find(':');
	const std::string_view host = origin.substr(0, colon);
	u32 origin_port = 80;
	if (colon != std::string_view::npos)
	{
		const std::string_view digits = origin.substr(colon + 1);
		if (digits.empty() || digits.size() > 5 || !std::all_of(digits.begin(), digits.end(), IsDigit))
			return false;

		origin_port = 0;
		for (const char c : digits)
			origin_port = origin_port * 10 + static_cast<u32>(c - '0');
	}

	if (origin_port != port)
		return false;

	return host == "127.0.0.1" || EqualsNoCase(host, "localhost");
}

bool MCP::IsRequestOriginAllowed(const HTTPRequest& request, u16 port)
{
	const size_t count = request.CountHeader("Origin");
	if (count == 0)
		return true;

	return count == 1 && IsOriginAllowed(*request.GetHeader("Origin"), port);
}

// ------------------------------------------------------------------------------------------------
// Response
// ------------------------------------------------------------------------------------------------

void MCP::HTTPResponse::SetHeader(std::string name, std::string value)
{
	for (HTTPHeader& header : headers)
	{
		if (EqualsNoCase(header.name, name))
		{
			header.value = std::move(value);
			return;
		}
	}

	headers.push_back(HTTPHeader{std::move(name), std::move(value)});
}

const char* MCP::GetHTTPStatusReason(int status)
{
	switch (status)
	{
		// clang-format off
		case 100: return "Continue";
		case 200: return "OK";
		case 201: return "Created";
		case 202: return "Accepted";
		case 204: return "No Content";
		case 304: return "Not Modified";
		case 400: return "Bad Request";
		case 401: return "Unauthorized";
		case 403: return "Forbidden";
		case 404: return "Not Found";
		case 405: return "Method Not Allowed";
		case 406: return "Not Acceptable";
		case 408: return "Request Timeout";
		case 409: return "Conflict";
		case 411: return "Length Required";
		case 413: return "Content Too Large";
		case 415: return "Unsupported Media Type";
		case 417: return "Expectation Failed";
		case 429: return "Too Many Requests";
		case 431: return "Request Header Fields Too Large";
		case 500: return "Internal Server Error";
		case 501: return "Not Implemented";
		case 503: return "Service Unavailable";
		case 505: return "HTTP Version Not Supported";
		default: return "Unknown";
		// clang-format on
	}
}

MCP::HTTPResponse MCP::MakeHTTPStatusResponse(int status)
{
	HTTPResponse response;
	response.status = status;
	if (status >= 200 && status != 204 && status != 304)
	{
		response.SetHeader("Content-Type", "text/plain; charset=utf-8");
		response.body = GetHTTPStatusReason(status);
		response.body += '\n';
	}

	return response;
}

std::string MCP::SerializeHTTPResponse(const HTTPResponse& response, bool keep_alive, bool head_only)
{
	const int status = (response.status >= 100 && response.status <= 599) ? response.status : 500;

	// HTTP has no body for these, and no Content-Length for 1xx and 204.
	const bool bodyless = (status < 200 || status == 204 || status == 304);
	const bool has_length = !response.streaming && status >= 200 && status != 204;

	std::string out;
	out.reserve(256 + response.body.size());
	out += "HTTP/1.1 ";
	out += std::to_string(status);
	out += ' ';
	out += GetHTTPStatusReason(status);
	out += "\r\n";

	for (const HTTPHeader& header : response.headers)
	{
		// The framing fields are ours, and a field that could not be written
		// on one line would let a value forge the rest of the response.
		if (EqualsNoCase(header.name, "Content-Length") || EqualsNoCase(header.name, "Connection") ||
			EqualsNoCase(header.name, "Transfer-Encoding"))
		{
			continue;
		}

		if (!IsToken(header.name) || header.value.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos)
			continue;

		out += header.name;
		out += ": ";
		out += header.value;
		out += "\r\n";
	}

	if (has_length)
	{
		out += "Content-Length: ";
		out += std::to_string(bodyless ? 0 : response.body.size());
		out += "\r\n";
	}

	// A streaming response has no length, so it ends when the connection does.
	out += (keep_alive && !response.streaming) ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
	out += "\r\n";

	if (!bodyless && !head_only)
		out += response.body;

	return out;
}

// ------------------------------------------------------------------------------------------------
// Sockets
// ------------------------------------------------------------------------------------------------

namespace
{
#if defined(_WIN32)
	using SocketType = SOCKET;
	using PollEntry = WSAPOLLFD;
	constexpr SocketType InvalidSocket = INVALID_SOCKET;
	constexpr short PollRead = POLLRDNORM;
	constexpr short PollWrite = POLLWRNORM;
	constexpr int SendFlags = 0;

	bool InitializeSockets()
	{
		static bool initialized = false;
		if (initialized)
			return true;

		WSADATA wsa = {};
		if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
			return false;

		initialized = true;
		std::atexit([]() { WSACleanup(); });
		return true;
	}

	int GetSocketError()
	{
		return WSAGetLastError();
	}

	bool IsWouldBlock(int error)
	{
		return error == WSAEWOULDBLOCK;
	}

	bool IsInterrupted(int error)
	{
		return error == WSAEINTR;
	}

	void CloseSocket(SocketType& sock)
	{
		if (sock != InvalidSocket)
		{
			closesocket(sock);
			sock = InvalidSocket;
		}
	}

	bool SetNonBlocking(SocketType sock)
	{
		u_long enabled = 1;
		return ioctlsocket(sock, FIONBIO, &enabled) == 0;
	}

	void ShutdownSend(SocketType sock)
	{
		shutdown(sock, SD_SEND);
	}

	int PollSockets(PollEntry* entries, size_t count, int timeout_ms)
	{
		return WSAPoll(entries, static_cast<ULONG>(count), timeout_ms);
	}
#else
	using SocketType = int;
	using PollEntry = pollfd;
	constexpr SocketType InvalidSocket = -1;
	constexpr short PollRead = POLLIN;
	constexpr short PollWrite = POLLOUT;
#if defined(MSG_NOSIGNAL)
	constexpr int SendFlags = MSG_NOSIGNAL;
#else
	constexpr int SendFlags = 0;
#endif

	bool InitializeSockets()
	{
		return true;
	}

	int GetSocketError()
	{
		return errno;
	}

	bool IsWouldBlock(int error)
	{
		return error == EAGAIN || error == EWOULDBLOCK;
	}

	bool IsInterrupted(int error)
	{
		return error == EINTR;
	}

	void CloseSocket(SocketType& sock)
	{
		if (sock != InvalidSocket)
		{
			close(sock);
			sock = InvalidSocket;
		}
	}

	bool SetNonBlocking(SocketType sock)
	{
		const int flags = fcntl(sock, F_GETFL, 0);
		if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0)
			return false;

		// Not for the processes the emulator starts.
		fcntl(sock, F_SETFD, FD_CLOEXEC);
		return true;
	}

	void ShutdownSend(SocketType sock)
	{
		shutdown(sock, SHUT_WR);
	}

	int PollSockets(PollEntry* entries, size_t count, int timeout_ms)
	{
		return poll(entries, static_cast<nfds_t>(count), timeout_ms);
	}
#endif

	void SetNoSigPipe([[maybe_unused]] SocketType sock)
	{
#if defined(__APPLE__)
		int enabled = 1;
		setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
	}

	sockaddr_in LoopbackAddress(u16 port)
	{
		sockaddr_in address = {};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = htons(port);
		return address;
	}

	using Clock = std::chrono::steady_clock;

	// Connections kept at once. One client uses a handful, the rest is slack.
	constexpr size_t MAX_CONNECTIONS = 16;

	// How long a request or a response may stay half way without any progress.
	constexpr std::chrono::seconds STALL_TIMEOUT{30};

	// Bytes a streaming response may have waiting for a client that is not reading.
	constexpr size_t MAX_STREAM_BACKLOG = 8 * 1024 * 1024;

	struct Connection
	{
		SocketType sock = InvalidSocket;
		u64 id = 0;
		std::string in;
		std::string out;
		size_t out_offset = 0;
		Clock::time_point last_activity;
		bool close_after_write = false;
		bool peer_closed = false;
		bool streaming = false;
		bool sent_continue = false;
		bool dead = false;

		bool HasPendingOutput() const { return out_offset < out.size(); }
		bool IsIdle() const { return !streaming && in.empty() && !HasPendingOutput(); }
	};

	struct StreamCommand
	{
		u64 id;
		std::string data;
		bool close;
	};
} // namespace

struct MCP::HTTPServer::Impl
{
	Handler handler;
	HTTPLimits limits;
	u16 port = 0;

	SocketType listen_sock = InvalidSocket;

	// A UDP socket connected to itself. Sending a byte to it takes the thread
	// out of poll(), on every platform alike.
	SocketType wake_sock = InvalidSocket;

	std::thread thread;
	std::atomic_bool running{false};
	std::atomic_bool stop{false};

	// Server thread only.
	std::vector<std::unique_ptr<Connection>> connections;
	u64 next_connection_id = 1;

	// Shared with the threads that write to streams.
	std::mutex stream_mutex;
	std::vector<u64> open_streams;
	std::vector<StreamCommand> stream_commands;

	bool Open(u16 requested_port, Error* error);
	void CloseSockets();
	void Wake();

	void MainLoop();
	void AcceptClients();
	void ReadInput(Connection& connection);
	bool FlushOutput(Connection& connection);
	bool HandleNextRequest(Connection& connection);
	void Service(Connection& connection);
	void ApplyStreamCommands();
	void RemoveDeadConnections();
	void ForgetStream(u64 id);
};

bool MCP::HTTPServer::Impl::Open(u16 requested_port, Error* error)
{
	if (!InitializeSockets())
	{
		Error::SetStringView(error, "Cannot initialize the socket library.");
		return false;
	}

	listen_sock = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_sock == InvalidSocket)
	{
		Error::SetSocket(error, "socket() failed: ", GetSocketError());
		return false;
	}

#if !defined(_WIN32)
	// Lets the port be taken again right after a restart. Not on Windows,
	// where the same option would let another process share the port.
	{
		int enabled = 1;
		setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
	}
#endif

	// Loopback only: the server is never reachable from another machine.
	sockaddr_in address = LoopbackAddress(requested_port);
	if (bind(listen_sock, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
	{
		Error::SetSocket(error, "bind() failed: ", GetSocketError());
		return false;
	}

	if (listen(listen_sock, static_cast<int>(MAX_CONNECTIONS)) != 0)
	{
		Error::SetSocket(error, "listen() failed: ", GetSocketError());
		return false;
	}

	socklen_t address_size = sizeof(address);
	if (getsockname(listen_sock, reinterpret_cast<sockaddr*>(&address), &address_size) != 0)
	{
		Error::SetSocket(error, "getsockname() failed: ", GetSocketError());
		return false;
	}
	port = ntohs(address.sin_port);

	wake_sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (wake_sock == InvalidSocket)
	{
		Error::SetSocket(error, "socket() failed: ", GetSocketError());
		return false;
	}

	// Connecting it to its own address also makes it drop datagrams that
	// come from anywhere else.
	sockaddr_in wake_address = LoopbackAddress(0);
	socklen_t wake_address_size = sizeof(wake_address);
	if (bind(wake_sock, reinterpret_cast<const sockaddr*>(&wake_address), sizeof(wake_address)) != 0 ||
		getsockname(wake_sock, reinterpret_cast<sockaddr*>(&wake_address), &wake_address_size) != 0 ||
		connect(wake_sock, reinterpret_cast<const sockaddr*>(&wake_address), sizeof(wake_address)) != 0)
	{
		Error::SetSocket(error, "Cannot set up the wake socket: ", GetSocketError());
		return false;
	}

	if (!SetNonBlocking(listen_sock) || !SetNonBlocking(wake_sock))
	{
		Error::SetSocket(error, "Cannot make the sockets non-blocking: ", GetSocketError());
		return false;
	}

	SetNoSigPipe(wake_sock);
	return true;
}

void MCP::HTTPServer::Impl::CloseSockets()
{
	CloseSocket(listen_sock);
	CloseSocket(wake_sock);
	port = 0;
}

void MCP::HTTPServer::Impl::Wake()
{
	if (wake_sock == InvalidSocket)
		return;

	const char byte = 0;
	send(wake_sock, &byte, 1, SendFlags);
}

void MCP::HTTPServer::Impl::MainLoop()
{
	Threading::SetNameOfCurrentThread("MCP HTTP Server");

	std::vector<PollEntry> entries;
	while (!stop.load(std::memory_order_acquire))
	{
		// A stalled connection is noticed by waking up now and then. With
		// none to watch the thread sleeps until a socket has something.
		bool watch_stalls = false;

		entries.clear();
		entries.push_back(PollEntry{listen_sock, PollRead, 0});
		entries.push_back(PollEntry{wake_sock, PollRead, 0});
		for (const std::unique_ptr<Connection>& connection : connections)
		{
			// Input is not read while a response is still going out, so a
			// client that does not read cannot make the buffers grow.
			short events;
			if (connection->streaming)
				events = PollRead | (connection->HasPendingOutput() ? PollWrite : 0);
			else
				events = connection->HasPendingOutput() ? PollWrite : PollRead;

			entries.push_back(PollEntry{connection->sock, events, 0});
			watch_stalls |= (!connection->streaming && !connection->IsIdle());
		}

		const size_t polled_connections = connections.size();
		const int ready = PollSockets(entries.data(), entries.size(), watch_stalls ? 1000 : -1);
		if (ready < 0)
		{
			const int error = GetSocketError();
			if (IsInterrupted(error))
				continue;

			Console.Error("MCP: poll() returned error %d, the HTTP server stops.", error);
			break;
		}

		if (stop.load(std::memory_order_acquire))
			break;

		if (entries[1].revents != 0)
		{
			char discard[64];
			while (recv(wake_sock, discard, sizeof(discard), 0) > 0)
				;
		}

		for (size_t i = 0; i < polled_connections; i++)
		{
			Connection& connection = *connections[i];
			const short revents = entries[i + 2].revents;
			if (revents == 0)
				continue;

			if (revents & (PollRead | POLLHUP | POLLERR | POLLNVAL))
				ReadInput(connection);

			Service(connection);
		}

		ApplyStreamCommands();

		if (entries[0].revents != 0)
			AcceptClients();

		const Clock::time_point now = Clock::now();
		for (const std::unique_ptr<Connection>& connection : connections)
		{
			if (!connection->streaming && !connection->IsIdle() && (now - connection->last_activity) > STALL_TIMEOUT)
				connection->dead = true;
		}

		RemoveDeadConnections();
	}

	for (const std::unique_ptr<Connection>& connection : connections)
		connection->dead = true;
	RemoveDeadConnections();
}

void MCP::HTTPServer::Impl::AcceptClients()
{
	for (;;)
	{
		SocketType sock = accept(listen_sock, nullptr, nullptr);
		if (sock == InvalidSocket)
		{
			if (IsInterrupted(GetSocketError()))
				continue;

			// Nothing more to accept, or a client that gave up while waiting.
			return;
		}

		if (!SetNonBlocking(sock))
		{
			CloseSocket(sock);
			continue;
		}

		SetNoSigPipe(sock);

		// Responses are small and written in one piece, do not hold them back.
		{
			int enabled = 1;
			setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
		}

		if (connections.size() >= MAX_CONNECTIONS)
		{
			// Make room by dropping the connection that has been idle the
			// longest. If every one is busy the new client is turned away.
			Connection* oldest = nullptr;
			for (const std::unique_ptr<Connection>& connection : connections)
			{
				if (!connection->dead && connection->IsIdle() && (!oldest || connection->last_activity < oldest->last_activity))
					oldest = connection.get();
			}

			if (!oldest)
			{
				CloseSocket(sock);
				continue;
			}

			oldest->dead = true;
			RemoveDeadConnections();
		}

		std::unique_ptr<Connection> connection = std::make_unique<Connection>();
		connection->sock = sock;
		connection->id = next_connection_id++;
		connection->last_activity = Clock::now();
		connections.push_back(std::move(connection));
	}
}

void MCP::HTTPServer::Impl::ReadInput(Connection& connection)
{
	char buffer[16384];
	for (;;)
	{
		const auto received = recv(connection.sock, buffer, sizeof(buffer), 0);
		if (received > 0)
		{
			// A streaming response has no use for what the client sends.
			if (!connection.streaming)
				connection.in.append(buffer, static_cast<size_t>(received));
			connection.last_activity = Clock::now();
		}
		else if (received == 0)
		{
			connection.peer_closed = true;
		}
		else
		{
			const int error = GetSocketError();
			if (IsInterrupted(error))
				continue;
			if (!IsWouldBlock(error))
				connection.dead = true;
		}

		return;
	}
}

// Returns true when everything was sent and the connection is still good.
bool MCP::HTTPServer::Impl::FlushOutput(Connection& connection)
{
	while (connection.HasPendingOutput())
	{
		const size_t remaining = connection.out.size() - connection.out_offset;
		const auto sent = send(connection.sock, connection.out.data() + connection.out_offset,
			static_cast<int>(std::min<size_t>(remaining, INT_MAX)), SendFlags);
		if (sent > 0)
		{
			connection.out_offset += static_cast<size_t>(sent);
			connection.last_activity = Clock::now();
			continue;
		}

		const int error = GetSocketError();
		if (sent < 0 && IsInterrupted(error))
			continue;
		if (sent < 0 && IsWouldBlock(error))
			return false;

		connection.dead = true;
		return false;
	}

	connection.out.clear();
	connection.out_offset = 0;
	return true;
}

// Takes one request from the input buffer, if a whole one is there, and
// queues its response. Returns true when something was queued.
bool MCP::HTTPServer::Impl::HandleNextRequest(Connection& connection)
{
	if (connection.in.empty())
		return false;

	HTTPRequest request;
	const HTTPParseResult result = ParseHTTPRequest(connection.in, limits, &request);
	if (result.state == HTTPParseState::Incomplete)
	{
		if (!result.expects_continue || connection.sent_continue)
			return false;

		connection.sent_continue = true;
		connection.out += "HTTP/1.1 100 Continue\r\n\r\n";
		return true;
	}

	if (result.state == HTTPParseState::Error)
	{
		// Where this request ends is unknown, so the connection cannot go on.
		connection.in.clear();
		connection.out += SerializeHTTPResponse(MakeHTTPStatusResponse(result.error_status), false);
		connection.close_after_write = true;
		return true;
	}

	connection.in.erase(0, result.consumed);
	connection.sent_continue = false;
	request.connection_id = connection.id;

	const HTTPResponse response = IsRequestOriginAllowed(request, port) ? handler(request) : MakeHTTPStatusResponse(403);
	const bool keep_alive = request.keep_alive && !response.close && !response.streaming;
	connection.out += SerializeHTTPResponse(response, keep_alive, request.method == "HEAD");

	if (response.streaming)
	{
		connection.streaming = true;
		connection.in.clear();

		std::unique_lock lock(stream_mutex);
		open_streams.push_back(connection.id);
	}
	else if (!keep_alive)
	{
		connection.close_after_write = true;
	}

	return true;
}

// Moves a connection as far as it can go without waiting: sends what is
// queued, then answers the requests already in the input buffer, one by one.
void MCP::HTTPServer::Impl::Service(Connection& connection)
{
	while (!connection.dead)
	{
		if (!FlushOutput(connection))
			return;

		if (connection.close_after_write)
		{
			// Say that the response is complete before the socket goes away.
			ShutdownSend(connection.sock);
			connection.dead = true;
			return;
		}

		if (connection.streaming)
		{
			if (connection.peer_closed)
				connection.dead = true;
			return;
		}

		if (!HandleNextRequest(connection))
		{
			// The client is gone and left nothing that can be answered.
			if (connection.peer_closed)
				connection.dead = true;
			return;
		}
	}
}

void MCP::HTTPServer::Impl::ApplyStreamCommands()
{
	std::vector<StreamCommand> commands;
	{
		std::unique_lock lock(stream_mutex);
		commands.swap(stream_commands);
	}

	for (StreamCommand& command : commands)
	{
		const auto it = std::find_if(connections.begin(), connections.end(),
			[&command](const std::unique_ptr<Connection>& connection) { return connection->id == command.id; });
		if (it == connections.end() || !(*it)->streaming || (*it)->dead || (*it)->close_after_write)
			continue;

		Connection& connection = **it;
		if (command.close)
		{
			connection.close_after_write = true;
		}
		else
		{
			connection.out += command.data;
			if ((connection.out.size() - connection.out_offset) > MAX_STREAM_BACKLOG)
			{
				connection.dead = true;
				continue;
			}
		}

		Service(connection);
	}
}

void MCP::HTTPServer::Impl::ForgetStream(u64 id)
{
	std::unique_lock lock(stream_mutex);
	std::erase(open_streams, id);
}

void MCP::HTTPServer::Impl::RemoveDeadConnections()
{
	for (const std::unique_ptr<Connection>& connection : connections)
	{
		if (!connection->dead)
			continue;

		if (connection->streaming)
			ForgetStream(connection->id);
		CloseSocket(connection->sock);
	}

	std::erase_if(connections, [](const std::unique_ptr<Connection>& connection) { return connection->dead; });
}

// ------------------------------------------------------------------------------------------------
// Server
// ------------------------------------------------------------------------------------------------

MCP::HTTPServer::HTTPServer()
	: m_impl(std::make_unique<Impl>())
{
}

MCP::HTTPServer::~HTTPServer()
{
	Stop();
}

bool MCP::HTTPServer::Start(u16 port, Handler handler, const HTTPLimits& limits, Error* error)
{
	if (m_impl->running.load(std::memory_order_acquire))
	{
		Error::SetStringView(error, "The server is already running.");
		return false;
	}

	if (!handler)
	{
		Error::SetStringView(error, "No request handler was given.");
		return false;
	}

	if (!m_impl->Open(port, error))
	{
		m_impl->CloseSockets();
		return false;
	}

	m_impl->handler = std::move(handler);
	m_impl->limits = limits;
	m_impl->stop.store(false, std::memory_order_release);
	m_impl->running.store(true, std::memory_order_release);
	m_impl->thread = std::thread([impl = m_impl.get()]() { impl->MainLoop(); });
	return true;
}

void MCP::HTTPServer::Stop()
{
	if (!m_impl->running.load(std::memory_order_acquire))
		return;

	m_impl->stop.store(true, std::memory_order_release);
	{
		std::unique_lock lock(m_impl->stream_mutex);
		m_impl->Wake();
	}

	if (m_impl->thread.joinable())
		m_impl->thread.join();

	{
		// From here on WriteStream() finds no stream and no socket to wake.
		std::unique_lock lock(m_impl->stream_mutex);
		m_impl->open_streams.clear();
		m_impl->stream_commands.clear();
		m_impl->CloseSockets();
	}

	m_impl->handler = {};
	m_impl->running.store(false, std::memory_order_release);
}

bool MCP::HTTPServer::IsRunning() const
{
	return m_impl->running.load(std::memory_order_acquire);
}

u16 MCP::HTTPServer::GetPort() const
{
	return IsRunning() ? m_impl->port : 0;
}

std::string MCP::HTTPServer::GetListenAddress() const
{
	if (!IsRunning())
		return std::string();

	sockaddr_in address = {};
	socklen_t address_size = sizeof(address);
	if (getsockname(m_impl->listen_sock, reinterpret_cast<sockaddr*>(&address), &address_size) != 0 ||
		address.sin_family != AF_INET)
	{
		return std::string();
	}

	const u32 host = ntohl(address.sin_addr.s_addr);
	return std::to_string((host >> 24) & 0xFF) + "." + std::to_string((host >> 16) & 0xFF) + "." +
		   std::to_string((host >> 8) & 0xFF) + "." + std::to_string(host & 0xFF);
}

bool MCP::HTTPServer::WriteStream(u64 connection_id, std::string_view data)
{
	std::unique_lock lock(m_impl->stream_mutex);
	if (std::find(m_impl->open_streams.begin(), m_impl->open_streams.end(), connection_id) == m_impl->open_streams.end())
		return false;

	m_impl->stream_commands.push_back(StreamCommand{connection_id, std::string(data), false});
	m_impl->Wake();
	return true;
}

void MCP::HTTPServer::CloseStream(u64 connection_id)
{
	std::unique_lock lock(m_impl->stream_mutex);
	const auto it = std::find(m_impl->open_streams.begin(), m_impl->open_streams.end(), connection_id);
	if (it == m_impl->open_streams.end())
		return;

	// Closed for writers at once; the thread closes the socket after sending.
	m_impl->open_streams.erase(it);
	m_impl->stream_commands.push_back(StreamCommand{connection_id, std::string(), true});
	m_impl->Wake();
}
