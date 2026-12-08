// File: filetransfer.cpp
// Author: Codex, 2026-12-07
// Purpose: Stream files, resume from partial files and verify SHA-256.
// Copyright: Remote Desk project contributors.

#include "filetransfer.h"

#include <atlbase.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>

namespace rd
{
namespace
{

constexpr unsigned long BUFFER_SIZE = 64 * 1024;
constexpr unsigned long BYTES_PER_SECOND = 16 * 1024 * 1024;

std::wstring HexString(const BYTE *value, size_t length)
{
	constexpr wchar_t digits[] = L"0123456789abcdef";
	std::wstring result;
	result.reserve(length * 2);
	for (size_t position = 0; position < length; ++position)
	{
		result += digits[value[position] >> 4];
		result += digits[value[position] & 0xf];
	}
	return result;
}

bool IsHex(std::wstring_view text, size_t length)
{
	return text.size() == length && text.find_first_not_of(L"0123456789abcdef") == std::wstring_view::npos;
}

bool ReadNumber(std::string_view text, std::uint64_t &value)
{
	const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
	return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value <= INT64_MAX;
}

std::wstring FileName(const std::wstring &path)
{
	return path.substr(path.find_last_of(L"\\/") + 1);
}

bool SeekFile(HANDLE file, std::uint64_t position)
{
	LARGE_INTEGER offset{};
	offset.QuadPart = static_cast<LONGLONG>(position);
	return SetFilePointerEx(file, offset, nullptr, FILE_BEGIN) != FALSE;
}

bool FileSize(HANDLE file, std::uint64_t &length)
{
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(file, &size) || size.QuadPart < 0)
		return false;
	length = static_cast<std::uint64_t>(size.QuadPart);
	return true;
}

class RDSha256
{
public:
	RDSha256() = default;
	~RDSha256()
	{
		if (m_hash)
			BCryptDestroyHash(m_hash);
		if (m_algorithm)
			BCryptCloseAlgorithmProvider(m_algorithm, 0);
	}

	bool init()
	{
		DWORD length = 0;
		DWORD read = 0;
		if (BCryptOpenAlgorithmProvider(&m_algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0
			|| BCryptGetProperty(m_algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&length),
				sizeof(length), &read, 0) != 0)
			return false;
		m_buffer.resize(length);
		return BCryptCreateHash(m_algorithm, &m_hash, m_buffer.data(), length, nullptr, 0, 0) == 0;
	}

	bool append(BYTE *data, DWORD count)
	{
		return BCryptHashData(m_hash, data, count, 0) == 0;
	}

	std::wstring finish()
	{
		std::array<BYTE, 32> hash{};
		if (BCryptFinishHash(m_hash, hash.data(), static_cast<ULONG>(hash.size()), 0) != 0)
			return {};
		return HexString(hash.data(), hash.size());
	}

private:
	RDSha256(const RDSha256 &) = delete;
	RDSha256 &operator=(const RDSha256 &) = delete;
	BCRYPT_ALG_HANDLE m_algorithm = nullptr;
	BCRYPT_HASH_HANDLE m_hash = nullptr;
	std::vector<BYTE> m_buffer;
};

std::wstring HashFile(HANDLE file, const std::atomic<bool> &cancelled)
{
	if (!SeekFile(file, 0))
		return {};
	RDSha256 hash;
	if (!hash.init())
		return {};
	std::array<BYTE, BUFFER_SIZE> buffer{};
	DWORD count = 0;
	while (!cancelled.load() && ReadFile(file, buffer.data(), BUFFER_SIZE, &count, nullptr))
	{
		if (count == 0)
			return hash.finish();
		if (!hash.append(buffer.data(), count))
			break;
	}
	return {};
}

bool Active(RDFileState state)
{
	return state == RDFileState::Preparing || state == RDFileState::Offered || state == RDFileState::Transferring
		|| state == RDFileState::Verifying;
}

} // namespace

