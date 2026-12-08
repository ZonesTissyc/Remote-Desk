// File: relaystream.cpp
// Author: Codex, 2026-11-18
// Purpose: Native Windows TCP and authenticated TLS streams.
// Copyright: Remote Desk project contributors.

#include "relaystream.h"

#include <schannel.h>
#include <wincrypt.h>
#include <ws2tcpip.h>
#include <objbase.h>

// Expose the TCP statistics layout without changing the minimum supported Windows version.
#pragma push_macro("NTDDI_VERSION")
#undef NTDDI_VERSION
#define NTDDI_VERSION NTDDI_WIN10_RS2
#include <mstcpip.h>
#pragma pop_macro("NTDDI_VERSION")

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>

#include "kcpsocket.h"

namespace rd
{
namespace
{

constexpr size_t MAX_ENCRYPTED_BUFFER = 256 * 1024;
constexpr size_t MAX_LINE = 32 * 1024;
constexpr int MAX_DATA_FRAME = 32 * 1024;
constexpr unsigned short END_DATA = 0xffff;

bool EnableInteractiveSending(SOCKET socket)
{
	const BOOL enabled = TRUE;
	// RDP input and TLS records can be small consecutive writes during a drag.
	return setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
		reinterpret_cast<const char *>(&enabled), sizeof(enabled)) == 0;
}

bool SplitAddress(const std::wstring &address, std::wstring &host, unsigned short &port)
{
	const size_t separator = address.find_last_of(L':');
	if (separator == std::wstring::npos || separator == 0 || separator + 1 == address.size())
		return false;
	host = address.substr(0, separator);
	if (host.size() > 2 && host.front() == L'[' && host.back() == L']')
		host = host.substr(1, host.size() - 2);
	const auto service = ToUtf8(address.substr(separator + 1));
	unsigned int number = 0;
	const auto parsed = std::from_chars(service.data(), service.data() + service.size(), number);
	if (parsed.ec != std::errc{} || parsed.ptr != service.data() + service.size() || number < 1 || number > 65535)
		return false;
	port = static_cast<unsigned short>(number);
	return !host.empty();
}

bool ConnectWithTimeout(SOCKET socket, const ADDRINFOW &address, DWORD milliseconds)
{
	u_long nonblocking = 1;
	if (ioctlsocket(socket, FIONBIO, &nonblocking) != 0)
		return false;
	if (::connect(socket, address.ai_addr, static_cast<int>(address.ai_addrlen)) == SOCKET_ERROR)
	{
		if (WSAGetLastError() != WSAEWOULDBLOCK)
			return false;
		fd_set writable{};
		fd_set failed{};
		FD_SET(socket, &writable);
		FD_SET(socket, &failed);
		const timeval timeout{static_cast<long>(milliseconds / 1000), static_cast<long>(milliseconds % 1000) * 1000};
		if (select(0, nullptr, &writable, &failed, &timeout) <= 0 || !FD_ISSET(socket, &writable))
			return false;
		int error = 0;
		int length = sizeof(error);
		if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &length) != 0 || error != 0)
			return false;
	}
	nonblocking = 0;
	return ioctlsocket(socket, FIONBIO, &nonblocking) == 0;
}

std::wstring FormatStatus(unsigned long status)
{
	wchar_t text[12]{};
	swprintf_s(text, L"0x%08lx", status);
	return text;
}

void KeepExtra(std::vector<char> &bytes, unsigned long count)
{
	bytes.erase(bytes.begin(), bytes.end() - count);
}

int HexValue(wchar_t character)
{
	if (character >= L'0' && character <= L'9')
		return character - L'0';
	if (character >= L'a' && character <= L'f')
		return character - L'a' + 10;
	if (character >= L'A' && character <= L'F')
		return character - L'A' + 10;
	return -1;
}

std::wstring FormatFingerprint(const std::array<BYTE, 32> &digest)
{
	constexpr wchar_t hex[] = L"0123456789ABCDEF";
	std::wstring fingerprint;
	for (const auto byte : digest)
	{
		fingerprint += hex[byte >> 4];
		fingerprint += hex[byte & 0x0f];
	}
	return fingerprint;
}

} // namespace

