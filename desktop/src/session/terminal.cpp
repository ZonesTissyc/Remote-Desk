// File: terminal.cpp
// Author: Codex, 2026-12-08
// Purpose: Stream a job-owned CMD or Windows pseudoconsole.
// Copyright: Remote Desk project contributors.

#include "terminal.h"

#include <atlbase.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "screen.h"

namespace rd
{
namespace
{

constexpr DWORD_PTR PSEUDOCONSOLE_ATTRIBUTE = 0x00020016;
constexpr size_t INPUT_LIMIT = 32768;
constexpr size_t OUTPUT_CHUNK = (SESSION_MESSAGE_LIMIT - 2) / 2;
using RDCreatePseudoConsole = HRESULT (WINAPI *)(COORD, HANDLE, HANDLE, DWORD, HANDLE *);
using RDClosePseudoConsole = void (WINAPI *)(HANDLE);

bool OpenPipe(ATL::CHandle &reader, ATL::CHandle &writer, bool inheritReader, bool inheritWriter)
{
	SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
	return CreatePipe(&reader.m_h, &writer.m_h, &attributes, 0)
		&& (inheritReader || SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0))
		&& (inheritWriter || SetHandleInformation(writer, HANDLE_FLAG_INHERIT, 0));
}

class RDProcessAttributes
{
public:
	~RDProcessAttributes()
	{
		if (m_list)
			DeleteProcThreadAttributeList(m_list);
	}

	bool prepare(DWORD_PTR key, void *value, size_t size)
	{
		SIZE_T bytes = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
		if (!bytes)
			return false;
		m_buffer.resize(bytes);
		const auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(m_buffer.data());
		if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes))
			return false;
		m_list = list;
		return UpdateProcThreadAttribute(m_list, 0, key, value, size, nullptr, nullptr) != FALSE;
	}

	LPPROC_THREAD_ATTRIBUTE_LIST m_list = nullptr;

private:
	std::vector<unsigned char> m_buffer;
};

bool DrainOutput(HANDLE pipe, char type, const RDTerminalOutput &output, bool &hadOutput)
{
	std::array<char, OUTPUT_CHUNK> buffer{};
	for (int batch = 0; batch < 32; ++batch)
	{
		DWORD available = 0;
		DWORD received = 0;
		if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0)
			return true;
		if (!ReadFile(pipe, buffer.data(), std::min<DWORD>(available, static_cast<DWORD>(buffer.size())),
			&received, nullptr))
			return true;
		hadOutput = true;
		if (!output(type, std::string_view(buffer.data(), received)))
			return false;
	}
	return true;
}

int HexValue(wchar_t character)
{
	if (character >= L'0' && character <= L'9')
		return character - L'0';
	return character >= L'a' && character <= L'f' ? character - L'a' + 10 : -1;
}

} // namespace

struct RDTerminal::Process
{
	~Process();
	bool start(const std::wstring &command, bool interactive);
	void pumpInput();

	ATL::CHandle m_job;
	ATL::CHandle m_child;
	ATL::CHandle m_input;
	ATL::CHandle m_out;
	ATL::CHandle m_err;
	HANDLE m_pseudoConsole = nullptr;
	RDClosePseudoConsole m_closePseudo = nullptr;
	std::thread m_writer;
	std::mutex m_mutex;
	std::condition_variable m_hasInput;
	std::string m_queue;
	bool m_stopping = false;
	bool m_inputFailed = false;
	bool m_ready = false;
	ULONGLONG m_exitedAt = 0;
};

RDTerminal::Process::~Process()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stopping = true;
	}
	m_hasInput.notify_one();
	m_job.Close();
	m_out.Close();
	if (m_pseudoConsole)
		m_closePseudo(m_pseudoConsole);
	if (m_writer.joinable())
	{
		CancelSynchronousIo(m_writer.native_handle());
		m_writer.join();
	}
}

void RDTerminal::Process::pumpInput()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	while (!m_stopping)
	{
		m_hasInput.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
		if (m_stopping)
			break;
		std::string pending;
		pending.swap(m_queue);
		lock.unlock();
		DWORD sent = 0;
		const bool ok = WriteFile(m_input, pending.data(), static_cast<DWORD>(pending.size()), &sent, nullptr)
			&& sent == pending.size();
		lock.lock();
		if (!ok)
		{
			m_inputFailed = true;
			break;
		}
	}
}

