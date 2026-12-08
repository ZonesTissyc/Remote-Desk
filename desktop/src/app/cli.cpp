// File: cli.cpp
// Author: Codex, 2026-12-08
// Purpose: CLI parsing and local IPC for Remote Desk controller sessions.
// Copyright: Remote Desk project contributors.

#include "cli.h"

#include <sddl.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <system_error>
#include <utility>

#include "preferences.h"

namespace rd
{
namespace
{

constexpr DWORD FRAME_LIMIT = 32768;
constexpr size_t QUEUE_LIMIT = 512 * 1024;
constexpr DWORD CONSOLE_VT_OUTPUT = 0x0004;
constexpr std::string_view STATUS_CONNECTED = "\"state\":\"connected\"";
constexpr std::string_view STATUS_FAILED = "\"state\":\"failed\"";

std::wstring PipeName(std::wstring_view id)
{
	return L"\\\\.\\pipe\\RemoteDesk.Controller." + std::wstring(id);
}

bool ReadFrame(HANDLE pipe, std::string &frame)
{
	DWORD available = 0;
	DWORD nextSize = 0;
	if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, &nextSize))
		return false;
	frame.clear();
	if (!available)
		return true;
	if (!nextSize || nextSize > FRAME_LIMIT)
		return false;
	frame.resize(nextSize);
	DWORD count = 0;
	return ReadFile(pipe, frame.data(), nextSize, &count, nullptr) && count == nextSize;
}

bool WriteFrame(HANDLE pipe, const std::string &frame)
{
	DWORD count = 0;
	return WriteFile(pipe, frame.data(), static_cast<DWORD>(frame.size()), &count, nullptr) && count == frame.size();
}

int ReportError(std::string_view reason)
{
	WriteCli(true, "{\"error\":" + JsonString(reason) + "}\n");
	return 1;
}

HANDLE OpenClient(const std::wstring &id)
{
	const auto name = PipeName(id);
	HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	if (pipe == INVALID_HANDLE_VALUE)
		return nullptr;
	DWORD mode = PIPE_READMODE_MESSAGE;
	if (SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr))
		return pipe;
	CloseHandle(pipe);
	return nullptr;
}

std::string ConsoleKey(const KEY_EVENT_RECORD &event, wchar_t &surrogate)
{
	if (!event.bKeyDown)
		return {};
	const wchar_t character = event.uChar.UnicodeChar;
	if (IS_HIGH_SURROGATE(character))
	{
		surrogate = character;
		return {};
	}
	if (character)
	{
		std::wstring value;
		if (IS_LOW_SURROGATE(character) && surrogate)
			value.push_back(surrogate);
		surrogate = 0;
		value.append(event.wRepeatCount, character);
		return ToUtf8(value);
	}
	switch (event.wVirtualKeyCode)
	{
	case VK_UP: return "\x1b[A";
	case VK_DOWN: return "\x1b[B";
	case VK_RIGHT: return "\x1b[C";
	case VK_LEFT: return "\x1b[D";
	case VK_HOME: return "\x1b[H";
	case VK_END: return "\x1b[F";
	case VK_DELETE: return "\x1b[3~";
	case VK_INSERT: return "\x1b[2~";
	case VK_PRIOR: return "\x1b[5~";
	case VK_NEXT: return "\x1b[6~";
	default: return {};
	}
}

class RDConsoleMode
{
public:
	~RDConsoleMode()
	{
		if (m_inputSet)
			SetConsoleMode(m_input, m_inputMode);
		if (m_outputSet)
			SetConsoleMode(m_output, m_outputMode);
	}

	bool enable(bool vt)
	{
		if (!GetConsoleMode(m_input, &m_inputMode))
			return false;
		m_inputSet = SetConsoleMode(m_input, m_inputMode
			& ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) != FALSE;
		if (vt && GetConsoleMode(m_output, &m_outputMode))
			m_outputSet = SetConsoleMode(m_output, m_outputMode | CONSOLE_VT_OUTPUT) != FALSE;
		return m_inputSet;
	}

