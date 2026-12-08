// File: preferences.cpp
// Author: Codex, 2026-11-18
// Purpose: Per-user relay settings protected by Windows DPAPI.
// Copyright: Remote Desk project contributors.

#include "preferences.h"

#include <wincrypt.h>

#ifdef REMOTE_DESK_PUBLIC_BETA
#include "public-beta-credentials.h"
#endif // REMOTE_DESK_PUBLIC_BETA

namespace rd
{
namespace
{

constexpr wchar_t REMOTE_EXECUTION_VALUE[] = L"AllowRemoteExecution";
constexpr wchar_t CLIPBOARD_VALUE[] = L"ShareClipboard";
constexpr wchar_t DIRECT_VALUE[] = L"AllowDirect";

const wchar_t *PreferencesPath(bool host)
{
	return host ? L"Software\\RemoteDesk\\Host" : L"Software\\RemoteDesk\\Controller";
}

std::wstring RelayPreferencesPath(bool host)
{
	std::wstring path = PreferencesPath(host);
	if (IS_PUBLIC_BETA)
		path += L"\\PublicBeta";
	return path;
}

bool LoadEnabled(bool host, const wchar_t *name)
{
	DWORD value = 0;
	DWORD size = sizeof(value);
	const auto result = RegGetValueW(HKEY_CURRENT_USER, PreferencesPath(host), name,
		RRF_RT_REG_DWORD, nullptr, &value, &size);
	return result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND || (result == ERROR_SUCCESS && value == 1);
}

bool SaveEnabled(bool host, const wchar_t *name, bool enabled)
{
	const DWORD value = enabled ? 1 : 0;
	return RegSetKeyValueW(HKEY_CURRENT_USER, PreferencesPath(host), name,
		REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}

std::wstring LoadText(const wchar_t *path, const wchar_t *name)
{
	wchar_t value[513]{};
	DWORD bytes = sizeof(value);
	const auto result = RegGetValueW(HKEY_CURRENT_USER, path, name, RRF_RT_REG_SZ, nullptr, value, &bytes);
	return result == ERROR_SUCCESS ? value : L"";
}

bool SaveText(HKEY key, const wchar_t *name, const std::wstring &value)
{
	const auto *data = reinterpret_cast<const BYTE *>(value.c_str());
	const auto size = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
	return RegSetValueExW(key, name, 0, REG_SZ, data, size) == ERROR_SUCCESS;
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

std::wstring RelayPresetPath(const RDRelayPreset &preset)
{
	return std::wstring(L"Software\\RemoteDesk\\RelayPresets\\") + preset.m_id;
}

RDTransportPreference LoadTransport(const wchar_t *path)
{
	const auto transport = LoadText(path, L"Transport");
	if (transport == L"tcp")
		return RDTransportPreference::Tcp;
	return transport == L"kcp" ? RDTransportPreference::Kcp : RDTransportPreference::Automatic;
}

const wchar_t *TransportValue(RDTransportPreference transport)
{
	if (transport == RDTransportPreference::Tcp)
		return L"tcp";
	return transport == RDTransportPreference::Kcp ? L"kcp" : L"auto";
}

RDConnectionSettings LoadSettings(const wchar_t *path, bool transportEnabled)
{
	RDConnectionSettings settings;
	settings.m_address = LoadText(path, L"RelayAddress");
	settings.m_fingerprint = LoadText(path, L"TlsSha256");
	settings.m_apiKey = LoadProtectedKey(path);
	if (transportEnabled)
		settings.m_transport = LoadTransport(path);
	return settings;
}

bool SaveSettings(const wchar_t *path, const RDConnectionSettings &settings, bool transportEnabled)
{
	HKEY key = nullptr;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)
		!= ERROR_SUCCESS)
		return false;
	// Clear the pin first so a partially saved address cannot inherit another server's pin.
	bool saved = SaveText(key, L"TlsSha256", L"");
	saved = saved && SaveText(key, L"RelayAddress", settings.m_address);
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
	const bool usesDefault = CompareStringOrdinal(settings.m_fingerprint.c_str(), -1,
		DefaultRelayFingerprint(settings.m_address), -1, TRUE) == CSTR_EQUAL;
	saved = saved && SaveText(key, L"TlsSha256", usesDefault ? L"" : settings.m_fingerprint);
	if (transportEnabled)
		saved = saved && SaveText(key, L"Transport", TransportValue(settings.m_transport));
	RegCloseKey(key);
	return saved;
}

} // namespace

const wchar_t *DefaultRelayFingerprint(std::wstring_view address)
{
	for (const auto &preset : RELAY_PRESETS)
	{
		if (address == preset.m_address)
			return preset.m_defaultFingerprint;
	}
	return L"";
}

RDConnectionSettings LoadPreferences(bool host)
{
	const auto path = RelayPreferencesPath(host);
	auto settings = LoadSettings(path.c_str(), !host);
	if (IS_PUBLIC_BETA)
	{
		if (!host && LoadText(path.c_str(), L"Transport").empty())
			settings.m_transport = LoadTransport(PreferencesPath(false));
		if (settings.m_address.empty() || settings.m_address == WUHAN_RELAY_PRESET.m_address)
		{
			auto preset = LoadRelayPreset(WUHAN_RELAY_PRESET);
			preset.m_transport = settings.m_transport;
			return preset;
		}
		return settings;
	}
	for (const auto &preset : RELAY_PRESETS)
	{
		if (settings.m_address != preset.m_address)
			continue;
		auto shared = LoadSettings(RelayPresetPath(preset).c_str(), false);
		const bool hasSharedKey = !shared.m_apiKey.empty();
		if (hasSharedKey)
			settings.m_apiKey = std::move(shared.m_apiKey);
		if (!shared.m_fingerprint.empty() && (hasSharedKey || settings.m_fingerprint.empty()))
			settings.m_fingerprint = std::move(shared.m_fingerprint);
		break;
	}
	const auto overrideAddress = ReadEnvironment(L"REMOTE_DESK_RELAY");
	if (!overrideAddress.empty())
	{
		if (overrideAddress != settings.m_address)
			settings.m_fingerprint.clear();
		settings.m_address = overrideAddress;
	}
	const auto overrideKey = ReadEnvironment(L"REMOTE_DESK_API_KEY");
	if (!overrideKey.empty())
		settings.m_apiKey = overrideKey;
	const auto overrideFingerprint = ReadEnvironment(L"REMOTE_DESK_TLS_SHA256");
	if (!overrideFingerprint.empty())
		settings.m_fingerprint = overrideFingerprint;
	if (settings.m_fingerprint.empty())
		settings.m_fingerprint = DefaultRelayFingerprint(settings.m_address);
	return settings;
}

bool SavePreferences(bool host, const RDConnectionSettings &settings)
{
	const auto path = RelayPreferencesPath(host);
	if constexpr (IS_PUBLIC_BETA)
	{
		if (settings.m_address == WUHAN_RELAY_PRESET.m_address)
		{
			RDConnectionSettings preset;
			preset.m_address = WUHAN_RELAY_PRESET.m_address;
			preset.m_transport = settings.m_transport;
			return SaveSettings(path.c_str(), preset, !host);
		}
	}
	return SaveSettings(path.c_str(), settings, !host);
}

bool LoadRemoteExecutionAllowed()
{
	return LoadEnabled(true, REMOTE_EXECUTION_VALUE);
}

bool SaveRemoteExecutionAllowed(bool allowed)
{
	return SaveEnabled(true, REMOTE_EXECUTION_VALUE, allowed);
}

bool LoadClipboardSharing()
{
	return LoadEnabled(true, CLIPBOARD_VALUE);
}

bool SaveClipboardSharing(bool enabled)
{
	return SaveEnabled(true, CLIPBOARD_VALUE, enabled);
}

bool LoadDirectAllowed(bool host)
{
	return LoadEnabled(host, DIRECT_VALUE);
}

bool SaveDirectAllowed(bool host, bool allowed)
{
	return SaveEnabled(host, DIRECT_VALUE, allowed);
}

RDConnectionSettings LoadCustomRelay(bool host)
{
	const auto path = RelayPreferencesPath(host) + L"\\CustomRelay";
	return LoadSettings(path.c_str(), !host);
}

bool SaveCustomRelay(bool host, const RDConnectionSettings &settings)
{
	const auto path = RelayPreferencesPath(host) + L"\\CustomRelay";
	return SaveSettings(path.c_str(), settings, !host);
}

RDConnectionSettings LoadRelayPreset(const RDRelayPreset &preset)
{
#ifdef REMOTE_DESK_PUBLIC_BETA
	if (preset.m_address == WUHAN_RELAY_PRESET.m_address)
		return {WUHAN_RELAY_PRESET.m_address, REMOTE_DESK_PUBLIC_BETA_API_KEY, WUHAN_RELAY_PRESET.m_defaultFingerprint};
#endif // REMOTE_DESK_PUBLIC_BETA
	auto settings = LoadSettings(RelayPresetPath(preset).c_str(), false);
	settings.m_address = preset.m_address;
	if (settings.m_fingerprint.empty())
		settings.m_fingerprint = preset.m_defaultFingerprint;
	return settings;
}

bool SaveRelayPreset(const RDRelayPreset &preset, const RDConnectionSettings &settings)
{
	return SaveSettings(RelayPresetPath(preset).c_str(), settings, false);
}

} // namespace rd
