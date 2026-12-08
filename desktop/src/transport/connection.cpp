// File: connection.cpp
// Author: Codex, 2026-11-18
// Purpose: Sharing registration and per-viewer relay connections.
// Copyright: Remote Desk project contributors.

#include "connection.h"

#include <algorithm>
#include <array>
#include <chrono>

#include "session/screen.h"

namespace rd
{
namespace
{

void Bridge(RDTlsStream &relay, RDSocket &local)
{
	std::thread downstream([&] {
		std::array<char, 16384> buffer{};
		int size = 0;
		while ((size = relay.readData(buffer.data(), static_cast<int>(buffer.size()))) > 0)
		{
			if (!local.write(buffer.data(), size))
				break;
		}
		local.cancel();
		relay.cancel();
	});
	std::array<char, 16384> buffer{};
	int size = 0;
	while ((size = local.read(buffer.data(), static_cast<int>(buffer.size()))) > 0)
	{
		if (!relay.writeData(buffer.data(), size))
			break;
	}
	if (size <= 0)
		relay.endData();
	relay.cancel();
	local.cancel();
	downstream.join();
}

bool StartsWith(const std::string &message, const char *prefix)
{
	return message.rfind(prefix, 0) == 0;
}

std::wstring RemoteError(const std::string &response)
{
	return StartsWith(response, "ERR ") ? FromUtf8(response.substr(4)) : L"relay_closed";
}

class RDAttachment
{
public:
	RDAttachment() = default;

	~RDAttachment()
	{
		cancel();
		if (m_thread.joinable())
			m_thread.join();
	}

	void launch(const RDConnectionSettings &settings, const std::string &offer, const std::wstring &listenAddress,
		unsigned short port)
	{
		m_thread = std::thread([this, settings, offer, listenAddress, port] {
			run(settings, offer, listenAddress, port);
			m_done.store(true);
		});
	}

	void cancel()
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		m_cancelled = true;
		if (m_relay)
			m_relay->cancel();
		if (m_local)
			m_local->cancel();
	}

	bool isDone() const
	{
		return m_done.load();
	}

private:
	void run(const RDConnectionSettings &settings, const std::string &offer, const std::wstring &listenAddress,
		unsigned short port)
	{
		auto local = std::make_shared<RDSocket>();
		if (!local->connectTo(listenAddress, port))
			return;
		const bool useKcp = offer.size() > 4 && offer.compare(offer.size() - 4, 4, " KCP") == 0;
		const auto token = useKcp ? offer.substr(0, offer.size() - 4) : offer;
		auto stream = std::make_shared<RDTlsStream>(useKcp ? RDTransport::Kcp : RDTransport::Tcp);
		std::wstring error;
		if (!stream->connectTo(settings.m_address, settings.m_fingerprint, error))
			return;
		{
			std::lock_guard<std::mutex> guard(m_mutex);
			if (m_cancelled)
				return;
			m_local = local;
			m_relay = stream;
		}
		stream->setReadTimeout(12000);
		std::string response;
		if (!stream->writeLine("RD1 ATTACH " + token) || !stream->readLine(response) || response != "OK")
			return;
		stream->setDataTimeout();
		Bridge(*stream, *local);
	}

	std::thread m_thread;
	std::mutex m_mutex;
	bool m_cancelled = false;
	std::atomic<bool> m_done{false};
	std::shared_ptr<RDTlsStream> m_relay;
	std::shared_ptr<RDSocket> m_local;
};

} // namespace

RDConnection::RDConnection(HWND window, unsigned int generation, const RDConnectionSettings &settings)
	: m_window(window), m_generation(generation), m_settings(settings)
{
}

RDConnection::~RDConnection()
{
	cancel();
	if (m_worker.joinable())
		m_worker.join();
}

void RDConnection::registerShare(const std::wstring &invitation, const std::wstring &listenAddress,
	unsigned short port)
{
	m_worker = std::thread([this, invitation, listenAddress, port] { runSharer(invitation, listenAddress, port); });
}