	bool forwardInput(HANDLE pipe, bool vt)
	{
		DWORD available = 0;
		if (!GetNumberOfConsoleInputEvents(m_input, &available))
			return false;
		std::array<INPUT_RECORD, 16> events{};
		DWORD received = 0;
		if (available && !ReadConsoleInputW(m_input, events.data(),
			(std::min)(available, static_cast<DWORD>(events.size())), &received))
			return false;
		for (DWORD index = 0; index < received; ++index)
		{
			if (events[index].EventType != KEY_EVENT)
				continue;
			const auto bytes = ConsoleKey(events[index].Event.KeyEvent, m_surrogate);
			if (bytes.empty())
				continue;
			if (!vt && bytes == "\x03")
				return WriteFrame(pipe, "C");
			if (!vt && bytes.front() == '\x1b')
				continue;
			const auto input = !vt && bytes == "\r" ? "\r\n" : bytes;
			if (!vt)
				WriteCli(false, bytes == "\r" ? "\r\n" : bytes);
			if (!WriteFrame(pipe, "I" + input))
				return false;
		}
		return true;
	}

	void writeVt(std::string_view bytes)
	{
		m_utf8.append(bytes);
		// The pseudoconsole can split a UTF-8 character across reads.
		size_t boundary = m_utf8.size();
		while (boundary && (static_cast<unsigned char>(m_utf8[boundary - 1]) & 0xc0) == 0x80)
			--boundary;
		if (boundary)
		{
			const auto lead = static_cast<unsigned char>(m_utf8[boundary - 1]);
			const size_t count = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : lead >= 0xc0 ? 2 : 1;
			if (m_utf8.size() - (boundary - 1) < count)
				--boundary;
			else
				boundary = m_utf8.size();
		}
		else if (m_utf8.size() >= 4)
		{
			boundary = m_utf8.size();
		}
		if (!boundary)
			return;
		const auto text = FromUtf8(m_utf8.substr(0, boundary));
		DWORD written = 0;
		if (!m_outputSet || !WriteConsoleW(m_output, text.data(), static_cast<DWORD>(text.size()), &written, nullptr))
			WriteCli(false, std::string_view(m_utf8).substr(0, boundary));
		m_utf8.erase(0, boundary);
	}

private:
	HANDLE m_input = GetStdHandle(STD_INPUT_HANDLE);
	HANDLE m_output = GetStdHandle(STD_OUTPUT_HANDLE);
	DWORD m_inputMode = 0;
	DWORD m_outputMode = 0;
	bool m_inputSet = false;
	bool m_outputSet = false;
	wchar_t m_surrogate = 0;
	std::string m_utf8;
};

int TransferReply(HANDLE pipe, bool shell, bool stream, std::string &result)
{
	RDConsoleMode console;
	bool interactive = false;
	bool vt = false;
	const auto start = GetTickCount64();
	for (;;)
	{
		std::string frame;
		if (!ReadFrame(pipe, frame))
			return ReportError("session_closed");
		if (frame.empty())
		{
			if (!stream && GetTickCount64() - start > 5000)
				return ReportError("request_timeout");
			if (interactive && !console.forwardInput(pipe, vt))
				return ReportError("terminal_input_failed");
			Sleep(10);
			continue;
		}
		const std::string_view data(frame.data() + 1, frame.size() - 1);
		switch (frame.front())
		{
		case 'J': result.assign(data); return 0;
		case 'F': return ReportError(data);
		case 'O':
			if (vt)
				console.writeVt(data);
			else
				WriteCli(false, data);
			break;
		case 'E': WriteCli(true, data); break;
		case 'R':
			vt = shell && data == "vt";
			if (shell && !console.enable(vt))
				return ReportError("interactive_console_required");
			interactive = shell;
			break;
		case 'X':
		{
			unsigned long code = 0;
			const auto parsed = std::from_chars(data.data(), data.data() + data.size(), code);
			return parsed.ec == std::errc{} && parsed.ptr == data.data() + data.size()
				? static_cast<int>(code) : ReportError("invalid_exit_code");
		}
		default: return ReportError("invalid_reply");
		}
	}
}

