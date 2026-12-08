// File: terminal.h
// Author: Codex, 2026-12-08
// Purpose: Own the child process behind an authorized remote terminal.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_TERMINAL_H__
#define __REMOTEDESK_TERMINAL_H__

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace rd
{

using RDTerminalOutput = std::function<bool(char, std::string_view)>;

class RDTerminal
{
public:
	RDTerminal();
	~RDTerminal();
	bool start(const std::wstring &command, bool interactive);
	bool write(std::string_view data);
	void poll(const RDTerminalOutput &output);
	void stop();

private:
	RDTerminal(const RDTerminal &) = delete;
	RDTerminal &operator=(const RDTerminal &) = delete;
	struct Process;
	std::unique_ptr<Process> m_process;
};

std::wstring EncodeTerminalFrame(char type, std::string_view data);
bool DecodeTerminalFrame(std::wstring_view frame, char &type, std::string &data);

} // namespace rd

#endif // __REMOTEDESK_TERMINAL_H__
