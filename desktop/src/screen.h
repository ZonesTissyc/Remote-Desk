// File: screen.h
// Author: Codex, 2026-11-18
// Purpose: Windows Desktop Sharing and ActiveX viewer ownership.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_SCREEN_H__
#define __REMOTEDESK_SCREEN_H__

#include <atlbase.h>
#include <rdpencomapi.h>

#include <functional>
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
	HRESULT open(HWND parent, HINSTANCE instance, const std::wstring &title, const std::wstring &invitation,
		const std::wstring &connectionInfo);
	void setConnectionInfo(const std::wstring &connectionInfo);
	void setFullscreenStatus(const std::wstring &protocol, std::function<unsigned long()> readLatency);
	bool handleShortcut(const MSG &message);
	void close();

private:
	RDScreenViewer(const RDScreenViewer &) = delete;
	RDScreenViewer &operator=(const RDScreenViewer &) = delete;
	static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK BannerProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	bool createFullscreenBanner(HINSTANCE instance);
	void layout();
	void toggleFullscreen();
	void layoutFullscreenBanner(int clientWidth);
	void updateFullscreenBanner();

	HWND m_frame = nullptr;
	HWND m_info = nullptr;
	HWND m_fullscreenButton = nullptr;
	HWND m_fullscreenBanner = nullptr;
	HWND m_fullscreenStatus = nullptr;
	HWND m_exitFullscreenButton = nullptr;
	HWND m_control = nullptr;
	HWND m_parent = nullptr;
	int m_infoHeight = 30;
	int m_infoInset = 10;
	int m_buttonWidth = 100;
	int m_edgeHeight = 5;
	int m_bannerWidth = 340;
	int m_bannerHeight = 42;
	int m_bannerProgress = 0;
	ULONGLONG m_bannerTick = 0;
	ULONGLONG m_nextLatencyRead = 0;
	std::wstring m_protocol;
	std::function<unsigned long()> m_readLatency;
	SIZE m_remoteSize{};
	WINDOWPLACEMENT m_windowPlacement{sizeof(WINDOWPLACEMENT)};
	LONG_PTR m_windowStyle = 0;
	bool m_wasTopmost = false;
	bool m_fullscreen = false;
	bool m_fullscreenHotkey = false;
	ATL::CComPtr<IRDPSRAPIViewer> m_viewer;
	ATL::CComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
};

std::wstring RedirectInvitation(const std::wstring &invitation, unsigned short port);

} // namespace rd

#endif // __REMOTEDESK_SCREEN_H__