std::wstring EncodeFileOffer(const RDFileOffer &offer)
{
	const auto prefix = offer.m_destination == RDFileDestination::Desktop ? L"FILED " : L"FILE ";
	return prefix + offer.m_token + L" " + offer.m_digest + L" " + std::to_wstring(offer.m_size)
		+ L" " + offer.m_name;
}

bool DecodeFileOffer(std::wstring_view message, RDFileOffer &offer)
{
	const bool desktop = message.substr(0, 6) == L"FILED ";
	if (!desktop && message.substr(0, 5) != L"FILE ")
		return false;
	message.remove_prefix(desktop ? 6 : 5);
	const size_t tokenEnd = message.find(L' ');
	if (tokenEnd == std::wstring_view::npos || !IsHex(message.substr(0, tokenEnd), 48))
		return false;
	const auto token = message.substr(0, tokenEnd);
	message.remove_prefix(tokenEnd + 1);
	const size_t digestEnd = message.find(L' ');
	if (digestEnd == std::wstring_view::npos || !IsHex(message.substr(0, digestEnd), 64))
		return false;
	const auto digest = message.substr(0, digestEnd);
	message.remove_prefix(digestEnd + 1);
	const size_t sizeEnd = message.find(L' ');
	std::uint64_t size = 0;
	if (sizeEnd == std::wstring_view::npos || !ReadNumber(ToUtf8(std::wstring(message.substr(0, sizeEnd))), size))
		return false;
	const auto name = message.substr(sizeEnd + 1);
	if (name.empty() || name.size() > 255 || name == L"." || name == L".."
		|| name.find_first_of(L"\\/:*?\"<>|") != std::wstring_view::npos
		|| std::any_of(name.begin(), name.end(), [](wchar_t character) { return character < L' '; }))
		return false;
	offer = {std::wstring(token), std::wstring(digest), std::wstring(name), size,
		desktop ? RDFileDestination::Desktop : RDFileDestination::ChosenPath};
	return true;
}

RDFileTransfer::~RDFileTransfer()
{
	cancel();
	if (m_worker.joinable())
		m_worker.join();
}

bool RDFileTransfer::isBusy() const
{
	return Active(progress().m_state);
}

RDFileProgress RDFileTransfer::progress() const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return m_progress;
}

void RDFileTransfer::setProgress(RDFileState state, std::uint64_t total, std::uint64_t done)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	m_progress = {state, total, done};
	if (!Active(state))
		m_stream.reset();
}

void RDFileTransfer::prepareWorker()
{
	if (m_worker.joinable())
		m_worker.join();
	m_cancelled.store(false);
	m_offer = {};
	m_offerAnnounced = false;
	m_offerAnswered = false;
	m_offerAccepted = false;
}

bool RDFileTransfer::send(const RDConnectionSettings &settings, const std::wstring &code, const std::wstring &path,
	RDFileDestination destination)
{
	if (isBusy())
		return false;
	prepareWorker();
	setProgress(RDFileState::Preparing, 0, 0);
	m_worker = std::thread(&RDFileTransfer::runSender, this, settings, code, path, destination);
	return true;
}

bool RDFileTransfer::receive(const RDConnectionSettings &settings, const std::wstring &code,
	const std::wstring &path, const RDFileOffer &offer)
{
	if (isBusy())
		return false;
	prepareWorker();
	setProgress(RDFileState::Transferring, offer.m_size, 0);
	m_worker = std::thread(&RDFileTransfer::runReceiver, this, settings, code, path, offer);
	return true;
}

bool RDFileTransfer::takeOffer(RDFileOffer &offer)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	if (m_progress.m_state != RDFileState::Offered || m_offerAnnounced)
		return false;
	offer = m_offer;
	m_offerAnnounced = true;
	return true;
}