RDSocket::~RDSocket()
{
	close();
}

void RDSocket::close()
{
	if (m_socket != INVALID_SOCKET)
	{
		closesocket(m_socket);
		m_socket = INVALID_SOCKET;
	}
}

bool RDSocket::connectTo(const std::wstring &host, unsigned short port, DWORD timeout)
{
	ADDRINFOW hints{};
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	ADDRINFOW *addresses = nullptr;
	if (GetAddrInfoW(host.c_str(), std::to_wstring(port).c_str(), &hints, &addresses) != 0)
		return false;
	for (auto *address = addresses; address != nullptr; address = address->ai_next)
	{
		const SOCKET candidate = socket(address->ai_family, SOCK_STREAM, IPPROTO_TCP);
		if (candidate == INVALID_SOCKET)
			continue;
		if (EnableInteractiveSending(candidate) && ConnectWithTimeout(candidate, *address, timeout))
		{
			m_socket = candidate;
			break;
		}
		closesocket(candidate);
	}
	FreeAddrInfoW(addresses);
	return m_socket != INVALID_SOCKET;
}

bool RDSocket::listenLocal(unsigned short &port)
{
	return listen(INADDR_LOOPBACK, port);
}

bool RDSocket::listenDirect(unsigned short &port)
{
	m_socket = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
	if (m_socket != INVALID_SOCKET)
	{
		const DWORD ipv6Only = 0;
		sockaddr_in6 address{};
		address.sin6_family = AF_INET6;
		int size = sizeof(address);
		auto *endpoint = reinterpret_cast<sockaddr *>(&address);
		if (setsockopt(m_socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&ipv6Only),
			sizeof(ipv6Only)) == 0 && bind(m_socket, endpoint, size) == 0 && ::listen(m_socket, 1) == 0
			&& getsockname(m_socket, endpoint, &size) == 0)
		{
			port = ntohs(address.sin6_port);
			return true;
		}
		close();
	}
	return listen(INADDR_ANY, port);
}

bool RDSocket::listen(unsigned long ip, unsigned short &port)
{
	m_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (m_socket == INVALID_SOCKET)
		return false;
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(ip);
	int size = sizeof(address);
	if (bind(m_socket, reinterpret_cast<const sockaddr *>(&address), size) != 0
		|| ::listen(m_socket, 1) != 0
		|| getsockname(m_socket, reinterpret_cast<sockaddr *>(&address), &size) != 0)
		return false;
	port = ntohs(address.sin_port);
	return true;
}

bool RDSocket::acceptOne(const std::atomic<bool> &cancelled, RDSocket &peer, int intervals) const
{
	for (int step = 0; step < intervals && !cancelled.load(); ++step)
	{
		fd_set ready{};
		FD_SET(m_socket, &ready);
		const timeval interval{0, 500000};
		const int result = select(0, &ready, nullptr, nullptr, &interval);
		if (result < 0)
			return false;
		if (result > 0)
		{
			peer.m_socket = accept(m_socket, nullptr, nullptr);
			return peer.m_socket != INVALID_SOCKET && EnableInteractiveSending(peer.m_socket);
		}
	}
	return false;
}

bool RDSocket::write(const char *data, int count) const
{
	while (count > 0)
	{
		const int written = send(m_socket, data, count, 0);
		if (written <= 0)
			return false;
		data += written;
		count -= written;
	}
	return true;
}

int RDSocket::read(char *buffer, int count) const
{
	return recv(m_socket, buffer, count, 0);
}

unsigned long RDSocket::relayLatencyMilliseconds() const
{
	TCP_INFO_v0 stats{};
	ULONG version = 0;
	DWORD bytes = 0;
	if (WSAIoctl(m_socket, SIO_TCP_INFO, &version, sizeof(version), &stats, sizeof(stats), &bytes,
		nullptr, nullptr) != 0 || bytes < sizeof(stats) || stats.RttUs == 0)
		return 0;
	return static_cast<unsigned long>((static_cast<unsigned long long>(stats.RttUs) + 999) / 1000);
}