void RDConnection::joinShare(const std::wstring &pairingCode)
{
	m_worker = std::thread([this, pairingCode] { runViewer(pairingCode); });
}

unsigned long RDConnection::relayLatencyMilliseconds()
{
	std::shared_ptr<RDTlsStream> relay;
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		relay = m_relay;
	}
	return relay ? relay->relayLatencyMilliseconds() : 0;
}

void RDConnection::cancel()
{
	std::shared_ptr<RDTlsStream> relay;
	std::shared_ptr<RDSocket> local;
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		m_cancelled.store(true);
		relay = m_relay;
		local = m_local;
	}
	if (relay)
	{
		if (local)
			relay->endData();
		relay->cancel();
	}
	if (local)
		local->cancel();
	m_notify.notify_all();
}

void RDConnection::post(RDTransportState state, const std::wstring &value, RDTransport transport)
{
	if (m_cancelled.load())
		return;
	auto event = std::make_unique<RDTransportEvent>();
	event->m_state = state;
	event->m_generation = m_generation;
	event->m_value = value;
	event->m_transport = transport;
	if (PostMessageW(m_window, TRANSPORT_EVENT, 0, reinterpret_cast<LPARAM>(event.get())))
		event.release();
}

std::shared_ptr<RDTlsStream> RDConnection::createRelay(RDTransport transport, std::wstring &error)
{
	if (m_cancelled.load())
		return nullptr;
	auto relay = std::make_shared<RDTlsStream>(transport);
	if (!relay->connectTo(m_settings.m_address, m_settings.m_fingerprint, error))
		return nullptr;
	std::lock_guard<std::mutex> guard(m_mutex);
	if (m_cancelled.load())
		return nullptr;
	m_relay = relay;
	return relay;
}

void RDConnection::reportRelayFailure(RDTransport transport, const std::wstring &error)
{
	if (error == TLS_UNTRUSTED && m_settings.m_fingerprint.empty() && !m_cancelled.load())
	{
		const auto fingerprint = RDTlsStream::ReadPeerFingerprint(m_settings.m_address, transport);
		if (!fingerprint.empty())
		{
			post(RDTransportState::CertificateConfirmation, fingerprint);
			return;
		}
	}
	post(RDTransportState::Failed, error);
}

void RDConnection::heartbeat(RDTlsStream &control)
{
	for (;;)
	{
		std::unique_lock<std::mutex> guard(m_mutex);
		if (m_notify.wait_for(guard, std::chrono::seconds(25), [this] { return m_cancelled.load(); }))
			return;
		guard.unlock();
		if (!control.writeLine("PING"))
		{
			control.cancel();
			return;
		}
	}
}

void RDConnection::runSharer(const std::wstring &invitation, const std::wstring &listenAddress,
	unsigned short port)
{
	wchar_t host[256]{};
	DWORD length = ARRAYSIZE(host);
	if (!GetComputerNameW(host, &length))
	{
		post(RDTransportState::Failed, L"hostname");
		return;
	}
	const auto registration = "RD1 REGISTER " + ToUtf8(m_settings.m_apiKey) + " "
		+ EncodeField(ToUtf8(host)) + " " + EncodeField(ToUtf8(invitation));
	std::wstring error;
	auto relay = createRelay(RDTransport::Tcp, error);
	if (!relay)
	{
		reportRelayFailure(RDTransport::Tcp, error);
		return;
	}
	std::string response;
	relay->setReadTimeout(15000);
	bool registered = relay->writeLine(registration + " KCP") && relay->readLine(response);
	if (registered && response == "ERR protocol")
	{
		relay = createRelay(RDTransport::Tcp, error);
		if (!relay)
		{
			reportRelayFailure(RDTransport::Tcp, error);
			return;
		}
		response.clear();
		relay->setReadTimeout(15000);
		registered = relay->writeLine(registration) && relay->readLine(response);
	}
	if (!registered || !StartsWith(response, "OK "))
	{
		post(RDTransportState::Failed, RemoteError(response));
		return;
	}
	relay->setReadTimeout(0);
	post(RDTransportState::Registered, FromUtf8(response.substr(3)));
	std::thread keepAlive([&] { heartbeat(*relay); });
	std::vector<std::unique_ptr<RDAttachment>> viewers;
	while (!m_cancelled.load() && relay->readLine(response))
	{
		if (!StartsWith(response, "OFFER "))
			break;
		viewers.erase(std::remove_if(viewers.begin(), viewers.end(), [](const auto &viewer) {
			return viewer->isDone();
		}), viewers.end());
		auto viewer = std::make_unique<RDAttachment>();
		viewer->launch(m_settings, response.substr(6), listenAddress, port);
		viewers.push_back(std::move(viewer));
	}
	post(RDTransportState::Ended);
	cancel();
	for (const auto &viewer : viewers)
		viewer->cancel();
	keepAlive.join();
}

