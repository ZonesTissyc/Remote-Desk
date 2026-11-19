// File: relaystream.h
// Author: Codex, 2026-11-18
// Purpose: Native Windows TCP and authenticated TLS streams.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_RELAYSTREAM_H__
#define __REMOTEDESK_RELAYSTREAM_H__

#include <winsock2.h>
#include <windows.h>
#include <security.h>

#include <atomic>
#include <string>
#include <vector>

namespace rd
{

class RDSocket
{
public:
	RDSocket() = default;
	~RDSocket();
	bool connectTo(const std::wstring &host, unsigned short port);
	bool listenLocal(unsigned short &port);
	bool acceptOne(const std::atomic<bool> &cancelled, RDSocket &peer) const;
	bool write(const char *data, int count) const;
	int read(char *buffer, int count) const;
	void setReadTimeout(DWORD milliseconds) const;
	void cancel() const;

private:
	RDSocket(const RDSocket &) = delete;
	RDSocket &operator=(const RDSocket &) = delete;
	SOCKET m_socket = INVALID_SOCKET;
};

class RDTlsStream
{
public:
	RDTlsStream() = default;
	~RDTlsStream();
	bool connectTo(const std::wstring &address, const std::wstring &pin, std::wstring &error);
	bool write(const char *data, int count);
	bool writeLine(const std::string &line);
	int read(char *data, int capacity);
	bool readLine(std::string &line);
	void setReadTimeout(DWORD milliseconds) const;
	void cancel() const;

private:
	RDTlsStream(const RDTlsStream &) = delete;
	RDTlsStream &operator=(const RDTlsStream &) = delete;
	SECURITY_STATUS handshake(const std::wstring &host, bool pinned);
	bool verifyPin(const std::wstring &pin);
	bool readEncrypted();
	bool decrypt();

	RDSocket m_socket;
	CredHandle m_credentials{};
	CtxtHandle m_context{};
	bool m_hasCredentials = false;
	bool m_hasContext = false;
	SecPkgContext_StreamSizes m_sizes{};
	std::vector<char> m_encrypted;
	std::vector<char> m_plain;
	size_t m_offset = 0;
};

std::string EncodeField(const std::string &value);
std::string DecodeField(const std::string &value);
std::string ToUtf8(const std::wstring &value);
std::wstring FromUtf8(const std::string &value);
std::wstring ReadEnvironment(const wchar_t *name);

} // namespace rd

#endif // __REMOTEDESK_RELAYSTREAM_H__
