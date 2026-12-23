# PCSX2

![Windows Build Status](https://img.shields.io/github/actions/workflow/status/PCSX2/pcsx2/windows_build_matrix.yml?label=%F0%9F%96%A5%EF%B8%8F%20Windows%20Builds)
![Linux Build Status](https://img.shields.io/github/actions/workflow/status/PCSX2/pcsx2/linux_build_matrix.yml?label=%F0%9F%90%A7%20Linux%20Builds)
![MacOS Build Status](https://img.shields.io/github/actions/workflow/status/PCSX2/pcsx2/macos_build_matrix.yml?label=%F0%9F%8D%8E%20MacOS%20Builds)
[![Codacy Badge](https://app.codacy.com/project/badge/Grade/1f7c0d75fec74d6daa6adb084e5b4f71)](https://app.codacy.com/gh/PCSX2/pcsx2/dashboard?utm_source=github.com&utm_medium=referral&utm_content=PCSX2/pcsx2&utm_campaign=Badge_Grade)
[![Discord Server](https://img.shields.io/discord/309643527816609793?color=%235CA8FA&label=PCSX2%20Discord&logo=discord&logoColor=white)](https://discord.com/invite/TCz3t9k)

PCSX2 is a free and open-source PlayStation 2 (PS2) emulator. Its purpose is to emulate the PS2's hardware, using a combination of MIPS CPU [Interpreters](<https://en.wikipedia.org/wiki/Interpreter_(computing)>), [Recompilers](https://en.wikipedia.org/wiki/Dynamic_recompilation) and a [Virtual Machine](https://en.wikipedia.org/wiki/Virtual_machine) which manages hardware states and PS2 system memory. This allows you to play PS2 games on your PC, with many additional features and benefits.

## MCP server (this fork)

> This is the `aguilasa/pcsx2` fork, branch `mcp`. It is not a PCSX2 project and the PCSX2 team does not support it. Report problems with the MCP server in [this fork's issues](https://github.com/aguilasa/pcsx2/issues), never to the official PCSX2 repository.

The fork builds a [Model Context Protocol](https://modelcontextprotocol.io) server into the emulator itself. It speaks Streamable HTTP, needs no external bridge, and answers clients of protocol revisions `2026-07-28` and `2025-11-25`. An MCP client such as Claude Code can then inspect and drive the game that is running: pause and step it, read and write memory and registers, set breakpoints, press buttons, take screenshots, manage save states, boot games and change settings.

### Turning it on

- In the interface: Settings > Advanced > MCP Server Settings > **Enable MCP Server**, and the **Port** (28012 by default).
- Or in `PCSX2.ini`, section `[EmuCore]`: `EnableMCP = true` and `MCPPort = 28012`.

The endpoint is `http://127.0.0.1:28012/mcp`.

### Adding it to a client

With Claude Code:

```sh
claude mcp add --transport http pcsx2 http://127.0.0.1:28012/mcp
```

### Tools

**Execution**

| Tool | What it does |
| --- | --- |
| `get_status` | Reports what the emulator is doing (shutdown, running, paused...) and the disc's title, serial, version and CRCs. |
| `pause` | Pauses the virtual machine where it is. |
| `resume` | Lets a paused virtual machine run again. |
| `reset` | Restarts the emulated console, as its reset button would. |
| `advance_frames` | Runs a number of video frames, then pauses again. |
| `wait_for_pause` | Waits, up to a timeout, until the virtual machine is paused. |
| `shutdown` | Stops the game and destroys the virtual machine. |
| `set_speed` | Chooses the emulation speed, as a percentage of the real console. |

**CPU and breakpoints**

| Tool | What it does |
| --- | --- |
| `read_registers` | Reads the registers of the EE or the IOP. |
| `write_register` | Sets one register of the EE or the IOP. |
| `disassemble` | Turns EE or IOP machine code into assembly text. |
| `step_into` | Runs one instruction and stops at the next one executed. |
| `step_over` | Runs one instruction, running calls and syscalls to their end. |
| `step_out` | Runs until the current function returns. |
| `get_backtrace` | Answers the call stack of the EE or the IOP. |
| `set_breakpoint` | Sets an execution breakpoint, optionally with a condition. |
| `set_watchpoint` | Sets a memory watchpoint on reads, writes or changes. |
| `list_breakpoints` | Lists the breakpoints and watchpoints. |
| `remove_breakpoint` | Removes one breakpoint or watchpoint. |
| `remove_all_breakpoints` | Removes every breakpoint and watchpoint of a CPU, or of both. |

**Memory**

| Tool | What it does |
| --- | --- |
| `read_memory` | Reads up to 4096 bytes from the EE or IOP address space. |
| `write_memory` | Writes bytes or a value to the EE or IOP address space. |

**Save states**

| Tool | What it does |
| --- | --- |
| `save_state` | Saves the whole machine to a slot or a named file. |
| `load_state` | Loads a saved state from a slot or a named file. |
| `undo_load_state` | Puts the machine back the way it was before the last load. |
| `list_save_states` | Lists the save states on disk. |
| `remove_save_state` | Deletes a save state. |
| `get_save_state_screenshot` | Answers the screenshot stored inside a save state, as a PNG. |

**Input and media**

| Tool | What it does |
| --- | --- |
| `get_screenshot` | Captures what the game shows right now, as a PNG. |
| `press_buttons` | Presses controller buttons, held until released or for a number of frames. |
| `release_buttons` | Lets go of some or all buttons of a controller. |
| `set_analog_stick` | Moves an analog stick to a position. |
| `play_input_sequence` | Plays a timed list of input steps on a controller. |
| `get_controller_state` | Reads what a controller is sending to the game right now. |
| `list_hotkeys` | Lists the emulator's hotkey actions. |
| `trigger_hotkey` | Runs a hotkey action as if its key were used. |
| `start_video_capture` | Starts recording the game with the emulator's recorder. |
| `stop_video_capture` | Stops the running video capture and finishes the file. |
| `get_video_capture_status` | Tells whether a video capture is running. |

The DualShock 2's pressure-sensitive buttons (the directions, Triangle, Circle, Cross, Square, L1, R1, L2 and R2) take a `pressure` from 0 to 255.

**Games and discs**

| Tool | What it does |
| --- | --- |
| `list_games` | Lists the games in the emulator's game list. |
| `boot` | Starts a game when no virtual machine is running. |
| `get_game_info` | Describes the running game. |
| `get_disc_info` | Describes the disc in the emulated DVD drive. |
| `set_disc` | Swaps the disc in the emulated drive, or ejects it. |
| `list_disc_files` | Lists a folder of a disc image's ISO 9660 file system. |
| `read_disc_file` | Reads bytes of a file on a disc image. |
| `read_disc_sectors` | Reads whole sectors of a disc image by number. |
| `boot_elf` | Runs a PS2 executable (ELF) from the host. |

**Settings**

| Tool | What it does |
| --- | --- |
| `list_setting_sections` | Lists the sections of `PCSX2.ini`. |
| `get_setting` | Reads a key, or a whole section, of `PCSX2.ini`. |
| `set_setting` | Changes an existing key of `PCSX2.ini` and applies it. |

### Security

> [!WARNING]
> Anyone who can reach the port controls the emulator completely: memory, input, save states, booting executables from the host and the settings. For that reason the server is off by default, listens on `127.0.0.1` only, and refuses with 403 any request whose `Origin` header names another site (only `http://127.0.0.1:<port>` and `http://localhost:<port>` are accepted). Do not expose the port: no tunnel, no proxy, no binding to another interface.

### Platforms

The server is built and tested on Linux only. Its Windows and macOS code exists but is not verified.

## Project Details

PCSX2 has been in development for more than 20 years. Past versions could only run a few public domain game demos, but newer versions can run most games at full speed, including popular titles such as Final Fantasy X and Devil May Cry 3. Visit the [PCSX2 compatibility list](https://pcsx2.net/compat/) to check the latest compatibility status of games (with more than 2500 titles tested).

Installers and binaries for both stable and nightly builds are available from [our website](https://pcsx2.net/downloads/).

## System Requirements

PCSX2 supports Windows, Linux, and Mac platforms. Our [setup documentation page](https://pcsx2.net/docs/setup/requirements) contains additional details on software and hardware requirements.

Please note that a BIOS dump from a legitimately-owned PS2 console is required to use the emulator. For more information, visit [this page](https://pcsx2.net/docs/setup/bios/).

## Contributing / Building

PCSX2 supports translation into other languages using [Crowdin](https://crowdin.com/project/pcsx2-emulator).

See the [Contribution Guide](https://pcsx2.net/docs/contributing/) for more info on how to contribute.
