// File: connection.cpp
// Author: Codex, 2026-11-18
// Purpose: Sharing registration and per-viewer relay connections.
// Copyright: Remote Desk project contributors.

#include "connection.h"

#include <algorithm>
#include <array>
#include <chrono>

#include "screen.h"

namespace rd
{
namespace
{

void Bridge(RDTlsStream &relay, RDSocket &local)
{
	std::thread downstream([&] {
		std::array<char, 16384> buffer{};
		int size = 0;
		while ((size = relay.read(buffer.data(), static_cast<int>(buffer.size()))) > 0)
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
		if (!relay.write(buffer.data(), size))
			break;
	}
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
		auto stream = std::make_shared<RDTlsStream>();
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
		if (!stream->writeLine("RD1 ATTACH " + offer) || !stream->readLine(response) || response != "OK")
			return;
		stream->setReadTimeout(0);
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

void RDConnection::cancel()
{
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		m_cancelled.store(true);
		if (m_relay)
			m_relay->cancel();
		if (m_local)
			m_local->cancel();
	}
	m_notify.notify_all();
}

void RDConnection::post(RDTransportState state, const std::wstring &value)
{
	if (m_cancelled.load())
		return;
	auto event = std::make_unique<RDTransportEvent>();
	event->m_state = state;
	event->m_generation = m_generation;
	event->m_value = value;
	if (PostMessageW(m_window, TRANSPORT_EVENT, 0, reinterpret_cast<LPARAM>(event.get())))
		event.release();
}

std::shared_ptr<RDTlsStream> RDConnection::openRelay()
{
	auto relay = std::make_shared<RDTlsStream>();
	std::wstring error;
	if (!relay->connectTo(m_settings.m_address, m_settings.m_fingerprint, error))
	{
		post(RDTransportState::Failed, error);
		return nullptr;
	}
	std::lock_guard<std::mutex> guard(m_mutex);
	if (m_cancelled.load())
		return nullptr;
	m_relay = relay;
	return relay;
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
	const auto relay = openRelay();
	if (!relay)
		return;
	wchar_t host[256]{};
	DWORD length = ARRAYSIZE(host);
	if (!GetComputerNameW(host, &length))
	{
		post(RDTransportState::Failed, L"hostname");
		return;
	}
	const auto registration = "RD1 REGISTER " + ToUtf8(m_settings.m_apiKey) + " "
		+ EncodeField(ToUtf8(host)) + " " + EncodeField(ToUtf8(invitation));
	relay->setReadTimeout(15000);
	std::string response;
	if (!relay->writeLine(registration) || !relay->readLine(response) || !StartsWith(response, "OK "))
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

void RDConnection::runViewer(const std::wstring &pairingCode)
{
	const auto relay = openRelay();
	if (!relay)
		return;
	RDSocket listener;
	unsigned short port = 0;
	if (!listener.listenLocal(port))
	{
		post(RDTransportState::Failed, L"listener");
		return;
	}
	relay->setReadTimeout(18000);
	std::string response;
	if (!relay->writeLine("RD1 JOIN " + ToUtf8(m_settings.m_apiKey) + " " + ToUtf8(pairingCode))
		|| !relay->readLine(response) || !StartsWith(response, "OK "))
	{
		post(RDTransportState::Failed, RemoteError(response));
		return;
	}
	const auto invitation = RedirectInvitation(FromUtf8(DecodeField(response.substr(3))), port);
	if (invitation.empty())
	{
		post(RDTransportState::Failed, L"invitation");
		return;
	}
	relay->setReadTimeout(0);
	post(RDTransportState::ViewerReady, invitation);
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