void RDSocket::setReadTimeout(DWORD milliseconds) const
{
	setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&milliseconds), sizeof(milliseconds));
}

void RDSocket::cancel() const
{
	if (m_socket != INVALID_SOCKET)
		shutdown(m_socket, SD_BOTH);
}

RDDirectIdentity::~RDDirectIdentity()
{
	if (m_certificate)
		CertFreeCertificateContext(m_certificate);
	if (m_provider)
	{
		CryptReleaseContext(m_provider, 0);
		HCRYPTPROV removed = 0;
		CryptAcquireContextW(&removed, m_container.c_str(), MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
			CRYPT_DELETEKEYSET | CRYPT_SILENT);
	}
}

bool RDDirectIdentity::create()
{
	GUID id{};
	wchar_t unique[40]{};
	if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, unique, ARRAYSIZE(unique)))
		return false;
	m_container = std::wstring(L"RemoteDesk-") + unique;
	if (!CryptAcquireContextW(&m_provider, m_container.c_str(), MS_ENH_RSA_AES_PROV_W,
		PROV_RSA_AES, CRYPT_NEWKEYSET | CRYPT_SILENT))
		return false;
	HCRYPTKEY key = 0;
	if (!CryptGenKey(m_provider, AT_KEYEXCHANGE, 2048 << 16, &key))
		return false;
	CryptDestroyKey(key);

	std::array<BYTE, 128> name{};
	DWORD bytes = static_cast<DWORD>(name.size());
	if (!CertStrToNameW(X509_ASN_ENCODING, L"CN=RemoteDesk Direct", CERT_X500_NAME_STR, nullptr,
		name.data(), &bytes, nullptr))
		return false;
	CERT_NAME_BLOB subject{bytes, name.data()};
	CRYPT_KEY_PROV_INFO provider{};
	provider.pwszContainerName = m_container.data();
	provider.pwszProvName = const_cast<wchar_t *>(MS_ENH_RSA_AES_PROV_W);
	provider.dwProvType = PROV_RSA_AES;
	provider.dwKeySpec = AT_KEYEXCHANGE;
	CRYPT_ALGORITHM_IDENTIFIER signature{};
	signature.pszObjId = const_cast<char *>(szOID_RSA_SHA256RSA);
	m_certificate = CertCreateSelfSignCertificate(m_provider, &subject, 0, &provider, &signature,
		nullptr, nullptr, nullptr);
	return m_certificate != nullptr;
}

PCCERT_CONTEXT RDDirectIdentity::certificate() const
{
	return m_certificate;
}

std::wstring RDDirectIdentity::fingerprint() const
{
	std::array<BYTE, 32> digest{};
	DWORD length = static_cast<DWORD>(digest.size());
	if (!m_certificate || !CryptHashCertificate2(L"SHA256", 0, nullptr, m_certificate->pbCertEncoded,
		m_certificate->cbCertEncoded, digest.data(), &length) || length != digest.size())
		return {};
	return FormatFingerprint(digest);
}

RDTlsStream::RDTlsStream(RDTransport transport)
{
	if (transport == RDTransport::Kcp)
		m_kcp = std::make_unique<RDKcpSocket>();
}

RDTlsStream::~RDTlsStream()
{
	if (m_hasContext)
		DeleteSecurityContext(&m_context);
	if (m_hasCredentials)
		FreeCredentialsHandle(&m_credentials);
}

bool RDTlsStream::connectTo(const std::wstring &address, const std::wstring &pin, std::wstring &error, DWORD timeout)
{
	std::wstring host;
	if (!connectTransport(address, host, timeout))
	{
		error = m_kcp ? L"KCP" : L"TCP";
		return false;
	}
	const SECURITY_STATUS status = handshake(host, !pin.empty(), timeout);
	if (status != SEC_E_OK)
	{
		error = L"TLS " + FormatStatus(static_cast<unsigned long>(status));
		return false;
	}
	if (!pin.empty() && !verifyPin(pin))
	{
		error = TLS_PIN_MISMATCH;
		return false;
	}
	setReadTimeout(0);
	return true;
}

