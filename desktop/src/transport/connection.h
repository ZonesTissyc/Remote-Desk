// File: connection.h
// Author: Codex, 2026-11-18
// Purpose: Sharing registration and per-viewer relay connections.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_CONNECTION_H__
#define __REMOTEDESK_CONNECTION_H__

#include "relaystream.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace rd
{

constexpr UINT TRANSPORT_EVENT = WM_APP + 2;

enum class RDTransportState
{
	Registered,
	TryingDirect,
	ViewerReady,
	CertificateConfirmation,
	Failed,
	Ended
};

struct RDTransportEvent
{
	RDTransportState m_state = RDTransportState::Ended;
	unsigned int m_generation = 0;
	std::wstring m_value;
	RDTransport m_transport = RDTransport::Tcp;
	bool m_direct = false;
};

enum class RDTransportPreference
{
	Automatic,
	Tcp,
	Kcp
};

struct RDConnectionSettings
{
	std::wstring m_address;
	std::wstring m_apiKey;
	std::wstring m_fingerprint;
	RDTransportPreference m_transport = RDTransportPreference::Automatic;
};

class RDConnection
{
public:
	RDConnection(HWND window, unsigned int generation, const RDConnectionSettings &settings, bool allowDirect);
	~RDConnection();
	void registerShare(const std::wstring &invitation, const std::wstring &listenAddress, unsigned short port);
	void joinShare(const std::wstring &pairingCode);
	unsigned long relayLatencyMilliseconds();
	void cancel();

private:
	RDConnection(const RDConnection &) = delete;
	RDConnection &operator=(const RDConnection &) = delete;
	void runSharer(const std::wstring &invitation, const std::wstring &listenAddress, unsigned short port);
	void runViewer(const std::wstring &pairingCode);
	void heartbeat(RDTlsStream &control);
	std::shared_ptr<RDTlsStream> createRelay(RDTransport transport, std::wstring &error);
	bool joinRelay(const std::wstring &pairingCode, std::shared_ptr<RDTlsStream> &relay,
		std::string &response, RDTransport &transport, std::wstring &error);
	std::shared_ptr<RDTlsStream> tryDirect(const std::wstring &pairingCode, std::shared_ptr<RDTlsStream> &guard,
		std::string &invitation);
	void reportRelayFailure(RDTransport transport, const std::wstring &error);
	void post(RDTransportState state, const std::wstring &value = {}, RDTransport transport = RDTransport::Tcp,
		bool direct = false);

	HWND m_window = nullptr;
	unsigned int m_generation = 0;
	RDConnectionSettings m_settings;
	const bool m_allowDirect;
	std::thread m_worker;
	std::atomic<bool> m_cancelled{false};
	std::mutex m_mutex;
	std::condition_variable m_notify;
	std::shared_ptr<RDTlsStream> m_relay;
	std::shared_ptr<RDTlsStream> m_direct;
	std::shared_ptr<RDSocket> m_local;
};

} // namespace rd

#endif // __REMOTEDESK_CONNECTION_H__
