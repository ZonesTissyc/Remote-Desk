// File: preferences.h
// Author: Codex, 2026-11-18
// Purpose: Per-user relay settings protected by Windows DPAPI.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_PREFERENCES_H__
#define __REMOTEDESK_PREFERENCES_H__

#include "connection.h"

namespace rd
{

RDConnectionSettings LoadPreferences(bool host);
bool SavePreferences(bool host, const RDConnectionSettings &settings);

} // namespace rd

#endif // __REMOTEDESK_PREFERENCES_H__