bool RDTlsStream::acceptTcp(const RDSocket &listener, const std::atomic<bool> &cancelled)
{
	return listener.acceptOne(cancelled, m_socket, 9);
}

bool RDTlsStream::authenticateDirect(const RDDirectIdentity &identity)
{
	auto certificate = identity.certificate();
	if (!certificate)
		return false;
	setReadTimeout(1800);
	SCHANNEL_CRED configuration{};
	configuration.dwVersion = SCHANNEL_CRED_VERSION;
	configuration.cCreds = 1;
	configuration.paCred = &certificate;
	configuration.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
	TimeStamp expiry{};
	m_hasCredentials = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W),
		SECPKG_CRED_INBOUND, nullptr, &configuration, nullptr, nullptr, &m_credentials, &expiry) == SEC_E_OK;
	return m_hasCredentials && exchangeHandshake({}, true, 1800) == SEC_E_OK;
}

std::wstring RDTlsStream::ReadPeerFingerprint(const std::wstring &address, RDTransport transport)
{
	// This connection only reads the certificate. Application traffic requires a separate verified connection.
	RDTlsStream probe(transport);
	std::wstring host;
	std::array<BYTE, 32> digest{};
	if (!probe.connectTransport(address, host) || probe.handshake(host, true) != SEC_E_OK
		|| !probe.readPeerDigest(digest.data(), static_cast<DWORD>(digest.size())))
		return {};
	return FormatFingerprint(digest);
}

bool RDTlsStream::connectTransport(const std::wstring &address, std::wstring &host, DWORD timeout)
{
	unsigned short port = 0;
	if (!SplitAddress(address, host, port)
		|| !(m_kcp ? m_kcp->connectTo(host, port) : m_socket.connectTo(host, port, timeout ? timeout : 5000)))
		return false;
	setReadTimeout(timeout ? timeout : m_kcp ? 3500 : 10000);
	return true;
}

SECURITY_STATUS RDTlsStream::handshake(const std::wstring &host, bool pinned, DWORD timeout)
{
	SCHANNEL_CRED configuration{};
	configuration.dwVersion = SCHANNEL_CRED_VERSION;
	configuration.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
	configuration.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
	if (pinned)
		configuration.dwFlags |= SCH_CRED_MANUAL_CRED_VALIDATION;
	TimeStamp expiry{};
	SECURITY_STATUS status = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W),
		SECPKG_CRED_OUTBOUND, nullptr, &configuration, nullptr, nullptr, &m_credentials, &expiry);
	if (status != SEC_E_OK)
		return status;
	m_hasCredentials = true;
	return exchangeHandshake(host, false, timeout);
}