bool RDTerminal::Process::start(const std::wstring &command, bool interactive)
{
	wchar_t system[MAX_PATH]{};
	const auto systemLength = GetSystemDirectoryW(system, MAX_PATH);
	if (systemLength == 0 || systemLength >= MAX_PATH)
		return false;
	const auto executable = (std::filesystem::path(std::wstring(system, systemLength)) / L"cmd.exe").wstring();
	std::wstring arguments = L"\"" + executable + L"\" /d /q";
	if (!interactive)
		arguments += L" /s /c \"" + command + L"\"";

	ATL::CHandle inputReader, outWriter, errWriter;
	if (!OpenPipe(inputReader, m_input, true, false) || !OpenPipe(m_out, outWriter, false, true))
		return false;
	const auto kernel = GetModuleHandleW(L"kernel32.dll");
	const auto createPseudo = reinterpret_cast<RDCreatePseudoConsole>(GetProcAddress(kernel, "CreatePseudoConsole"));
	m_closePseudo = reinterpret_cast<RDClosePseudoConsole>(GetProcAddress(kernel, "ClosePseudoConsole"));
	if (interactive && createPseudo && m_closePseudo
		&& FAILED(createPseudo({120, 30}, inputReader, outWriter, 0, &m_pseudoConsole)))
		return false;

	STARTUPINFOEXW startup{};
	startup.StartupInfo.cb = sizeof(startup);
	RDProcessAttributes attributes;
	HANDLE inherited[3]{inputReader, outWriter, outWriter};
	if (m_pseudoConsole)
	{
		if (!attributes.prepare(PSEUDOCONSOLE_ATTRIBUTE, m_pseudoConsole, sizeof(m_pseudoConsole)))
			return false;
	}
	else
	{
		if (!interactive)
		{
			if (!OpenPipe(m_err, errWriter, false, true))
				return false;
			inherited[2] = errWriter;
		}
		if (!attributes.prepare(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
			interactive ? 2 * sizeof(HANDLE) : sizeof(inherited)))
			return false;
		startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		startup.StartupInfo.hStdInput = inherited[0];
		startup.StartupInfo.hStdOutput = inherited[1];
		startup.StartupInfo.hStdError = inherited[2];
	}
	startup.lpAttributeList = attributes.m_list;

	m_job.Attach(CreateJobObjectW(nullptr, nullptr));
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!m_job || !SetInformationJobObject(m_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
		return false;
	PROCESS_INFORMATION process{};
	const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | (m_pseudoConsole ? 0 : CREATE_NO_WINDOW);
	if (!CreateProcessW(executable.c_str(), arguments.data(), nullptr, nullptr, !m_pseudoConsole,
		flags, nullptr, nullptr, &startup.StartupInfo, &process))
		return false;
	m_child.Attach(process.hProcess);
	ATL::CHandle childThread(process.hThread);
	if (!AssignProcessToJobObject(m_job, m_child) || ResumeThread(childThread) == static_cast<DWORD>(-1))
	{
		TerminateProcess(m_child, ERROR_ACCESS_DENIED);
		return false;
	}
	if (interactive)
		m_writer = std::thread([this] { pumpInput(); });
	else
		m_input.Close();
	return true;
}

RDTerminal::RDTerminal() = default;
RDTerminal::~RDTerminal() = default;

bool RDTerminal::start(const std::wstring &command, bool interactive)
{
	if (m_process)
		return false;
	auto process = std::make_unique<Process>();
	if (!process->start(command, interactive))
		return false;
	m_process = std::move(process);
	return true;
}

bool RDTerminal::write(std::string_view data)
{
	if (!m_process || !m_process->m_writer.joinable())
		return false;
	std::lock_guard<std::mutex> lock(m_process->m_mutex);
	if (m_process->m_inputFailed || data.size() > INPUT_LIMIT - m_process->m_queue.size())
		return false;
	m_process->m_queue.append(data);
	m_process->m_hasInput.notify_one();
	return true;
}

void RDTerminal::poll(const RDTerminalOutput &output)
{
	if (!m_process)
		return;
	auto &process = *m_process;
	if (!process.m_ready)
	{
		process.m_ready = true;
		if (!output('R', process.m_pseudoConsole ? "vt" : "pipe"))
		{
			stop();
			return;
		}
	}
	bool hadOutput = false;
	if (!DrainOutput(process.m_out, 'O', output, hadOutput)
		|| (process.m_err && !DrainOutput(process.m_err, 'E', output, hadOutput)))
	{
		stop();
		return;
	}
	if (WaitForSingleObject(process.m_child, 0) != WAIT_OBJECT_0)
		return;
	const auto now = GetTickCount64();
	if (hadOutput || !process.m_exitedAt)
		process.m_exitedAt = now;
	if (now - process.m_exitedAt < 100)
		return;
	DWORD code = 1;
	GetExitCodeProcess(process.m_child, &code);
	output('X', std::to_string(code));
	stop();
}

bool RDTerminal::stop()
{
	const bool running = m_process != nullptr;
	m_process.reset();
	return running;
}

std::wstring EncodeTerminalFrame(char type, std::string_view data)
{
	if (data.size() > OUTPUT_CHUNK)
		return {};
	constexpr wchar_t digits[] = L"0123456789abcdef";
	std::wstring message{L'T', static_cast<wchar_t>(type)};
	message.reserve(2 + data.size() * 2);
	for (const unsigned char byte : data)
	{
		message.push_back(digits[byte >> 4]);
		message.push_back(digits[byte & 15]);
	}
	return message;
}

bool DecodeTerminalFrame(std::wstring_view frame, char &type, std::string &data)
{
	if (frame.size() < 2 || frame.size() > SESSION_MESSAGE_LIMIT || frame[0] != L'T'
		|| frame[1] < L'A' || frame[1] > L'Z' || frame.size() % 2 != 0)
		return false;
	type = static_cast<char>(frame[1]);
	data.clear();
	for (size_t index = 2; index < frame.size(); index += 2)
	{
		const int high = HexValue(frame[index]);
		const int low = HexValue(frame[index + 1]);
		if (high < 0 || low < 0)
			return false;
		data.push_back(static_cast<char>(high * 16 + low));
	}
	return true;
}

} // namespace rd
