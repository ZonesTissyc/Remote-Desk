// File: screen.h
// Author: Codex, 2026-11-18
// Purpose: Windows Desktop Sharing and ActiveX viewer ownership.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_SCREEN_H__
#define __REMOTEDESK_SCREEN_H__

#include <atlbase.h>
#include <rdpencomapi.h>

#include <string>
#include <vector>

namespace rd
{

constexpr UINT SCREEN_EVENT = WM_APP + 3;
constexpr WPARAM SCREEN_CLOSED = 0;

class RDScreenHost
{
public:
	RDScreenHost() = default;
	~RDScreenHost();
	HRESULT start(HWND parent, std::wstring &invitation, std::wstring &listenAddress, unsigned short &port);
	void stop();

private:
	RDScreenHost(const RDScreenHost &) = delete;
	RDScreenHost &operator=(const RDScreenHost &) = delete;
	void onEvent(DISPID eventId, const DISPPARAMS &parameters);
	void grantControl();

	ATL::CComPtr<IRDPSRAPISharingSession> m_session;
	ATL::CComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
	bool m_started = false;
	HWND m_parent = nullptr;
	std::vector<ATL::CComPtr<IRDPSRAPIAttendee>> m_attendees;
};

class RDScreenViewer
{
public:
	RDScreenViewer() = default;
	~RDScreenViewer();
	HRESULT open(HWND parent, HINSTANCE instance, const std::wstring &title, const std::wstring &invitation);
	void close();

private:
	RDScreenViewer(const RDScreenViewer &) = delete;
	RDScreenViewer &operator=(const RDScreenViewer &) = delete;
	static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

	HWND m_frame = nullptr;
	HWND m_control = nullptr;
	HWND m_parent = nullptr;
	ATL::CComPtr<IRDPSRAPIViewer> m_viewer;
	ATL::CComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
};

std::wstring RedirectInvitation(const std::wstring &invitation, unsigned short port);

} // namespace rd

#endif // __REMOTEDESK_SCREEN_H__
