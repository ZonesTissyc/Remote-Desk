// File: cli.h
// Author: Codex, 2026-12-08
// Purpose: Per-user controller sessions and console clients.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_CLI_H__
#define __REMOTEDESK_CLI_H__

#include <winsock2.h>

#include <atlbase.h>

#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace rd
{

using RDCliMessage = std::function<void(char, std::string_view)>;

class RDCliServer
{
public:
	RDCliServer() = default;
	bool open(const std::wstring &id);
	void poll(const RDCliMessage &receive, const std::function<void()> &disconnected);
	bool send(char type, std::string_view data);
	bool isOpen() const;

private:
	RDCliServer(const RDCliServer &) = delete;
	RDCliServer &operator=(const RDCliServer &) = delete;
	bool exchange(const RDCliMessage &receive);
	ATL::CHandle m_pipe;
	bool m_connected = false;
	bool m_overflow = false;
	size_t m_queued = 0;
	std::deque<std::string> m_output;
};

std::wstring NewSessionId();
bool IsSessionId(std::wstring_view value);
bool IsPairingCode(std::wstring_view value);
bool LaunchController(std::wstring_view args);
void AttachCliConsole();
void WriteCli(bool error, std::string_view data);
std::string JsonString(std::string_view data);
int RunCli(const std::vector<std::wstring> &args);

} // namespace rd

#endif // __REMOTEDESK_CLI_H__
