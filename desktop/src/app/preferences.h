// File: preferences.h
// Author: Codex, 2026-11-18
// Purpose: Per-user relay settings protected by Windows DPAPI.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_PREFERENCES_H__
#define __REMOTEDESK_PREFERENCES_H__

#include <array>
#include <string_view>

#include "transport/connection.h"

namespace rd
{

struct RDRelayPreset
{
	const wchar_t *m_id;
	const wchar_t *m_address;
	const wchar_t *m_defaultFingerprint = L"";
};

#ifdef REMOTE_DESK_PUBLIC_BETA
inline constexpr bool IS_PUBLIC_BETA = true;
inline constexpr wchar_t WUHAN_RELAY_ADDRESS[] = L"aliyun-wuhan.ztcdream.com:18000";
#else
inline constexpr bool IS_PUBLIC_BETA = false;
inline constexpr wchar_t WUHAN_RELAY_ADDRESS[] = L"8.148.72.117:18000";
#endif // REMOTE_DESK_PUBLIC_BETA

inline constexpr RDRelayPreset WUHAN_RELAY_PRESET{L"Wuhan", WUHAN_RELAY_ADDRESS,
	L"201AC2F0B7402A6B69F63ED1AAA59BB02D1B35B5FDFCCD26F033239266774D3D"};

#ifdef REMOTE_DESK_PUBLIC_BETA
inline constexpr std::array<RDRelayPreset, 1> RELAY_PRESETS{WUHAN_RELAY_PRESET};
#else
inline constexpr std::array<RDRelayPreset, 2> RELAY_PRESETS{{
	{L"Pve", L"192.168.31.150:18443"},
	WUHAN_RELAY_PRESET
}};
#endif // REMOTE_DESK_PUBLIC_BETA

const wchar_t *DefaultRelayFingerprint(std::wstring_view address);
RDConnectionSettings LoadPreferences(bool host);
bool SavePreferences(bool host, const RDConnectionSettings &settings);
bool LoadRemoteExecutionAllowed();
bool SaveRemoteExecutionAllowed(bool allowed);
bool LoadClipboardSharing();
bool SaveClipboardSharing(bool enabled);
bool LoadDirectAllowed(bool host);
bool SaveDirectAllowed(bool host, bool allowed);
RDConnectionSettings LoadCustomRelay(bool host);
bool SaveCustomRelay(bool host, const RDConnectionSettings &settings);
RDConnectionSettings LoadRelayPreset(const RDRelayPreset &preset);
bool SaveRelayPreset(const RDRelayPreset &preset, const RDConnectionSettings &settings);

} // namespace rd

#endif // __REMOTEDESK_PREFERENCES_H__