bool RDConnection::joinRelay(const std::wstring &pairingCode, std::shared_ptr<RDTlsStream> &relay,
	std::string &response, RDTransport &transport, std::wstring &error)
{
	const auto join = "RD1 JOIN " + ToUtf8(m_settings.m_apiKey) + " " + ToUtf8(pairingCode);
	const auto request = [&](RDTransport mode, const std::string &command, DWORD timeout) {
		transport = mode;
		response.clear();
		error.clear();
		relay = createRelay(mode, error);
		if (!relay)
			return false;
		relay->setReadTimeout(timeout);
		if (!relay->writeLine(command) || !relay->readLine(response))
		{
			response.clear();
			return false;
		}
		return true;
	};
	const auto preference = m_settings.m_transport;
	if (preference == RDTransportPreference::Tcp)
		return request(RDTransport::Tcp, join, 18000) && StartsWith(response, "OK ");
	if (preference == RDTransportPreference::Automatic && !request(RDTransport::Tcp, join + " AUTO", 18000))
		return false;
	if (preference == RDTransportPreference::Kcp || response == "USE KCP")
	{
		const auto command = preference == RDTransportPreference::Kcp ? join + " KCP" : join;
		if (request(RDTransport::Kcp, command, 14000) && StartsWith(response, "OK "))
			return true;
		if (error == TLS_UNTRUSTED || error == TLS_PIN_MISMATCH)
			return false;
		if (!response.empty() && response != "ERR timeout" && response != "ERR transport"
			&& response != "ERR protocol")
			return false;
		if (!request(RDTransport::Tcp, join, 18000))
			return false;
	}
	else if (response == "ERR protocol" && !request(RDTransport::Tcp, join, 18000))
	{
		return false;
	}
	return StartsWith(response, "OK ");
}

void RDConnection::runViewer(const std::wstring &pairingCode)
{
	RDSocket listener;
	unsigned short port = 0;
	if (!listener.listenLocal(port))
	{
		post(RDTransportState::Failed, L"listener");
		return;
	}
	std::shared_ptr<RDTlsStream> relay;
	std::string response;
	std::wstring error;
	RDTransport transport = RDTransport::Tcp;
	if (!joinRelay(pairingCode, relay, response, transport, error))
	{
		reportRelayFailure(transport, error.empty() ? RemoteError(response) : error);
		return;
	}
	const auto invitation = RedirectInvitation(FromUtf8(DecodeField(response.substr(3))), port);
	if (invitation.empty())
	{
		post(RDTransportState::Failed, L"invitation");
		return;
	}
	relay->setDataTimeout();
	post(RDTransportState::ViewerReady, invitation, transport);
	auto local = std::make_shared<RDSocket>();
	if (!listener.acceptOne(m_cancelled, *local))
	{
		post(RDTransportState::Failed, L"viewer_timeout");
		return;
	}
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		if (m_cancelled.load())
			return;
		m_local = local;
	}
	Bridge(*relay, *local);
	post(RDTransportState::Ended);
}

} // namespace rd
