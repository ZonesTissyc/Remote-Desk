// File: kcpsocket.cpp
// Author: Codex, 2026-12-03
// Purpose: Own the UDP socket, KCP update loop and bounded send queue.
// Copyright: Remote Desk project contributors.

#include "kcpsocket.h"

#include <windows.h>
#include <bcrypt.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "ikcp.h"

namespace rd
{
namespace
{

void UpdateKcp(IKCPCB *session, bool flush)
{
	const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
	const auto now = static_cast<IUINT32>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
	const bool needsFlush = flush && ikcp_check(session, now) != now;
	ikcp_update(session, now);
	// Do not wait for the next timer tick to send queued data or ACK a received batch.
	if (needsFlush)
		ikcp_flush(session);
}

SOCKET OpenDatagramSocket(const std::wstring &host, unsigned short port)
{
	ADDRINFOW hints{};
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_protocol = IPPROTO_UDP;
	ADDRINFOW *addresses = nullptr;
	if (GetAddrInfoW(host.c_str(), std::to_wstring(port).c_str(), &hints, &addresses) != 0)
		return INVALID_SOCKET;
	SOCKET connected = INVALID_SOCKET;
	for (auto *address = addresses; address; address = address->ai_next)
	{
		const SOCKET candidate = socket(address->ai_family, SOCK_DGRAM, IPPROTO_UDP);
		if (candidate == INVALID_SOCKET)
			continue;
		u_long nonblocking = 1;
		if (::connect(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0
			&& ioctlsocket(candidate, FIONBIO, &nonblocking) == 0)
		{
			// The advertised KCP window can deliver more than the default UDP queue in one burst.
			constexpr int bufferSize = 2 * 1024 * 1024;
			const auto *option = reinterpret_cast<const char *>(&bufferSize);
			setsockopt(candidate, SOL_SOCKET, SO_RCVBUF, option, sizeof(bufferSize));
			setsockopt(candidate, SOL_SOCKET, SO_SNDBUF, option, sizeof(bufferSize));
			connected = candidate;
			break;
		}
		closesocket(candidate);
	}
	FreeAddrInfoW(addresses);
	return connected;
}

} // namespace

RDKcpSocket::~RDKcpSocket()
{
	cancel();
	if (m_worker.joinable())
		m_worker.join();
	if (m_session)
		ikcp_release(m_session);
	if (m_socket != INVALID_SOCKET)
		closesocket(m_socket);
}

bool RDKcpSocket::connectTo(const std::wstring &host, unsigned short port)
{
	IUINT32 conversation = 0;
	if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&conversation),
		sizeof(conversation), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
		return false;
	m_socket = OpenDatagramSocket(host, port);
	if (m_socket == INVALID_SOCKET)
		return false;
	m_session = ikcp_create(conversation, this);
	if (!m_session || ikcp_setmtu(m_session, MTU) != 0)
		return false;
	m_session->stream = 1;
	ikcp_wndsize(m_session, WINDOW_SIZE, WINDOW_SIZE);
	ikcp_nodelay(m_session, 1, 10, 2, 0);
	ikcp_setoutput(m_session, SendPacket);
	m_worker = std::thread(&RDKcpSocket::pump, this);
	return true;
}

int RDKcpSocket::SendPacket(const char *data, int count, IKCPCB *, void *user)
{
	const auto *socket = static_cast<const RDKcpSocket *>(user);
	return send(socket->m_socket, data, count, 0);
}

void RDKcpSocket::pump()
{
	for (;;)
	{
		fd_set readable{};
		FD_SET(m_socket, &readable);
		const timeval interval{0, 10000};
		const int ready = select(0, &readable, nullptr, nullptr, &interval);
		std::lock_guard<std::mutex> lock(m_mutex);
		const auto previousRto = m_session->rx_rto;
		if (m_cancelled || ready == SOCKET_ERROR || (ready > 0 && !receivePackets()))
			break;
		// A sub-millisecond acknowledgement can update the timeout while the integer RTT is still zero.
		if (m_session->rx_srtt > 0 || m_session->rx_rto != previousRto)
		{
			const auto latency = static_cast<unsigned long>(std::max<IINT32>(1, m_session->rx_srtt));
			m_relayLatencyMilliseconds.store(latency, std::memory_order_relaxed);
		}
		UpdateKcp(m_session, ready > 0);
		if (m_session->state == static_cast<IUINT32>(-1))
			break;
		m_notify.notify_all();
	}
	cancel();
}

bool RDKcpSocket::receivePackets()
{
	std::array<char, MTU> datagram{};
	for (int packet = 0; packet < 128; ++packet)
	{
		const int received = recv(m_socket, datagram.data(), static_cast<int>(datagram.size()), 0);
		if (received == SOCKET_ERROR)
		{
			const int error = WSAGetLastError();
			if (error == WSAEMSGSIZE)
				continue;
			return error == WSAEWOULDBLOCK;
		}
		if (received > 0)
			ikcp_input(m_session, datagram.data(), received);
	}
	return true;
}

bool RDKcpSocket::write(const char *data, int count, bool closing)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	const bool ready = closing || m_notify.wait_for(lock, std::chrono::seconds(15), [this] {
		return m_cancelled || ikcp_waitsnd(m_session) < WINDOW_SIZE;
	});
	if (!ready || m_cancelled || ikcp_send(m_session, data, count) != count)
		return false;
	UpdateKcp(m_session, true);
	return true;
}

int RDKcpSocket::read(char *buffer, int count)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	const auto ready = [this] {
		return m_cancelled || m_receivedOffset < m_receivedSize || ikcp_peeksize(m_session) > 0;
	};
	if (m_readTimeout)
	{
		if (!m_notify.wait_for(lock, std::chrono::milliseconds(m_readTimeout), ready))
			return 0;
	}
	else
	{
		m_notify.wait(lock, ready);
	}
	if (m_cancelled)
		return 0;
	if (m_receivedOffset == m_receivedSize)
	{
		m_receivedSize = ikcp_recv(m_session, m_received.data(), static_cast<int>(m_received.size()));
		m_receivedOffset = 0;
		if (m_receivedSize <= 0)
			return 0;
	}
	const int copied = std::min(count, m_receivedSize - m_receivedOffset);
	std::memcpy(buffer, m_received.data() + m_receivedOffset, copied);
	m_receivedOffset += copied;
	return copied;
}

unsigned long RDKcpSocket::relayLatencyMilliseconds() const
{
	return m_relayLatencyMilliseconds.load(std::memory_order_relaxed);
}

void RDKcpSocket::setReadTimeout(DWORD milliseconds)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_readTimeout = milliseconds;
}

void RDKcpSocket::cancel()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_cancelled = true;
	m_notify.notify_all();
}

void RDKcpSocket::drain()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	m_notify.wait_for(lock, std::chrono::milliseconds(350), [this] {
		return m_cancelled || ikcp_waitsnd(m_session) == 0;
	});
}

} // namespace rd