int RunRequest(const std::wstring &session, std::string request, bool shell, std::string &result)
{
	ATL::CHandle pipe;
	const auto start = GetTickCount64();
	do
	{
		pipe.Attach(OpenClient(session));
		if (!pipe)
			Sleep(20);
	} while (!pipe && GetTickCount64() - start < 350);
	if (!pipe)
		return ReportError("session_missing_or_busy");
	if (request.size() > FRAME_LIMIT || !WriteFrame(pipe, request))
		return ReportError("request_failed");
	return TransferReply(pipe, shell, request.front() == 'S' || request.front() == 'X', result);
}

std::wstring ReadKey()
{
	const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	DWORD mode = 0;
	if (GetConsoleMode(input, &mode))
	{
		std::array<wchar_t, 515> buffer{};
		DWORD count = 0;
		SetConsoleMode(input, mode & ~ENABLE_ECHO_INPUT);
		const BOOL read = ReadConsoleW(input, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr);
		SetConsoleMode(input, mode);
		std::wstring key(buffer.data(), read ? count : 0);
		while (!key.empty() && (key.back() == L'\r' || key.back() == L'\n'))
			key.pop_back();
		return key;
	}
	std::string bytes;
	for (char byte = 0; bytes.size() <= 512;)
	{
		DWORD count = 0;
		if (!ReadFile(input, &byte, 1, &count, nullptr) || !count || byte == '\n')
			break;
		if (byte != '\r')
			bytes.push_back(byte);
	}
	return FromUtf8(bytes);
}

const char *TransportName(RDTransportPreference value)
{
	if (value == RDTransportPreference::Tcp)
		return "tcp";
	return value == RDTransportPreference::Kcp ? "kcp" : "auto";
}

constexpr const char *SET_RELAY_USAGE =
	"config set [--relay HOST:PORT] [--key-stdin] [--fingerprint SHA256] [--transport auto|tcp|kcp]";

