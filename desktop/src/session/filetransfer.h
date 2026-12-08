// File: filetransfer.h
// Author: Codex, 2026-12-07
// Purpose: Resumable file transfers over the relay's independent TLS stream.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_FILETRANSFER_H__
#define __REMOTEDESK_FILETRANSFER_H__

#include <cstdint>
#include <string_view>

#include "transport/connection.h"

namespace rd
{

enum class RDFileDestination
{
	ChosenPath, Desktop
};

struct RDFileOffer
{
	std::wstring m_token;
	std::wstring m_digest;
	std::wstring m_name;
	std::uint64_t m_size = 0;
	RDFileDestination m_destination = RDFileDestination::ChosenPath;
};

std::wstring EncodeFileOffer(const RDFileOffer &offer);
bool DecodeFileOffer(std::wstring_view message, RDFileOffer &offer);

enum class RDFileState
{
	Idle, Preparing, Offered, Transferring, Verifying, Complete, Interrupted, Rejected, Corrupt
};

struct RDFileProgress
{
	RDFileState m_state = RDFileState::Idle;
	std::uint64_t m_total = 0;
	std::uint64_t m_done = 0;
};

class RDFileTransfer
{
public:
	RDFileTransfer() = default;
	~RDFileTransfer();
	bool isBusy() const;
	bool send(const RDConnectionSettings &settings, const std::wstring &code, const std::wstring &path,
		RDFileDestination destination);
	bool receive(const RDConnectionSettings &settings, const std::wstring &code, const std::wstring &path,
		const RDFileOffer &offer);
	bool takeOffer(RDFileOffer &offer);
	void resolveOffer(std::wstring_view token, bool accept);
	RDFileProgress progress() const;
	void cancel();

private:
	RDFileTransfer(const RDFileTransfer &) = delete;
	RDFileTransfer &operator=(const RDFileTransfer &) = delete;
	void runSender(const RDConnectionSettings &settings, const std::wstring &code, const std::wstring &path,
		RDFileDestination destination);
	void runReceiver(const RDConnectionSettings &settings, const std::wstring &code, const std::wstring &path,
		const RDFileOffer &offer);
	std::shared_ptr<RDTlsStream> openRelay(const RDConnectionSettings &settings, const std::wstring &code,
		const RDFileOffer &offer, bool sending);
	void setProgress(RDFileState state, std::uint64_t total, std::uint64_t done);
	void prepareWorker();

	mutable std::mutex m_mutex;
	std::condition_variable m_decision;
	std::thread m_worker;
	std::atomic<bool> m_cancelled{false};
	std::shared_ptr<RDTlsStream> m_stream;
	RDFileOffer m_offer;
	RDFileProgress m_progress;
	bool m_offerAnnounced = false;
	bool m_offerAnswered = false;
	bool m_offerAccepted = false;
};

} // namespace rd

#endif // __REMOTEDESK_FILETRANSFER_H__
