// File: kcpsocket.h
// Author: Codex, 2026-12-03
// Purpose: Ordered KCP stream over a connected Windows UDP socket.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_KCPSOCKET_H__
#define __REMOTEDESK_KCPSOCKET_H__

#include <winsock2.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

struct IKCPCB;

namespace rd
{

class RDKcpSocket
{
public:
	RDKcpSocket() = default;
	~RDKcpSocket();
	bool connectTo(const std::wstring &host, unsigned short port);
	bool write(const char *data, int count, bool closing);
	int read(char *buffer, int count);
	unsigned long relayLatencyMilliseconds() const;
	void setReadTimeout(DWORD milliseconds);
	void cancel();
	void drain();

private:
	RDKcpSocket(const RDKcpSocket &) = delete;
	RDKcpSocket &operator=(const RDKcpSocket &) = delete;
	static int SendPacket(const char *data, int count, IKCPCB *session, void *user);
	void pump();
	bool receivePackets();

	static constexpr int MTU = 1200;
	static constexpr int WINDOW_SIZE = 512;
	SOCKET m_socket = INVALID_SOCKET;
	IKCPCB *m_session = nullptr;
	std::thread m_worker;
	std::mutex m_mutex;
	std::atomic<unsigned long> m_relayLatencyMilliseconds{0};
	std::condition_variable m_notify;
	bool m_cancelled = false;
	DWORD m_readTimeout = 0;
	std::array<char, MTU> m_received{};
	int m_receivedSize = 0;
	int m_receivedOffset = 0;
};

} // namespace rd

#endif // __REMOTEDESK_KCPSOCKET_H__