int Configure(const std::vector<std::wstring> &args)
{
	if (args.size() == 2 && args[0] == L"direct" && (args[1] == L"on" || args[1] == L"off"))
	{
		if (!SaveDirectAllowed(false, args[1] == L"on"))
			return ReportError("config_save_failed");
		WriteCli(false, "{\"saved\":true}\n");
		return 0;
	}
	if (args.empty() || (args[0] != L"set" && args[0] != L"show"))
		return ReportError(std::string("usage: config show | config direct on|off | ") + SET_RELAY_USAGE);
	auto settings = LoadPreferences(false);
	if (args[0] == L"show" && args.size() == 1)
	{
		WriteCli(false, "{\"relay\":" + JsonString(ToUtf8(settings.m_address)) + ",\"fingerprint\":"
			+ JsonString(ToUtf8(settings.m_fingerprint)) + ",\"transport\":" + JsonString(TransportName(settings.m_transport))
			+ ",\"allowDirect\":" + (LoadDirectAllowed(false) ? "true" : "false")
			+ ",\"hasApiKey\":" + (settings.m_apiKey.empty() ? "false" : "true") + "}\n");
		return 0;
	}
	if (args[0] != L"set" || args.size() < 2)
		return ReportError("invalid_config_arguments");
	bool readKey = false;
	bool fingerprintSet = false;
	std::wstring fingerprint;
	for (size_t index = 1; index < args.size(); ++index)
	{
		const auto &option = args[index];
		if (option == L"--key-stdin")
		{
			readKey = true;
			continue;
		}
		if (++index >= args.size())
			return ReportError("missing_config_value");
		const auto &value = args[index];
		if (option == L"--relay" && !value.empty() && value.find_first_of(L" \t\r\n") == std::wstring::npos)
		{
			if (value != settings.m_address)
			{
				const auto preset = std::find_if(RELAY_PRESETS.begin(), RELAY_PRESETS.end(), [&value](const auto &candidate) {
					return value == candidate.m_address;
				});
				auto saved = preset != RELAY_PRESETS.end() ? LoadRelayPreset(*preset) : LoadCustomRelay(false);
				if (saved.m_address != value)
					saved = {};
				settings.m_apiKey = std::move(saved.m_apiKey);
				settings.m_fingerprint = std::move(saved.m_fingerprint);
			}
			settings.m_address = value;
		}
		else if (option == L"--fingerprint")
		{
			fingerprint.clear();
			fingerprintSet = true;
			for (const auto character : value)
			{
				if (character != L':' && character != L' ')
					fingerprint.push_back(character);
			}
			if ((!value.empty() && fingerprint.size() != 64)
				|| fingerprint.find_first_not_of(L"0123456789abcdefABCDEF") != std::wstring::npos)
				return ReportError("invalid_fingerprint");
		}
		else if (option == L"--transport" && (value == L"auto" || value == L"tcp" || value == L"kcp"))
		{
			settings.m_transport = value == L"tcp" ? RDTransportPreference::Tcp
				: value == L"kcp" ? RDTransportPreference::Kcp : RDTransportPreference::Automatic;
		}
		else
		{
			return ReportError("invalid_config_option");
		}
	}
	if (IS_PUBLIC_BETA && settings.m_address == WUHAN_RELAY_PRESET.m_address && (readKey || fingerprintSet))
		return ReportError("public_beta_relay_locked");
	if (readKey)
		settings.m_apiKey = ReadKey();
	if (fingerprintSet)
		settings.m_fingerprint = std::move(fingerprint);
	if (settings.m_address.empty() || settings.m_apiKey.empty() || settings.m_apiKey.size() > 512
		|| settings.m_apiKey.find_first_of(L" \t\r\n") != std::wstring::npos)
		return ReportError("relay_and_api_key_required");
	if (settings.m_fingerprint.empty())
		settings.m_fingerprint = DefaultRelayFingerprint(settings.m_address);
	const auto preset = std::find_if(RELAY_PRESETS.begin(), RELAY_PRESETS.end(), [&settings](const auto &candidate) {
		return settings.m_address == candidate.m_address;
	});
	const bool savedRelay = preset == RELAY_PRESETS.end() ? SaveCustomRelay(false, settings)
		: IS_PUBLIC_BETA || SaveRelayPreset(*preset, settings);
	if (!savedRelay || !SavePreferences(false, settings))
		return ReportError("config_save_failed");
	WriteCli(false, "{\"saved\":true}\n");
	return 0;
}

int Connect(const std::wstring &code)
{
	if (!IsPairingCode(code))
		return ReportError("invalid_pairing_code");
	const auto id = NewSessionId();
	if (id.empty() || !LaunchController(L"--worker " + id + L" " + code))
		return ReportError("controller_start_failed");
	const auto start = GetTickCount64();
	ULONGLONG connectedAt = 0;
	while (GetTickCount64() - start < 45000)
	{
		ATL::CHandle pipe(OpenClient(id));
		if (pipe && WriteFrame(pipe, "?"))
		{
			std::string result;
			if (const int status = TransferReply(pipe, false, false, result); status != 0)
				return status;
			if (result.find(STATUS_CONNECTED) != std::string::npos)
			{
				const auto now = GetTickCount64();
				if (!connectedAt)
					connectedAt = now;
				if (result.find("\"canControl\":true") != std::string::npos || now - connectedAt >= 800)
				{
					WriteCli(false, result + "\n");
					return 0;
				}
			}
			if (result.find(STATUS_FAILED) != std::string::npos)
			{
				WriteCli(true, result + "\n");
				return 1;
			}
		}
		Sleep(80);
	}
	return ReportError("connect_timeout");
}