SECURITY_STATUS RDTlsStream::exchangeHandshake(const std::wstring &host, bool server, DWORD timeout)
{
	constexpr DWORD clientRequirements = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY
		| ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
	constexpr DWORD serverRequirements = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY
		| ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
	TimeStamp expiry{};
	const auto deadline = GetTickCount64() + timeout;
	if (server && !readEncrypted())
		return SEC_E_INTERNAL_ERROR;
	for (;;)
	{
		SecBuffer incoming[] = {{static_cast<unsigned long>(m_encrypted.size()), SECBUFFER_TOKEN, m_encrypted.data()},
			{0, SECBUFFER_EMPTY, nullptr}};
		SecBufferDesc input{SECBUFFER_VERSION, ARRAYSIZE(incoming), incoming};
		SecBuffer outgoing{0, SECBUFFER_TOKEN, nullptr};
		SecBufferDesc output{SECBUFFER_VERSION, 1, &outgoing};
		ULONG attributes = 0;
		const auto previous = m_hasContext ? &m_context : nullptr;
		const auto status = server ? AcceptSecurityContext(&m_credentials, previous, &input, serverRequirements,
			SECURITY_NATIVE_DREP, &m_context, &output, &attributes, &expiry)
			: InitializeSecurityContextW(&m_credentials, previous, const_cast<wchar_t *>(host.c_str()),
				clientRequirements, 0, SECURITY_NATIVE_DREP, previous ? &input : nullptr, 0, &m_context,
				&output, &attributes, &expiry);
		if (status == SEC_E_OK || status == SEC_I_CONTINUE_NEEDED)
			m_hasContext = true;
		if (outgoing.pvBuffer)
		{
			const bool sent = writeRaw(static_cast<const char *>(outgoing.pvBuffer),
				static_cast<int>(outgoing.cbBuffer), false);
			FreeContextBuffer(outgoing.pvBuffer);
			if (!sent)
				return SEC_E_INTERNAL_ERROR;
		}
		if (status != SEC_E_INCOMPLETE_MESSAGE)
			KeepExtra(m_encrypted, incoming[1].BufferType == SECBUFFER_EXTRA ? incoming[1].cbBuffer : 0);
		if (status == SEC_E_OK)
			return QueryContextAttributesW(&m_context, SECPKG_ATTR_STREAM_SIZES, &m_sizes);
		if (status != SEC_I_CONTINUE_NEEDED && status != SEC_E_INCOMPLETE_MESSAGE)
			return status;
		if (status == SEC_E_INCOMPLETE_MESSAGE || m_encrypted.empty())
		{
			if (timeout)
			{
				const auto now = GetTickCount64();
				if (now >= deadline)
					return SEC_E_INTERNAL_ERROR;
				setReadTimeout(static_cast<DWORD>(deadline - now));
			}
			if (!readEncrypted())
				return SEC_E_INTERNAL_ERROR;
		}
	}
}

bool RDTlsStream::readPeerDigest(BYTE *digest, DWORD size)
{
	PCCERT_CONTEXT certificate = nullptr;
	if (QueryContextAttributesW(&m_context, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &certificate) != SEC_E_OK
		|| !certificate)
		return false;
	DWORD length = size;
	const BOOL hashed = CryptHashCertificate2(L"SHA256", 0, nullptr, certificate->pbCertEncoded,
		certificate->cbCertEncoded, digest, &length);
	CertFreeCertificateContext(certificate);
	return hashed && length == size;
}

bool RDTlsStream::verifyPin(const std::wstring &pin)
{
	std::array<BYTE, 32> digest{};
	if (pin.size() != digest.size() * 2 || !readPeerDigest(digest.data(), static_cast<DWORD>(digest.size())))
		return false;
	unsigned int differences = 0;
	for (size_t index = 0; index < digest.size(); ++index)
	{
		const int upper = HexValue(pin[index * 2]);
		const int lower = HexValue(pin[index * 2 + 1]);
		if (upper < 0 || lower < 0)
			return false;
		differences |= digest[index] ^ static_cast<unsigned int>((upper << 4) | lower);
	}
	return differences == 0;
}

bool RDTlsStream::readEncrypted()
{
	std::array<char, 16384> buffer{};
	const int capacity = static_cast<int>(buffer.size());
	const int count = m_kcp ? m_kcp->read(buffer.data(), capacity) : m_socket.read(buffer.data(), capacity);
	if (count <= 0 || m_encrypted.size() + count > MAX_ENCRYPTED_BUFFER)
		return false;
	m_encrypted.insert(m_encrypted.end(), buffer.data(), buffer.data() + count);
	return true;
}

bool RDTlsStream::decrypt()
{
	for (;;)
	{
		if (m_encrypted.empty() && !readEncrypted())
			return false;
		SecBuffer blocks[] = {{static_cast<unsigned long>(m_encrypted.size()), SECBUFFER_DATA, m_encrypted.data()},
			{0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}};
		SecBufferDesc message{SECBUFFER_VERSION, ARRAYSIZE(blocks), blocks};
		const auto status = DecryptMessage(&m_context, &message, 0, nullptr);
		if (status == SEC_E_INCOMPLETE_MESSAGE)
		{
			if (!readEncrypted())
				return false;
			continue;
		}
		if (status != SEC_E_OK)
			return false;
		unsigned long extra = 0;
		for (const auto &block : blocks)
		{
			if (block.BufferType == SECBUFFER_DATA && block.cbBuffer > 0)
			{
				const auto *data = static_cast<const char *>(block.pvBuffer);
				m_plain.assign(data, data + block.cbBuffer);
			}
			else if (block.BufferType == SECBUFFER_EXTRA)
			{
				extra = block.cbBuffer;
			}
		}
		KeepExtra(m_encrypted, extra);
		if (!m_plain.empty())
			return true;
	}
}

