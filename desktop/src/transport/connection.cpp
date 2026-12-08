// File: connection.cpp
// Author: Codex, 2026-11-18
// Purpose: Sharing registration and per-viewer relay connections.
// Copyright: Remote Desk project contributors.

#include "connection.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <sstream>
#include <vector>
#include <ws2tcpip.h>
#include <iphlpapi.h>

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

void BridgeDirect(RDTlsStream &guard, RDTlsStream &direct, RDSocket &local)
{
	std::thread watch([&] {
		char unused = 0;
		guard.read(&unused, 1);
		direct.cancel();
		local.cancel();
	});
	Bridge(direct, local);
	guard.cancel();
	watch.join();
}

bool SameTicket(std::string_view left, std::string_view right)
{
	if (left.size() != right.size())
		return false;
	unsigned int differences = 0;
	for (size_t index = 0; index < left.size(); ++index)
		differences |= static_cast<unsigned char>(left[index]) ^ static_cast<unsigned char>(right[index]);
	return differences == 0;
}

bool StartsWith(const std::string &message, const char *prefix)
{
	return message.rfind(prefix, 0) == 0;
}

std::wstring RemoteError(const std::string &response)
{
	return StartsWith(response, "ERR ") ? FromUtf8(response.substr(4)) : L"relay_closed";
}

std::string DirectIPv6Addresses()
{
	ULONG size = 15 * 1024;
	std::vector<ULONG_PTR> storage;
	IP_ADAPTER_ADDRESSES *adapters = nullptr;
	constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
	for (int attempt = 0; attempt < 3; ++attempt)
	{
		storage.resize((size + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR));
		adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data());
		const auto result = GetAdaptersAddresses(AF_INET6, flags, nullptr, adapters, &size);
		if (result == NO_ERROR)
			break;
		adapters = nullptr;
		if (result != ERROR_BUFFER_OVERFLOW)
			return "-";
	}
	std::string first;
	for (auto *adapter = adapters; adapter; adapter = adapter->Next)
	{
		if (adapter->OperStatus != IfOperStatusUp)
			continue;
		for (auto *entry = adapter->FirstUnicastAddress; entry; entry = entry->Next)
		{
			if (entry->DadState != IpDadStatePreferred || !entry->Address.lpSockaddr
				|| entry->Address.lpSockaddr->sa_family != AF_INET6)
				continue;
			const auto &ip = reinterpret_cast<const sockaddr_in6 *>(entry->Address.lpSockaddr)->sin6_addr;
			if ((ip.u.Byte[0] & 0xe0) != 0x20 && (ip.u.Byte[0] & 0xfe) != 0xfc)
				continue;
			wchar_t text[INET6_ADDRSTRLEN]{};
			if (!InetNtopW(AF_INET6, &ip, text, ARRAYSIZE(text)))
				continue;
			const auto address = ToUtf8(text);
			if (first.empty())
				first = address;
			else if (address != first)
				return first + "," + address;
		}
	}
	return first.empty() ? "-" : first;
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
		unsigned short port, const RDDirectIdentity &identity)
	{
		m_thread = std::thread([this, settings, offer, listenAddress, port, &identity] {
			const auto marker = offer.find(" DIRECT ");
			if (marker == std::string::npos)
				run(settings, offer, listenAddress, port);
			else
				runDirect(settings, offer.substr(0, marker), offer.substr(marker + 8), listenAddress, port, identity);
			cancel();
			m_done.store(true);
		});
	}

	void cancel()
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		m_cancelled = true;
		if (m_relay)
			m_relay->cancel();
		if (m_direct)
			m_direct->cancel();
		if (m_local)
			m_local->cancel();
	}

	bool isDone() const
	{
		return m_done.load();
	}

