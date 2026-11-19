// File: preferences.cpp
// Author: Codex, 2026-11-18
// Purpose: Per-user relay settings protected by Windows DPAPI.
// Copyright: Remote Desk project contributors.

#include "preferences.h"

#include <wincrypt.h>

namespace rd
{
namespace
{

const wchar_t *PreferencesPath(bool host)
{
	return host ? L"Software\\RemoteDesk\\Host" : L"Software\\RemoteDesk\\Controller";
}

std::wstring LoadProtectedKey(const wchar_t *path)
{
	DWORD count = 0;
	if (RegGetValueW(HKEY_CURRENT_USER, path, L"ApiKey", RRF_RT_REG_BINARY, nullptr, nullptr, &count) != ERROR_SUCCESS
		|| count == 0 || count > 16384)
		return {};
	std::vector<BYTE> data(count);
	if (RegGetValueW(HKEY_CURRENT_USER, path, L"ApiKey", RRF_RT_REG_BINARY, nullptr, data.data(), &count)
		!= ERROR_SUCCESS)
		return {};
	DATA_BLOB source{count, data.data()};
	DATA_BLOB decoded{};
	if (!CryptUnprotectData(&source, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &decoded))
		return {};
	const auto *text = reinterpret_cast<const wchar_t *>(decoded.pbData);
	std::wstring result(text, decoded.cbData / sizeof(wchar_t));
	SecureZeroMemory(decoded.pbData, decoded.cbData);
	LocalFree(decoded.pbData);
	return result;
}

} // namespace

RDConnectionSettings LoadPreferences(bool host)
{
	RDConnectionSettings settings;
	wchar_t address[513]{};
	DWORD bytes = sizeof(address);
	const auto *path = PreferencesPath(host);
	if (RegGetValueW(HKEY_CURRENT_USER, path, L"RelayAddress", RRF_RT_REG_SZ, nullptr, address, &bytes)
		== ERROR_SUCCESS)
		settings.m_address = address;
	settings.m_apiKey = LoadProtectedKey(path);
	const auto overrideAddress = ReadEnvironment(L"REMOTE_DESK_RELAY");
	if (!overrideAddress.empty())
		settings.m_address = overrideAddress;
	const auto overrideKey = ReadEnvironment(L"REMOTE_DESK_API_KEY");
	if (!overrideKey.empty())
		settings.m_apiKey = overrideKey;
	settings.m_fingerprint = ReadEnvironment(L"REMOTE_DESK_TLS_SHA256");
	return settings;
}

bool SavePreferences(bool host, const RDConnectionSettings &settings)
{
	HKEY key = nullptr;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, PreferencesPath(host), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)
		!= ERROR_SUCCESS)
		return false;
	const auto text = reinterpret_cast<const BYTE *>(settings.m_address.c_str());
	const auto addressBytes = static_cast<DWORD>((settings.m_address.size() + 1) * sizeof(wchar_t));
	bool saved = RegSetValueExW(key, L"RelayAddress", 0, REG_SZ, text, addressBytes) == ERROR_SUCCESS;
	if (settings.m_apiKey.empty())
	{
		const auto result = RegDeleteValueW(key, L"ApiKey");
		saved = saved && (result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND);
	}
	else
	{
		DATA_BLOB input{static_cast<DWORD>(settings.m_apiKey.size() * sizeof(wchar_t)),
			reinterpret_cast<BYTE *>(const_cast<wchar_t *>(settings.m_apiKey.data()))};
		DATA_BLOB output{};
		if (CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output))
		{
			saved = saved && RegSetValueExW(key, L"ApiKey", 0, REG_BINARY, output.pbData, output.cbData) == ERROR_SUCCESS;
			LocalFree(output.pbData);
		}
		else
		{
			saved = false;
		}
	}
	RegCloseKey(key);
	return saved;
}

} // namespace rd
