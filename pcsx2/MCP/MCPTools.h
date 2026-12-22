// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "MCP/MCPServer.h"

// The tools of the built-in MCP server, one source file per group
// (MCPTools_<Group>.cpp), each with one registration function declared here.
//
// Naming: lower snake_case, verb first, then what it acts on: get_status,
// read_memory, set_breakpoint, list_save_states. The verbs are kept to a small
// set (get, list, read, write, set, add, remove, load, save, and the plain
// action for commands such as pause or reset). A name says what the tool does,
// not which group or source file it lives in, and a variant (which CPU, which
// slot, which pad) is an argument instead of a second tool.
//
// Handlers run on the HTTP server thread. Whatever reads or changes the
// emulated machine goes through MCPServer::RunOnCPUThread(), and a handler
// answers CPUThreadUnavailable() when that returns false.
namespace MCP
{
	// The result of a tool whose work could not be handed to the CPU thread.
	inline ToolResult CPUThreadUnavailable()
	{
		return ToolResult::Error("The emulator could not run the request: the MCP server is stopping.");
	}

	// Emulator status and control of the virtual machine's execution.
	void RegisterSystemTools(MCPServer& server);

	// Registers, disassembly, stepping, call stack, breakpoints and watchpoints
	// of the EE and IOP CPUs.
	void RegisterCpuTools(MCPServer& server);

	// Breakpoint bookkeeping that VMManager calls on the CPU thread, whether or
	// not the server runs (MCPTools_Cpu.cpp).
	//
	// Before a pause: true when it comes from a change watchpoint and the store
	// about to run leaves the watched bytes as they are. The store is then let
	// run and the machine must not pause.
	bool IsUnchangingWatchedStore();

	// Right after the machine pauses: records why (a breakpoint, a watchpoint,
	// a step or a request) and makes the breakpoint each CPU stopped at let it
	// run on resume. Right after it resumes: forgets the reason.
	void OnMachinePaused();
	void OnMachineResumed();

	// On the CPU thread: sets `out` to an object telling why the machine last
	// paused, for wait_for_pause.
	void WritePauseReason(rapidjson::Value& out, rapidjson::Document::AllocatorType& allocator);

	// Memory of the EE and IOP.
	void RegisterMemoryTools(MCPServer& server);

	// Save states: saving, loading, listing and removing them by slot or by
	// file, undoing the last load, and the screenshot a state carries.
	void RegisterStateTools(MCPServer& server);

	// Screenshots of the running game, video capture and controller input.
	void RegisterInputTools(MCPServer& server);

	// The game list, booting a game, and the running game and its disc.
	void RegisterGameTools(MCPServer& server);

	// Reading and changing the emulator's main settings (PCSX2.ini).
	void RegisterConfigTools(MCPServer& server);

	// Every group. Called once on a server that is not running yet.
	inline void RegisterAllTools(MCPServer& server)
	{
		RegisterSystemTools(server);
		RegisterCpuTools(server);
		RegisterMemoryTools(server);
		RegisterStateTools(server);
		RegisterInputTools(server);
		RegisterGameTools(server);
		RegisterConfigTools(server);
	}
} // namespace MCP