void RDFileTransfer::resolveOffer(std::wstring_view token, bool accept)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	if (m_progress.m_state != RDFileState::Offered || m_offerAnswered || token != m_offer.m_token)
		return;
	m_offerAnswered = true;
	m_offerAccepted = accept;
	m_decision.notify_all();
}

void RDFileTransfer::cancel()
{
	m_cancelled.store(true);
	std::shared_ptr<RDTlsStream> stream;
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		stream = m_stream;
	}
	if (stream)
		stream->cancel();
	m_decision.notify_all();
}

std::shared_ptr<RDTlsStream> RDFileTransfer::openRelay(const RDConnectionSettings &settings,
	const std::wstring &code, const RDFileOffer &offer, bool sending)
{
	auto stream = std::make_shared<RDTlsStream>();
	std::wstring error;
	if (m_cancelled.load() || !stream->connectTo(settings.m_address, settings.m_fingerprint, error, 2500))
		return {};
	{
		std::lock_guard<std::mutex> guard(m_mutex);
		if (m_cancelled.load())
			return {};
		m_stream = stream;
	}
	stream->setReadTimeout(25000);
	const auto command = "RD1 FILE " + ToUtf8(settings.m_apiKey) + " " + ToUtf8(code) + " " + ToUtf8(offer.m_token)
		+ (sending ? " SEND" : " RECV");
	std::string response;
	if (!stream->writeLine(command) || !stream->readLine(response) || response != "OK")
		return {};
	return stream;
}