std::string AbsolutePath(const std::wstring &path)
{
	std::error_code error;
	const auto absolute = std::filesystem::absolute(path, error);
	return error || path.empty() ? std::string{} : ToUtf8(absolute.wstring());
}

} // namespace

bool RDCliServer::open(const std::wstring &id)
{
	if (m_pipe || !IsSessionId(id))
		return false;
	HANDLE current = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &current))
		return false;
	ATL::CHandle token(current);
	DWORD bytes = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
	if (!bytes)
		return false;
	std::vector<unsigned char> buffer(bytes);
	if (!GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes))
		return false;
	LPWSTR sid = nullptr;
	if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buffer.data())->User.Sid, &sid))
		return false;
	const std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
	LocalFree(sid);
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
		return false;
	SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
	const auto name = PipeName(id);
	const auto pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
		PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
		1, FRAME_LIMIT, FRAME_LIMIT, 0, &attributes);
	LocalFree(descriptor);
	if (pipe == INVALID_HANDLE_VALUE)
		return false;
	m_pipe.Attach(pipe);
	return true;
}

bool RDCliServer::exchange(const RDCliMessage &receive)
{
	if (m_overflow)
		return false;
	for (int index = 0; index < 16 && !m_output.empty(); ++index)
	{
		const auto &frame = m_output.front();
		DWORD count = 0;
		if (!WriteFile(m_pipe, frame.data(), static_cast<DWORD>(frame.size()), &count, nullptr))
			return false;
		if (!count)
			break;
		if (count != frame.size())
			return false;
		m_queued -= frame.size();
		m_output.pop_front();
	}
	if (!m_output.empty() || !m_connected)
		return true;
	for (int index = 0; index < 16; ++index)
	{
		std::string frame;
		if (!ReadFrame(m_pipe, frame))
			return false;
		if (frame.empty())
			break;
		receive(frame.front(), std::string_view(frame).substr(1));
	}
	return true;
}

void RDCliServer::poll(const RDCliMessage &receive, const std::function<void()> &disconnected)
{
	if (!m_pipe)
		return;
	if (!m_connected)
	{
		if (!ConnectNamedPipe(m_pipe, nullptr))
		{
			const DWORD error = GetLastError();
			if (error == ERROR_NO_DATA)
				DisconnectNamedPipe(m_pipe);
			if (error != ERROR_PIPE_CONNECTED)
				return;
		}
		m_connected = true;
	}
	if (exchange(receive))
		return;
	DisconnectNamedPipe(m_pipe);
	m_connected = false;
	m_overflow = false;
	m_queued = 0;
	m_output.clear();
	disconnected();
}

bool RDCliServer::send(char type, std::string_view data)
{
	if (!m_connected || data.size() >= FRAME_LIMIT)
		return false;
	if (m_queued + data.size() + 1 > QUEUE_LIMIT)
	{
		m_overflow = true;
		return false;
	}
	m_output.emplace_back(1, type);
	m_output.back().append(data);
	m_queued += data.size() + 1;
	return true;
}

bool RDCliServer::isOpen() const
{
	return m_pipe.m_h != nullptr;
}

std::wstring NewSessionId()
{
	GUID id{};
	wchar_t name[39]{};
	return SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, name, ARRAYSIZE(name)) != 0
		? std::wstring(name + 1, 36) : std::wstring{};
}

bool IsSessionId(std::wstring_view value)
{
	if (value.size() != 36)
		return false;
	for (size_t index = 0; index < value.size(); ++index)
	{
		const bool dash = index == 8 || index == 13 || index == 18 || index == 23;
		if (dash ? value[index] != L'-' : std::wstring_view(L"0123456789abcdefABCDEF").find(value[index])
			== std::wstring_view::npos)
			return false;
	}
	return true;
}

bool IsPairingCode(std::wstring_view value)
{
	return value.size() == 8 && value.find_first_not_of(L"0123456789") == std::wstring_view::npos;
}