private:
	void runDirect(const RDConnectionSettings &settings, const std::string &token, const std::string &ticket,
		const std::wstring &listenAddress, unsigned short port, const RDDirectIdentity &identity)
	{
		RDSocket listener;
		unsigned short directPort = 0;
		std::wstring error;
		auto guard = std::make_shared<RDTlsStream>();
		if (!identity.certificate() || ticket.empty() || !listener.listenDirect(directPort)
			|| !guard->connectTo(settings.m_address, settings.m_fingerprint, error, 1800))
			return;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_cancelled.load())
				return;
			m_relay = guard;
		}
		guard->setReadTimeout(1800);
		std::string line;
		if (!guard->writeLine("RD1 ATTACH " + token + " DIRECT " + std::to_string(directPort))
			|| !guard->readLine(line) || line != "OK")
			return;
		guard->setReadTimeout(0);
		std::thread watch([&] {
			char unused = 0;
			guard->read(&unused, 1);
			cancel();
		});
		while (!m_cancelled.load() && !acceptDirectPeer(listener, ticket, listenAddress, port, identity))
		{
			// Keep listening if a candidate closes before completing peer authentication.
		}
		guard->cancel();
		watch.join();
	}

	bool acceptDirectPeer(RDSocket &listener, const std::string &ticket, const std::wstring &listenAddress,
		unsigned short port, const RDDirectIdentity &identity)
	{
		auto direct = std::make_shared<RDTlsStream>();
		if (!direct->acceptTcp(listener, m_cancelled))
			return true;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_cancelled.load())
				return true;
			m_direct = direct;
		}
		std::string line;
		if (!direct->authenticateDirect(identity))
		{
			direct->cancel();
			return false;
		}
		direct->setReadTimeout(1500);
		if (!direct->readLine(line) || !SameTicket(line, "RD1 PEER " + ticket))
		{
			direct->cancel();
			return false;
		}
		listener.close();
		auto local = std::make_shared<RDSocket>();
		if (!local->connectTo(listenAddress, port, 1000))
			return true;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_cancelled.load())
				return true;
			m_local = local;
		}
		if (!direct->writeLine("OK"))
			return true;
		direct->setDataTimeout();
		Bridge(*direct, *local);
		return true;
	}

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
	std::atomic<bool> m_cancelled{false};
	std::atomic<bool> m_done{false};
	std::shared_ptr<RDTlsStream> m_relay;
	std::shared_ptr<RDTlsStream> m_direct;
	std::shared_ptr<RDSocket> m_local;
};

} // namespace

RDConnection::RDConnection(HWND window, unsigned int generation, const RDConnectionSettings &settings, bool allowDirect)
	: m_window(window), m_generation(generation), m_settings(settings), m_allowDirect(allowDirect)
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
		relay = m_direct ? m_direct : m_relay;
	}
	return relay ? relay->relayLatencyMilliseconds() : 0;
}

void RDConnection::cancel()
{
	std::shared_ptr<RDTlsStream> relay;
	std::shared_ptr<RDTlsStream> direct;
	std::shared_ptr<RDSocket> local;
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		m_cancelled.store(true);
		relay = m_relay;
		direct = m_direct;
		local = m_local;
	}
	if (relay)
	{
		if (local && !direct)
			relay->endData();
		relay->cancel();
	}
	if (direct)
		direct->cancel();
	if (local)
		local->cancel();
	m_notify.notify_all();
}

void RDConnection::post(RDTransportState state, const std::wstring &value, RDTransport transport, bool direct)
{
	if (m_cancelled.load())
		return;
	auto event = std::make_unique<RDTransportEvent>();
	event->m_state = state;
	event->m_generation = m_generation;
	event->m_value = value;
	event->m_transport = transport;
	event->m_direct = direct;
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
	RDDirectIdentity identity;
	IN_ADDR address{};
	std::wstring pin;
	if (m_allowDirect && InetPtonW(AF_INET, listenAddress.c_str(), &address) == 1 && identity.create())
		pin = identity.fingerprint();
	std::vector<std::string> registrations;
	if (!pin.empty())
	{
		const auto addressField = ToUtf8(listenAddress) + " ";
		const auto pinField = ToUtf8(pin);
		registrations.push_back(" KCP DIRECT2 " + addressField + DirectIPv6Addresses() + " " + pinField);
		registrations.push_back(" KCP DIRECT " + addressField + pinField);
	}
	registrations.emplace_back(" KCP");
	registrations.emplace_back();
	std::wstring error;
	std::string response;
	std::shared_ptr<RDTlsStream> relay;
	bool registered = false;
	for (const auto &suffix : registrations)
	{
		relay = createRelay(RDTransport::Tcp, error);
		if (!relay)
		{
			reportRelayFailure(RDTransport::Tcp, error);
			return;
		}
		response.clear();
		relay->setReadTimeout(15000);
		registered = relay->writeLine(registration + suffix) && relay->readLine(response);
		if (!registered || response != "ERR protocol")
			break;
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
		viewer->launch(m_settings, response.substr(6), listenAddress, port, identity);
		viewers.push_back(std::move(viewer));
	}
	post(RDTransportState::Ended);
	cancel();
	for (const auto &viewer : viewers)
		viewer->cancel();
	keepAlive.join();
}

