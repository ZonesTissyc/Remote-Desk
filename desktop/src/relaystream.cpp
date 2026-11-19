// File: relaystream.cpp
// Author: Codex, 2026-11-18
// Purpose: Native Windows TCP and authenticated TLS streams.
// Copyright: Remote Desk project contributors.

#include "relaystream.h"

#include <schannel.h>
#include <wincrypt.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>

namespace rd
{
namespace
{

constexpr size_t MAX_ENCRYPTED_BUFFER = 256 * 1024;
constexpr size_t MAX_LINE = 32 * 1024;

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

bool ConnectWithTimeout(SOCKET socket, const ADDRINFOW &address)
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
		const timeval timeout{5, 0};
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

} // namespace

RDSocket::~RDSocket()
{
	if (m_socket != INVALID_SOCKET)
		closesocket(m_socket);
}

bool RDSocket::connectTo(const std::wstring &host, unsigned short port)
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
		if (ConnectWithTimeout(candidate, *address))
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
	m_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (m_socket == INVALID_SOCKET)
		return false;
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int size = sizeof(address);
	if (bind(m_socket, reinterpret_cast<const sockaddr *>(&address), size) != 0
		|| listen(m_socket, 1) != 0
		|| getsockname(m_socket, reinterpret_cast<sockaddr *>(&address), &size) != 0)
		return false;
	port = ntohs(address.sin_port);
	return true;
}

bool RDSocket::acceptOne(const std::atomic<bool> &cancelled, RDSocket &peer) const
{
	for (int step = 0; step < 40 && !cancelled.load(); ++step)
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
			return peer.m_socket != INVALID_SOCKET;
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

void RDSocket::setReadTimeout(DWORD milliseconds) const
{
	setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&milliseconds), sizeof(milliseconds));
}

void RDSocket::cancel() const
{
	if (m_socket != INVALID_SOCKET)
		shutdown(m_socket, SD_BOTH);
}

RDTlsStream::~RDTlsStream()
{
	if (m_hasContext)
		DeleteSecurityContext(&m_context);
	if (m_hasCredentials)
		FreeCredentialsHandle(&m_credentials);
}

bool RDTlsStream::connectTo(const std::wstring &address, const std::wstring &pin, std::wstring &error)
{
	std::wstring host;
	unsigned short port = 0;
	if (!SplitAddress(address, host, port) || !m_socket.connectTo(host, port))
	{
		error = L"TCP";
		return false;
	}
	m_socket.setReadTimeout(10000);
	const SECURITY_STATUS status = handshake(host, !pin.empty());
	if (status != SEC_E_OK)
	{
		error = L"TLS " + FormatStatus(static_cast<unsigned long>(status));
		return false;
	}
	if (!pin.empty() && !verifyPin(pin))
	{
		error = L"TLS fingerprint";
		return false;
	}
	m_socket.setReadTimeout(0);
	return true;
}

SECURITY_STATUS RDTlsStream::handshake(const std::wstring &host, bool pinned)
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

	const DWORD requirements = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY
		| ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
	for (;;)
	{
		SecBuffer incoming[] = {{static_cast<unsigned long>(m_encrypted.size()), SECBUFFER_TOKEN, m_encrypted.data()},
			{0, SECBUFFER_EMPTY, nullptr}};
		SecBufferDesc input{SECBUFFER_VERSION, ARRAYSIZE(incoming), incoming};
		SecBuffer outgoing{0, SECBUFFER_TOKEN, nullptr};
		SecBufferDesc output{SECBUFFER_VERSION, 1, &outgoing};
		ULONG attributes = 0;
		status = InitializeSecurityContextW(&m_credentials, m_hasContext ? &m_context : nullptr,
			const_cast<wchar_t *>(host.c_str()), requirements, 0, SECURITY_NATIVE_DREP,
			m_hasContext ? &input : nullptr, 0, &m_context, &output, &attributes, &expiry);
		if (status == SEC_E_OK || status == SEC_I_CONTINUE_NEEDED)
			m_hasContext = true;
		if (outgoing.pvBuffer)
		{
			const bool sent = m_socket.write(static_cast<const char *>(outgoing.pvBuffer),
				static_cast<int>(outgoing.cbBuffer));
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
		if ((status == SEC_E_INCOMPLETE_MESSAGE || m_encrypted.empty()) && !readEncrypted())
			return SEC_E_INTERNAL_ERROR;
	}
}

bool RDTlsStream::verifyPin(const std::wstring &pin)
{
	std::array<BYTE, 32> digest{};
	if (pin.size() != digest.size() * 2)
		return false;
	PCCERT_CONTEXT certificate = nullptr;
	if (QueryContextAttributesW(&m_context, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &certificate) != SEC_E_OK
		|| !certificate)
		return false;
	DWORD length = static_cast<DWORD>(digest.size());
	const BOOL hashed = CryptHashCertificate2(L"SHA256", 0, nullptr, certificate->pbCertEncoded,
		certificate->cbCertEncoded, digest.data(), &length);
	CertFreeCertificateContext(certificate);
	if (!hashed || length != digest.size())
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
	const int count = m_socket.read(buffer.data(), static_cast<int>(buffer.size()));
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
		if (EncryptMessage(&m_context, 0, &message, 0) != SEC_E_OK
			|| !m_socket.write(buffer.data(), static_cast<int>(blocks[0].cbBuffer + blocks[1].cbBuffer + blocks[2].cbBuffer)))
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

void RDTlsStream::setReadTimeout(DWORD milliseconds) const
{
	m_socket.setReadTimeout(milliseconds);
}

void RDTlsStream::cancel() const
{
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