bool LaunchController(std::wstring_view args)
{
	std::array<wchar_t, 32768> path{};
	const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
	if (!length || length >= path.size())
		return false;
	std::wstring command = L"\"" + std::wstring(path.data(), length) + L"\" ";
	command.append(args);
	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(path.data(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
		return false;
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
}

void AttachCliConsole()
{
	const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
	const HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
	if (AttachConsole(ATTACH_PARENT_PROCESS))
	{
		// Preserve handles explicitly redirected by the parent.
		if (input && GetFileType(input) != FILE_TYPE_CHAR)
			SetStdHandle(STD_INPUT_HANDLE, input);
		if (output && GetFileType(output) != FILE_TYPE_CHAR)
			SetStdHandle(STD_OUTPUT_HANDLE, output);
		if (error && GetFileType(error) != FILE_TYPE_CHAR)
			SetStdHandle(STD_ERROR_HANDLE, error);
	}
}

void WriteCli(bool error, std::string_view data)
{
	DWORD written = 0;
	WriteFile(GetStdHandle(error ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE), data.data(),
		static_cast<DWORD>(data.size()), &written, nullptr);
}

std::string JsonString(std::string_view data)
{
	std::string result = "\"";
	constexpr char HEX[] = "0123456789abcdef";
	for (const unsigned char byte : data)
	{
		if (byte < 32)
		{
			result += "\\u00";
			result += HEX[byte >> 4];
			result += HEX[byte & 15];
		}
		else
		{
			if (byte == '"' || byte == '\\')
				result += '\\';
			result += static_cast<char>(byte);
		}
	}
	return result + '"';
}

int RunCli(const std::vector<std::wstring> &args)
{
	if (args.empty() || args[0] == L"help" || args[0] == L"--help")
	{
		WriteCli(false, std::string("RemoteDesk commands:\n  config show | config test | config direct on|off | ")
			+ SET_RELAY_USAGE + "\n"
			"  connect PAIRING_CODE | status SESSION | disconnect SESSION\n"
			"  display SESSION | click SESSION X Y\n"
			"  file-send SESSION PATH [--to-desktop] | file-receive SESSION PATH\n"
			"  file-status SESSION | file-pause SESSION\n"
			"  exec SESSION \"CMD COMMAND\" | shell SESSION\n");
		return 0;
	}
	const auto &action = args[0];
	if (action == L"config")
		return Configure({args.begin() + 1, args.end()});
	if (action == L"connect" && args.size() == 2)
		return Connect(args[1]);
	if (args.size() < 2 || !IsSessionId(args[1]))
		return ReportError("valid_session_id_required");

	std::string request;
	if (args.size() == 2)
	{
		if (action == L"status") request = "?";
		if (action == L"disconnect") request = "Q";
		if (action == L"display") request = "D";
		if (action == L"shell") request = "S";
		if (action == L"file-status") request = "P";
		if (action == L"file-pause") request = "A";
	}
	else if (args.size() == 3 && action == L"exec" && !args[2].empty())
	{
		request = "X" + ToUtf8(args[2]);
	}
	else if ((args.size() == 3 && (action == L"file-send" || action == L"file-receive"))
		|| (args.size() == 4 && action == L"file-send" && args[3] == L"--to-desktop"))
	{
		auto path = AbsolutePath(args[2]);
		if (path.empty())
			return ReportError("invalid_file_path");
		request = (action == L"file-receive" ? "G" : args.size() == 4 ? "H" : "F") + path;
	}
	else if (args.size() == 4 && action == L"click")
	{
		request = "M" + ToUtf8(args[2]) + " " + ToUtf8(args[3]);
	}
	if (request.empty())
		return ReportError("invalid_arguments");
	std::string result;
	const int status = RunRequest(args[1], std::move(request), action == L"shell", result);
	if (!result.empty())
		WriteCli(false, result + "\n");
	return status;
}

} // namespace rd