std::shared_ptr<RDTlsStream> RDConnection::tryDirect(const std::wstring &pairingCode,
	std::shared_ptr<RDTlsStream> &guard, std::string &invitation)
{
	std::wstring error;
	std::shared_ptr<RDTlsStream> control;
	std::string response;
	const auto join = "RD1 JOIN " + ToUtf8(m_settings.m_apiKey) + " " + ToUtf8(pairingCode);
	for (const char *mode : {" DIRECT2", " DIRECT"})
	{
		control = createRelay(RDTransport::Tcp, error);
		if (!control)
			return nullptr;
		control->setReadTimeout(2600);
		if (!control->writeLine(join + mode) || !control->readLine(response))
		{
			control->cancel();
			return nullptr;
		}
		if (response != "ERR protocol")
			break;
	}
	std::istringstream fields(response);
	std::string mode;
	std::string addresses;
	std::string pin;
	std::string ticket;
	fields >> mode >> invitation >> addresses;
	if (mode == "DIRECT")
	{
		std::string observed;
		fields >> observed;
		addresses += "," + observed;
	}
	if ((mode == "DIRECT2" || mode == "DIRECT") && fields >> pin >> ticket && pin.size() == 64)
	{
		std::replace(addresses.begin(), addresses.end(), ',', ' ');
		std::istringstream candidates(addresses);
		std::string address;
		for (int index = 0; index < 4 && !m_cancelled.load() && candidates >> address; ++index)
		{
			if (address == "-")
				continue;
			auto direct = std::make_shared<RDTlsStream>();
			if (!direct->connectTo(FromUtf8(address), FromUtf8(pin), error, mode == "DIRECT2" ? 700 : 850))
				continue;
			direct->setReadTimeout(1100);
			if (!direct->writeLine("RD1 PEER " + ticket) || !direct->readLine(response) || response != "OK")
				continue;
			if (!control->writeLine("READY"))
				break;
			control->setReadTimeout(0);
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_cancelled.load())
					break;
				m_direct = direct;
			}
			guard = control;
			return direct;
		}
	}
	control->cancel();
	return nullptr;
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
	std::string encodedInvitation;
	std::shared_ptr<RDTlsStream> direct;
	if (m_allowDirect)
	{
		post(RDTransportState::TryingDirect);
		direct = tryDirect(pairingCode, relay, encodedInvitation);
	}
	if (!direct && !joinRelay(pairingCode, relay, response, transport, error))
	{
		reportRelayFailure(transport, error.empty() ? RemoteError(response) : error);
		return;
	}
	if (!direct)
		encodedInvitation = response.substr(3);
	const auto invitation = RedirectInvitation(FromUtf8(DecodeField(encodedInvitation)), port);
	if (invitation.empty())
	{
		post(RDTransportState::Failed, L"invitation");
		return;
	}
	(direct ? direct : relay)->setDataTimeout();
	post(RDTransportState::ViewerReady, invitation, transport, direct != nullptr);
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
	if (direct)
		BridgeDirect(*relay, *direct, *local);
	else
		Bridge(*relay, *local);
	post(RDTransportState::Ended);
}

} // namespace rd