int RDTlsStream::read(char *data, int capacity)
{
	if (m_offset == m_plain.size())
	{
		m_plain.clear();
		m_offset = 0;
		if (!decrypt())
			return 0;
	}
	const int count = static_cast<int>(std::min(static_cast<size_t>(capacity), m_plain.size() - m_offset));
	std::memcpy(data, m_plain.data() + m_offset, count);
	m_offset += count;
	return count;
}

bool RDTlsStream::readLine(std::string &line)
{
	line.clear();
	char byte = 0;
	while (line.size() < MAX_LINE && read(&byte, 1) == 1)
	{
		if (byte == '\n')
			return true;
		line.push_back(byte);
	}
	return false;
}

bool RDTlsStream::write(const char *data, int count)
{
	return writeEncrypted(data, count, false);
}

bool RDTlsStream::writeEncrypted(const char *data, int count, bool closing)
{
	const size_t allocation = m_sizes.cbHeader + m_sizes.cbMaximumMessage + m_sizes.cbTrailer;
	std::vector<char> buffer(allocation);
	while (count > 0)
	{
		const unsigned long chunk = std::min(static_cast<unsigned long>(count), m_sizes.cbMaximumMessage);
		char *payload = buffer.data() + m_sizes.cbHeader;
		std::memcpy(payload, data, chunk);
		SecBuffer blocks[] = {{m_sizes.cbHeader, SECBUFFER_STREAM_HEADER, buffer.data()},
			{chunk, SECBUFFER_DATA, payload}, {m_sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, payload + chunk},
			{0, SECBUFFER_EMPTY, nullptr}};
		SecBufferDesc message{SECBUFFER_VERSION, ARRAYSIZE(blocks), blocks};
		if (EncryptMessage(&m_context, 0, &message, 0) != SEC_E_OK)
			return false;
		const int encryptedSize = static_cast<int>(blocks[0].cbBuffer + blocks[1].cbBuffer + blocks[2].cbBuffer);
		if (!writeRaw(buffer.data(), encryptedSize, closing))
			return false;
		data += chunk;
		count -= static_cast<int>(chunk);
	}
	return true;
}

bool RDTlsStream::writeLine(const std::string &line)
{
	const auto frame = line + "\n";
	return frame.size() < MAX_LINE && write(frame.data(), static_cast<int>(frame.size()));
}

bool RDTlsStream::readExact(char *data, int count)
{
	while (count > 0)
	{
		const int received = read(data, count);
		if (received <= 0)
			return false;
		data += received;
		count -= received;
	}
	return true;
}

int RDTlsStream::readData(char *data, int capacity)
{
	if (!m_kcp)
		return read(data, capacity);
	while (m_dataRemaining == 0)
	{
		unsigned short length = 0;
		if (!readExact(reinterpret_cast<char *>(&length), sizeof(length)))
			return 0;
		m_dataRemaining = ntohs(length);
		if (m_dataRemaining > MAX_DATA_FRAME)
			return 0;
		if (m_dataRemaining == 0 && !writeFrame(nullptr, 0))
			return 0;
	}
	const int received = read(data, std::min(capacity, m_dataRemaining));
	m_dataRemaining -= received;
	return received;
}

bool RDTlsStream::writeFrame(const char *data, int count)
{
	const unsigned short header = htons(static_cast<unsigned short>(count));
	std::vector<char> frame(sizeof(header) + count);
	std::memcpy(frame.data(), &header, sizeof(header));
	if (count > 0)
		std::memcpy(frame.data() + sizeof(header), data, count);
	std::lock_guard<std::mutex> lock(m_dataWriteMutex);
	return !m_dataEnded && write(frame.data(), static_cast<int>(frame.size()));
}