void RDFileTransfer::runSender(const RDConnectionSettings &settings, const std::wstring &code, const std::wstring &path,
	RDFileDestination destination)
{
	const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
	{
		setProgress(RDFileState::Interrupted, 0, 0);
		return;
	}
	ATL::CHandle file(handle);
	RDFileOffer offer;
	offer.m_destination = destination;
	std::array<BYTE, 24> token{};
	if (!FileSize(file, offer.m_size)
		|| BCryptGenRandom(nullptr, token.data(), static_cast<ULONG>(token.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
	{
		setProgress(RDFileState::Interrupted, 0, 0);
		return;
	}
	offer.m_digest = HashFile(file, m_cancelled);
	if (offer.m_digest.empty())
	{
		setProgress(RDFileState::Interrupted, offer.m_size, 0);
		return;
	}
	offer.m_name = FileName(path);
	offer.m_token = HexString(token.data(), token.size());
	{
		std::unique_lock<std::mutex> guard(m_mutex);
		m_offer = offer;
		m_progress = {RDFileState::Offered, offer.m_size, 0};
		m_decision.wait_for(guard, std::chrono::minutes(2), [this] {
			return m_cancelled.load() || m_offerAnswered;
		});
		if (m_cancelled.load() || !m_offerAccepted)
		{
			m_progress.m_state = m_cancelled.load() ? RDFileState::Interrupted : RDFileState::Rejected;
			return;
		}
	}

	setProgress(RDFileState::Transferring, offer.m_size, 0);
	auto stream = openRelay(settings, code, offer, true);
	std::uint64_t offset = 0;
	std::string response;
	if (!stream || !stream->readLine(response) || response.compare(0, 7, "OFFSET ") != 0
		|| !ReadNumber(std::string_view(response).substr(7), offset) || offset > offer.m_size || !SeekFile(file, offset))
	{
		setProgress(RDFileState::Interrupted, offer.m_size, 0);
		return;
	}

	std::array<char, BUFFER_SIZE> buffer{};
	setProgress(RDFileState::Transferring, offer.m_size, offset);
	auto nextWrite = std::chrono::steady_clock::now();
	while (offset < offer.m_size && !m_cancelled.load())
	{
		DWORD count = 0;
		const auto wanted = static_cast<DWORD>(std::min<std::uint64_t>(BUFFER_SIZE, offer.m_size - offset));
		if (!ReadFile(file, buffer.data(), wanted, &count, nullptr) || count == 0
			|| !stream->write(buffer.data(), static_cast<int>(count)))
			break;
		offset += count;
		setProgress(RDFileState::Transferring, offer.m_size, offset);
		const auto interval = std::chrono::microseconds(static_cast<std::uint64_t>(count) * 1000000 / BYTES_PER_SECOND);
		const auto now = std::chrono::steady_clock::now();
		nextWrite = std::max(nextWrite, now - std::chrono::milliseconds(16)) + interval;
		if (nextWrite > now + std::chrono::milliseconds(1))
			std::this_thread::sleep_until(nextWrite);
	}
	if (offset != offer.m_size || m_cancelled.load())
	{
		setProgress(RDFileState::Interrupted, offer.m_size, offset);
		return;
	}
	setProgress(RDFileState::Verifying, offer.m_size, offset);
	stream->setReadTimeout(120000);
	const bool acknowledged = stream->readLine(response);
	const auto state = !acknowledged ? RDFileState::Interrupted : response == "DONE" ? RDFileState::Complete
		: response == "CORRUPT" ? RDFileState::Corrupt : RDFileState::Interrupted;
	setProgress(state, offer.m_size, offset);
}

void RDFileTransfer::runReceiver(const RDConnectionSettings &settings, const std::wstring &code,
	const std::wstring &path, const RDFileOffer &offer)
{
	const auto directory = path.substr(0, path.find_last_of(L"\\/") + 1);
	const auto partial = directory + L".remotedesk-" + offer.m_digest + L".part";
	const HANDLE handle = CreateFileW(partial.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
	{
		setProgress(RDFileState::Interrupted, offer.m_size, 0);
		return;
	}
	ATL::CHandle file(handle);
	std::uint64_t offset = 0;
	BY_HANDLE_FILE_INFORMATION information{};
	if (!GetFileInformationByHandle(file, &information)
		|| (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || information.nNumberOfLinks != 1
		|| !FileSize(file, offset) || offset > offer.m_size || !SeekFile(file, offset))
	{
		setProgress(RDFileState::Interrupted, offer.m_size, 0);
		return;
	}
	auto stream = openRelay(settings, code, offer, false);
	if (!stream || !stream->writeLine("OFFSET " + std::to_string(offset)))
	{
		setProgress(RDFileState::Interrupted, offer.m_size, offset);
		return;
	}

	std::array<char, BUFFER_SIZE> buffer{};
	setProgress(RDFileState::Transferring, offer.m_size, offset);
	while (offset < offer.m_size && !m_cancelled.load())
	{
		const auto wanted = static_cast<int>(std::min<std::uint64_t>(BUFFER_SIZE, offer.m_size - offset));
		const int received = stream->read(buffer.data(), wanted);
		DWORD saved = 0;
		if (received <= 0 || !WriteFile(file, buffer.data(), static_cast<DWORD>(received), &saved, nullptr)
			|| saved != static_cast<DWORD>(received))
			break;
		offset += saved;
		setProgress(RDFileState::Transferring, offer.m_size, offset);
	}
	const bool flushed = FlushFileBuffers(file) != FALSE;
	if (!flushed || offset != offer.m_size || m_cancelled.load())
	{
		setProgress(RDFileState::Interrupted, offer.m_size, offset);
		return;
	}

	setProgress(RDFileState::Verifying, offer.m_size, offset);
	const auto digest = HashFile(file, m_cancelled);
	if (m_cancelled.load())
	{
		setProgress(RDFileState::Interrupted, offer.m_size, offset);
		return;
	}
	if (digest != offer.m_digest)
	{
		if (SeekFile(file, 0))
			SetEndOfFile(file);
		stream->writeLine("CORRUPT");
		setProgress(RDFileState::Corrupt, offer.m_size, 0);
		return;
	}
	file.Close();
	const bool saved = MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
	stream->writeLine(saved ? "DONE" : "FAILED");
	setProgress(saved ? RDFileState::Complete : RDFileState::Interrupted, offer.m_size, offset);
}

} // namespace rd
