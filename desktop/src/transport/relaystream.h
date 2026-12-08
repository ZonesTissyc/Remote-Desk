// File: relaystream.h
// Author: Codex, 2026-11-18
// Purpose: Native Windows TCP and authenticated TLS streams.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_RELAYSTREAM_H__
#define __REMOTEDESK_RELAYSTREAM_H__

#include <winsock2.h>
#include <windows.h>
#include <security.h>
#include <wincrypt.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rd
{

class RDKcpSocket;

constexpr wchar_t TLS_UNTRUSTED[] = L"TLS 0x80090325";
constexpr wchar_t TLS_PIN_MISMATCH[] = L"TLS fingerprint";

enum class RDTransport
{
	Tcp,
	Kcp
};

class RDSocket
{
public:
	RDSocket() = default;
	~RDSocket();
	bool connectTo(const std::wstring &host, unsigned short port, DWORD timeout = 5000);
	bool listenLocal(unsigned short &port);
	bool listenDirect(unsigned short &port);
	bool acceptOne(const std::atomic<bool> &cancelled, RDSocket &peer, int intervals = 40) const;
	bool write(const char *data, int count) const;
	int read(char *buffer, int count) const;
	unsigned long relayLatencyMilliseconds() const;
	void setReadTimeout(DWORD milliseconds) const;
	void cancel() const;
	void close();

private:
	RDSocket(const RDSocket &) = delete;
	RDSocket &operator=(const RDSocket &) = delete;
	bool listen(unsigned long ip, unsigned short &port);
	SOCKET m_socket = INVALID_SOCKET;
};

class RDDirectIdentity
{
public:
	RDDirectIdentity() = default;
	~RDDirectIdentity();
	bool create();
	PCCERT_CONTEXT certificate() const;
	std::wstring fingerprint() const;

private:
	RDDirectIdentity(const RDDirectIdentity &) = delete;
	RDDirectIdentity &operator=(const RDDirectIdentity &) = delete;
	PCCERT_CONTEXT m_certificate = nullptr;
	HCRYPTPROV m_provider = 0;
	std::wstring m_container;
};

class RDTlsStream
{
public:
	explicit RDTlsStream(RDTransport transport = RDTransport::Tcp);
	~RDTlsStream();
	bool connectTo(const std::wstring &address, const std::wstring &pin, std::wstring &error, DWORD timeout = 0);
	bool acceptTcp(const RDSocket &listener, const std::atomic<bool> &cancelled);
	bool authenticateDirect(const RDDirectIdentity &identity);
	static std::wstring ReadPeerFingerprint(const std::wstring &address, RDTransport transport);
	bool write(const char *data, int count);
	bool writeLine(const std::string &line);
	int read(char *data, int capacity);
	bool readLine(std::string &line);
	int readData(char *data, int capacity);
	bool writeData(const char *data, int count);
	unsigned long relayLatencyMilliseconds() const;
	void endData();
	void setDataTimeout() const;
	void setReadTimeout(DWORD milliseconds) const;
	void cancel() const;

private:
	RDTlsStream(const RDTlsStream &) = delete;
	RDTlsStream &operator=(const RDTlsStream &) = delete;
	bool connectTransport(const std::wstring &address, std::wstring &host, DWORD timeout = 0);
	SECURITY_STATUS handshake(const std::wstring &host, bool pinned, DWORD timeout = 0);
	SECURITY_STATUS exchangeHandshake(const std::wstring &host, bool server, DWORD timeout);
	bool readPeerDigest(BYTE *digest, DWORD size);
	bool verifyPin(const std::wstring &pin);
	bool readEncrypted();
	bool decrypt();
	bool readExact(char *data, int count);
	bool writeFrame(const char *data, int count);
	bool writeEncrypted(const char *data, int count, bool closing);
	bool writeRaw(const char *data, int count, bool closing);

	RDSocket m_socket;
	std::unique_ptr<RDKcpSocket> m_kcp;
	std::mutex m_dataWriteMutex;
	bool m_dataEnded = false;
	int m_dataRemaining = 0;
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