bool RDTlsStream::writeData(const char *data, int count)
{
	if (!m_kcp)
		return write(data, count);
	return count <= MAX_DATA_FRAME && writeFrame(data, count);
}

void RDTlsStream::endData()
{
	if (!m_kcp)
		return;
	std::unique_lock<std::mutex> lock(m_dataWriteMutex, std::try_to_lock);
	if (!lock || m_dataEnded)
		return;
	m_dataEnded = true;
	const unsigned short header = htons(END_DATA);
	const bool sent = writeEncrypted(reinterpret_cast<const char *>(&header), sizeof(header), true);
	lock.unlock();
	if (sent)
		m_kcp->drain();
}

unsigned long RDTlsStream::relayLatencyMilliseconds() const
{
	return m_kcp ? m_kcp->relayLatencyMilliseconds() : m_socket.relayLatencyMilliseconds();
}

void RDTlsStream::setDataTimeout() const
{
	setReadTimeout(m_kcp ? 40000 : 0);
}

bool RDTlsStream::writeRaw(const char *data, int count, bool closing)
{
	return m_kcp ? m_kcp->write(data, count, closing) : m_socket.write(data, count);
}

void RDTlsStream::setReadTimeout(DWORD milliseconds) const
{
	if (m_kcp)
		m_kcp->setReadTimeout(milliseconds);
	else
		m_socket.setReadTimeout(milliseconds);
}

void RDTlsStream::cancel() const
{
	if (m_kcp)
		m_kcp->cancel();
	else
		m_socket.cancel();
}

std::string ToUtf8(const std::wstring &value)
{
	const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
		static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
	if (count <= 0)
		return {};
	std::string converted(count, '\0');
	WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
		converted.data(), count, nullptr, nullptr);
	return converted;
}

std::wstring FromUtf8(const std::string &value)
{
	const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
		static_cast<int>(value.size()), nullptr, 0);
	if (count <= 0)
		return {};
	std::wstring converted(count, L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
		converted.data(), count);
	return converted;
}

std::string EncodeField(const std::string &value)
{
	DWORD size = 0;
	const auto *bytes = reinterpret_cast<const BYTE *>(value.data());
	constexpr DWORD format = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
	if (!CryptBinaryToStringA(bytes, static_cast<DWORD>(value.size()), format, nullptr, &size))
		return {};
	std::string result(size, '\0');
	if (!CryptBinaryToStringA(bytes, static_cast<DWORD>(value.size()), format, result.data(), &size))
		return {};
	result.resize(size);
	std::replace(result.begin(), result.end(), '+', '-');
	std::replace(result.begin(), result.end(), '/', '_');
	const auto padding = result.find_first_of("=\0", 0, 2);
	if (padding != std::string::npos)
		result.resize(padding);
	return result;
}

std::string DecodeField(const std::string &value)
{
	std::string input = value;
	std::replace(input.begin(), input.end(), '-', '+');
	std::replace(input.begin(), input.end(), '_', '/');
	input.append((4 - input.size() % 4) % 4, '=');
	DWORD size = 0;
	if (!CryptStringToBinaryA(input.data(), static_cast<DWORD>(input.size()), CRYPT_STRING_BASE64,
		nullptr, &size, nullptr, nullptr))
		return {};
	std::string result(size, '\0');
	if (!CryptStringToBinaryA(input.data(), static_cast<DWORD>(input.size()), CRYPT_STRING_BASE64,
		reinterpret_cast<BYTE *>(result.data()), &size, nullptr, nullptr))
		return {};
	result.resize(size);
	return result;
}

std::wstring ReadEnvironment(const wchar_t *name)
{
	const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
	if (needed == 0 || needed > 32768)
		return {};
	std::wstring value(needed, L'\0');
	const DWORD size = GetEnvironmentVariableW(name, value.data(), needed);
	if (size == 0 || size >= needed)
		return {};
	value.resize(size);
	return value;
}

} // namespace rd
